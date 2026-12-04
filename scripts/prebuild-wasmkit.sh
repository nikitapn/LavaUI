#!/usr/bin/env bash
# Builds WasmKit once, in release, for the main package to link in place of
# its sources — in debug builds too, where an interpreter at -Onone runs
# extension guests about fifty times slower (third-party/wasmkit-prebuilt).
#
#   scripts/prebuild-wasmkit.sh
#
# Writes third-party/wasmkit-prebuilt/out/: the static library, the Swift
# modules, the `_CWasmKit` headers and module map, and stamps of the WasmKit
# version and the compiler. Run it again after a toolchain upgrade (a module
# built by another compiler cannot be imported) or a WasmKit bump. Delete
# `out/`, or set LAVA_WASMKIT=source, to build WasmKit from source again.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=lib/lava.sh
source "$here/lib/lava.sh"

pkg="$LAVA_ROOT/third-party/wasmkit-prebuilt"
build="$pkg/.build"
out="$pkg/out"

# The native build system's layout (`release/Modules`) is the simple one to
# copy out of; it is deprecated, and only this script knows that.
lava_info "building WasmKit in release (a few minutes the first time)"
swift build --package-path "$pkg" --scratch-path "$build" --build-system native -c release \
    2> >(grep -v "'--build-system native' has been deprecated" >&2)

version="$(sed -n 's/.*WasmKit.git", exact: "\([0-9.]*\)".*/\1/p' "$pkg/Package.swift")"
[[ -n "$version" ]] || lava_die "could not read the WasmKit version from $pkg/Package.swift"

rm -rf "$out.tmp"
mkdir -p "$out.tmp/Modules" "$out.tmp/include"
cp "$build/release/libWasmKitPrebuilt.a" "$out.tmp/"
cp "$build/release/Modules/"*.swiftmodule "$out.tmp/Modules/"
cp -r "$build/checkouts/WasmKit/Sources/_CWasmKit/include" "$out.tmp/include/_CWasmKit"
chmod -R u+w "$out.tmp"
printf '%s\n' "$version" > "$out.tmp/wasmkit-version"
swiftc --version 2>&1 | head -1 > "$out.tmp/swift-version"
rm -rf "$out"
mv "$out.tmp" "$out"

lava_info "WasmKit $version prebuilt in $out; the next build links it"
