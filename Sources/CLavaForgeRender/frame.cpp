// A frame: the instance and light tables (and growing the buffers they
// live in), and the command buffer that draws the scene, the glass, bloom
// and the tonemap into an exported buffer.

#include "renderer_internal.hpp"

auto LFRenderer::prepare(Buffer &b, const LFCamera &camera, const LFInstance *instances,
                         uint32_t count, const LFVolume *passed, uint32_t volumeCount) -> Frame {
  // Build this frame's GPU material table: persistent materials first (once per
  // handle), followed by any transient rows for instances/volumes with material == 0.
  std::vector<GpuMaterial> matTable;
  matTable.reserve(materials.entries.size() + count + volumeCount);
  std::map<uint32_t, uint32_t> persistentIndex;
  for (const auto &[handle, mat] : materials.entries) {
    persistentIndex[handle] = uint32_t(matTable.size());
    matTable.push_back(mat);
  }

  auto resolveInstanceMat = [&](const LFInstance &in) -> uint32_t {
    if (in.material != 0) {
      auto it = persistentIndex.find(in.material);
      if (it != persistentIndex.end()) return it->second;
    }
    const uint32_t idx = uint32_t(matTable.size());
    matTable.push_back(MaterialStore::fromInstance(in));
    return idx;
  };
  auto resolveVolumeMat = [&](const LFVolume &in) -> uint32_t {
    if (in.material != 0) {
      auto it = persistentIndex.find(in.material);
      if (it != persistentIndex.end()) return it->second;
    }
    const uint32_t idx = uint32_t(matTable.size());
    matTable.push_back(MaterialStore::fromVolume(in));
    return idx;
  };

  struct ResolvedInstance {
    uint32_t srcIndex;
    uint32_t matIndex;
  };
  const float3 eye(camera.eye[0], camera.eye[1], camera.eye[2]);
  const float4x4 viewProj = loadMat4(camera.view_proj);
  const Frustum frustum = Frustum::fromViewProj(viewProj);

  std::map<uint32_t, std::vector<ResolvedInstance>> byMesh, byWaxMesh, byVoxelMesh;
  std::vector<std::pair<float, ResolvedInstance>> glass, clear;  // distance², instance
  for (uint32_t i = 0; i < count; ++i) {
    const LFInstance &in = instances[i];
    const Mesh *mesh = meshes.find(in.mesh);
    if (!mesh) continue;
    const uint32_t matIdx = resolveInstanceMat(in);
    const GpuMaterial &mat = matTable[matIdx];
    const uint32_t model = MaterialStore::shadingModel(mat);
    const ResolvedInstance ri{i, matIdx};
    if (model == LF_SHADING_GLASS ||
        (model != LF_SHADING_WAX && model != LF_SHADING_VOXEL && mat.color[3] < 0.999f)) {
      const AABB wb = mesh->bounds.transformed(loadMat4(in.model));
      const float3 center = wb.valid() ? wb.center()
                                       : float3(in.model[12], in.model[13], in.model[14]);
      const float3 delta = center - eye;
      const float d2 = hlslpp::dot(delta, delta);
      (model == LF_SHADING_GLASS ? glass : clear).emplace_back(d2, ri);
    } else if (model == LF_SHADING_WAX) {
      byWaxMesh[in.mesh].push_back(ri);
    } else if (model == LF_SHADING_VOXEL) {
      byVoxelMesh[in.mesh].push_back(ri);
    } else {
      byMesh[in.mesh].push_back(ri);
    }
  }
  // Back to front: each goes over what is behind it.
  const auto farthestFirst = [](const auto &a, const auto &b) { return a.first > b.first; };
  std::sort(glass.begin(), glass.end(), farthestFirst);
  std::sort(clear.begin(), clear.end(), farthestFirst);

  std::vector<std::pair<uint32_t, uint32_t>> drawable;  // volume input index, matIndex
  for (uint32_t i = 0; i < volumeCount; ++i) {
    if (wax.volumes.count(passed[i].volume)) {
      drawable.emplace_back(i, resolveVolumeMat(passed[i]));
    }
  }

  Frame frame;
  uint32_t total = uint32_t(glass.size() + clear.size() + drawable.size());
  for (auto &[mesh, list] : byMesh) total += uint32_t(list.size());
  for (auto &[mesh, list] : byWaxMesh) total += uint32_t(list.size());
  for (auto &[mesh, list] : byVoxelMesh) total += uint32_t(list.size());
  const uint32_t cmdCount = uint32_t(byMesh.size() + byWaxMesh.size() + byVoxelMesh.size());
  if (!reserve(b, total, cmdCount) ||
      !materials.upload(b.materials, b.set, matTable)) {
    return frame;
  }

  auto *rows = static_cast<GpuInstance *>(b.instances.mapped);
  auto *commands = static_cast<VkDrawIndexedIndirectCommand *>(b.commands.mapped);
  uint32_t row = 0;
  uint32_t cmdIdx = 0;
  auto instanceFlags = [](const LFInstance &in) {
    return (in.selected ? 1u : 0u) | (in.cube_edges ? 2u : 0u);
  };
  for (auto &[handle, list] : byMesh) {
    const Mesh &mesh = *meshes.find(handle);
    commands[cmdIdx++] = VkDrawIndexedIndirectCommand{
      .indexCount = mesh.indexCount,
      .instanceCount = uint32_t(list.size()),
      .firstIndex = 0,
      .vertexOffset = 0,
      .firstInstance = row,
    };
    AABB batchBounds;
    const uint32_t firstRow = row;
    for (const ResolvedInstance &ri : list) {
      const LFInstance &in = instances[ri.srcIndex];
      batchBounds.expand(mesh.bounds.transformed(loadMat4(in.model)));
      writeInstance(rows[row++], in.model, ri.matIndex, instanceFlags(in));
    }
    frame.opaque.push_back({&mesh, firstRow, uint32_t(list.size()), batchBounds});
  }
  for (auto &[handle, list] : byWaxMesh) {
    const Mesh &mesh = *meshes.find(handle);
    commands[cmdIdx++] = VkDrawIndexedIndirectCommand{
      .indexCount = mesh.indexCount,
      .instanceCount = uint32_t(list.size()),
      .firstIndex = 0,
      .vertexOffset = 0,
      .firstInstance = row,
    };
    AABB batchBounds;
    const uint32_t firstRow = row;
    for (const ResolvedInstance &ri : list) {
      const LFInstance &in = instances[ri.srcIndex];
      batchBounds.expand(mesh.bounds.transformed(loadMat4(in.model)));
      writeInstance(rows[row], in.model, ri.matIndex, instanceFlags(in));
      rows[row].waxParams[0] = -0.5f;
      rows[row].waxParams[1] = 0.5f;
      rows[row].waxParams[2] = 1.0f;
      ++row;
    }
    frame.wax.push_back({&mesh, firstRow, uint32_t(list.size()), batchBounds});
  }
  for (auto &[handle, list] : byVoxelMesh) {
    const Mesh &mesh = *meshes.find(handle);
    commands[cmdIdx++] = VkDrawIndexedIndirectCommand{
      .indexCount = mesh.indexCount,
      .instanceCount = uint32_t(list.size()),
      .firstIndex = 0,
      .vertexOffset = 0,
      .firstInstance = row,
    };
    AABB batchBounds;
    const uint32_t firstRow = row;
    for (const ResolvedInstance &ri : list) {
      const LFInstance &in = instances[ri.srcIndex];
      batchBounds.expand(mesh.bounds.transformed(loadMat4(in.model)));
      writeInstance(rows[row], in.model, ri.matIndex, instanceFlags(in), in.voxel_origin);
      // Voxel rows have no wax: its parameters carry the planet radius, the
      // sea level above it and whether the ocean covers this ground.
      rows[row].waxParams[0] = in.voxel_planet_radius;
      rows[row].waxParams[1] = in.voxel_sea_level;
      rows[row].waxParams[2] = in.voxel_ocean && ocean.radius > 0 ? 1.0f : 0.0f;
      ++row;
    }
    frame.voxel.push_back({&mesh, firstRow, uint32_t(list.size()), batchBounds});
  }

  std::vector<ScreenRect> batchRects;
  for (auto &[distance, ri] : glass) {
    const LFInstance &in = instances[ri.srcIndex];
    const Mesh *mesh = meshes.find(in.mesh);
    const float4x4 modelMat = loadMat4(in.model);
    const AABB wb = mesh->bounds.transformed(modelMat);
    const uint32_t glassIdx = uint32_t(frame.glass.size());
    frame.glass.push_back({mesh, row, 1, wb});
    writeInstance(rows[row++], in.model, ri.matIndex, instanceFlags(in));

    // Skip frustum-culled glass from overlap batching; TLAS still includes it.
    if (!frustum.intersects(wb)) continue;
    const ScreenRect rect = projectAabbToNdc(mesh->bounds, modelMat, viewProj);
    bool overlapsBatch = false;
    for (const ScreenRect &prev : batchRects) {
      if (rect.overlaps(prev)) {
        overlapsBatch = true;
        break;
      }
    }
    if (frame.glassBatches.empty() || overlapsBatch) {
      frame.glassBatches.push_back({{glassIdx}});
      batchRects.clear();
    } else {
      frame.glassBatches.back().indices.push_back(glassIdx);
    }
    batchRects.push_back(rect);
  }
  for (auto &[distance, ri] : clear) {
    const LFInstance &in = instances[ri.srcIndex];
    const Mesh *mesh = meshes.find(in.mesh);
    const AABB wb = mesh->bounds.transformed(loadMat4(in.model));
    frame.seeThrough.push_back({mesh, row, 1, wb});
    writeInstance(rows[row++], in.model, ri.matIndex, instanceFlags(in));
  }
  for (auto &[i, matIdx] : drawable) {
    const LFVolume &in = passed[i];
    frame.volumes.push_back({&wax.volumes.at(in.volume), &in, row});
    writeInstance(rows[row], in.model, matIdx, in.selected ? 1u : 0u);
    // Wax: its heat runs from the bottom of the box to the top, and its glow
    // scales with the bulb relative to kReferenceBulb.
    rows[row].waxParams[0] = in.box_min[1];
    rows[row].waxParams[1] = in.box_max[1];
    rows[row].waxParams[2] = in.bulb > 0.0f ? in.bulb / kReferenceBulb : 1.0f;
    ++row;
  }
  return frame;
}

