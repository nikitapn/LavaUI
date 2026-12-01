#!/bin/sh
# Builds the LavaUI WASI demo extension against the main package's `LavaUIGuest`
# SDK product, verifies it stays Foundation-free (size ceiling), builds the
# side-by-side comparison host, and runs the full differential check.
set -eu
cd "$(dirname "$0")/.."

sdk="${SWIFT_WASM_SDK:-swift-6.4.3-RELEASE_wasm}"
max_bytes="${LAVA_WASM_MAX_BYTES:-16777216}"

swift build \
    --package-path extension-host-poc/lavaui-guest \
    --build-system native \
    --swift-sdk "$sdk" \
    -c release \
    --product Demo \
    -Xcxx -fno-exceptions \
    -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --export=lava_start \
    -Xlinker --export=lava_frame \
    -Xlinker --export=lava_input \
    -Xlinker --strip-all

wasm="extension-host-poc/lavaui-guest/.build/wasm32-unknown-wasip1/release/Demo.wasm"
size=$(wc -c < "$wasm")
echo "test-wasm-guest: $wasm is $size bytes"
if [ "$size" -gt "$max_bytes" ]; then
    echo "test-wasm-guest: FAIL — $size bytes exceeds $max_bytes (did Foundation sneak into LavaUI core?)" >&2
    exit 1
fi

swift build \
    --package-path extension-host-poc/lavaui-guest/host \
    --build-system native \
    -c release \
    --scratch-path extension-host-poc/.build/lavaui-guest-host

extension-host-poc/.build/lavaui-guest-host/release/LavaUIHost "$wasm"
