#!/bin/sh
# Regenerates the embedded SPIR-V headers for CLavaForgeCMS's GPU brick mesher
# and the level 2 erosion passes.
set -e
cd "$(dirname "$0")"
mkdir -p ../spv
for pass in brick_classify brick_cells brick_dc_classify brick_dc_edges erosion_tile; do
  glslangValidator --target-env vulkan1.4 -V --vn cms_${pass}_spv -o ../spv/${pass}.h ${pass}.comp
done
# SPIR-V 1.5 expresses specialized workgroup sizes via WorkgroupSize.
# LocalSizeId in SPIR-V 1.6 requires maintenance4 on standalone CMS devices.
glslangValidator --target-env vulkan1.2 -V --vn cms_volume_flow_spv -o ../spv/volume_flow.h volume_flow.comp
# Only the restriction pipeline needs subgroup arithmetic. Fold away the
# other passes to keep this optional module small.
glslangValidator --target-env vulkan1.2 -V -Os -DSUBGROUP_RESTRICT --vn cms_volume_restrict_spv -o ../spv/volume_restrict.h volume_flow.comp
glslangValidator --target-env vulkan1.2 -V --vn cms_volume_surface_spv -o ../spv/volume_surface.h volume_surface.comp
glslangValidator --target-env vulkan1.2 -V --vn cms_layered_flow_spv -o ../spv/layered_flow.h layered_flow.comp
glslangValidator --target-env vulkan1.2 -V --vn cms_mpm_splash_spv -o ../spv/mpm_splash.h mpm_splash.comp
glslangValidator --target-env vulkan1.2 -V --vn cms_layered_mesh_spv -o ../spv/layered_mesh.h layered_mesh.comp
glslangValidator --target-env vulkan1.2 -V --vn cms_mpm_surface_spv -o ../spv/mpm_surface.h mpm_surface.comp
