#!/usr/bin/env bash
# Compiles GNCore natively with its checks and runs them.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
swiftc -O "$DIR"/Sources/GNCore/*.swift "$DIR/Tests/GNCoreTests/main.swift" \
    -o "$OUT/check" -module-name GNCoreTests
"$OUT/check"
