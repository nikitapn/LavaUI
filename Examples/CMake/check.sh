#!/usr/bin/env bash
# Compiles CMakeCore natively with its checks and runs them.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
swiftc -O "$DIR"/Sources/CMakeCore/*.swift "$DIR/Tests/CMakeCoreTests/main.swift" \
    -o "$OUT/check" -module-name CMakeCoreTests
"$OUT/check"
