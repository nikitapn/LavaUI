#!/usr/bin/env bash
# The host-driven async executor prototype (README.md): the guest for the
# Swift WASM SDK, the WasmKit host for this machine. Needs Swift 6.4.3 and
# its swift-6.4.3-RELEASE_wasm SDK installed (`swift sdk list`).
set -euo pipefail
cd "$(dirname "$0")/.."
build="$PWD/.build"

swift build --package-path async/guest --build-system native --scratch-path "$build/async-guest" \
    --swift-sdk swift-6.4.3-RELEASE_wasm -c release \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start -Xlinker --export=lava_event \
    -Xlinker --export=lava_alloc -Xlinker --export=lava_free -Xlinker --strip-all
swift build --package-path async/host --build-system native -c release \
    --scratch-path "$build/async-host" --cache-path "$build/swift-cache" --force-resolved-versions

echo "Run: $build/async-host/release/async-extension-host $build/async-guest/wasm32-unknown-wasip1/release/Model.wasm"
