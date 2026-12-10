// The SPIR-V the binary carries: the only file that includes the shaders' headers.

#include "renderer_internal.hpp"

#include "bloom_down_frag.h"
#include "bloom_up_frag.h"
#include "copy_frag.h"
#include "fluid_clear.h"
#include "fluid_forces.h"
#include "fluid_init.h"
#include "fluid_normalize.h"
#include "fluid_pressure.h"
#include "fluid_project.h"
#include "fluid_smooth.h"
#include "fluid_bin.h"
#include "fluid_pbf_lambda.h"
#include "fluid_pbf_delta.h"
#include "fluid_pbf_apply.h"
#include "fluid_st_normal.h"
#include "fluid_st_force.h"
#include "volume_blobs.h"
#include "fullscreen_vert.h"
#include "glass_frag.h"
#include "mesh_frag.h"
#include "mesh_rt_frag.h"
#include "glass_rt_frag.h"
#include "shadow_rt_frag.h"
#include "shadow_temporal_frag.h"
#include "shadow_filter_frag.h"
#include "mesh_vert.h"
#include "overlay_frag.h"
#include "overlay_vert.h"
#include "shadow_frag.h"
#include "shadow_vert.h"
#include "tonemap_frag.h"
#include "volume_cells.h"
#include "volume_field.h"
#include "volume_quads.h"

namespace lf {

extern const EmbeddedShader kGraphicsShaders[kGraphicsShaderCount] = {
  {"mesh.vert", mesh_vert_spv, sizeof mesh_vert_spv},
  {"mesh.frag", mesh_frag_spv, sizeof mesh_frag_spv},
  {"mesh_rt.frag", mesh_rt_frag_spv, sizeof mesh_rt_frag_spv},
  {"glass.frag", glass_frag_spv, sizeof glass_frag_spv},
  {"glass_rt.frag", glass_rt_frag_spv, sizeof glass_rt_frag_spv},
  {"fullscreen.vert", fullscreen_vert_spv, sizeof fullscreen_vert_spv},
  {"copy.frag", copy_frag_spv, sizeof copy_frag_spv},
  {"overlay.vert", overlay_vert_spv, sizeof overlay_vert_spv},
  {"overlay.frag", overlay_frag_spv, sizeof overlay_frag_spv},
  {"bloom_down.frag", bloom_down_frag_spv, sizeof bloom_down_frag_spv},
  {"bloom_up.frag", bloom_up_frag_spv, sizeof bloom_up_frag_spv},
  {"tonemap.frag", tonemap_frag_spv, sizeof tonemap_frag_spv},
  {"shadow.vert", shadow_vert_spv, sizeof shadow_vert_spv},
  {"shadow.frag", shadow_frag_spv, sizeof shadow_frag_spv},
};

extern const EmbeddedShader kShadowShaders[3] = {
  {"shadow_rt.frag", shadow_rt_frag_spv, sizeof shadow_rt_frag_spv},
  {"shadow_temporal.frag", shadow_temporal_frag_spv, sizeof shadow_temporal_frag_spv},
  {"shadow_filter.frag", shadow_filter_frag_spv, sizeof shadow_filter_frag_spv},
};

}  // namespace lf

auto LFRenderer::computeShaders() -> const std::vector<ComputeShaderDesc> & {
  static const std::vector<ComputeShaderDesc> table = {
    {"volume_field.comp", volume_field_spv, sizeof volume_field_spv, &LFRenderer::volumeField},
    {"volume_cells.comp", volume_cells_spv, sizeof volume_cells_spv, &LFRenderer::volumeCells},
    {"volume_quads.comp", volume_quads_spv, sizeof volume_quads_spv, &LFRenderer::volumeQuads},
    {"fluid_init.comp", fluid_init_spv, sizeof fluid_init_spv, &LFRenderer::fluidInit},
    {"fluid_clear.comp", fluid_clear_spv, sizeof fluid_clear_spv, &LFRenderer::fluidClear},
    {"fluid_p2g.comp", fluid_p2g_spv, sizeof fluid_p2g_spv, &LFRenderer::fluidP2G},
    {"fluid_normalize.comp", fluid_normalize_spv, sizeof fluid_normalize_spv, &LFRenderer::fluidNormalize},
    {"fluid_smooth.comp", fluid_smooth_spv, sizeof fluid_smooth_spv, &LFRenderer::fluidSmooth},
    {"fluid_forces.comp", fluid_forces_spv, sizeof fluid_forces_spv, &LFRenderer::fluidForces},
    {"fluid_pressure.comp", fluid_pressure_spv, sizeof fluid_pressure_spv, &LFRenderer::fluidPressure},
    {"fluid_project.comp", fluid_project_spv, sizeof fluid_project_spv, &LFRenderer::fluidProject},
    {"fluid_g2p.comp", fluid_g2p_spv, sizeof fluid_g2p_spv, &LFRenderer::fluidG2P},
    {"fluid_bin.comp", fluid_bin_spv, sizeof fluid_bin_spv, &LFRenderer::fluidBin},
    {"fluid_pbf_lambda.comp", fluid_pbf_lambda_spv, sizeof fluid_pbf_lambda_spv, &LFRenderer::fluidPbfLambda},
    {"fluid_pbf_delta.comp", fluid_pbf_delta_spv, sizeof fluid_pbf_delta_spv, &LFRenderer::fluidPbfDelta},
    {"fluid_pbf_apply.comp", fluid_pbf_apply_spv, sizeof fluid_pbf_apply_spv, &LFRenderer::fluidPbfApply},
    {"fluid_st_normal.comp", fluid_st_normal_spv, sizeof fluid_st_normal_spv, &LFRenderer::fluidStNormal},
    {"fluid_st_force.comp", fluid_st_force_spv, sizeof fluid_st_force_spv, &LFRenderer::fluidStForce},
    {"volume_blobs.comp", volume_blobs_spv, sizeof volume_blobs_spv, &LFRenderer::volumeBlobs},
  };
  return table;
}
