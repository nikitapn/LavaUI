#!/usr/bin/env bash
# Compiles MesonCore natively with its checks and runs them.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
swiftc -O "$DIR"/Sources/MesonCore/*.swift "$DIR/Tests/MesonCoreTests/main.swift" \
    -o "$OUT/check" -module-name MesonCoreTests
"$OUT/check"
