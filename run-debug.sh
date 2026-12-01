#!/bin/sh
set -eu
cd "$(dirname "$0")"
exec swift run --no-color-diagnostics --scratch-path .build/debug-only "$@"
