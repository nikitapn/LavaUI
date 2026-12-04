#!/usr/bin/env bash
# Builds the GLSL extension (`model.wasm`). Pass
# `--install` to copy it into
# `${XDG_DATA_HOME:-$HOME/.local/share}/lavaeditor/extensions/examples.glsl/`,
# or `--link` to install it as symlinks into this folder, so a rebuild is
# picked up by an editor that is running.
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SDK="${SWIFT_WASM_SDK:-swift-6.4.3-RELEASE_wasm}"
MAX_BYTES="${LAVA_WASM_MAX_BYTES:-16777216}"

swift build \
    --package-path "$DIR" \
    --build-system native \
    --swift-sdk "$SDK" \
    -c release \
    --product GLSLModel \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start \
    -Xlinker --export=lava_alloc \
    -Xlinker --export=lava_free \
    -Xlinker --export=lava_event \
    -Xlinker --strip-all

cp "$DIR/.build/wasm32-unknown-wasip1/release/GLSLModel.wasm" "$DIR/model.wasm"
SIZE="$(wc -c < "$DIR/model.wasm")"
echo "GLSL: built $DIR/model.wasm ($SIZE bytes)"
if [ "$SIZE" -gt "$MAX_BYTES" ]; then
    echo "GLSL: FAIL — model.wasm ($SIZE bytes) exceeds $MAX_BYTES" >&2
    exit 1
fi

BASE="${XDG_DATA_HOME:-$HOME/.local/share}/lavaeditor/extensions/examples.glsl"
case "${1:-}" in
--install)
    mkdir -p "$BASE"
    cp "$DIR/extension.json" "$DIR/model.wasm" "$BASE/"
    echo "GLSL: installed to $BASE"
    ;;
--link)
    mkdir -p "$BASE"
    ln -sf "$DIR/extension.json" "$BASE/extension.json"
    ln -sf "$DIR/model.wasm" "$BASE/model.wasm"
    echo "GLSL: linked into $BASE"
    ;;
esac
