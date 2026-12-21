// The SPIR-V the binary carries: the only file that includes the shaders' headers.

#include "renderer_internal.hpp"

#include "spv/bloom_down_frag.h"
#include "spv/bloom_up_frag.h"
#include "spv/copy_frag.h"
#include "spv/fluid_clear.h"
#include "spv/fluid_forces.h"
#include "spv/fluid_g2p.h"
#include "spv/fluid_init.h"
#include "spv/fluid_normalize.h"
#include "spv/fluid_p2g.h"
#include "spv/fluid_pressure.h"
#include "spv/fluid_project.h"
#include "spv/fluid_smooth.h"
#include "spv/fluid_bin.h"
#include "spv/fluid_pbf_lambda.h"
#include "spv/fluid_pbf_delta.h"
#include "spv/fluid_pbf_apply.h"
#include "spv/fluid_st_normal.h"
#include "spv/fluid_st_force.h"
#include "spv/volume_blobs.h"
#include "spv/fullscreen_vert.h"
#include "spv/glass_frag.h"
#include "spv/mesh_frag.h"
#include "spv/mesh_rt_frag.h"
#include "spv/glass_rt_frag.h"
#include "spv/shadow_rt_frag.h"
#include "spv/shadow_temporal_frag.h"
#include "spv/shadow_filter_frag.h"
#include "spv/mesh_vert.h"
#include "spv/overlay_frag.h"
#include "spv/overlay_vert.h"
#include "spv/shadow_frag.h"
#include "spv/shadow_vert.h"
#include "spv/skybox_frag.h"
#include "spv/skybox_vert.h"
#include "spv/voxel_frag.h"
#include "spv/voxel_rt_frag.h"
#include "spv/ocean_vert.h"
#include "spv/ocean_frag.h"
#include "spv/lake_vert.h"
#include "spv/lake_tess_vert.h"
#include "spv/lake_tesc.h"
#include "spv/lake_tese.h"
#include "spv/lake_frag.h"
#include "spv/flood_frag.h"
#include "spv/river_vert.h"
#include "spv/river_frag.h"
#include "spv/tonemap_frag.h"
#include "spv/wax_frag.h"
#include "spv/wax_rt_frag.h"
#include "spv/volume_cells.h"
#include "spv/volume_field.h"
#include "spv/volume_quads.h"

namespace lf {

extern const EmbeddedShader kGraphicsShaders[kGraphicsShaderCount] = {
  {"mesh.vert", mesh_vert_spv, sizeof mesh_vert_spv},
  {"mesh.frag", mesh_frag_spv, sizeof mesh_frag_spv},
  {"mesh_rt.frag", mesh_rt_frag_spv, sizeof mesh_rt_frag_spv},
  {"wax.frag", wax_frag_spv, sizeof wax_frag_spv},
  {"wax_rt.frag", wax_rt_frag_spv, sizeof wax_rt_frag_spv},
  {"glass.frag", glass_frag_spv, sizeof glass_frag_spv},
  {"glass_rt.frag", glass_rt_frag_spv, sizeof glass_rt_frag_spv},
  {"fullscreen.vert", fullscreen_vert_spv, sizeof fullscreen_vert_spv},
  {"copy.frag", copy_frag_spv, sizeof copy_frag_spv},
  {"overlay.vert", overlay_vert_spv, sizeof overlay_vert_spv},
  {"overlay.frag", overlay_frag_spv, sizeof overlay_frag_spv},
  {"shadow.vert", shadow_vert_spv, sizeof shadow_vert_spv},
  {"shadow.frag", shadow_frag_spv, sizeof shadow_frag_spv},
  {"skybox.vert", skybox_vert_spv, sizeof skybox_vert_spv},
  {"skybox.frag", skybox_frag_spv, sizeof skybox_frag_spv},
  {"voxel.frag", voxel_frag_spv, sizeof voxel_frag_spv},
  {"voxel_rt.frag", voxel_rt_frag_spv, sizeof voxel_rt_frag_spv},
  {"ocean.vert", ocean_vert_spv, sizeof ocean_vert_spv},
  {"ocean.frag", ocean_frag_spv, sizeof ocean_frag_spv},
  {"lake.vert", lake_vert_spv, sizeof lake_vert_spv},
  {"lake_tess.vert", lake_tess_vert_spv, sizeof lake_tess_vert_spv},
  {"lake.tesc", lake_tesc_spv, sizeof lake_tesc_spv},
  {"lake.tese", lake_tese_spv, sizeof lake_tese_spv},
  {"lake.frag", lake_frag_spv, sizeof lake_frag_spv},
  {"flood.frag", flood_frag_spv, sizeof flood_frag_spv},
  {"river.vert", river_vert_spv, sizeof river_vert_spv},
  {"river.frag", river_frag_spv, sizeof river_frag_spv},
};

extern const EmbeddedShader kShadowShaders[3] = {
  {"shadow_rt.frag", shadow_rt_frag_spv, sizeof shadow_rt_frag_spv},
  {"shadow_temporal.frag", shadow_temporal_frag_spv, sizeof shadow_temporal_frag_spv},
  {"shadow_filter.frag", shadow_filter_frag_spv, sizeof shadow_filter_frag_spv},
};

extern const EmbeddedShader kPostShaders[3] = {
  {"bloom_down.frag", bloom_down_frag_spv, sizeof bloom_down_frag_spv},
  {"bloom_up.frag", bloom_up_frag_spv, sizeof bloom_up_frag_spv},
  {"tonemap.frag", tonemap_frag_spv, sizeof tonemap_frag_spv},
};

}  // namespace lf

