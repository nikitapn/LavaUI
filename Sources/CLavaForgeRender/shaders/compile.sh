#!/bin/sh
# Regenerates the SPIR-V headers the renderer embeds. Run after editing a
# shader here; the headers are checked in under ../spv/, like canvas's SPIR-V.
set -e
cd "$(dirname "$0")"
mkdir -p ../spv
for stage in mesh.vert mesh.frag mesh_rt.frag wax.frag wax_rt.frag \
             voxel.frag voxel_rt.frag ocean.vert ocean.frag \
             lake.vert lake_tess.vert lake.tesc lake.tese lake.frag flood.frag river.vert river.frag \
             glass.frag glass_rt.frag \
             fullscreen.vert copy.frag overlay.vert overlay.frag \
             skybox.vert skybox.frag \
             bloom_down.frag bloom_up.frag tonemap.frag \
             shadow.vert shadow.frag shadow_rt.frag shadow_temporal.frag shadow_filter.frag; do
  name=$(echo "$stage" | tr . _)
  glslangValidator --target-env vulkan1.4 -V --vn ${name}_spv -o ../spv/${name}.h $stage
done
for pass in field cells quads blobs; do
  glslangValidator --target-env vulkan1.4 -V --vn volume_${pass}_spv -o ../spv/volume_${pass}.h volume_${pass}.comp
done
for pass in init clear p2g normalize smooth forces pressure project g2p bin pbf_lambda pbf_delta pbf_apply st_normal st_force; do
  glslangValidator --target-env vulkan1.4 -V --vn fluid_${pass}_spv -o ../spv/fluid_${pass}.h fluid_${pass}.comp
done
