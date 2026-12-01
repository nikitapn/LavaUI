#!/usr/bin/env bash
# Builds the paired `SwiftTestRunner` WASM extension (`view.wasm` + `model.wasm`).
# Pass `--install` to copy `extension.json`, `view.wasm`, and `model.wasm` into
# `${XDG_DATA_HOME:-$HOME/.local/share}/lavaeditor/extensions/examples.swift-test-runner/`.
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SDK="${SWIFT_WASM_SDK:-swift-6.4.3-RELEASE_wasm}"
MAX_BYTES="${LAVA_WASM_MAX_BYTES:-16777216}"

echo "SwiftTestRunner: building model.wasm…"
swift build \
    --package-path "$DIR" \
    --build-system native \
    --swift-sdk "$SDK" \
    -c release \
    --product SwiftTestModel \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start \
    -Xlinker --export=lava_alloc \
    -Xlinker --export=lava_free \
    -Xlinker --export=lava_event \
    -Xlinker --strip-all

echo "SwiftTestRunner: building view.wasm…"
swift build \
    --package-path "$DIR" \
    --build-system native \
    --swift-sdk "$SDK" \
    -c release \
    --product SwiftTestView \
    -Xcxx -fno-exceptions \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start \
    -Xlinker --export=lava_frame \
    -Xlinker --export=lava_input \
    -Xlinker --export=lava_channel_event \
    -Xlinker --strip-all

cp "$DIR/.build/wasm32-unknown-wasip1/release/SwiftTestModel.wasm" "$DIR/model.wasm"
cp "$DIR/.build/wasm32-unknown-wasip1/release/SwiftTestView.wasm" "$DIR/view.wasm"

for artifact in model.wasm view.wasm; do
    SIZE="$(wc -c < "$DIR/$artifact")"
    echo "SwiftTestRunner: built $DIR/$artifact ($SIZE bytes)"
    if [ "$SIZE" -gt "$MAX_BYTES" ]; then
        echo "SwiftTestRunner: FAIL — $artifact ($SIZE bytes) exceeds $MAX_BYTES" >&2
        exit 1
    fi
done

if [ "${1:-}" = "--install" ]; then
    BASE="${XDG_DATA_HOME:-$HOME/.local/share}/lavaeditor/extensions/examples.swift-test-runner"
    mkdir -p "$BASE"
    cp "$DIR/extension.json" "$DIR/view.wasm" "$DIR/model.wasm" "$BASE/"
    echo "SwiftTestRunner: installed to $BASE"
fi
