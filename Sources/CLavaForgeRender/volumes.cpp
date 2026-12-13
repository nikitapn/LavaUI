// See volumes.hpp.

#include "renderer_internal.hpp"

namespace lf {

WaxVolumes::~WaxVolumes() {
  if (!gpu.device) return;
  for (auto &[handle, volume] : volumes) releaseVolume(volume);
  volumes.clear();
  for (const ComputeShaderDesc &desc : computeShaders()) {
    if (this->*desc.pipeline) vkDestroyPipeline(gpu.device, this->*desc.pipeline, nullptr);
  }
  if (layout) vkDestroyPipelineLayout(gpu.device, layout, nullptr);
  if (pool) vkDestroyDescriptorPool(gpu.device, pool, nullptr);
  if (setLayout) vkDestroyDescriptorSetLayout(gpu.device, setLayout, nullptr);
}

bool WaxVolumes::create(char *error, size_t cap) {
  constexpr uint32_t kBindings = 18;
  VkDescriptorSetLayoutBinding bindings[kBindings];
  for (uint32_t i = 0; i < kBindings; ++i) {
    bindings[i] = VkDescriptorSetLayoutBinding{
      .binding = i,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
  }
  VkDescriptorSetLayoutCreateInfo setInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = kBindings,
    .pBindings = bindings,
  };
  VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                kBindings * kMaxVolumes};
  VkDescriptorPoolCreateInfo poolInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
    .maxSets = kMaxVolumes,
    .poolSizeCount = 1,
    .pPoolSizes = &poolSize,
  };
  VkPushConstantRange range{
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .offset = 0,
    .size = sizeof(VolumePush),
  };
  if (vkCreateDescriptorSetLayout(gpu.device, &setInfo, nullptr, &setLayout) != VK_SUCCESS ||
      vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
    say(error, cap, "volume descriptors failed");
    return false;
  }
  VkPipelineLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1,
    .pSetLayouts = &setLayout,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &range,
  };
  if (vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &layout) != VK_SUCCESS) {
    say(error, cap, "volume pipeline layout failed");
    return false;
  }
  for (const ComputeShaderDesc &desc : computeShaders()) {
    if (!createComputePipeline(desc.code, desc.bytes, this->*desc.pipeline)) {
      say(error, cap, "volume compute pipeline failed (%s)", desc.file);
      return false;
    }
  }
  return true;
}

bool WaxVolumes::createComputePipeline(const uint32_t *code, size_t bytes, VkPipeline &out) {
  VkShaderModuleCreateInfo moduleInfo{
    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
    .codeSize = bytes,
    .pCode = code,
  };
  VkShaderModule module = VK_NULL_HANDLE;
  if (vkCreateShaderModule(gpu.device, &moduleInfo, nullptr, &module) != VK_SUCCESS) {
    return false;
  }
  VkComputePipelineCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      .module = module,
      .pName = "main",
    },
    .layout = layout,
  };
  const bool ok = vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &info,
                                           nullptr, &out) == VK_SUCCESS;
  vkDestroyShaderModule(gpu.device, module, nullptr);
  return ok;
}

uint32_t WaxVolumes::add(uint32_t x, uint32_t y, uint32_t z, char *error, size_t cap) {
  if (x < 2 || y < 2 || z < 2 || x > 256 || y > 256 || z > 256) {
    say(error, cap, "a volume is 2 to 256 cells along each axis, not %ux%ux%u", x, y, z);
    return 0;
  }
  Volume volume;
  volume.res[0] = x;
  volume.res[1] = y;
  volume.res[2] = z;
  if (!makeVolume(volume, error, cap)) {
    releaseVolume(volume);
    return 0;
  }
  const uint32_t handle = next++;
  volumes[handle] = volume;
  return handle;
}

