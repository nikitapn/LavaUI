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

# The same host over Wasmtime's C API, from the core prototype's download
# (scripts/build.sh --dependencies-only fetches it).
wasmtime_root="$build/deps/wasmtime-v40.0.4-x86_64-linux-c-api"
if [[ -f $wasmtime_root/lib/libwasmtime.so ]]; then
    cmake -S async/wasmtime -B "$build/async-wasmtime" -DCMAKE_BUILD_TYPE=Release -DWASMTIME_ROOT="$wasmtime_root"
    cmake --build "$build/async-wasmtime"
fi

model="$build/async-guest/wasm32-unknown-wasip1/release/Model.wasm"
echo "Run: $build/async-host/release/async-extension-host $model"
echo "     $build/async-wasmtime/async-extension-host-wasmtime $model"
