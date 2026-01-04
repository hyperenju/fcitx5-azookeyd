# fcitx5-azookeyd (Phase1 minimal addon)

This is a minimal fcitx5 InputMethodEngine addon that sends the current preedit to `azookey-cli`, parses its JSON output, and shows candidates via the fcitx5 preedit/CandidateList API (no GTK/Qt UI).
This project is extremely experimental.

## Why nlohmann/json
- Fedora provides `json-devel` (nlohmann/json) as a header-only package.
- It avoids adding a custom JSON parser and keeps dependencies small and standard.

## Dependencies / Runtime requirements

- `azookeyd` must be running and listening on the Unix domain socket
  `/tmp/azookeyd.sock` (this addon connects directly to that socket).
- `azookey-cli` is used by `azookeyd` and is not invoked by the addon
  directly.

### Verified environment

- Fedora 43
- fcitx5
- azookeyd (listening on `/tmp/azookeyd.sock`)

## Build (Fedora 43)

```sh
sudo dnf install -y gcc-c++ cmake make pkgconf-pkg-config \
  fcitx5-devel json-devel

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DFCITX_INSTALL_USE_FCITX_SYS_PATHS=On

cmake --build build
sudo cmake --install build
```

## Restart fcitx5

```sh
fcitx5 -r
```

## Enable the IME

1. Run `fcitx5-configtool`.
2. Add the input method named `Azookey` (unique name: `azookey`).
3. Activate it from the input method list.

## Usage

1. Switch to the `Azookey` input method.
2. Type kana/romaji (e.g. `きょうはいいてんき`).
3. Press `Space` or `Henkan` to convert.
4. Use `Up/Down` to change selection.
5. Press `Enter` to commit the selected candidate.

## Future work

- Add `azookeyd` startup instructions.
- Provide configuration examples for `azookeyd`.

## Notes

- The `azookeyd` socket path is currently fixed in `src/azookey.cpp`.
- Errors will be logged via fcitx5 logging, and the preedit will be kept when conversion fails.
