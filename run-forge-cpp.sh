#!/bin/bash
# LavaForge on the C++ engine (docs/forge-cpp-rewrite.md), optimised, from a
# build folder of its own. Arguments go to the app: a project folder to open,
# such as Examples/ForgeDemo.
set -euo pipefail
cd "$(dirname "$0")"
[ -d build-forge ] || meson setup build-forge --buildtype=release
ninja -C build-forge forge/LavaForgeEngine
export LAVA_FORGE_ENGINE="$PWD/build-forge/forge/LavaForgeEngine"
# The app shows its Water and Spring brushes only with this.
export LAVA_FORGE_HYBRID_WATER=1
exec ./run-debug.sh LavaForge "$@"
