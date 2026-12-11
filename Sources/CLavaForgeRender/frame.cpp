// A frame: the instance and light tables (and growing the buffers they
// live in), and the command buffer that draws the scene, the glass, bloom
// and the tonemap into an exported buffer.

#include "renderer_internal.hpp"

auto LFRenderer::prepare(Buffer &b, const LFCamera &camera, const LFInstance *instances,
                         uint32_t count, const LFVolume *passed, uint32_t volumeCount) -> Frame {
  std::map<uint32_t, std::vector<uint32_t>> byMesh;
  std::vector<std::pair<float, uint32_t>> glass, clear;  // distance², instance
  for (uint32_t i = 0; i < count; ++i) {
    const LFInstance &in = instances[i];
    if (!meshes.find(in.mesh)) continue;
    if (in.glass || in.color[3] < 0.999f) {
      float d2 = 0;
      for (int k = 0; k < 3; ++k) {
        const float d = in.model[12 + k] - camera.eye[k];
        d2 += d * d;
      }
      (in.glass ? glass : clear).emplace_back(d2, i);
    } else {
      byMesh[in.mesh].push_back(i);
    }
  }
  // Back to front: each goes over what is behind it.
  const auto farthestFirst = [](const auto &a, const auto &b) { return a.first > b.first; };
  std::sort(glass.begin(), glass.end(), farthestFirst);
  std::sort(clear.begin(), clear.end(), farthestFirst);
  std::vector<uint32_t> drawable;
  for (uint32_t i = 0; i < volumeCount; ++i) {
    if (wax.volumes.count(passed[i].volume)) drawable.push_back(i);
  }

  Frame frame;
  uint32_t total = uint32_t(glass.size() + clear.size() + drawable.size());
  for (auto &[mesh, list] : byMesh) total += uint32_t(list.size());
  if (!reserve(b, total, uint32_t(byMesh.size()))) return frame;

  auto *rows = static_cast<GpuInstance *>(b.instances.mapped);
  auto *commands = static_cast<VkDrawIndexedIndirectCommand *>(b.commands.mapped);
  uint32_t row = 0;
  for (auto &[handle, list] : byMesh) {
    const Mesh &mesh = *meshes.find(handle);
    commands[frame.opaque.size()] = VkDrawIndexedIndirectCommand{
      .indexCount = mesh.indexCount,
      .instanceCount = uint32_t(list.size()),
      .firstIndex = 0,
      .vertexOffset = 0,
      .firstInstance = row,
    };
    frame.opaque.push_back({&mesh, row, uint32_t(list.size())});
    for (uint32_t i : list) write(rows[row++], instances[i]);
  }
  for (auto &[distance, i] : glass) {
    frame.glass.push_back({meshes.find(instances[i].mesh), row, 1});
    write(rows[row++], instances[i]);
  }
  for (auto &[distance, i] : clear) {
    frame.seeThrough.push_back({meshes.find(instances[i].mesh), row, 1});
    write(rows[row++], instances[i]);
  }
  for (uint32_t i : drawable) {
    const LFVolume &in = passed[i];
    LFInstance as{};
    std::memcpy(as.model, in.model, sizeof as.model);
    std::memcpy(as.color, in.color, sizeof as.color);
    as.selected = in.selected;
    as.emissive = in.emissive;
    frame.volumes.push_back({&wax.volumes.at(in.volume), &in, row});
    write(rows[row], as);
    // Wax: its heat runs from the bottom of the box to the top.
    rows[row].material[0] = kWax;
    rows[row].material[1] = in.box_min[1];
    rows[row].material[2] = in.box_max[1];
    // How brightly its bulb lights it, 1 at the bulb the wax was tuned under.
    rows[row].material[3] = in.bulb > 0.0f ? in.bulb / kReferenceBulb : 1.0f;
    ++row;
  }
  return frame;
}

void LFRenderer::write(GpuInstance &out, const LFInstance &in) {
  std::memcpy(out.model, in.model, sizeof out.model);
  // The normal matrix: the upper 3x3's inverse transpose, which is its
  // cofactor matrix over its determinant. M(r, c) reads column-major.
  const auto M = [&](int r, int c) { return in.model[c * 4 + r]; };
  float C[3][3];
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 3; ++c) {
      const int r1 = (r + 1) % 3, r2 = (r + 2) % 3;
      const int c1 = (c + 1) % 3, c2 = (c + 2) % 3;
      // Cyclic indices carry the cofactor's sign with them.
      C[r][c] = M(r1, c1) * M(r2, c2) - M(r1, c2) * M(r2, c1);
    }
  }
  const float det = M(0, 0) * C[0][0] + M(0, 1) * C[0][1] + M(0, 2) * C[0][2];
  const float inv = std::abs(det) > 1e-20f ? 1.0f / det : 0.0f;
  for (int c = 0; c < 3; ++c) {
    for (int r = 0; r < 3; ++r) out.normalColumns[c * 4 + r] = C[r][c] * inv;
    out.normalColumns[c * 4 + 3] = 0;
  }
  std::memcpy(out.color, in.color, sizeof out.color);
  out.params[0] = in.checker;
  out.params[1] = in.selected ? 1.0f : 0.0f;
  out.params[2] = in.cube_edges ? 1.0f : 0.0f;
  out.params[3] = std::clamp(in.emissive, 0.0f, 1.0f);
  out.material[0] = in.glass ? kGlass : kPaint;
  // Thickness is in the mesh's own units; the shader walks it in world
  // units, so it grows with the model's scale.
  const float scale = std::sqrt(M(0, 0) * M(0, 0) + M(1, 0) * M(1, 0) + M(2, 0) * M(2, 0));
  out.material[1] = in.ior;
  out.material[2] = in.thickness * scale;
  out.material[3] = 0;
  out.pbr[0] = std::clamp(in.metallic, 0.0f, 1.0f);
  out.pbr[1] = in.roughness > 0.0f ? std::clamp(in.roughness, 0.04f, 1.0f) : 0.45f;
  out.pbr[2] = 0;
  out.pbr[3] = 0;
}

