#!/bin/sh
# Builds the LavaUI WASI demo extension against the main package's `LavaUIGuest`
# SDK product, verifies it stays Foundation-free (size ceiling), builds the
# side-by-side comparison host, and runs the full differential check.
set -eu
cd "$(dirname "$0")/.."

sdk="${SWIFT_WASM_SDK:-swift-6.4.3-RELEASE_wasm}"
max_bytes="${LAVA_WASM_MAX_BYTES:-16777216}"

swift build \
    --package-path tools/wasm-guest-parity \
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

wasm="tools/wasm-guest-parity/.build/wasm32-unknown-wasip1/release/Demo.wasm"
size=$(wc -c < "$wasm")
echo "test-wasm-guest: $wasm is $size bytes"
if [ "$size" -gt "$max_bytes" ]; then
    echo "test-wasm-guest: FAIL — $size bytes exceeds $max_bytes (did Foundation sneak into LavaUI core?)" >&2
    exit 1
fi

swift build \
    --package-path tools/wasm-guest-parity/host \
    --build-system native \
    -c release \
    --scratch-path tools/wasm-guest-parity/.build/host

tools/wasm-guest-parity/.build/host/release/LavaUIHost "$wasm"
