#!/usr/bin/env bash
# Compiles SwiftTestDiscovery natively with its checks and runs them.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
swiftc -O "$DIR/Sources/SwiftTestDiscovery/Discovery.swift" "$DIR/Tests/DiscoveryCheck/main.swift" \
    -o "$OUT/check" -module-name DiscoveryCheck
"$OUT/check"