void LFRenderer::uploadLights(Buffer &b) {
  if (!b.lightsBuffer.mapped) return;
  auto *dst = static_cast<GpuLightsBuffer *>(b.lightsBuffer.mapped);
  dst->pad[0] = frameCounter++;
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
  for (size_t i = 0; i < frame.opaque.size(); ++i) {
    const Draw &draw = frame.opaque[i];
    vkCmdBindVertexBuffers(cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
    vkCmdBindIndexBuffer(cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
    if (gpu.indirectFirstInstance) {
      vkCmdDrawIndexedIndirect(cmd, b.commands.buffer,
                               i * sizeof(VkDrawIndexedIndirectCommand), 1,
                               sizeof(VkDrawIndexedIndirectCommand));
    } else {
      vkCmdDrawIndexed(cmd, draw.mesh->indexCount, draw.count, 0, 0, draw.first);
    }
  }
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
                        bool stepVolumes, uint32_t overlayLineVertices, uint32_t overlayTriVertices) {
  VkCommandBufferBeginInfo begin{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  vkBeginCommandBuffer(b.cmd, &begin);

  // Volumes first, outside the render pass. Secondary targets (camera preview)
  // reuse the mesh already extracted by the main target without re-stepping.
  const bool volumesDrawn = !frame.volumes.empty() && gpu.indirectFirstInstance;
  if (!frame.volumes.empty() && !gpu.indirectFirstInstance && !warnedNoVolumes) {
    warnedNoVolumes = true;
    fprintf(stderr, "LavaForge renderer: %s cannot start an indirect draw past "
                    "instance 0; metaball volumes are not drawn\n", gpu.name.c_str());
  }
  if (volumesDrawn && stepVolumes) {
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
    for (const auto &v : frame.volumes) {
      vkCmdUpdateBuffer(b.cmd, v.volume->command.buffer,
                        offsetof(VkDrawIndexedIndirectCommand, firstInstance),
                        sizeof(uint32_t), &v.row);
    }
    barrier(b.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
  }

  uploadLights(b);

  // ── Build per-frame TLAS for hardware ray tracing (VK_KHR_ray_query) ──
  meshes.buildTlas(b.cmd, b.tlas, b.set,
                   static_cast<const GpuInstance *>(b.instances.mapped),
                   frame, volumesDrawn);

  if (shadows.built() && t.shadow.filtered.view && b.tlas.handle) {
    shadows.record(b.cmd, t.shadow, camera, shadowSceneHash(b, frame), !frame.volumes.empty(),
                   b.set, [&] { drawOpaque(b.cmd, b, frame, volumesDrawn); });
  }

  const VkDeviceSize zero = 0;

  // ── Pass 0: omnidirectional point-light shadow cubemap array (up to 4 lights × 6 faces) ──
  // On RT GPUs, hardware ray_query replaces the 24-pass cubemap; we still clear once on
  // frame 0 so `shadowCube` is in READ_ONLY layout for descriptor binding 2.
  const bool runShadowPass = !gpu.hasRayQuery && stepVolumes && activeShadowCount > 0;
  if (runShadowPass || !shadowCubeInitialized) {
    VkClearValue shadowClear{};
    shadowClear.depthStencil = {1.0f, 0};
    VkViewport svp{0, 0, float(shadowSize), float(shadowSize), 0, 1};
    VkRect2D ssc{{0, 0}, {shadowSize, shadowSize}};
    const uint32_t slotsToVisit = shadowCubeInitialized ? activeShadowCount : kMaxShadowCubes;
    for (uint32_t slot = 0; slot < slotsToVisit; ++slot) {
      const bool drawSlot = runShadowPass && (slot < activeShadowCount);
      for (uint32_t face = 0; face < 6; ++face) {
        const uint32_t layer = slot * 6 + face;
        VkRenderPassBeginInfo shadowBegin{
          .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
          .renderPass = shadowPass,
          .framebuffer = shadowFramebuffers[layer],
          .renderArea = {{0, 0}, {shadowSize, shadowSize}},
          .clearValueCount = 1,
          .pClearValues = &shadowClear,
        };
        vkCmdBeginRenderPass(b.cmd, &shadowBegin, VK_SUBPASS_CONTENTS_INLINE);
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
        vkCmdEndRenderPass(b.cmd);
      }
    }
    shadowCubeInitialized = true;
  }

  VkClearValue clears[2];
  // Convert sRGB clear colour into linear HDR so AgX + sRGB lands accurately.
  // Encoded, as everything in the HDR targets is (hdr_encode.glsl).
  {
    float c[3] = {srgbToLinear(camera.clear[0]), srgbToLinear(camera.clear[1]),
                  srgbToLinear(camera.clear[2])};
    const float peak = std::max({c[0], c[1], c[2], 0.0f});
    for (int i = 0; i < 3; ++i) {
      clears[0].color.float32[i] = std::max(c[i], 0.0f) / (1.0f + peak);
    }
  }
  clears[0].color.float32[3] = camera.clear[3];
  clears[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo sceneBegin{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass = pass,
    .framebuffer = t.sceneFramebuffer,
    .renderArea = {{0, 0}, {t.width, t.height}},
    .clearValueCount = 2,
    .pClearValues = clears,
  };
  VkViewport viewport{0, 0, float(t.width), float(t.height), 0, 1};
  VkRect2D scissor{{0, 0}, {t.width, t.height}};
  PushConstants push{};
  std::memcpy(push.viewProj, camera.view_proj, sizeof push.viewProj);
  std::memcpy(push.eye, camera.eye, sizeof push.eye);
  push.debug[0] = float(debugView);
  const bool showNormals = (debugView & LF_DEBUG_NORMALS) != 0;
  const bool showWire = (debugView & LF_DEBUG_WIREFRAME) != 0 && wirePipeline;

  // ── The scene: everything opaque ──
  vkCmdBeginRenderPass(b.cmd, &sceneBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  vkCmdSetViewport(b.cmd, 0, 1, &viewport);
  vkCmdSetScissor(b.cmd, 0, 1, &scissor);
  vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                          1, &b.set, 0, nullptr);
  vkCmdPushConstants(b.cmd, layout,
                     VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                     0, sizeof push, &push);
  drawOpaque(b.cmd, b, frame, volumesDrawn);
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
  // The gizmos are not drawn here: they go over the finished picture,
  // after tonemapping (pass 4). Their pipelines are built for that pass,
  // which this one is not compatible with, and drawn here too they were
  // light in the HDR image, bloomed and refracted through the glass.
  vkCmdEndRenderPass(b.cmd);

  // ── The compositor's buffer: the scene, then what looks through it ──
  // ── Pass 2: glass and see-through geometry into linear HDR (`hdrResolved`) ──
  VkRenderPassBeginInfo presentBegin{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass = presentPass,
    .framebuffer = t.hdrPresentFramebuffer,
    .renderArea = {{0, 0}, {t.width, t.height}},
  };
  vkCmdBeginRenderPass(b.cmd, &presentBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1,
                          1, &t.sceneSet, 0, nullptr);
  if (!hasMsaa()) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copyPipeline);
    vkCmdDraw(b.cmd, 3, 1, 0, 0);
  }
  // Normals hide the glass: what is under it is what the view is for.
  if (!frame.glass.empty() && !showNormals) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, glassPipeline);
    for (const Draw &draw : frame.glass) {
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
      vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
      vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, 1, 0, 0, draw.first);
    }
  }
  if (!frame.seeThrough.empty()) {
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blendPipeline);
    for (const Draw &draw : frame.seeThrough) {
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
      vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
      vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, 1, 0, 0, draw.first);
    }
  }
  vkCmdEndRenderPass(b.cmd);

  // ── Passes 3 & 4: HDR bloom + AgX tonemap composite + crisp sRGB 3D overlays ──
  post.record(b.cmd, t.post, exportViaCopy ? t.compositeFramebuffer : b.framebuffer,
              showNormals, [&] {
    if (overlayTriVertices > 0 || overlayLineVertices > 0) {
      vkCmdPushConstants(b.cmd, layout,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof push, &push);
    }
    if (overlayTriVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayTriPipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayTris.buffer, &zero);
      vkCmdDraw(b.cmd, overlayTriVertices, 1, 0, 0);
    }
    if (overlayLineVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linePipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayLines.buffer, &zero);
      vkCmdDraw(b.cmd, overlayLineVertices, 1, 0, 0);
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
    for (const Draw &draw : frame.opaque) {
      mix(&draw.mesh, sizeof draw.mesh);
      for (uint32_t j = 0; j < draw.count; ++j) {
        mix(rows[draw.first + j].model, sizeof rows[draw.first + j].model);
      }
    }
  }
  return hash;
}
