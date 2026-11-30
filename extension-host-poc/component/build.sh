#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

./scripts/build.sh --dependencies-only
build="$PWD/.build"
out="$build/component"
mkdir -p "$out/generated"

tool_release() {
    local name=$1 version=$2 checksum=$3
    local archive="$build/deps/$name-$version.tar.gz"
    local distribution="$name-$version-x86_64-linux"
    local url="https://github.com/bytecodealliance/$name/releases/download/v$version/$distribution.tar.gz"
    if [[ ! -x $build/deps/$distribution/$name ]]; then
        if [[ ! -f $archive ]]; then
            curl -fL --retry 2 -o "$archive.part" "$url"
            printf '%s  %s\n' "$checksum" "$archive.part" | sha256sum -c - >&2
            mv "$archive.part" "$archive"
        fi
        printf '%s  %s\n' "$checksum" "$archive" | sha256sum -c - >&2
        tar -xf "$archive" -C "$build/deps"
    fi
    printf '%s\n' "$build/deps/$distribution/$name"
}

wasm_tools=$(tool_release wasm-tools 1.245.1 b171e20fd107e63e89ef6c936b5581597666a086af677d7818de92b7cdd5a86d)
wit_bindgen=$(tool_release wit-bindgen 0.53.1 7f68ef804c0eb56f06cc0252b5595427fb595013e94e6701b52bb46e32c12979)
swift_bin=$(dirname "$(readlink -f "$(command -v swift)")")
sdk="$build/sdks/swift-6.4.3-RELEASE_wasm.artifactbundle/swift-6.4.3-RELEASE_wasm/wasm32-unknown-wasip1"
swift_lib="$sdk/swift.xctoolchain/usr/lib"
wasm_cc=("$swift_bin/clang" --target=wasm32-unknown-wasip1 --sysroot="$sdk/WASI.sdk"
         -resource-dir "$swift_lib/swift_static/clang")
"$wit_bindgen" c --world extension --out-dir "$out/generated" component/wit

componentize() {
    "$wasm_tools" component new "$1" -o "$2"
    "$wasm_tools" validate "$2"
    "$wasm_tools" component targets --world extension component/wit "$2"
}

build_c() {
    local name=$1
    shift
    local gen="$out/generated"
    # The pinned Swift WASM SDK also ships wasi-libc and C compiler builtins.
    "${wasm_cc[@]}" \
        -mexec-model=reactor -O2 -Wl,--strip-all -I "$gen" "$@" \
        "$gen/extension.c" "$gen/extension_component_type.o" component/guests/c/trim.c \
        -o "$out/$name.core.wasm"
    componentize "$out/$name.core.wasm" "$out/$name.wasm"
}
build_c trim-c
build_c faults -DCOMPONENT_TEST_FIXTURE
build_c oversized -Wl,--initial-memory=67174400

if [[ -x $build/deps/rust/cargo/bin/cargo ]]; then
    export RUSTUP_HOME="$build/deps/rust/rustup"
    export CARGO_HOME="$build/deps/rust/cargo"
    export PATH="$CARGO_HOME/bin:$PATH"
fi
CARGO_TARGET_DIR="$out/rust" cargo +1.94.0 build --locked \
    --manifest-path component/guests/rust/Cargo.toml --target wasm32-unknown-unknown --release
componentize "$out/rust/wasm32-unknown-unknown/release/trim_component.wasm" "$out/trim-rust.wasm"

# Compile the same generated canonical ABI bindings as the C fixture. The
# Swift guest implements the command through Clang's imported declarations.
mkdir -p "$out/swift"
"${wasm_cc[@]}" -O2 -c "$out/generated/extension.c" -o "$out/swift/bindings.o"
"$swift_bin/swiftc" -target wasm32-unknown-wasip1 -sdk "$sdk/WASI.sdk" -resource-dir "$swift_lib/swift" \
    -enable-experimental-feature Embedded -wmo -parse-as-library -Osize \
    -Xclang-linker -resource-dir -Xclang-linker "$swift_lib/swift_static/clang" \
    -Xclang-linker -mexec-model=reactor -Xlinker --strip-all -module-cache-path "$out/swift/module-cache" \
    -I component/guests/swift -Xcc -I"$out/generated" -module-name TrimSwift \
    component/guests/swift/Trim.swift "$out/swift/bindings.o" "$out/generated/extension_component_type.o" \
    -o "$out/trim-swift.core.wasm"
componentize "$out/trim-swift.core.wasm" "$out/trim-swift.wasm"

printf '%s\n' '(component (import "ungranted" (func)))' |
    "$wasm_tools" parse - -o "$out/denied.wasm"

host_build="$build/wasmtime"
host_flags=(-DCMAKE_BUILD_TYPE=Release)
if [[ ${SANITIZE:-0} == 1 ]]; then
    host_build="$build/wasmtime-asan"
    host_flags=(-DCMAKE_BUILD_TYPE=RelWithDebInfo -DSANITIZE=ON)
fi
cmake -S hosts/wasmtime -B "$host_build" "${host_flags[@]}" \
    -DCMAKE_CXX_COMPILER="${CXX:-g++}" -DWASMTIME_ROOT="$build/deps/wasmtime-v40.0.4-x86_64-linux-c-api"
cmake --build "$host_build" --target wasmtime-component-host --parallel "${JOBS:-4}"
