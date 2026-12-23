#!/usr/bin/env bash
# Builds a minimal, target-free LLVM (middle-end optimizer only: NO x86/ARM/WASM
# codegen backends) as static libraries once into third-party/llvm-opt-prebuilt/out/,
# and — if stvm/ is present — builds a statically-linked `stc` compiler
# helper binary against it.
#
#   scripts/prebuild-llvm-opt.sh
#
# Environment overrides:
#   LLVM_VERSION=19.1.7                      LLVM release tag to fetch if LLVM_SRC is absent
#   LLVM_SRC=/path/to/llvm-project/llvm      Existing local llvm-project/llvm source tree
#   ST_LLVM_SRC=/path/to/stvm                Path to stvm compiler tree (default: ./stvm)
#   JOBS=8                                   Parallel ninja/make jobs (default: nproc)
#
# See docs/forge-plc-programming.md for why `stc` is shipped as a statically
# linked helper binary with LLVM_TARGETS_TO_BUILD="".
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=lib/lava.sh
source "$here/lib/lava.sh"

LLVM_VERSION="${LLVM_VERSION:-19.1.7}"
JOBS="${JOBS:-$(nproc)}"
PREBUILT_ROOT="$LAVA_ROOT/third-party/llvm-opt-prebuilt"
SRC_CACHE="$PREBUILT_ROOT/src"
LLVM_BUILD="$PREBUILT_ROOT/build-llvm"
OUT="$PREBUILT_ROOT/out"
ST_LLVM_SRC="${ST_LLVM_SRC:-$LAVA_ROOT/stvm}"

mkdir -p "$PREBUILT_ROOT"

# 1. Locate or fetch llvm-project source (shallow clone of release tag).
if [[ -z "${LLVM_SRC:-}" ]]; then
    LLVM_REPO="$SRC_CACHE/llvm-project"
    if [[ ! -d "$LLVM_REPO/llvm" ]]; then
        lava_info "fetching llvm-project llvmorg-$LLVM_VERSION (shallow clone)"
        mkdir -p "$SRC_CACHE"
        git clone --depth 1 --branch "llvmorg-$LLVM_VERSION" \
            https://github.com/llvm/llvm-project.git "$LLVM_REPO"
    fi
    LLVM_SRC="$LLVM_REPO/llvm"
fi
[[ -f "$LLVM_SRC/CMakeLists.txt" ]] || lava_die "LLVM_SRC does not look like llvm-project/llvm: $LLVM_SRC"

# 2. Configure & build minimal middle-end-only static LLVM (zero hardware targets).
GENERATOR="Unix Makefiles"
if command -v ninja >/dev/null 2>&1; then
    GENERATOR="Ninja"
fi

lava_info "configuring target-free LLVM ($LLVM_VERSION) with $GENERATOR (no CPU/GPU backends)"
cmake -S "$LLVM_SRC" -B "$LLVM_BUILD" -G "$GENERATOR" \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DCMAKE_INSTALL_PREFIX="$OUT" \
    -DLLVM_TARGETS_TO_BUILD="" \
    -DLLVM_ENABLE_PROJECTS="" \
    -DBUILD_SHARED_LIBS=OFF \
    -DLLVM_BUILD_LLVM_DYLIB=OFF \
    -DLLVM_LINK_LLVM_DYLIB=OFF \
    -DLLVM_ENABLE_RTTI=OFF \
    -DLLVM_ENABLE_EH=OFF \
    -DLLVM_ENABLE_ZLIB=OFF \
    -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_LIBXML2=OFF \
    -DLLVM_ENABLE_BINDINGS=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_DOCS=OFF \
    -DLLVM_INCLUDE_TOOLS=OFF \
    -DLLVM_INCLUDE_UTILS=OFF \
    -DLLVM_BUILD_TOOLS=OFF \
    -DLLVM_BUILD_UTILS=OFF \
    -DLLVM_ENABLE_OCAMLDOC=OFF

# Install the complete target-free middle-end library set so LLVMExports.cmake
# matches every installed archive (tools, tests, utils, and backends are all OFF).
lava_info "building and installing target-free LLVM static libraries (-j$JOBS)"
cmake --build "$LLVM_BUILD" -j "$JOBS" --target install

printf '%s\n' "$LLVM_VERSION" > "$OUT/llvm-version"
lava_info "target-free LLVM $LLVM_VERSION installed in $OUT"

# 3. If stvm/ is available, build statically-linked `stc` against $OUT.
if [[ -f "$ST_LLVM_SRC/CMakeLists.txt" ]]; then
    STC_BUILD="$PREBUILT_ROOT/build-stc"
    rm -rf "$STC_BUILD"
    lava_info "building statically-linked stc from $ST_LLVM_SRC"
    cmake -S "$ST_LLVM_SRC" -B "$STC_BUILD" -G "$GENERATOR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DLLVM_DIR="$OUT/lib/cmake/llvm"
    cmake --build "$STC_BUILD" -j "$JOBS" --target stc stvm-run
    ctest --test-dir "$STC_BUILD" --output-on-failure
    mkdir -p "$OUT/bin"
    cp "$STC_BUILD/stc" "$OUT/bin/stc"
    strip "$OUT/bin/stc" 2>/dev/null || true
    lava_info "stc built at $OUT/bin/stc ($(du -h "$OUT/bin/stc" | cut -f1))"
else
    lava_info "stvm not found at $ST_LLVM_SRC; set ST_LLVM_SRC to build stc"
fi