auto WaxVolumes::computeShaders() -> const std::vector<ComputeShaderDesc> & {
  static const std::vector<ComputeShaderDesc> table = {
    {"volume_field.comp", volume_field_spv, sizeof volume_field_spv, &WaxVolumes::volumeField},
    {"volume_cells.comp", volume_cells_spv, sizeof volume_cells_spv, &WaxVolumes::volumeCells},
    {"volume_quads.comp", volume_quads_spv, sizeof volume_quads_spv, &WaxVolumes::volumeQuads},
    {"fluid_init.comp", fluid_init_spv, sizeof fluid_init_spv, &WaxVolumes::fluidInit},
    {"fluid_clear.comp", fluid_clear_spv, sizeof fluid_clear_spv, &WaxVolumes::fluidClear},
    {"fluid_p2g.comp", fluid_p2g_spv, sizeof fluid_p2g_spv, &WaxVolumes::fluidP2G},
    {"fluid_normalize.comp", fluid_normalize_spv, sizeof fluid_normalize_spv, &WaxVolumes::fluidNormalize},
    {"fluid_smooth.comp", fluid_smooth_spv, sizeof fluid_smooth_spv, &WaxVolumes::fluidSmooth},
    {"fluid_forces.comp", fluid_forces_spv, sizeof fluid_forces_spv, &WaxVolumes::fluidForces},
    {"fluid_pressure.comp", fluid_pressure_spv, sizeof fluid_pressure_spv, &WaxVolumes::fluidPressure},
    {"fluid_project.comp", fluid_project_spv, sizeof fluid_project_spv, &WaxVolumes::fluidProject},
    {"fluid_g2p.comp", fluid_g2p_spv, sizeof fluid_g2p_spv, &WaxVolumes::fluidG2P},
    {"fluid_bin.comp", fluid_bin_spv, sizeof fluid_bin_spv, &WaxVolumes::fluidBin},
    {"fluid_pbf_lambda.comp", fluid_pbf_lambda_spv, sizeof fluid_pbf_lambda_spv, &WaxVolumes::fluidPbfLambda},
    {"fluid_pbf_delta.comp", fluid_pbf_delta_spv, sizeof fluid_pbf_delta_spv, &WaxVolumes::fluidPbfDelta},
    {"fluid_pbf_apply.comp", fluid_pbf_apply_spv, sizeof fluid_pbf_apply_spv, &WaxVolumes::fluidPbfApply},
    {"fluid_st_normal.comp", fluid_st_normal_spv, sizeof fluid_st_normal_spv, &WaxVolumes::fluidStNormal},
    {"fluid_st_force.comp", fluid_st_force_spv, sizeof fluid_st_force_spv, &WaxVolumes::fluidStForce},
    {"volume_blobs.comp", volume_blobs_spv, sizeof volume_blobs_spv, &WaxVolumes::volumeBlobs},
  };
  return table;
}
