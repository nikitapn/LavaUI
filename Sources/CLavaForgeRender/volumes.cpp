// Wax volumes: their buffers, and the compute passes that make their
// surface each frame — the fluid simulation or the lamp's bones, then
// surface nets.

#include "renderer_internal.hpp"

bool LFRenderer::makeVolume(Volume &v, char *error, size_t cap) {
  const auto local = [&](Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage) {
    return gpu.allocate(out, size, usage | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  };
  const VkDeviceSize nCells = VkDeviceSize(v.cells());
  // The surface is also a BLAS's input on RT GPUs.
  const VkBufferUsageFlags rtInput =
    gpu.hasRayQuery ? VkBufferUsageFlags(
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
                : 0;
  if (!local(v.particles, VkDeviceSize(v.particleCount()) * 8 * sizeof(float), 0) ||
      !local(v.field, VkDeviceSize(v.points()) * sizeof(float), 0) ||
      !local(v.vertices, nCells * sizeof(LFVertex),
             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | rtInput) ||
      !local(v.indices, VkDeviceSize(v.indexCapacity()) * sizeof(uint32_t),
             VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
               rtInput) ||
      !local(v.command, sizeof(VkDrawIndexedIndirectCommand),
             VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
      (gpu.hasRayQuery &&
       !gpu.allocateShared(v.countReadback, sizeof(uint32_t),
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT)) ||
      !local(v.accum, nCells * 5 * sizeof(int32_t), 0) ||
      !local(v.vel, nCells * 4 * sizeof(float), 0) ||
      !local(v.velOld, nCells * 4 * sizeof(float), 0) ||
      !local(v.density, nCells * sizeof(float), 0) ||
      !local(v.densityTmp, nCells * sizeof(float), 0) ||
      !local(v.pressure, nCells * sizeof(float), 0) ||
      !local(v.pressureTmp, nCells * sizeof(float), 0) ||
      !local(v.binCount, nCells * sizeof(uint32_t), 0) ||
      !local(v.binItems, nCells * kBinCapacity * sizeof(uint32_t), 0) ||
      !local(v.lambda, VkDeviceSize(v.particleCount()) * 2 * sizeof(float), 0) ||
      !local(v.delta, VkDeviceSize(v.particleCount()) * 4 * sizeof(float), 0) ||
      !local(v.accel, VkDeviceSize(v.particleCount()) * 4 * sizeof(float), 0) ||
      !local(v.blobs, LF_MAX_BLOBS * sizeof(LFBlob), VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
    say(error, cap, "a %ux%ux%u fluid volume's buffers failed", v.res[0], v.res[1], v.res[2]);
    return false;
  }
  if (v.countReadback.mapped) *static_cast<uint32_t *>(v.countReadback.mapped) = 0;
  VkDescriptorSetAllocateInfo alloc{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
    .descriptorPool = volumePool,
    .descriptorSetCount = 1,
    .pSetLayouts = &volumeSetLayout,
  };
  if (vkAllocateDescriptorSets(gpu.device, &alloc, &v.set) != VK_SUCCESS) {
    v.set = VK_NULL_HANDLE;
    say(error, cap, "no descriptor set left for another volume");
    return false;
  }
  constexpr uint32_t kBindings = 18;
  const Allocation *buffers[kBindings] = {
    &v.particles, &v.field, &v.vertices, &v.indices, &v.command, &v.accum,
    &v.vel, &v.velOld, &v.density, &v.densityTmp, &v.pressure, &v.pressureTmp,
    &v.binCount, &v.binItems, &v.lambda, &v.delta, &v.accel, &v.blobs,
  };
  VkDescriptorBufferInfo infos[kBindings];
  VkWriteDescriptorSet writes[kBindings];
  for (uint32_t i = 0; i < kBindings; ++i) {
    infos[i] = {buffers[i]->buffer, 0, VK_WHOLE_SIZE};
    writes[i] = VkWriteDescriptorSet{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = v.set,
      .dstBinding = i,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &infos[i],
    };
  }
  vkUpdateDescriptorSets(gpu.device, kBindings, writes, 0, nullptr);
  return true;
}

void LFRenderer::releaseVolume(Volume &v) {
  if (v.blas && gpu.destroyAS) gpu.destroyAS(gpu.device, v.blas, nullptr);
  v.blas = VK_NULL_HANDLE;
  v.blasAddress = 0;
  v.blasCapacity = 0;
  v.blasTriangles = 0;
  for (Allocation *a : {&v.blasBuffer, &v.blasScratch, &v.countReadback}) gpu.release(*a);
  for (Allocation *a : {&v.particles, &v.field, &v.vertices, &v.indices, &v.command,
                        &v.accum, &v.vel, &v.velOld, &v.density, &v.densityTmp,
                        &v.pressure, &v.pressureTmp, &v.binCount, &v.binItems,
                        &v.lambda, &v.delta, &v.accel, &v.blobs}) {
    gpu.release(*a);
  }
  if (v.set) vkFreeDescriptorSets(gpu.device, volumePool, 1, &v.set);
  v.set = VK_NULL_HANDLE;
}

void LFRenderer::recordVolume(VkCommandBuffer cmd, Volume &v, const LFVolume &in,
                              uint32_t row) {
  const VkDrawIndexedIndirectCommand start{
    .indexCount = 0, .instanceCount = 1, .firstIndex = 0, .vertexOffset = 0,
    .firstInstance = row,
  };
  vkCmdUpdateBuffer(cmd, v.command.buffer, 0, sizeof start, &start);
  barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

  const uint32_t steps = in.dt > 0.0f ? std::clamp(in.fluid.steps, 1u, 8u) : 1u;
  const float subDt = in.dt > 0.0f ? in.dt : 0.0f;

  VolumePush push{};
  std::memcpy(push.boxMin, in.box_min, 3 * sizeof(float));
  std::memcpy(push.boxMax, in.box_max, 3 * sizeof(float));
  push.boxMin[3] = in.threshold;
  push.boxMax[3] = subDt;
  push.res[0] = v.res[0];
  push.res[1] = v.res[1];
  push.res[2] = v.res[2];
  push.res[3] = v.particleCount();
  push.params[0] = 0;
  push.params[1] = v.frameCounter;
  push.fluid0[0] = in.fluid.heater_power;
  push.fluid0[1] = in.fluid.glass_cooling;
  push.fluid0[2] = in.fluid.room_temp;
  push.fluid0[3] = in.fluid.buoyancy;
  push.fluid1[0] = in.fluid.crossover_temp;
  push.fluid1[1] = in.fluid.surface_tension;
  push.fluid1[2] = in.fluid.hot_wax_drag;
  push.fluid1[3] = in.fluid.viscosity_sensitivity;
  push.fluid2[0] = in.fluid.liquid_drag;
  push.fluid2[1] = in.fluid.wax_heat_diffusion;
  push.fluid2[2] = in.fluid.cohesion;
  push.fluid2[3] = 0.0f;

  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeLayout, 0, 1,
                          &v.set, 0, nullptr);
  auto pushNow = [&](uint32_t passParam) {
    push.params[0] = passParam;
    push.params[1] = v.frameCounter;
    vkCmdPushConstants(cmd, volumeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                       sizeof push, &push);
  };
  auto computeBarrier = [&]() {
    barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  };

  const auto groups = [](uint32_t n) { return (n + 3) / 4; };
  const uint32_t cx = groups(v.res[0]), cy = groups(v.res[1]), cz = groups(v.res[2]);
  const uint32_t px = groups(v.res[0] + 1), py = groups(v.res[1] + 1), pz = groups(v.res[2] + 1);
  const uint32_t pGroups = (v.particleCount() + 127) / 128;
  const uint32_t cellGroups = (v.cells() + 127) / 128;

  // The lamp model (LavaLampModel): its metaballs make the surface, and
  // there is nothing to simulate here.
  if (in.blob_count > 0 && in.blobs != nullptr) {
    const uint32_t count = std::min<uint32_t>(in.blob_count, LF_MAX_BLOBS);
    vkCmdUpdateBuffer(cmd, v.blobs.buffer, 0, count * sizeof(LFBlob), in.blobs);
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    push.params[2] = count;
    pushNow(0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeBlobs);
    vkCmdDispatch(cmd, px, py, pz);
    computeBarrier();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeCells);
    vkCmdDispatch(cmd, cx, cy, cz);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeQuads);
    vkCmdDispatch(cmd, px, py, pz);
    return;
  }

  pushNow(0);
  if (!v.initialized || in.reset != 0) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidInit);
    vkCmdDispatch(cmd, pGroups, 1, 1);
    computeBarrier();
    v.initialized = true;
  }

  auto scatterAndSmooth = [&]() {
    pushNow(0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidClear);
    vkCmdDispatch(cmd, cx, cy, cz);
    computeBarrier();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidP2G);
    vkCmdDispatch(cmd, pGroups, 1, 1);
    computeBarrier();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidNormalize);
    vkCmdDispatch(cmd, cx, cy, cz);
    computeBarrier();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidSmooth);
    pushNow(0);
    vkCmdDispatch(cmd, cx, cy, cz);
    computeBarrier();
    pushNow(1);
    vkCmdDispatch(cmd, cx, cy, cz);
    computeBarrier();
  };

  if (in.dt > 0.0f) {
    for (uint32_t step = 0; step < steps; ++step) {
      ++v.frameCounter;
      scatterAndSmooth();

      pushNow(0);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidForces);
      vkCmdDispatch(cmd, cx, cy, cz);
      computeBarrier();

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPressure);
      // Jacobi carries pressure about a cell an iteration, so a finer grid
      // needs more of them to settle the same distance: 16 at 72 cells tall.
      const uint32_t pressureIterations = std::clamp(v.res[1] * 16 / 72, 16u, 64u);
      for (uint32_t k = 0; k < pressureIterations; ++k) {
        pushNow(k & 1u);
        vkCmdDispatch(cmd, cx, cy, cz);
        computeBarrier();
      }

      pushNow(0);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidProject);
      vkCmdDispatch(cmd, cx, cy, cz);
      computeBarrier();

      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidG2P);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();

      // Wax as a fluid of its own: the particles are moved toward their
      // rest density (shaders/fluid_pbf_*). Binned once per step; within
      // the iterations particles move a fraction of a cell, which the
      // 3x3x3 search absorbs.
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidBin);
      pushNow(0);
      vkCmdDispatch(cmd, cellGroups, 1, 1);
      computeBarrier();
      pushNow(1);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();
      pushNow(0);
      constexpr uint32_t kDensityIterations = 3;
      for (uint32_t k = 0; k < kDensityIterations; ++k) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfLambda);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfDelta);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfApply);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
      }

      // Surface tension between the particles (shaders/fluid_st_*), from
      // the densities the last lambda pass measured.
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidStNormal);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidStForce);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();
      pushNow(1);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfApply);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();
      pushNow(0);
    }
  } else {
    scatterAndSmooth();
  }

  // 4. Extract smooth surface-nets mesh from the smoothed density field.
  pushNow(0);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeField);
  vkCmdDispatch(cmd, px, py, pz);
  computeBarrier();
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeCells);
  vkCmdDispatch(cmd, cx, cy, cz);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeQuads);
  vkCmdDispatch(cmd, px, py, pz);
}

void LFRenderer::barrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage,
                         VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                         VkAccessFlags dstAccess) {
  VkMemoryBarrier memory{
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .srcAccessMask = srcAccess,
    .dstAccessMask = dstAccess,
  };
  vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &memory, 0, nullptr, 0, nullptr);
}
