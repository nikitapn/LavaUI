#!/bin/sh
# Regenerates the embedded SPIR-V headers for CLavaForgeCMS's GPU brick mesher
# and the level 2 erosion passes.
set -e
cd "$(dirname "$0")"
mkdir -p ../spv
for pass in brick_classify brick_cells brick_dc_classify brick_dc_edges erosion_tile volume_flow; do
  glslangValidator --target-env vulkan1.4 -V --vn cms_${pass}_spv -o ../spv/${pass}.h ${pass}.comp
done
