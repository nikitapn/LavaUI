#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

swift_version=6.4.3
wasmtime_version=40.0.4
gcc_version=16.2.1
case "$(uname -sm)" in
    'Linux x86_64') ;;
    *) echo 'The dependency pins target Linux x86-64.' >&2; exit 1 ;;
esac
if ! swift --version | head -n 1 | grep -Fq "Swift version $swift_version "; then
    echo "Select Swift $swift_version to match the WASM SDK." >&2
    exit 1
fi
compiler=${CXX:-g++}
if [[ -z ${CXX:-} && $("$compiler" -dumpfullversion) != "$gcc_version" ]]; then
    echo "Use GCC $gcc_version for comparable results, or explicitly set CXX." >&2
    exit 1
fi
mkdir -p .build/{deps,sdks,fixtures}
build="$PWD/.build"

download() {
    local path=$1 hash=$2 url=$3
    if [[ ! -f $path ]]; then
        curl -fL --retry 2 -o "$path.part" "$url"
        printf '%s  %s\n' "$hash" "$path.part" | sha256sum -c -
        mv "$path.part" "$path"
    else
        printf '%s  %s\n' "$hash" "$path" | sha256sum -c -
    fi
}

sdk="swift-$swift_version-RELEASE_wasm"
if [[ ! -f $build/sdks/$sdk.artifactbundle/info.json ]]; then
    download "$build/deps/swift-wasm.tar.gz" 5f24408dc9737ce4cb23b7e3ed4306cabfa02cc02f22ab260b14579b955d4b12 \
        "https://download.swift.org/swift-$swift_version-release/wasm-sdk/swift-$swift_version-RELEASE/$sdk.artifactbundle.tar.gz"
    tar -xf "$build/deps/swift-wasm.tar.gz" -C "$build/sdks"
fi
wasmtime_dist="wasmtime-v$wasmtime_version-x86_64-linux-c-api"
if [[ ! -f $build/deps/$wasmtime_dist/lib/libwasmtime.so ]]; then
    download "$build/deps/wasmtime.tar.xz" d9277af3d6df58176b4c1899e63b62c060e0a1e818e567121c8f4ec410dccf25 \
        "https://github.com/bytecodealliance/wasmtime/releases/download/v$wasmtime_version/$wasmtime_dist.tar.xz"
    tar -xf "$build/deps/wasmtime.tar.xz" -C "$build/deps"
fi

if [[ ${1:-} == --dependencies-only ]]; then
    exit 0
fi

guest_flags=(--package-path guests --build-system native --swift-sdks-path "$build/sdks"
             --scratch-path "$build/guest-native" --swift-sdk "$sdk" -c release)
swift build "${guest_flags[@]}" -Xswiftc -Xclang-linker -Xswiftc -mexec-model=reactor \
    -Xlinker --strip-all -Xlinker --export=extension_init -Xlinker --export=extension_alloc \
    -Xlinker --export=extension_run -Xlinker --export=extension_free
cp "$build/guest-native/wasm32-unknown-wasip1/release/Demo.wasm" "$build/fixtures/Demo.wasm"

swift build --package-path hosts/wasmkit/SwiftHost --build-system native -c release \
    --scratch-path "$build/wasmkit" --cache-path "$build/swift-cache" --force-resolved-versions

cmake -S hosts/wasmtime -B "$build/wasmtime" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_COMPILER="$compiler" -DWASMTIME_ROOT="$build/deps/$wasmtime_dist"
cmake --build "$build/wasmtime" --parallel "${JOBS:-4}"

if [[ ${SANITIZE:-0} == 1 ]]; then
    cmake -S hosts/wasmtime -B "$build/wasmtime-asan" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DCMAKE_CXX_COMPILER="$compiler" -DWASMTIME_ROOT="$build/deps/$wasmtime_dist" -DSANITIZE=ON
    cmake --build "$build/wasmtime-asan" --parallel "${JOBS:-4}"
fi
python3 scripts/fixtures.py
