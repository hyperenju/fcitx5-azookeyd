/*
 * Minimal fcitx5 addon for azookey-cli
 * Phase1: preedit -> azookey-cli -> candidates -> commit
 */

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "fcitx-utils/key.h"
#include "fcitx-utils/keysym.h"
#include "fcitx-utils/log.h"
#include "fcitx-utils/macros.h"
#include "fcitx-utils/textformatflags.h"
#include "fcitx-utils/utf8.h"
#include "fcitx-utils/event.h"
#include "fcitx/addonfactory.h"
#include "fcitx/addonmanager.h"
#include "fcitx/candidatelist.h"
#include "fcitx/event.h"
#include "fcitx/inputcontext.h"
#include "fcitx/inputcontextmanager.h"
#include "fcitx/inputcontextproperty.h"
#include "fcitx/inputmethodengine.h"
#include "fcitx/inputmethodentry.h"
#include "fcitx/inputpanel.h"
#include "fcitx/instance.h"
#include "fcitx/text.h"
#include "minimal_romaji_kana.h"

namespace fcitx {
namespace {

constexpr int kMaxCandidatesToShow = 5;
const char kAzookeySocketPath[] = "/tmp/azookeyd.sock";

class UniqueFd {
public:
    explicit UniqueFd(int fd) : fd_(fd) {}
    ~UniqueFd() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    UniqueFd(const UniqueFd &) = delete;
    UniqueFd &operator=(const UniqueFd &) = delete;
    UniqueFd(UniqueFd &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd &operator=(UniqueFd &&other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) {
                close(fd_);
            }
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    int get() const { return fd_; }
    bool valid() const { return fd_ >= 0; }

private:
    int fd_ = -1;
};

std::string toFullwidthAscii(const std::string &input) {
    std::string out;
    out.reserve(input.size() * 3);
    for (unsigned char c : input) {
        if (c >= 0x21 && c <= 0x7E) {
            uint32_t codepoint = 0xFF01 + (c - 0x21);
            if (codepoint <= 0x7FF) {
                out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
                out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
                out.push_back(
                    static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
            }
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

struct SegmentRange {
    int start = 0;
    int end = 0;
};

struct Segment {
    std::string text;
    SegmentRange inputRange;
};

struct Candidate {
    std::string text;
    double score = 0.0;
    std::vector<Segment> segments;
};

class AzookeyEngine;

class AzookeyCandidateWord : public CandidateWord {
public:
    AzookeyCandidateWord(AzookeyEngine *engine, std::string text, int index)
        : CandidateWord(Text(std::move(text))), engine_(engine), index_(index) {}

    void select(InputContext *inputContext) const override;

private:
    AzookeyEngine *engine_;
    int index_;
};

struct AzookeyState : public InputContextProperty {
    MinimalRomajiKana romaji;
    bool isConverting = false;
    std::vector<Candidate> candidates;
    int selectedIndex = -1;
    int currentSegmentIndex = -1;
    std::string fullInput;
    CommonCandidateList *candidateList = nullptr;

    void updatePreedit(InputContext *ic) {
        if (isConverting && selectedIndex >= 0 &&
            selectedIndex < static_cast<int>(candidates.size())) {
            updatePreeditWithSegment(ic, candidates[selectedIndex]);
            return;
        }
        std::string text = romaji.committedKana();
        if (!romaji.pendingRoman().empty()) {
            text += toFullwidthAscii(romaji.pendingRoman());
        }
        Text preedit(text);
        preedit.setCursor(static_cast<int>(text.size()));
        ic->inputPanel().setPreedit(preedit);
        ic->updatePreedit();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    }

    void updatePreeditWithSegment(InputContext *ic, const Candidate &cand) {
        Text preedit;
        if (cand.segments.empty() || currentSegmentIndex < 0 ||
            currentSegmentIndex >= static_cast<int>(cand.segments.size())) {
            preedit = Text(cand.text);
        } else {
            for (size_t i = 0; i < cand.segments.size(); ++i) {
                TextFormatFlags flags = TextFormatFlag::NoFlag;
                if (static_cast<int>(i) == currentSegmentIndex) {
                    flags = TextFormatFlag::HighLight;
                }
                preedit.append(cand.segments[i].text, flags);
            }
        }
        preedit.setCursor(static_cast<int>(preedit.toString().size()));
        ic->inputPanel().setPreedit(preedit);
        ic->updatePreedit();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    }

    void clearCandidates(InputContext *ic) {
        candidates.clear();
        selectedIndex = -1;
        currentSegmentIndex = -1;
        isConverting = false;
        fullInput.clear();
        candidateList = nullptr;
        ic->inputPanel().setCandidateList(std::unique_ptr<CandidateList>());
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    }

    void reset(InputContext *ic) {
        romaji.reset();
        clearCandidates(ic);
        ic->inputPanel().setPreedit(Text());
        ic->updatePreedit();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    }
};

class AzookeyEngine final : public InputMethodEngineV3 {
public:
    explicit AzookeyEngine(Instance *instance) : instance_(instance) {
        instance_->inputContextManager().registerProperty("azookeyState",
                                                          &factory_);
        reconvertEvent_ = instance_->eventLoop().addAsyncEvent(
            [this](EventSource *) { return handleReconvertResult(); });
    }

    std::vector<InputMethodEntry> listInputMethods() override {
        std::vector<InputMethodEntry> result;
        InputMethodEntry entry("azookey", "Azookey", "ja", "azookey");
        entry.setLabel("AZ");
        result.push_back(std::move(entry));
        return result;
    }

    void keyEvent(const InputMethodEntry &entry, KeyEvent &event) override {
        FCITX_UNUSED(entry);
        if (event.isRelease()) {
            return;
        }

        auto *ic = event.inputContext();
        auto *state = ic->propertyFor(&factory_);
        const auto &key = event.key();

        FCITX_DEBUG() << "azookey keyEvent: " << key.toString()
                      << " committed=" << state->romaji.committedKana()
                      << " pending=" << state->romaji.pendingRoman()
                      << " converting=" << state->isConverting;

        if (key.isModifier()) {
            return;
        }

        if (state->isConverting) {
            if (handleConvertingKey(ic, state, key)) {
                event.filterAndAccept();
            }
            return;
        }

        if (handleComposingKey(ic, state, key)) {
            event.filterAndAccept();
        }
    }

    void reset(const InputMethodEntry &entry, InputContextEvent &event) override {
        FCITX_UNUSED(entry);
        auto *ic = event.inputContext();
        auto *state = ic->propertyFor(&factory_);
        state->reset(ic);
        reconvertInFlight_.store(false);
    }

    void commitCandidate(InputContext *ic, int index) {
        auto *state = ic->propertyFor(&factory_);
        if (!state->isConverting) {
            return;
        }
        if (index < 0 || index >= static_cast<int>(state->candidates.size())) {
            return;
        }
        ic->commitString(state->candidates[index].text);
        state->reset(ic);
    }

private:
    bool handleComposingKey(InputContext *ic, AzookeyState *state,
                            const Key &key) {
        if (key.sym() == FcitxKey_Escape) {
            state->reset(ic);
            return true;
        }

        if (key.sym() == FcitxKey_BackSpace) {
            if (!state->romaji.committedKana().empty() ||
                !state->romaji.pendingRoman().empty()) {
                state->romaji.backspace();
                state->updatePreedit(ic);
                return true;
            }
            return false;
        }

        if (key.sym() == FcitxKey_Return || key.sym() == FcitxKey_KP_Enter) {
            state->romaji.flush();
            std::string text = state->romaji.committedKana();
            if (!text.empty()) {
                ic->commitString(text);
                state->reset(ic);
                return true;
            }
            return false;
        }

        if (key.sym() == FcitxKey_space || key.sym() == FcitxKey_Henkan ||
            key.sym() == FcitxKey_Tab) {
            if (state->romaji.composingKana().empty()) {
                return false;
            }
            FCITX_DEBUG() << "azookey start conversion: "
                          << state->romaji.composingKana();
            startConversion(ic, state);
            return true;
        }

        if (key.isSimple()) {
            std::string chr = Key::keySymToUTF8(key.sym());
            if (!chr.empty()) {
                state->romaji.inputChar(chr[0]);
                FCITX_DEBUG() << "azookey append: " << chr
                              << " -> " << state->romaji.composingKana();
                state->updatePreedit(ic);
                return true;
            }
        }

        return false;
    }

    bool handleConvertingKey(InputContext *ic, AzookeyState *state,
                             const Key &key) {
        if (key.sym() == FcitxKey_Escape) {
            state->reset(ic);
            return true;
        }

        if (key.sym() == FcitxKey_BackSpace) {
            if (!state->romaji.committedKana().empty() ||
                !state->romaji.pendingRoman().empty()) {
                state->romaji.backspace();
                state->clearCandidates(ic);
                state->updatePreedit(ic);
                return true;
            }
            return false;
        }

        if (key.sym() == FcitxKey_Left) {
            if (state->currentSegmentIndex > 0) {
                state->currentSegmentIndex--;
                state->updatePreedit(ic);
            }
            return true;
        }

        if (key.sym() == FcitxKey_Right) {
            const int maxIndex = segmentCountForSelected(*state) - 1;
            if (maxIndex >= 0 && state->currentSegmentIndex < maxIndex) {
                state->currentSegmentIndex++;
                state->updatePreedit(ic);
            }
            return true;
        }

        if (key.sym() == FcitxKey_Return || key.sym() == FcitxKey_KP_Enter) {
            commitCandidate(ic, state->selectedIndex);
            return true;
        }

        if (key.sym() == FcitxKey_space) {
            if (key.states().test(KeyState::Ctrl) &&
                !reconvertInFlight_.load() &&
                state->currentSegmentIndex >= 0) {
                startReconversion(ic, state);
                return true;
            }
            if (key.states().test(KeyState::Shift)) {
                moveCandidate(state, false);
            } else {
                moveCandidate(state, true);
            }
            state->updatePreedit(ic);
            return true;
        }

        if (key.sym() == FcitxKey_Tab) {
            if (key.states().test(KeyState::Shift)) {
                moveCandidate(state, false);
            } else {
                moveCandidate(state, true);
            }
            state->updatePreedit(ic);
            return true;
        }

        if (key.isSimple()) {
            std::string chr = Key::keySymToUTF8(key.sym());
            if (!chr.empty()) {
                commitCandidate(ic, state->selectedIndex);
                state->romaji.inputChar(chr[0]);
                state->updatePreedit(ic);
                return true;
            }
        }

        if (key.sym() == FcitxKey_Up) {
            moveCandidate(state, false);
            state->updatePreedit(ic);
            return true;
        }

        if (key.sym() == FcitxKey_Down) {
            moveCandidate(state, true);
            state->updatePreedit(ic);
            return true;
        }

        return false;
    }

    void startConversion(InputContext *ic, AzookeyState *state) {
        state->romaji.flush();
        const std::string input = state->romaji.committedKana();
        if (input.empty()) {
            state->updatePreedit(ic);
            return;
        }
        state->fullInput = input;
        std::string output;
        if (!requestCandidates(input, std::string(), &output)) {
            FCITX_ERROR() << "Failed to run azookey-cli";
            state->clearCandidates(ic);
            state->updatePreedit(ic);
            return;
        }

        std::vector<Candidate> candidates;
        if (!parseCandidates(output, &candidates)) {
            FCITX_ERROR() << "Failed to parse azookey-cli JSON output";
            state->clearCandidates(ic);
            state->updatePreedit(ic);
            return;
        }

        if (candidates.empty()) {
            FCITX_INFO() << "azookey-cli returned no candidates";
            state->clearCandidates(ic);
            state->updatePreedit(ic);
            return;
        }

        state->candidates = std::move(candidates);
        state->isConverting = true;
        updateCandidateList(ic, state);
        state->updatePreedit(ic);
    }

    bool requestCandidates(const std::string &input, const std::string &context,
                           std::string *output) {
        nlohmann::json payload = { {"input", input} };
        if (!context.empty()) {
            payload["context"] = context;
        }
        const std::string inputJson = payload.dump();
        FCITX_INFO() << "azookey-cli request: " << input;
        return runAzookeyd(inputJson, output);
    }

    bool runAzookeyd(const std::string &inputJson, std::string *output) {
        UniqueFd sock(socket(AF_UNIX, SOCK_STREAM, 0));
        if (!sock.valid()) {
            FCITX_ERROR() << "socket() failed: " << std::strerror(errno);
            return false;
        }
        sockaddr_un addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s",
                      kAzookeySocketPath);
        if (connect(sock.get(), reinterpret_cast<sockaddr *>(&addr),
                    sizeof(addr)) != 0) {
            FCITX_ERROR() << "connect() failed: " << std::strerror(errno);
            return false;
        }

        uint32_t len = static_cast<uint32_t>(inputJson.size());
        std::string payload;
        payload.resize(sizeof(len) + inputJson.size());
        encodeLE32(len, payload.data());
        std::memcpy(payload.data() + sizeof(len), inputJson.data(),
                    inputJson.size());
        if (!writeAll(sock.get(), payload)) {
            FCITX_ERROR() << "Failed to write to azookeyd socket";
            return false;
        }

        uint32_t respLen = 0;
        std::string lengthBuf;
        if (!readN(sock.get(), sizeof(respLen), &lengthBuf)) {
            FCITX_ERROR() << "Failed to read response length";
            return false;
        }
        respLen = decodeLE32(lengthBuf.data());
        if (!readN(sock.get(), respLen, output)) {
            FCITX_ERROR() << "Failed to read response body";
            return false;
        }
        return true;
    }

    static bool writeAll(int fd, const std::string &data) {
        const char *buf = data.data();
        size_t remaining = data.size();
        while (remaining > 0) {
            ssize_t written = write(fd, buf, remaining);
            if (written < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            buf += written;
            remaining -= static_cast<size_t>(written);
        }
        return true;
    }

    static bool readN(int fd, size_t size, std::string *out) {
        out->clear();
        out->resize(size);
        size_t offset = 0;
        while (offset < size) {
            ssize_t n = read(fd, out->data() + offset, size - offset);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                return false;
            }
            offset += static_cast<size_t>(n);
        }
        return true;
    }

    static void encodeLE32(uint32_t value, char *out) {
        out[0] = static_cast<char>(value & 0xFF);
        out[1] = static_cast<char>((value >> 8) & 0xFF);
        out[2] = static_cast<char>((value >> 16) & 0xFF);
        out[3] = static_cast<char>((value >> 24) & 0xFF);
    }

    static uint32_t decodeLE32(const char *in) {
        return static_cast<uint32_t>(static_cast<unsigned char>(in[0])) |
               (static_cast<uint32_t>(static_cast<unsigned char>(in[1])) << 8) |
               (static_cast<uint32_t>(static_cast<unsigned char>(in[2])) << 16) |
               (static_cast<uint32_t>(static_cast<unsigned char>(in[3])) << 24);
    }

    static bool parseCandidates(const std::string &jsonText,
                                std::vector<Candidate> *out) {
        const auto json = nlohmann::json::parse(jsonText, nullptr, false);
        if (json.is_discarded()) {
            return false;
        }

        const auto it = json.find("candidates");
        if (it == json.end() || !it->is_array()) {
            return false;
        }

        for (const auto &item : *it) {
            if (!item.is_object()) {
                continue;
            }
            const auto textIt = item.find("text");
            if (textIt == item.end() || !textIt->is_string()) {
                continue;
            }
            Candidate cand;
            cand.text = textIt->get<std::string>();
            cand.score = item.value("score", 0.0);

            const auto segIt = item.find("segments");
            if (segIt != item.end() && segIt->is_array()) {
                for (const auto &seg : *segIt) {
                    if (!seg.is_object()) {
                        continue;
                    }
                    Segment segment;
                    segment.text = seg.value("text", "");
                    const auto rangeIt = seg.find("inputRange");
                    if (rangeIt != seg.end() && rangeIt->is_object()) {
                        segment.inputRange.start =
                            rangeIt->value("start", 0);
                        segment.inputRange.end = rangeIt->value("end", 0);
                    }
                    cand.segments.push_back(std::move(segment));
                }
            }

            out->push_back(std::move(cand));
        }

        return true;
    }

    void updateCandidateList(InputContext *ic, AzookeyState *state) {
        updateCandidateList(ic, state, kUseFirstSegment);
    }

    void updateCandidateList(InputContext *ic, AzookeyState *state,
                             int initialSegmentIndex) {
        auto list = std::make_unique<CommonCandidateList>();
        list->setLayoutHint(CandidateLayoutHint::Vertical);
        list->setPageSize(kMaxCandidatesToShow);

        const int count = std::min(
            kMaxCandidatesToShow, static_cast<int>(state->candidates.size()));
        for (int i = 0; i < count; ++i) {
            list->append<AzookeyCandidateWord>(this, state->candidates[i].text,
                                               i);
        }

        list->setCursorIndex(0);
        state->selectedIndex = 0;
        if (initialSegmentIndex == kUseFirstSegment) {
            state->currentSegmentIndex = clampSegmentIndex(
                0, state->candidates[0]);
        } else {
            state->currentSegmentIndex = clampSegmentIndex(
                initialSegmentIndex, state->candidates[0]);
        }
        state->candidateList = list.get();
        ic->inputPanel().setCandidateList(std::move(list));
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    }

    void moveCandidate(AzookeyState *state, bool next) {
        if (!state->candidateList) {
            return;
        }
        if (next) {
            state->candidateList->nextCandidate();
        } else {
            state->candidateList->prevCandidate();
        }
        state->selectedIndex = state->candidateList->globalCursorIndex();
        if (state->selectedIndex >= 0 &&
            state->selectedIndex < static_cast<int>(state->candidates.size())) {
            state->currentSegmentIndex =
                clampSegmentIndex(0, state->candidates[state->selectedIndex]);
        } else {
            state->currentSegmentIndex = -1;
        }
    }

    static int segmentCountForSelected(const AzookeyState &state) {
        if (state.selectedIndex < 0 ||
            state.selectedIndex >= static_cast<int>(state.candidates.size())) {
            return 0;
        }
        return static_cast<int>(
            state.candidates[state.selectedIndex].segments.size());
    }

    static int lastSegmentIndex(const Candidate &cand) {
        if (cand.segments.empty()) {
            return -1;
        }
        return static_cast<int>(cand.segments.size() - 1);
    }

    static int clampSegmentIndex(int index, const Candidate &cand) {
        const int maxIndex = lastSegmentIndex(cand);
        if (maxIndex < 0) {
            return -1;
        }
        if (index < 0) {
            return 0;
        }
        if (index > maxIndex) {
            return maxIndex;
        }
        return index;
    }

    static std::string prefixTextForSegment(const Candidate &cand,
                                            int segmentIndex) {
        std::string prefix;
        for (int i = 0; i < segmentIndex; ++i) {
            prefix += cand.segments[i].text;
        }
        return prefix;
    }

    static std::string substrFromCharIndex(const std::string &text,
                                           int charIndex) {
        if (charIndex <= 0) {
            return text;
        }
        const size_t len = utf8::length(text);
        if (static_cast<size_t>(charIndex) >= len) {
            return std::string();
        }
        const auto byteOffset = utf8::ncharByteLength(text.begin(), charIndex);
        return text.substr(static_cast<size_t>(byteOffset));
    }

    static std::vector<Candidate> mergeReconversionCandidates(
        const std::vector<Candidate> &partialCandidates,
        const std::string &prefixText, int inputOffset) {
        std::vector<Candidate> merged;
        merged.reserve(partialCandidates.size());
        for (const auto &cand : partialCandidates) {
            Candidate out;
            out.text = prefixText + cand.text;
            Segment prefixSeg;
            prefixSeg.text = prefixText;
            prefixSeg.inputRange.start = 0;
            prefixSeg.inputRange.end = inputOffset;
            out.segments.push_back(std::move(prefixSeg));
            for (const auto &seg : cand.segments) {
                Segment newSeg = seg;
                newSeg.inputRange.start += inputOffset;
                newSeg.inputRange.end += inputOffset;
                out.segments.push_back(std::move(newSeg));
            }
            merged.push_back(std::move(out));
        }
        return merged;
    }

    void startReconversion(InputContext *ic, AzookeyState *state) {
        if (reconvertInFlight_.exchange(true)) {
            return;
        }
        if (state->selectedIndex < 0 ||
            state->selectedIndex >= static_cast<int>(state->candidates.size())) {
            reconvertInFlight_.store(false);
            return;
        }
        const Candidate &cand = state->candidates[state->selectedIndex];
        if (cand.segments.empty() || state->currentSegmentIndex < 0 ||
            state->currentSegmentIndex >= static_cast<int>(cand.segments.size())) {
            reconvertInFlight_.store(false);
            return;
        }
        const int inputOffset =
            cand.segments[state->currentSegmentIndex].inputRange.start;
        const std::string prefixText =
            prefixTextForSegment(cand, state->currentSegmentIndex);
        const std::string partialInput =
            substrFromCharIndex(state->fullInput, inputOffset);
        if (partialInput.empty()) {
            reconvertInFlight_.store(false);
            return;
        }

        std::thread([this, ic, prefixText, partialInput, inputOffset]() {
            std::string output;
            bool ok = requestCandidates(partialInput, prefixText, &output);
            std::vector<Candidate> partialCandidates;
            if (ok) {
                ok = parseCandidates(output, &partialCandidates);
            }
            std::optional<ReconvertResult> result;
            if (ok) {
                const auto merged =
                    mergeReconversionCandidates(partialCandidates, prefixText,
                                                inputOffset);
                if (!merged.empty()) {
                    ReconvertResult res;
                    res.ic = ic;
                    res.candidates = merged;
                    res.initialSegmentIndex = 1;
                    result = std::move(res);
                }
            }
            {
                std::lock_guard<std::mutex> lock(reconvertMutex_);
                reconvertResult_ = std::move(result);
            }
            if (reconvertEvent_) {
                reconvertEvent_->send();
            }
        }).detach();
    }

    bool handleReconvertResult() {
        std::optional<ReconvertResult> result;
        {
            std::lock_guard<std::mutex> lock(reconvertMutex_);
            result = std::move(reconvertResult_);
            reconvertResult_.reset();
        }
        reconvertInFlight_.store(false);
        if (!result) {
            return true;
        }
        auto *ic = result->ic;
        if (!ic) {
            return true;
        }
        auto *state = ic->propertyFor(&factory_);
        state->candidates = std::move(result->candidates);
        state->isConverting = true;
        updateCandidateList(ic, state, result->initialSegmentIndex);
        state->updatePreedit(ic);
        return true;
    }

    static void eraseLastChar(std::string *text) {
        if (text->empty()) {
            return;
        }
        const size_t len = utf8::length(*text);
        if (len == 0) {
            text->clear();
            return;
        }
        const auto bytes = utf8::ncharByteLength(text->begin(), len - 1);
        text->erase(static_cast<size_t>(bytes));
    }

    Instance *instance_;
    struct ReconvertResult {
        InputContext *ic = nullptr;
        std::vector<Candidate> candidates;
        int initialSegmentIndex = -1;
    };
    std::mutex reconvertMutex_;
    std::optional<ReconvertResult> reconvertResult_;
    std::atomic_bool reconvertInFlight_{false};
    std::unique_ptr<EventSourceAsync> reconvertEvent_;
    static constexpr int kUseFirstSegment = -2;
    FactoryFor<AzookeyState> factory_{[](InputContext &) {
        return new AzookeyState();
    }};
};

void AzookeyCandidateWord::select(InputContext *inputContext) const {
    engine_->commitCandidate(inputContext, index_);
}

class AzookeyFactory : public AddonFactory {
public:
    AddonInstance *create(AddonManager *manager) override {
        return new AzookeyEngine(manager->instance());
    }
};

} // namespace
} // namespace fcitx

FCITX_ADDON_FACTORY_V2(azookey, fcitx::AzookeyFactory)
