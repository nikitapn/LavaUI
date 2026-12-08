#!/bin/sh
# Builds the LavaUI WASI demo extension against the main package's `LavaUIGuest`
# SDK product, verifies it stays Foundation-free (size ceiling), builds the
# side-by-side comparison host, and runs the full differential check.
set -eu
cd "$(dirname "$0")/.."

sdk="${SWIFT_WASM_SDK:-swift-6.4.3-RELEASE_wasm}"
max_bytes="${LAVA_WASM_MAX_BYTES:-16777216}"

# An incremental build does not recompile a module when a struct it reads
# changes layout (AGENTS.md, "Two ways the incremental build will lie to
# you"). The guest then reads fields at their old offsets and traps with
# "out of bounds memory access" — which looks like a real bug and is not
# one. So both builds start from scratch whenever anything they are made
# from changed since the last run; an unchanged rerun stays incremental.
build=tools/wasm-guest-parity/.build
inputs() {
    swift --version 2>&1
    echo "$sdk"
    git rev-parse HEAD:Sources HEAD:Package.swift HEAD:tools/wasm-guest-parity
    git diff HEAD -- Sources Package.swift tools/wasm-guest-parity
    git ls-files -o --exclude-standard -- Sources tools/wasm-guest-parity | sort | while IFS= read -r f; do
        echo "$f"; cat "$f"
    done
}
stamp=$(inputs | sha256sum | cut -d' ' -f1)
if [ "$(cat "$build/inputs.sha256" 2>/dev/null)" != "$stamp" ]; then
    echo "test-wasm-guest: sources changed since the last run; building from scratch"
    rm -rf "$build/wasm32-unknown-wasip1" "$build/host/x86_64-unknown-linux-gnu" "$build/inputs.sha256"
fi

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

echo "$stamp" > "$build/inputs.sha256"

tools/wasm-guest-parity/.build/host/release/LavaUIHost "$wasm"
