#!/bin/sh
set -eu
cd "$(dirname "$0")"
exec swift build --no-color-diagnostics --scratch-path .build/debug-only "$@"
