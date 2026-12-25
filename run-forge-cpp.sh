#!/bin/bash
# LavaForge with its engine (forge/) built anew, optimised, in a build folder
# of its own. Arguments go to the app: a project folder to open,
# such as Examples/ForgeDemo.
set -euo pipefail
cd "$(dirname "$0")"
[ -d build-forge ] || meson setup build-forge --buildtype=release
ninja -C build-forge forge/LavaForgeEngine
export LAVA_FORGE_ENGINE="$PWD/build-forge/forge/LavaForgeEngine"
exec ./run-debug.sh LavaForge "$@"
