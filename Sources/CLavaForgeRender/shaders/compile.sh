#!/bin/sh
# Regenerates the SPIR-V headers the renderer embeds. Run after editing a
# shader here; the headers are checked in, like canvas's SPIR-V.
set -e
cd "$(dirname "$0")"
for stage in mesh.vert mesh.frag glass.frag fullscreen.vert copy.frag overlay.vert overlay.frag bloom_down.frag bloom_up.frag tonemap.frag shadow.vert shadow.frag; do
  name=$(echo "$stage" | tr . _)
  glslangValidator -V --vn ${name}_spv -o ../${name}.h $stage
done
glslangValidator --target-env vulkan1.2 -V --vn mesh_rt_frag_spv -o ../mesh_rt_frag.h mesh_rt.frag
for stage in glass_rt.frag shadow_rt.frag shadow_temporal.frag shadow_filter.frag; do
  name=$(echo "$stage" | tr . _)
  glslangValidator --target-env vulkan1.2 -V --vn ${name}_spv -o ../${name}.h $stage
done
for pass in field cells quads blobs; do
  glslangValidator -V --vn volume_${pass}_spv -o ../volume_${pass}.h volume_${pass}.comp
done
for pass in init clear p2g normalize smooth forces pressure project g2p bin pbf_lambda pbf_delta pbf_apply st_normal st_force; do
  glslangValidator -V --vn fluid_${pass}_spv -o ../fluid_${pass}.h fluid_${pass}.comp
done