void LFRenderer::writeInstance(GpuInstance &out, const float model[16],
                               uint32_t materialIndex, uint32_t flags, const float *voxelOrigin) {
  std::memcpy(out.model, model, sizeof out.model);
  // The normal matrix: the upper 3x3's inverse transpose. Because `model` is
  // loaded directly into row-major `hlslpp::float4x4` without transposing,
  // `transpose(inverse(upper))` produces the exact column-major normal matrix
  // layout GLSL expects in `normalColumns`.
  const float4x4 m = loadMat4(model);
  const float3x3 upper(m);
  const float det = hlslpp::determinant(upper);
  const float3x3 normalMat =
    std::abs(det) > 1e-20f ? hlslpp::transpose(hlslpp::inverse(upper)) : float3x3(0.0f);
  // Store the matrix as a whole. Indexing rows through hlsl++ vector
  // references can alias the SIMD registers incorrectly in optimized GCC.
  // Use the std430 padding for the terrain's volume-space texture offset.
  float normal[9];
  hlslpp::store(normal, normalMat);
  for (int c = 0; c < 3; ++c) {
    std::memcpy(&out.normalColumns[4 * c], &normal[3 * c], 3 * sizeof(float));
    out.normalColumns[4 * c + 3] = voxelOrigin ? voxelOrigin[c] : 0.0f;
  }
  out.materialIndex = materialIndex;
  out.flags = flags;
  out.scale = hlslpp::length(float3(model[0], model[1], model[2]));
  out._pad = 0;
  out.waxParams[0] = 0;
  out.waxParams[1] = 0;
  out.waxParams[2] = 0;
  out.waxParams[3] = 0;
}

