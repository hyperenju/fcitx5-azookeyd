#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// Minimal romaji -> hiragana converter (standalone, STL only)
class MinimalRomajiKana {
public:
    void reset() {
        baseCommitted_.clear();
        committed_.clear();
        pending_.clear();
        history_.clear();
    }

    void inputChar(char c) {
        history_.push_back(c);
        recompute();
    }

    void backspace() {
        if (!history_.empty()) {
            history_.pop_back();
            recompute();
            return;
        }
        if (baseCommitted_.empty()) {
            return;
        }
        eraseLastUtf8Char(&baseCommitted_);
        recompute();
    }

    void flush() {
        // Commit remaining pending on explicit finalize.
        commitPending();
        baseCommitted_ = committed_;
        history_.clear();
    }

    std::string committedKana() const { return committed_; }
    std::string pendingRoman() const { return pending_; }

    std::string composingKana() const {
        // Preview: apply rules to a copy without final flush.
        std::string tmpCommitted = committed_;
        std::string tmpPending = pending_;
        applyRulesTo(tmpCommitted, tmpPending, /*flush=*/false);
        return tmpCommitted;
    }

private:
    void recompute() {
        committed_ = baseCommitted_;
        pending_.clear();
        for (char raw : history_) {
            char c = normalize(raw);
            if (!isAsciiLetter(c)) {
                if (raw == '-') {
                    commitPendingAndAppend("ー");
                    continue;
                }
                if (raw == '.') {
                    commitPendingAndAppend("。");
                    continue;
                }
                if (raw == ',') {
                    commitPendingAndAppend("、");
                    continue;
                }
                if (isAsciiPrintableSymbolOrDigit(raw)) {
                    commitPendingAndAppend(toFullwidthAscii(raw));
                    continue;
                }
                // Unsupported: commit pending and pass through as-is.
                commitPending();
                committed_.push_back(raw);
                continue;
            }
            pending_.push_back(c);
            applyRules(/*flush=*/false);
        }
    }

    void applyRules(bool flush) {
        applyRulesTo(committed_, pending_, flush);
    }

    void commitPending() {
        applyRules(/*flush=*/true);
        if (pending_ == "n") {
            committed_ += "ん";
            pending_.clear();
        }
    }

    void commitPendingAndAppend(const std::string &text) {
        commitPending();
        committed_ += text;
    }

    static void applyRulesTo(std::string &committed, std::string &pending,
                             bool flush) {
        bool progressed = true;
        while (progressed) {
            progressed = false;
            if (pending.size() == 2 && pending == "nn") {
                committed += "ん";
                pending.clear();
                progressed = true;
                continue;
            }
            if (pending.size() >= 2 && pending[0] == 'n' &&
                !isVowelOrY(pending[1])) {
                committed += "ん";
                pending.erase(0, 1);
                progressed = true;
                continue;
            }
            if (pending.size() >= 2 && pending[0] == pending[1] &&
                isSokuonConsonant(pending[0])) {
                committed += "っ";
                pending.erase(0, 1);
                progressed = true;
                continue;
            }

            const auto &table = romajiTable();
            const auto &keys = romajiKeys();
            size_t maxLen = maxKeyLength();
            size_t limit = std::min(maxLen, pending.size());
            size_t matchLen = 0;
            const std::string *matchKana = nullptr;
            for (size_t len = limit; len >= 1; --len) {
                std::string_view cand(pending.data(), len);
                auto it = table.find(std::string(cand));
                if (it != table.end()) {
                    if (!flush && pending.size() == len &&
                        hasLongerPrefix(cand, keys)) {
                        break;
                    }
                    matchLen = len;
                    matchKana = &it->second;
                    break;
                }
                if (len == 1) {
                    break;
                }
            }
            if (matchLen > 0 && matchKana) {
                committed += *matchKana;
                pending.erase(0, matchLen);
                progressed = true;
                continue;
            }
        }
    }

    static bool hasLongerPrefix(std::string_view prefix,
                                const std::vector<std::string> &keys) {
        for (const auto &key : keys) {
            if (key.size() > prefix.size() &&
                key.compare(0, prefix.size(), prefix) == 0) {
                return true;
            }
        }
        return false;
    }

    static bool isAsciiLetter(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }

    static char normalize(char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    static bool isVowel(char c) {
        return c == 'a' || c == 'i' || c == 'u' || c == 'e' || c == 'o';
    }

    static bool isVowelOrY(char c) { return isVowel(c) || c == 'y'; }

    static bool isSokuonConsonant(char c) {
        if (!isAsciiLetter(c)) {
            return false;
        }
        c = normalize(c);
        if (isVowel(c) || c == 'n' || c == 'y' || c == 'w') {
            return false;
        }
        return true;
    }

    static bool isAsciiPrintableSymbolOrDigit(char c) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x21 || uc > 0x7E) {
            return false;
        }
        return !isAsciiLetter(c);
    }

    static std::string toFullwidthAscii(char c) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x21 || uc > 0x7E) {
            return std::string(1, c);
        }
        uint32_t codepoint = 0xFF01 + (uc - 0x21);
        std::string out;
        if (codepoint <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
            out.push_back(
                static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
        return out;
    }

    static const std::unordered_map<std::string, std::string> &romajiTable() {
        static const std::unordered_map<std::string, std::string> table = {
            {"a", "あ"}, {"i", "い"}, {"u", "う"}, {"e", "え"}, {"o", "お"},
            {"ka", "か"}, {"ki", "き"}, {"ku", "く"}, {"ke", "け"},
            {"ko", "こ"},
            {"sa", "さ"}, {"shi", "し"}, {"si", "し"}, {"su", "す"},
            {"se", "せ"}, {"so", "そ"},
            {"ta", "た"}, {"chi", "ち"}, {"ti", "ち"}, {"tsu", "つ"},
            {"tu", "つ"}, {"te", "て"}, {"to", "と"},
            {"na", "な"}, {"ni", "に"}, {"nu", "ぬ"}, {"ne", "ね"},
            {"no", "の"},
            {"ha", "は"}, {"hi", "ひ"}, {"fu", "ふ"}, {"hu", "ふ"},
            {"he", "へ"}, {"ho", "ほ"},
            {"ma", "ま"}, {"mi", "み"}, {"mu", "む"}, {"me", "め"},
            {"mo", "も"},
            {"ya", "や"}, {"yu", "ゆ"}, {"yo", "よ"},
            {"ra", "ら"}, {"ri", "り"}, {"ru", "る"}, {"re", "れ"},
            {"ro", "ろ"},
            {"wa", "わ"}, {"wo", "を"},
            {"ga", "が"}, {"gi", "ぎ"}, {"gu", "ぐ"}, {"ge", "げ"},
            {"go", "ご"},
            {"za", "ざ"}, {"ji", "じ"}, {"zi", "じ"}, {"zu", "ず"},
            {"ze", "ぜ"}, {"zo", "ぞ"},
            {"da", "だ"}, {"di", "じ"}, {"du", "ず"}, {"de", "で"},
            {"do", "ど"},
            {"dhi", "でぃ"},
            {"ba", "ば"}, {"bi", "び"}, {"bu", "ぶ"}, {"be", "べ"},
            {"bo", "ぼ"},
            {"pa", "ぱ"}, {"pi", "ぴ"}, {"pu", "ぷ"}, {"pe", "ぺ"},
            {"po", "ぽ"},
            {"kya", "きゃ"}, {"kyu", "きゅ"}, {"kyo", "きょ"},
            {"sha", "しゃ"}, {"shu", "しゅ"}, {"sho", "しょ"},
            {"cha", "ちゃ"}, {"chu", "ちゅ"}, {"cho", "ちょ"},
            {"nya", "にゃ"}, {"nyu", "にゅ"}, {"nyo", "にょ"},
            {"hya", "ひゃ"}, {"hyu", "ひゅ"}, {"hyo", "ひょ"},
            {"mya", "みゃ"}, {"myu", "みゅ"}, {"myo", "みょ"},
            {"rya", "りゃ"}, {"ryu", "りゅ"}, {"ryo", "りょ"},
            {"gya", "ぎゃ"}, {"gyu", "ぎゅ"}, {"gyo", "ぎょ"},
            {"bya", "びゃ"}, {"byu", "びゅ"}, {"byo", "びょ"},
            {"pya", "ぴゃ"}, {"pyu", "ぴゅ"}, {"pyo", "ぴょ"},
            {"ja", "じゃ"}, {"ju", "じゅ"}, {"jo", "じょ"},
        };
        return table;
    }

    static const std::vector<std::string> &romajiKeys() {
        static const std::vector<std::string> keys = []() {
            std::vector<std::string> result;
            result.reserve(romajiTable().size());
            for (const auto &kv : romajiTable()) {
                result.push_back(kv.first);
            }
            return result;
        }();
        return keys;
    }

    static size_t maxKeyLength() {
        static const size_t maxLen = []() {
            size_t maxLen = 0;
            for (const auto &kv : romajiTable()) {
                maxLen = std::max(maxLen, kv.first.size());
            }
            return maxLen;
        }();
        return maxLen;
    }

    static void eraseLastUtf8Char(std::string *text) {
        if (text->empty()) {
            return;
        }
        size_t i = text->size();
        while (i > 0) {
            unsigned char c = static_cast<unsigned char>((*text)[i - 1]);
            if ((c & 0xC0) != 0x80) {
                break;
            }
            --i;
        }
        if (i == 0) {
            text->clear();
            return;
        }
        text->erase(i - 1);
    }

    std::string baseCommitted_;
    std::string committed_;
    std::string pending_;
    std::string history_;
};