// The particles and frame counter are the persistent simulation state. The
// next draw reconstructs the grid and surface from them on the new device.
uint32_t WaxVolumes::clone(const WaxVolumes &source, uint32_t handle,
                           char *error, size_t cap) {
  auto found = source.volumes.find(handle);
  if (found == source.volumes.end()) {
    say(error, cap, "unknown source volume %u", handle);
    return 0;
  }
  const Volume &old = found->second;
  const uint32_t cloned = add(old.res[0], old.res[1], old.res[2], error, cap);
  if (!cloned || !old.initialized) return cloned;

  Volume &volume = volumes.at(cloned);
  Gpu &from = source.gpu;
  Allocation staging;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  const VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = from.pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  bool ok = from.allocateShared(staging, old.particles.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT) &&
            vkAllocateCommandBuffers(from.device, &cmdInfo, &cmd) == VK_SUCCESS;
  if (ok) {
    const VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ok = vkBeginCommandBuffer(cmd, &begin) == VK_SUCCESS;
  }
  if (ok) {
    barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy region{.size = old.particles.size};
    vkCmdCopyBuffer(cmd, old.particles.buffer, staging.buffer, 1, &region);
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    const VkSubmitInfo submit{
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
    };
    ok = vkEndCommandBuffer(cmd) == VK_SUCCESS &&
         vkQueueSubmit(from.queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS &&
         vkQueueWaitIdle(from.queue) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(from.device, from.pool, 1, &cmd);
  if (ok) {
    Allocation particles;
    ok = gpu.upload(particles, staging.mapped, old.particles.size,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (ok) {
      gpu.release(volume.particles);
      volume.particles = particles;
      const VkDescriptorBufferInfo info{.buffer = particles.buffer, .range = particles.size};
      const VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = volume.set,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &info,
      };
      vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
      volume.initialized = true;
      volume.frameCounter = old.frameCounter;
    }
  }
  from.release(staging);
  if (!ok) {
    say(error, cap, "could not transfer the fluid particles for volume %u", handle);
    remove(cloned);
    return 0;
  }
  return cloned;
}

void WaxVolumes::remove(uint32_t handle) {
  auto it = volumes.find(handle);
  if (it == volumes.end()) return;
  vkDeviceWaitIdle(gpu.device);
  releaseVolume(it->second);
  volumes.erase(it);
}

bool WaxVolumes::makeVolume(Volume &v, char *error, size_t cap) {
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
  if (!local(v.particles, VkDeviceSize(v.particleCount()) * 8 * sizeof(float),
             VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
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
    .descriptorPool = pool,
    .descriptorSetCount = 1,
    .pSetLayouts = &setLayout,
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

void WaxVolumes::releaseVolume(Volume &v) {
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
  if (v.set) vkFreeDescriptorSets(gpu.device, pool, 1, &v.set);
  v.set = VK_NULL_HANDLE;
}

void WaxVolumes::record(VkCommandBuffer cmd, Volume &v, const LFVolume &in,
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

  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1,
                          &v.set, 0, nullptr);
  auto pushNow = [&](uint32_t passParam) {
    push.params[0] = passParam;
    push.params[1] = v.frameCounter;
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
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
    LF_GPU_ZONE(gpu.trace, cmd, "Wax: Metaball Mesh");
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
    LF_GPU_ZONE(gpu.trace, cmd, "Fluid: P2G + Smooth");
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

      {
        LF_GPU_ZONE(gpu.trace, cmd, "Fluid: Pressure Jacobi");
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPressure);
        // Jacobi carries pressure about a cell an iteration, so a finer grid
        // needs more of them to settle the same distance: 16 at 72 cells tall.
        const uint32_t pressureIterations = std::clamp(v.res[1] * 16 / 72, 16u, 64u);
        for (uint32_t k = 0; k < pressureIterations; ++k) {
          pushNow(k & 1u);
          vkCmdDispatch(cmd, cx, cy, cz);
          computeBarrier();
        }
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
      {
        LF_GPU_ZONE(gpu.trace, cmd, "Fluid: PBF Density");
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
      }

      // Surface tension between the particles (shaders/fluid_st_*), from
      // the densities the last lambda pass measured.
      {
        LF_GPU_ZONE(gpu.trace, cmd, "Fluid: Surface Tension");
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
    }
  } else {
    scatterAndSmooth();
  }

  // 4. Extract smooth surface-nets mesh from the smoothed density field.
  {
    LF_GPU_ZONE(gpu.trace, cmd, "Wax: Surface Nets");
    pushNow(0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeField);
    vkCmdDispatch(cmd, px, py, pz);
    computeBarrier();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeCells);
    vkCmdDispatch(cmd, cx, cy, cz);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeQuads);
    vkCmdDispatch(cmd, px, py, pz);
  }
}

void WaxVolumes::planBlas(VkCommandBuffer cmd, Volume &v) {
  const uint32_t capacity = v.indexCapacity() / 3;
  const uint32_t counted =
    v.countReadback.mapped ? *static_cast<const uint32_t *>(v.countReadback.mapped) / 3 : 0;
  // A margin, so a surface that grew since the count was taken is still
  // all in; what falls past it is missing from the shadows for a frame.
  const uint32_t want = std::min(capacity, counted + counted / 4 + 4096);
  if (want > v.blasCapacity) {
    vkDeviceWaitIdle(gpu.device);  // rare: growth only, and older frames use it
    if (v.blas && gpu.destroyAS) gpu.destroyAS(gpu.device, v.blas, nullptr);
    v.blas = VK_NULL_HANDLE;
    v.blasAddress = 0;
    gpu.release(v.blasBuffer);
    gpu.release(v.blasScratch);
    const uint32_t grown = std::min(capacity, want + want / 2);
    VkAccelerationStructureGeometryKHR geom = geometry(v);
    VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(geom);
    VkAccelerationStructureBuildSizesInfoKHR sizes{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    gpu.getASBuildSizes(gpu.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info,
                        &grown, &sizes);
    VkAccelerationStructureCreateInfoKHR createInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      .size = sizes.accelerationStructureSize,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    };
    const bool ok =
      gpu.allocate(v.blasBuffer, sizes.accelerationStructureSize,
                   VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
      gpu.allocate(v.blasScratch, sizes.buildScratchSize + gpu.scratchAlign,
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
      (createInfo.buffer = v.blasBuffer.buffer,
       gpu.createAS(gpu.device, &createInfo, nullptr, &v.blas) == VK_SUCCESS);
    if (!ok) {
      gpu.release(v.blasBuffer);
      gpu.release(v.blasScratch);
      v.blas = VK_NULL_HANDLE;
      v.blasCapacity = 0;
      v.blasTriangles = 0;
      return;
    }
    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      .accelerationStructure = v.blas,
    };
    v.blasAddress = gpu.getASAddress(gpu.device, &addrInfo);
    v.blasCapacity = grown;
  }
  v.blasTriangles = want;
  vkCmdFillBuffer(cmd, v.indices.buffer, 0, VkDeviceSize(want) * 3 * sizeof(uint32_t), 0);
}

VkAccelerationStructureGeometryKHR WaxVolumes::geometry(const Volume &v) const {
  VkAccelerationStructureGeometryTrianglesDataKHR triangles{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
    .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
    .vertexData = {.deviceAddress = gpu.bufferAddress(v.vertices.buffer)},
    .vertexStride = sizeof(LFVertex),
    .maxVertex = v.cells() - 1,
    .indexType = VK_INDEX_TYPE_UINT32,
    .indexData = {.deviceAddress = gpu.bufferAddress(v.indices.buffer)},
  };
  return VkAccelerationStructureGeometryKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
    .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
    .geometry = {.triangles = triangles},
  };
}

VkAccelerationStructureBuildGeometryInfoKHR WaxVolumes::buildInfo(
    const VkAccelerationStructureGeometryKHR &geom) {
  return VkAccelerationStructureBuildGeometryInfoKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
    .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
    .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
    .geometryCount = 1,
    .pGeometries = &geom,
  };
}

void WaxVolumes::buildBlas(VkCommandBuffer cmd, Volume &v) {
  if (v.countReadback.buffer) {
    VkBufferCopy copy{offsetof(VkDrawIndexedIndirectCommand, indexCount), 0,
                      sizeof(uint32_t)};
    vkCmdCopyBuffer(cmd, v.command.buffer, v.countReadback.buffer, 1, &copy);
  }
  if (!v.blas || v.blasTriangles == 0) return;
  VkAccelerationStructureGeometryKHR geom = geometry(v);
  VkAccelerationStructureBuildGeometryInfoKHR info = buildInfo(geom);
  info.dstAccelerationStructure = v.blas;
  info.scratchData.deviceAddress = alignUp(gpu.bufferAddress(v.blasScratch.buffer), gpu.scratchAlign);
  VkAccelerationStructureBuildRangeInfoKHR range{.primitiveCount = v.blasTriangles};
  const VkAccelerationStructureBuildRangeInfoKHR *pRange = &range;
  gpu.cmdBuildAS(cmd, 1, &info, &pRange);
}

int WaxVolumes::reload(const std::set<std::string> &changed, const std::string &shaderDir) {
  int reloaded = 0;
  // Compute shaders (volume_common.glsl triggers an atomic rebuild of all
  //    19 compute passes; a single .comp file rebuilds just that pass).
  const auto &computes = computeShaders();
  if (changed.count("volume_common.glsl")) {
    std::vector<VkPipeline> made(computes.size(), VK_NULL_HANDLE);
    bool allOk = true;
    for (size_t i = 0; i < computes.size(); ++i) {
      std::vector<uint32_t> spv;
      std::string err;
      const std::string path = shaderDir + "/" + computes[i].file;
      if (!compileShaderToSpv(path, spv, err)) {
        fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                computes[i].file, err.c_str());
        allOk = false;
        break;
      }
      if (!createComputePipeline(spv.data(), spv.size() * 4, made[i])) {
        fprintf(stderr, "LavaForgeRender: compute pipeline rebuild failed (%s)\n",
                computes[i].file);
        allOk = false;
        break;
      }
    }
    if (allOk) {
      vkDeviceWaitIdle(gpu.device);
      for (size_t i = 0; i < computes.size(); ++i) {
        VkPipeline &slot = this->*computes[i].pipeline;
        if (slot) vkDestroyPipeline(gpu.device, slot, nullptr);
        slot = made[i];
      }
      reloaded += int(computes.size());
      fprintf(stderr,
              "LavaForgeRender: hot-reloaded volume_common.glsl (%zu compute pipelines)\n",
              computes.size());
    } else {
      for (VkPipeline p : made) {
        if (p) vkDestroyPipeline(gpu.device, p, nullptr);
      }
    }
  } else {
    for (const ComputeShaderDesc &desc : computes) {
      if (!changed.count(desc.file)) continue;
      std::vector<uint32_t> spv;
      std::string err;
      const std::string path = shaderDir + "/" + desc.file;
      if (!compileShaderToSpv(path, spv, err)) {
        fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                desc.file, err.c_str());
        continue;
      }
      VkPipeline made = VK_NULL_HANDLE;
      if (!createComputePipeline(spv.data(), spv.size() * 4, made)) {
        fprintf(stderr, "LavaForgeRender: compute pipeline rebuild failed (%s)\n",
                desc.file);
        continue;
      }
      vkDeviceWaitIdle(gpu.device);
      VkPipeline &slot = this->*desc.pipeline;
      if (slot) vkDestroyPipeline(gpu.device, slot, nullptr);
      slot = made;
      reloaded += 1;
      fprintf(stderr, "LavaForgeRender: hot-reloaded %s\n", desc.file);
    }
  }

  return reloaded;
}

}  // namespace lf