void LFRenderer::uploadLights(Buffer &b, const LFCamera &camera) {
  if (!b.lightsBuffer.mapped) return;
  auto *dst = static_cast<GpuLightsBuffer *>(b.lightsBuffer.mapped);
  dst->frameIndex = frameCounter++;
  // The eye's height above the sea in double: the shader's sphere test
  // takes it as given, since |eye - centre|^2 - r^2 in float at a 10 km
  // radius cancels to metres of error near the surface.
  std::memset(dst->oceanSphere, 0, sizeof dst->oceanSphere + sizeof dst->oceanParams +
                                   sizeof dst->oceanColor + sizeof dst->oceanMap +
                                   sizeof dst->oceanLocal + sizeof dst->oceanFlow +
                                   sizeof dst->floodOrigin + sizeof dst->floodCells +
                                   sizeof dst->floodEye);
  if (ocean.radius > 0) {
    double d2 = 0;
    for (int i = 0; i < 3; ++i) {
      const double d = double(camera.eye[i]) - double(ocean.center[i]);
      d2 += d * d;
    }
    for (int i = 0; i < 3; ++i) {
      dst->oceanSphere[i] = ocean.center[i];
      dst->oceanColor[i] = ocean.color[i];
    }
    dst->oceanSphere[3] = ocean.radius;
    dst->oceanParams[0] = float(std::sqrt(d2) - double(ocean.radius));
    dst->oceanParams[1] = ocean.time;
    dst->oceanParams[2] = ocean.no_sea ? 0.0f : 1.0f; // oceanOn(): a sea to draw
    dst->oceanParams[3] = ocean.clarity > 0 ? ocean.clarity : 1.0f;
    const bool mapped = ocean.water_map >= 0 && ocean.water_map_cells > 0;
    dst->oceanMap[0] = mapped ? float(ocean.water_map) : -1.0f;
    dst->oceanMap[1] = mapped ? float(ocean.water_map_cells) : 0.0f;
    dst->oceanMap[2] = ocean.sea_level;
    dst->oceanMap[3] = ocean.scale > 0 ? ocean.scale : 1.0f;
    dst->oceanFlow[0] = mapped && ocean.water_progress < 1 ? std::max(ocean.water_progress, 0.0f) : 1.0f;
    // The bed layer's first row (water.glsl's waterDepthAt), 0 for none.
    const uint32_t levels = dst->oceanFlow[0] < 1 ? 2 : 1;
    dst->oceanFlow[1] = mapped && ocean.water_layers > levels
                            ? float((ocean.water_layers - 1) * ocean.water_map_cells) : 0.0f;
    bool zero = true;
    for (float x : ocean.to_local) zero = zero && x == 0;
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 3; ++c)
        dst->oceanLocal[4 * r + c] = zero ? float(r == c) : ocean.to_local[3 * r + c];
    if (ocean.flood_spacing > 0 && ocean.flood_grid >= 0 && ocean.flood_tiles > 0) {
      // The eye in planet space, in double: the inverse of the planet's
      // frame (oceanWorldOffset) applied to its offset from the centre.
      const double scale = ocean.scale > 0 ? ocean.scale : 1.0;
      double eye[3] = {0, 0, 0};
      for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
          eye[r] += double(dst->oceanLocal[4 * r + c]) * (double(camera.eye[c]) - double(ocean.center[c]));
      for (int i = 0; i < 3; ++i) {
        dst->floodOrigin[i] = float(double(ocean.flood_origin[i]) * ocean.flood_spacing);
        dst->floodCells[i] = float(ocean.flood_cells[i]);
        dst->floodEye[i] = float(eye[i] / scale);
      }
      dst->floodOrigin[3] = ocean.flood_spacing;
      dst->floodCells[3] = float(ocean.flood_grid);
      dst->floodEye[3] = float(ocean.flood_tiles);
    }
  }
  dst->envTexIndex = envTexIndex;
  dst->envMaxLod = envMaxLod;
  activeShadowCount = 0;
  for (uint32_t s = 0; s < kMaxShadowCubes; ++s) {
    dst->shadowRanges[s] = 0.0f;
    activeShadowRange[s] = 0.0f;
  }
  if (lights.empty()) {
    dst->count = 1;
    GpuLight &key = dst->lights[0];
    key = GpuLight{};
    const float len = std::sqrt(0.45f * 0.45f + 0.85f * 0.85f + 0.35f * 0.35f);
    key.posKind[3] = float(LF_LIGHT_DIRECTIONAL);
    key.dirRange[0] = -0.45f / len;
    key.dirRange[1] = -0.85f / len;
    key.dirRange[2] = -0.35f / len;
    key.colorInt[0] = 1.0f;
    key.colorInt[1] = 0.98f;
    key.colorInt[2] = 0.95f;
    key.colorInt[3] = 2.4f;
    key.spotRadius[2] = 0.1f;
    key.spotRadius[3] = -1.0f;
  } else {
    const uint32_t n = uint32_t(std::min<size_t>(lights.size(), kMaxLights));
    dst->count = n;
    std::memcpy(dst->lights, lights.data(), n * sizeof(GpuLight));
    // Pick up to kMaxShadowCubes brightest active point lights as shadow casters.
    std::vector<uint32_t> pointIndices;
    for (uint32_t i = 0; i < n; ++i) {
      dst->lights[i].spotRadius[3] = -1.0f;
      if (int(dst->lights[i].posKind[3] + 0.5f) == int(LF_LIGHT_POINT) &&
          dst->lights[i].colorInt[3] > 0.0f) {
        pointIndices.push_back(i);
      }
    }
    std::sort(pointIndices.begin(), pointIndices.end(), [&](uint32_t a, uint32_t b) {
      return dst->lights[a].colorInt[3] > dst->lights[b].colorInt[3];
    });
    const uint32_t casters = uint32_t(std::min<size_t>(pointIndices.size(), kMaxShadowCubes));
    activeShadowCount = casters;
    for (uint32_t slot = 0; slot < casters; ++slot) {
      GpuLight &l = dst->lights[pointIndices[slot]];
      const float range = l.dirRange[3] > 0.1f ? l.dirRange[3] : 20.0f;
      l.spotRadius[3] = float(slot);
      dst->shadowRanges[slot] = range;
      activeShadowRange[slot] = range;
      activeShadowPos[slot][0] = l.posKind[0];
      activeShadowPos[slot][1] = l.posKind[1];
      activeShadowPos[slot][2] = l.posKind[2];
    }
  }
}

