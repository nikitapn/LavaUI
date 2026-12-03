#!/bin/sh
set -eu
cd "$(dirname "$0")"
exec bash scripts/swift-with-diagnostics.sh build --no-color-diagnostics --scratch-path .build/debug-only "$@"
