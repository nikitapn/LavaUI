#!/usr/bin/env bash
# Builds the Foundation-free `JSONOverview` view.wasm extension.
# Pass `--install` to copy `extension.json` + `view.wasm` into
# `${XDG_DATA_HOME:-$HOME/.local/share}/lavaeditor/extensions/examples.json-overview/`.
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SDK="${SWIFT_WASM_SDK:-swift-6.4.3-RELEASE_wasm}"
MAX_BYTES="${LAVA_WASM_MAX_BYTES:-16777216}"

swift build \
    --package-path "$DIR" \
    --build-system native \
    --swift-sdk "$SDK" \
    -c release \
    --product JSONOverview \
    -Xcxx -fno-exceptions \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start \
    -Xlinker --export=lava_frame \
    -Xlinker --export=lava_input \
    -Xlinker --strip-all

WASM="$DIR/.build/wasm32-unknown-wasip1/release/JSONOverview.wasm"
cp "$WASM" "$DIR/view.wasm"

SIZE="$(wc -c < "$DIR/view.wasm")"
echo "JSONOverview: built $DIR/view.wasm ($SIZE bytes)"
if [ "$SIZE" -gt "$MAX_BYTES" ]; then
    echo "JSONOverview: FAIL — $SIZE bytes exceeds $MAX_BYTES" >&2
    exit 1
fi

if [ "${1:-}" = "--install" ]; then
    BASE="${XDG_DATA_HOME:-$HOME/.local/share}/lavaeditor/extensions/examples.json-overview"
    mkdir -p "$BASE"
    cp "$DIR/extension.json" "$DIR/view.wasm" "$BASE/"
    echo "JSONOverview: installed to $BASE"
fi