void LFRenderer::drawOpaque(VkCommandBuffer cmd, const Buffer &b, const Frame &frame,
                            bool volumesDrawn) {
  const VkDeviceSize zero = 0;
  auto drawList = [&](const std::vector<Draw> &list, size_t cmdBase) {
    for (size_t i = 0; i < list.size(); ++i) {
      const Draw &draw = list[i];
      vkCmdBindVertexBuffers(cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
      vkCmdBindIndexBuffer(cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
      if (gpu.indirectFirstInstance) {
        vkCmdDrawIndexedIndirect(cmd, b.commands.buffer,
                                 (cmdBase + i) * sizeof(VkDrawIndexedIndirectCommand), 1,
                                 sizeof(VkDrawIndexedIndirectCommand));
      } else {
        vkCmdDrawIndexed(cmd, draw.mesh->indexCount, draw.count, 0, 0, draw.first);
      }
    }
  };
  drawList(frame.opaque, 0);
  drawList(frame.wax, frame.opaque.size());
  drawList(frame.voxel, frame.opaque.size() + frame.wax.size());
  if (volumesDrawn) {
    for (const auto &v : frame.volumes) {
      vkCmdBindVertexBuffers(cmd, 0, 1, &v.volume->vertices.buffer, &zero);
      vkCmdBindIndexBuffer(cmd, v.volume->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
      vkCmdDrawIndexedIndirect(cmd, v.volume->command.buffer, 0, 1,
                               sizeof(VkDrawIndexedIndirectCommand));
    }
  }
}

void LFRenderer::record(RenderTarget &t, Buffer &b, const LFCamera &camera, const Frame &frame,
                        bool stepVolumes, uint32_t overlayLineVertices, uint32_t depthLineVertices,
                        uint32_t overlayTriVertices) {
  VkCommandBufferBeginInfo begin{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  vkBeginCommandBuffer(b.cmd, &begin);
  gpu.trace.collect(b.cmd);

  // Volumes first, outside the render pass. Secondary targets (camera preview)
  // reuse the mesh already extracted by the main target without re-stepping.
  const bool volumesDrawn = !frame.volumes.empty() && gpu.indirectFirstInstance;
  if (!frame.volumes.empty() && !gpu.indirectFirstInstance && !warnedNoVolumes) {
    warnedNoVolumes = true;
    fprintf(stderr, "LavaForge renderer: %s cannot start an indirect draw past "
                    "instance 0; metaball volumes are not drawn\n", gpu.name.c_str());
  }
  if (volumesDrawn && stepVolumes) {
    LF_GPU_ZONE(gpu.trace, b.cmd, "Wax: Compute + BLAS");
    // Last frame's BLAS build read the surface too.
    const VkPipelineStageFlags rtStage =
      gpu.hasRayQuery ? VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR : 0;
    barrier(b.cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
              VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | rtStage,
            VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
              VK_ACCESS_SHADER_WRITE_BIT);
    for (const auto &v : frame.volumes) {
      // Zero the range the BLAS will read; recordVolume's first barrier
      // (after its own transfer write) orders this before the quad pass.
      if (gpu.hasRayQuery) wax.planBlas(b.cmd, *v.volume);
      wax.record(b.cmd, *v.volume, *v.in, v.row);
    }
    barrier(b.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
              (gpu.hasRayQuery ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0) | rtStage,
            VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
              VK_ACCESS_INDEX_READ_BIT |
              (gpu.hasRayQuery ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT : 0));
    if (gpu.hasRayQuery) {
      LF_GPU_ZONE(gpu.trace, b.cmd, "Wax: BLAS Build");
      // The BLAS is about to be rebuilt in place: last frame's ray queries
      // and build are done with it first.
      barrier(b.cmd,
              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | rtStage,
              VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
              rtStage,
              VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
      for (const auto &v : frame.volumes) wax.buildBlas(b.cmd, *v.volume);
      barrier(b.cmd, rtStage, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, rtStage,
              VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    }
  } else if (volumesDrawn) {
    // Update each volume's firstInstance to match this target's instance table row.
    // The main viewport may still be reading the shared indirect command.
    barrier(b.cmd, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    for (const auto &v : frame.volumes) {
      vkCmdUpdateBuffer(b.cmd, v.volume->command.buffer,
                        offsetof(VkDrawIndexedIndirectCommand, firstInstance),
                        sizeof(uint32_t), &v.row);
    }
    barrier(b.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
  }

  uploadLights(b, camera);

  // ── Build per-frame TLAS for hardware ray tracing (VK_KHR_ray_query) ──
  {
    LF_GPU_ZONE(gpu.trace, b.cmd, "TLAS: Build");
    meshes.buildTlas(b.cmd, b.tlas, b.set,
                     static_cast<const GpuInstance *>(b.instances.mapped),
                     static_cast<const GpuMaterial *>(b.materials.mapped),
                     frame, volumesDrawn);
  }

  if (shadows.built() && t.shadow.filtered.view && b.tlas.handle) {
    LF_GPU_ZONE(gpu.trace, b.cmd, "Shadow: RT + Denoise");
    shadows.record(b.cmd, t.shadow, camera, shadowSceneHash(b, frame), !frame.volumes.empty(),
                   b.set, [&] { drawOpaque(b.cmd, b, frame, volumesDrawn); });
  }

  const VkDeviceSize zero = 0;

  // ── Pass 0: omnidirectional point-light shadow cubemap array (up to 4 lights × 6 faces) ──
  // On RT GPUs, hardware ray_query replaces the 24-pass cubemap; we still clear once on
  // frame 0 so `shadowCube` is in READ_ONLY layout for descriptor binding 2.
  const bool runShadowPass = !gpu.hasRayQuery && stepVolumes && activeShadowCount > 0;
  if (runShadowPass || !shadowCubeInitialized) {
    LF_GPU_ZONE(gpu.trace, b.cmd, "Shadow: Cubemaps");
    VkViewport svp{0, 0, float(shadowSize), float(shadowSize), 0, 1};
    VkRect2D ssc{{0, 0}, {shadowSize, shadowSize}};
    const uint32_t slotsToVisit = shadowCubeInitialized ? activeShadowCount : kMaxShadowCubes;
    imageBarrier(b.cmd, shadowCube, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_ASPECT_DEPTH_BIT, 0, slotsToVisit * 6);
    for (uint32_t slot = 0; slot < slotsToVisit; ++slot) {
      const bool drawSlot = runShadowPass && (slot < activeShadowCount);
      for (uint32_t face = 0; face < 6; ++face) {
        const uint32_t layer = slot * 6 + face;
        VkRenderingAttachmentInfo depthAtt{
          .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
          .imageView = shadowFaceViews[layer],
          .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
          .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
          .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .clearValue = {.depthStencil = {1.0f, 0}},
        };
        VkRenderingInfo shadowRendering{
          .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
          .renderArea = ssc,
          .layerCount = 1,
          .pDepthAttachment = &depthAtt,
        };
        vkCmdBeginRendering(b.cmd, &shadowRendering);
        if (drawSlot) {
          vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline);
          vkCmdSetViewport(b.cmd, 0, 1, &svp);
          vkCmdSetScissor(b.cmd, 0, 1, &ssc);
          vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                  0, 1, &b.set, 0, nullptr);
          PushConstants sp{};
          shadowFaceViewProj(face, activeShadowPos[slot], 0.05f,
                             activeShadowRange[slot], sp.viewProj);
          sp.eye[0] = activeShadowPos[slot][0];
          sp.eye[1] = activeShadowPos[slot][1];
          sp.eye[2] = activeShadowPos[slot][2];
          sp.eye[3] = activeShadowRange[slot];
          vkCmdPushConstants(b.cmd, layout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof sp, &sp);
          drawOpaque(b.cmd, b, frame, volumesDrawn);
        }
        vkCmdEndRendering(b.cmd);
      }
    }
    imageBarrier(b.cmd, shadowCube,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                 VK_ACCESS_SHADER_READ_BIT,
                 VK_IMAGE_ASPECT_DEPTH_BIT, 0, slotsToVisit * 6);
    shadowCubeInitialized = true;
  }

  VkClearValue colorClear{};
  // Convert sRGB clear colour into linear HDR so AgX + sRGB lands accurately.
  // Encoded, as everything in the HDR targets is (hdr_encode.glsl).
  {
    float c[3] = {srgbToLinear(camera.clear[0]), srgbToLinear(camera.clear[1]),
                  srgbToLinear(camera.clear[2])};
    const float peak = std::max({c[0], c[1], c[2], 0.0f});
    for (int i = 0; i < 3; ++i) {
      colorClear.color.float32[i] = std::max(c[i], 0.0f) / (1.0f + peak);
    }
  }
  colorClear.color.float32[3] = camera.clear[3];

  if (hasMsaa()) {
    imageBarrier(b.cmd, t.msaaColor, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  }
  imageBarrier(b.cmd, t.scene, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  imageBarrier(b.cmd, t.depth, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT);

  VkRenderingAttachmentInfo sceneColor{
    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
    .imageView = hasMsaa() ? t.msaaColorView : t.sceneView,
    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .resolveMode = hasMsaa() ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE,
    .resolveImageView = hasMsaa() ? t.sceneView : VK_NULL_HANDLE,
    .resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    .clearValue = colorClear,
  };
  VkRenderingAttachmentInfo sceneDepth{
    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
    .imageView = t.depthView,
    .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    .clearValue = {.depthStencil = {1.0f, 0}},
  };
  VkViewport viewport{0, 0, float(t.width), float(t.height), 0, 1};
  VkRect2D scissor{{0, 0}, {t.width, t.height}};
  VkRenderingInfo sceneRendering{
    .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
    .renderArea = scissor,
    .layerCount = 1,
    .colorAttachmentCount = 1,
    .pColorAttachments = &sceneColor,
    .pDepthAttachment = &sceneDepth,
  };
  PushConstants push{};
  std::memcpy(push.viewProj, camera.view_proj, sizeof push.viewProj);
  std::memcpy(push.eye, camera.eye, sizeof push.eye);
  push.debug[0] = float(debugView);
  // The camera's clip transform times the planet's frame (the ocean's
  // centre, rotation and scale), in double: lake vertices are planet-space,
  // and the product of a 10 km offset with a projection loses metres in float.
  auto planetClip = [&](float out[16]) {
    bool zero = true;
    for (float x : ocean.to_local) zero = zero && x == 0;
    const double scale = ocean.scale > 0 ? ocean.scale : 1.0;
    double model[16] = {};
    for (int k = 0; k < 3; ++k)
      for (int r = 0; r < 3; ++r)
        model[4 * k + r] = scale * (zero ? double(k == r) : double(ocean.to_local[3 * k + r]));
    for (int r = 0; r < 3; ++r) model[12 + r] = ocean.center[r];
    model[15] = 1;
    for (int c = 0; c < 4; ++c)
      for (int r = 0; r < 4; ++r) {
        double sum = 0;
        for (int m = 0; m < 4; ++m) sum += double(camera.view_proj[4 * m + r]) * model[4 * c + m];
        out[4 * c + r] = float(sum);
      }
  };
  const bool showNormals = (debugView & LF_DEBUG_NORMALS) != 0;
  const bool showWire = (debugView & LF_DEBUG_WIREFRAME) != 0 && wirePipeline;

  // ── The scene: everything opaque (standard PBR/unlit, then wax) ──
  {
    LF_GPU_ZONE(gpu.trace, b.cmd, "Pass 1: Opaque & Wax");
    vkCmdBeginRendering(b.cmd, &sceneRendering);
  vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  vkCmdSetViewport(b.cmd, 0, 1, &viewport);
  vkCmdSetScissor(b.cmd, 0, 1, &scissor);
  vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                          1, &b.set, 0, nullptr);
  vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2,
                          1, &textures.set, 0, nullptr);
  vkCmdPushConstants(b.cmd, layout,
                     VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                     0, sizeof push, &push);
  auto drawMeshes = [&](const std::vector<Draw> &list, size_t cmdBase) {
    for (size_t i = 0; i < list.size(); ++i) {
      const Draw &draw = list[i];
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
      vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
      if (gpu.indirectFirstInstance) {
        vkCmdDrawIndexedIndirect(b.cmd, b.commands.buffer,
                                 (cmdBase + i) * sizeof(VkDrawIndexedIndirectCommand), 1,
                                 sizeof(VkDrawIndexedIndirectCommand));
      } else {
        vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, draw.count, 0, 0, draw.first);
      }
    }
  };
  drawMeshes(frame.opaque, 0);
  if (!frame.voxel.empty()) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, voxelPipeline);
    drawMeshes(frame.voxel, frame.opaque.size() + frame.wax.size());
  }
  if (!frame.wax.empty() || volumesDrawn) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, waxPipeline);
    drawMeshes(frame.wax, frame.opaque.size());
    if (volumesDrawn) {
      for (const auto &v : frame.volumes) {
        vkCmdBindVertexBuffers(b.cmd, 0, 1, &v.volume->vertices.buffer, &zero);
        vkCmdBindIndexBuffer(b.cmd, v.volume->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexedIndirect(b.cmd, v.volume->command.buffer, 0, 1,
                                 sizeof(VkDrawIndexedIndirectCommand));
      }
    }
  }
  // Skybox: drawn inside Pass 1 at z = 1.0 (depth test LESS_OR_EQUAL, no write)
  // so opaque/wax early-Z rejects covered pixels and Pass 2 glass refracts the
  // resolved background naturally. Skipped for transparent targets (LavaLock)
  // and non-wireframe debug views (normals, etc.).
  if (textures.hasSkybox && skyboxPipeline && camera.clear[3] > 0.5f &&
      (debugView & ~LF_DEBUG_WIREFRAME) == 0) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, skyboxPipeline);
    vkCmdDraw(b.cmd, 3, 1, 0, 0);
  }
  // The same triangles again as edges (debug view), then the push put back:
  // the see-through pass draws with the mesh shaders too.
  if (showWire) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, wirePipeline);
    push.debug[1] = 1.0f;
    vkCmdPushConstants(b.cmd, layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof push, &push);
    drawOpaque(b.cmd, b, frame, volumesDrawn);
    push.debug[1] = 0.0f;
    vkCmdPushConstants(b.cmd, layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof push, &push);
  }
  if (depthLineVertices > 0 && depthLinePipeline) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depthLinePipeline);
    vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayLines.buffer, &zero);
    vkCmdDraw(b.cmd, depthLineVertices, 1, 0, 0);
  }
  vkCmdEndRendering(b.cmd);
  }

  imageBarrier(b.cmd, t.scene, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT);
  if (hasMsaa()) {
    imageBarrier(b.cmd, t.msaaColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  }
  imageBarrier(b.cmd, t.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT);
  imageBarrier(b.cmd, t.hdrResolved, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

  // ── Pass 2: glass and see-through geometry into linear HDR (`hdrResolved`) ──
  // Glass is partitioned on the CPU into non-overlapping screen-space batches
  // (farthest first). When a closer glass overlaps a farther one from the
  // current viewpoint, we resolve into `hdrResolved`, copy it back to `t.scene`,
  // and run another glass pass so the front glass refracts the back glass.
  const size_t glassPassCount =
    (!showNormals && !frame.glassBatches.empty()) ? frame.glassBatches.size() : 1;
  for (size_t pass = 0; pass < glassPassCount; ++pass) {
    const bool isFirst = (pass == 0);
    const bool isLast = (pass + 1 == glassPassCount);
    VkRenderingAttachmentInfo presentColor{
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = hasMsaa() ? t.msaaColorView : t.hdrResolvedView,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .resolveMode = hasMsaa() ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE,
      .resolveImageView = hasMsaa() ? t.hdrResolvedView : VK_NULL_HANDLE,
      .resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = (hasMsaa() || !isFirst) ? VK_ATTACHMENT_LOAD_OP_LOAD
                                        : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = (hasMsaa() && isLast) ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                                       : VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingAttachmentInfo presentDepth{
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = t.depthView,
      .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
      .storeOp = isLast ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                        : VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo presentRendering{
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = scissor,
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &presentColor,
      .pDepthAttachment = &presentDepth,
    };
    {
      LF_GPU_ZONE(gpu.trace, b.cmd, "Pass 2: Glass");
      vkCmdBeginRendering(b.cmd, &presentRendering);
      vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1,
                              1, &t.sceneSet, 0, nullptr);
      if (!hasMsaa() && isFirst) {
        vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copyPipeline);
        vkCmdDraw(b.cmd, 3, 1, 0, 0);
      }
      // The ocean before any glass, so glass in front of the sea refracts it.
      if (isFirst && !showNormals && ocean.radius > 0 && oceanPipeline) {
        vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, oceanPipeline);
        vkCmdDraw(b.cmd, 3, 1, 0, 0);
        // The lakes, then volumetric water: planet-space vertices, so the
        // push carries the planet's clip transform for them (lake.vert),
        // then the camera's again for the glass.
        const Mesh *lakes = ocean.lakes && lakePipeline ? meshes.find(ocean.lakes) : nullptr;
        const Mesh *flood = ocean.flood && floodPipeline ? meshes.find(ocean.flood) : nullptr;
        PushConstants planetPush = push;
        if (lakes || flood) planetClip(planetPush.viewProj);
        const auto drawPlanetMesh = [&](VkPipeline pipe, const Mesh *mesh) {
          vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
          vkCmdPushConstants(b.cmd, layout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof planetPush, &planetPush);
          vkCmdBindVertexBuffers(b.cmd, 0, 1, &mesh->vertices.buffer, &zero);
          vkCmdBindIndexBuffer(b.cmd, mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
          vkCmdDrawIndexed(b.cmd, mesh->indexCount, 1, 0, 0, 0);
        };
        if (lakes) {
          // How far the lakes have changed (lake.vert), as oceanFlow.x.
          planetPush.debug[2] = ocean.water_progress < 1 ? std::max(ocean.water_progress, 0.0f) : 1.0f;
          drawPlanetMesh(lakePipeline, lakes);
        }
        if (flood) {
          planetPush.debug[2] = 1.0f; // settled: no lift (lake.vert)
          drawPlanetMesh(floodPipeline, flood);
        }
        if (lakes || flood) {
          vkCmdPushConstants(b.cmd, layout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, sizeof push, &push);
        }
      }
      // Normals hide the glass: what is under it is what the view is for.
      if (!showNormals && pass < frame.glassBatches.size()) {
        const Frame::GlassBatch &batch = frame.glassBatches[pass];
        vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, glassPipeline);
        for (uint32_t idx : batch.indices) {
          const Draw &draw = frame.glass[idx];
          vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
          vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
          vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, 1, 0, 0, draw.first);
        }
      }
      if (isLast && !frame.seeThrough.empty()) {
        vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blendPipeline);
        for (const Draw &draw : frame.seeThrough) {
          vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
          vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
          vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, 1, 0, 0, draw.first);
        }
      }
      vkCmdEndRendering(b.cmd);
    }

    if (!isLast) {
      LF_GPU_ZONE(gpu.trace, b.cmd, "Pass 2: Glass Snapshot");
      // Snapshot the resolved HDR image (now including this glass batch) into
      // `t.scene` so the next overlapping closer glass refracts it.
      imageBarrier(b.cmd, t.hdrResolved, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT);
      imageBarrier(b.cmd, t.scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                   VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT);
      VkImageCopy region{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {t.width, t.height, 1},
      };
      vkCmdCopyImage(b.cmd, t.hdrResolved, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     t.scene, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      imageBarrier(b.cmd, t.scene, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                   VK_ACCESS_SHADER_READ_BIT);
      imageBarrier(b.cmd, t.hdrResolved, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
      if (hasMsaa()) {
        imageBarrier(b.cmd, t.msaaColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
      }
    }
  }
  imageBarrier(b.cmd, t.hdrResolved, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT);

  // ── Passes 3 & 4: HDR bloom + AgX tonemap composite + crisp sRGB 3D overlays ──
  post.record(b.cmd, t.post,
              exportViaCopy ? t.composite : b.image,
              exportViaCopy ? t.compositeView : b.view,
              showNormals, [&] {
    const uint32_t topLineVertices = overlayLineVertices > depthLineVertices
                                         ? overlayLineVertices - depthLineVertices : 0;
    if (overlayTriVertices > 0 || topLineVertices > 0) {
      vkCmdPushConstants(b.cmd, layout,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof push, &push);
    }
    if (overlayTriVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayTriPipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayTris.buffer, &zero);
      vkCmdDraw(b.cmd, overlayTriVertices, 1, 0, 0);
    }
    if (topLineVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linePipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayLines.buffer, &zero);
      vkCmdDraw(b.cmd, topLineVertices, 1, depthLineVertices, 0);
    }
  });

  // Handed to the compositor's device: GENERAL, released to EXTERNAL —
  // the pair its importer acquires from.
  if (exportViaCopy) {
    VkImageMemoryBarrier preCopy[2] = {
      {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t.composite,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      },
      {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = b.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      },
    };
    vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, preCopy);
    VkImageCopy region{
      .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .extent = {t.width, t.height, 1},
    };
    vkCmdCopyImage(b.cmd, t.composite, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   b.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier release{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = 0,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = gpu.queueFamily,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
      .image = b.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &release);
  } else {
    VkImageMemoryBarrier release{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = 0,
      .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = gpu.queueFamily,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
      .image = b.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &release);
  }
  vkEndCommandBuffer(b.cmd);
}

