#!/usr/bin/env bash
set -eu

if [[ ${LAVA_SWIFT_RAW_DIAGNOSTICS:-0} == 1 ]]; then
    exec swift "$@"
fi

# SwiftPM repeats this pkg-config diagnostic for several native dependencies.
# Match only pthread-only warnings from the two packages that emit them here.
exec swift "$@" 2> >(LC_ALL=C sed -u -E "/^warning: '(canvas|helloworld)': prohibited flag\(s\): -pthread(, -pthread)*$/d" >&2)
