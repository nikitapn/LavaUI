#!/bin/sh
# Regenerates the SPIR-V headers the renderer embeds. Run after editing a
# shader here; the headers are checked in, like canvas's SPIR-V.
set -e
cd "$(dirname "$0")"
glslangValidator -V --vn mesh_vert_spv -o ../mesh_vert.h mesh.vert
glslangValidator -V --vn mesh_frag_spv -o ../mesh_frag.h mesh.frag
for pass in field cells quads; do
  glslangValidator -V --vn volume_${pass}_spv -o ../volume_${pass}.h volume_${pass}.comp
done