bool LFRenderer::reserve(Buffer &b, uint32_t instanceCount, uint32_t commandCount) {
  const VkDeviceSize wantInstances =
    std::max<VkDeviceSize>(64, instanceCount) * sizeof(GpuInstance);
  if (b.instances.size < wantInstances) {
    gpu.release(b.instances);
    // Doubled, so a scene that grows one node at a time does not
    // reallocate every frame.
    if (!gpu.allocateShared(b.instances, wantInstances * 2,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
      return false;
    }
    VkDescriptorBufferInfo bufferInfo{b.instances.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = b.set,
      .dstBinding = 0,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &bufferInfo,
    };
    vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
  }
  const VkDeviceSize wantCommands =
    std::max<VkDeviceSize>(16, commandCount) *
    sizeof(VkDrawIndexedIndirectCommand);
  if (b.commands.size < wantCommands) {
    gpu.release(b.commands);
    if (!gpu.allocateShared(b.commands, wantCommands * 2,
                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT)) {
      return false;
    }
  }
  return true;
}

void LFRenderer::uploadOverlay(Buffer &b, const LFOverlayVertex *lines, uint32_t lineCount,
                               const LFOverlayVertex *tris, uint32_t triCount,
                               uint32_t &outLines, uint32_t &outTris) {
  outLines = 0;
  outTris = 0;
  auto copyInto = [&](Allocation &alloc, const LFOverlayVertex *src, uint32_t count) -> uint32_t {
    if (src == nullptr || count == 0) return 0;
    const VkDeviceSize bytes = VkDeviceSize(count) * sizeof(LFOverlayVertex);
    if (alloc.size < bytes) {
      gpu.release(alloc);
      if (!gpu.allocateShared(alloc, std::max<VkDeviceSize>(bytes * 2, 4096),
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
        return 0;
      }
    }
    std::memcpy(alloc.mapped, src, bytes);
    return count;
  };
  outLines = copyInto(b.overlayLines, lines, lineCount);
  outTris = copyInto(b.overlayTris, tris, triCount);
}

uint64_t LFRenderer::shadowSceneHash(const Buffer &b, const Frame &frame) const {
  // A shadow can change with no surface moving — a light or an occluder
  // moved — and reprojection cannot see that: the denoiser keeps its
  // history only while this is last frame's.
  uint64_t hash = 1469598103934665603ull;
  auto mix = [&hash](const void *data, size_t bytes) {
    const auto *p = static_cast<const unsigned char *>(data);
    for (size_t i = 0; i < bytes; ++i) {
      hash ^= p[i];
      hash *= 1099511628211ull;
    }
  };
  if (const auto *l = static_cast<const GpuLightsBuffer *>(b.lightsBuffer.mapped)) {
    mix(&l->count, sizeof l->count);
    mix(l->lights, std::min<uint32_t>(l->count, kMaxLights) * sizeof(GpuLight));
  }
  if (const auto *rows = static_cast<const GpuInstance *>(b.instances.mapped)) {
    for (const auto *list : {&frame.opaque, &frame.voxel, &frame.wax}) {
      for (const Draw &draw : *list) {
        mix(&draw.mesh, sizeof draw.mesh);
        for (uint32_t j = 0; j < draw.count; ++j) {
          mix(rows[draw.first + j].model, sizeof rows[draw.first + j].model);
        }
      }
    }
  }
  return hash;
}
