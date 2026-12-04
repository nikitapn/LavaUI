#!/usr/bin/env bash
# Compiles GLSLCheck natively with its checks and runs them, against the
# real glslangValidator when it is installed.
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
swiftc -O "$DIR/Sources/GLSLCheck/GLSLCheck.swift" "$DIR/Sources/GLSLCheck/GLSLDocs.swift" \
    "$DIR/Sources/GLSLCheck/GLSLAnalysis.swift" \
    "$DIR/Tests/GLSLCheckTests/main.swift" \
    -o "$OUT/check" -module-name GLSLCheckTests
"$OUT/check" "$DIR"
