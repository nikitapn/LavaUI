#include "voxel/cms/gpu_erosion.hpp"

#include "spv/erosion_tile.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>

namespace cms::erosion {

namespace {

constexpr u32 kBindings = 10;
constexpr u32 kGroup = 16;
// Steps per submission (kStepsPerSubmit): about 0.45 s of GPU time for a
// batch of 16 tiles of 609² on a laptop RTX 3060, short enough to share a
// queue with rendering.

void check(VkResult r, const char* what) {
  if (r != VK_SUCCESS) throw std::runtime_error(std::string("GpuTileEroder: ") + what + " failed (" + std::to_string(r) + ")");
}

void computeBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags srcAccess,
                    VkPipelineStageFlags dst, VkAccessFlags dstAccess) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = srcAccess;
  mb.dstAccessMask = dstAccess;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

} // namespace

GpuTileEroder::GpuTileEroder(const ComputeContext& ctx) : ctx_(ctx) {
  VkDescriptorSetLayoutBinding b[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = kBindings;
  li.pBindings = b;
  check(vkCreateDescriptorSetLayout(ctx_.device, &li, nullptr, &setLayout_), "set layout");
  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &setLayout_;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &pipeLayout_), "pipeline layout");

  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = sizeof cms_erosion_tile_spv;
  mi.pCode = cms_erosion_tile_spv;
  VkShaderModule module = VK_NULL_HANDLE;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &module), "shader module");
  for (u32 pass = 0; pass < 6; ++pass) {
    const VkSpecializationMapEntry entry{0, 0, sizeof(u32)};
    VkSpecializationInfo spec{1, &entry, sizeof(u32), &pass};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = pipeLayout_;
    const VkResult r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &passes_[pass]);
    if (r != VK_SUCCESS) vkDestroyShaderModule(ctx_.device, module, nullptr);
    check(r, "pipeline");
  }
  vkDestroyShaderModule(ctx_.device, module, nullptr);

  const VkDescriptorPoolSize sizes[2] = {
    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBindings - 1},
  };
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 1;
  dp.poolSizeCount = 2;
  dp.pPoolSizes = sizes;
  check(vkCreateDescriptorPool(ctx_.device, &dp, nullptr, &descPool_), "descriptor pool");
  VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  da.descriptorPool = descPool_;
  da.descriptorSetCount = 1;
  da.pSetLayouts = &setLayout_;
  check(vkAllocateDescriptorSets(ctx_.device, &da, &set_), "descriptor set");

  VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cp.queueFamilyIndex = ctx_.queueFamily;
  check(vkCreateCommandPool(ctx_.device, &cp, nullptr, &cmdPool_), "command pool");
  VkCommandBuffer cmds[3];
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = cmdPool_;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = 3;
  check(vkAllocateCommandBuffers(ctx_.device, &ca, cmds), "command buffers");
  upload_ = cmds[0];
  steps_ = cmds[1];
  readback_ = cmds[2];
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  check(vkCreateFence(ctx_.device, &fi, nullptr, &fence_), "fence");
}

GpuTileEroder::~GpuTileEroder() {
  if (!ctx_.device) return;
  vkDeviceWaitIdle(ctx_.device);
  for (Buffer* b : {&params_, &terrain_, &water_, &sediment_, &metric_, &inflow_, &flux_, &velocity_, &scratch_,
                    &discharge_, &staging_, &results_})
    destroy(*b);
  vkDestroyFence(ctx_.device, fence_, nullptr);
  vkDestroyCommandPool(ctx_.device, cmdPool_, nullptr);
  vkDestroyDescriptorPool(ctx_.device, descPool_, nullptr);
  for (VkPipeline p : passes_) vkDestroyPipeline(ctx_.device, p, nullptr);
  vkDestroyPipelineLayout(ctx_.device, pipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, setLayout_, nullptr);
}

// Host memory for readback prefers HOST_CACHED: write-combined memory makes
// CPU reads crawl (see GpuBrickMesher::ensure).
void GpuTileEroder::ensure(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory) {
  if (b.size >= bytes) return;
  destroy(b);
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = bytes;
  bi.usage = usage;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateBuffer(ctx_.device, &bi, nullptr, &b.buffer), "buffer");
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(ctx_.device, b.buffer, &req);
  VkPhysicalDeviceMemoryProperties props;
  vkGetPhysicalDeviceMemoryProperties(ctx_.physical, &props);
  const auto pick = [&](VkMemoryPropertyFlags flags) {
    for (u32 i = 0; i < props.memoryTypeCount; ++i)
      if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return ~0u;
  };
  const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  u32 type = ~0u;
  switch (memory) {
    case Memory::Device: type = pick(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); break;
    case Memory::Upload: type = pick(host); break;
    case Memory::Readback:
      type = pick(host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
      if (type == ~0u) type = pick(host);
      break;
  }
  if (type == ~0u) throw std::runtime_error("GpuTileEroder: no suitable memory type");
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  check(vkAllocateMemory(ctx_.device, &ai, nullptr, &b.memory), "memory");
  check(vkBindBufferMemory(ctx_.device, b.buffer, b.memory, 0), "bind");
  if (memory != Memory::Device) check(vkMapMemory(ctx_.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "map");
  b.size = bytes;
}

void GpuTileEroder::destroy(Buffer& b) {
  if (b.mapped) vkUnmapMemory(ctx_.device, b.memory);
  if (b.buffer) vkDestroyBuffer(ctx_.device, b.buffer, nullptr);
  if (b.memory) vkFreeMemory(ctx_.device, b.memory, nullptr);
  b = Buffer{};
}

void GpuTileEroder::submit(VkCommandBuffer cmd) {
  check(vkResetFences(ctx_.device, 1, &fence_), "reset fence");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    check(vkQueueSubmit(ctx_.queue, 1, &si, fence_), "submit");
  }
  check(vkWaitForFences(ctx_.device, 1, &fence_, VK_TRUE, ~0ull), "wait");
}

void GpuTileEroder::simulate(TileBatch& batch, const TileParams& params, u32 steps) {
  if (batch.side < 2 || batch.terrain.size() != batch.cells() || batch.metric.size() != batch.cells() * 4
      || batch.water.size() != batch.cells() || batch.sediment.size() != batch.cells()
      || batch.inflow.size() != batch.cells())
    throw std::runtime_error("GpuTileEroder: invalid tile batch");
  const auto start = std::chrono::steady_clock::now();
  const VkDeviceSize n = batch.cells();
  const VkDeviceSize scalar = n * sizeof(float), vector = scalar * 4;
  constexpr VkBufferUsageFlags storage =
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  ensure(params_, sizeof(TileParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
  for (Buffer* b : {&terrain_, &water_, &sediment_, &inflow_, &scratch_}) ensure(*b, scalar, storage, Memory::Device);
  for (Buffer* b : {&metric_, &flux_, &velocity_}) ensure(*b, vector, storage, Memory::Device);
  ensure(discharge_, scalar * 2, storage, Memory::Device);
  ensure(staging_, scalar * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
  ensure(results_, scalar * 6, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Readback);

  TileParams uniform = params;
  uniform.side = batch.side;
  uniform.tiles = batch.tiles;
  std::memcpy(params_.mapped, &uniform, sizeof uniform);

  Buffer* bound[kBindings] = {&params_, &terrain_, &water_,    &sediment_, &metric_,
                              &inflow_, &flux_,    &velocity_, &scratch_,  &discharge_};
  VkDescriptorBufferInfo info[kBindings];
  VkWriteDescriptorSet writes[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    const VkDeviceSize range = i == 4 || i == 6 || i == 7 ? vector : i == 9 ? scalar * 2 : scalar;
    info[i] = {bound[i]->buffer, 0, i == 0 ? VkDeviceSize(sizeof(TileParams)) : range};
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = set_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kBindings, writes, 0, nullptr);

  // Staging: terrain, water, sediment, inflow, then the metric's four floats.
  auto* staged = static_cast<u8*>(staging_.mapped);
  std::memcpy(staged, batch.terrain.data(), scalar);
  std::memcpy(staged + scalar, batch.water.data(), scalar);
  std::memcpy(staged + 2 * scalar, batch.sediment.data(), scalar);
  std::memcpy(staged + 3 * scalar, batch.inflow.data(), scalar);
  std::memcpy(staged + 4 * scalar, batch.metric.data(), vector);

  const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                       VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
  check(vkResetCommandBuffer(upload_, 0), "reset");
  check(vkBeginCommandBuffer(upload_, &begin), "begin");
  const VkBuffer targets[5] = {terrain_.buffer, water_.buffer, sediment_.buffer, inflow_.buffer, metric_.buffer};
  for (u32 i = 0; i < 5; ++i) {
    const VkBufferCopy region{i * scalar, 0, i == 4 ? vector : scalar};
    vkCmdCopyBuffer(upload_, staging_.buffer, targets[i], 1, &region);
  }
  vkCmdFillBuffer(upload_, flux_.buffer, 0, vector, 0);
  vkCmdFillBuffer(upload_, velocity_.buffer, 0, vector, 0);
  vkCmdFillBuffer(upload_, scratch_.buffer, 0, scalar, 0);
  vkCmdFillBuffer(upload_, discharge_.buffer, 0, scalar * 2, 0);
  computeBarrier(upload_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  check(vkEndCommandBuffer(upload_), "end");
  submit(upload_);

  const u32 groups = (batch.side + kGroup - 1) / kGroup;
  const u32 from = averageStart(steps);
  u32 recorded = 0;
  for (u32 done = 0; done < steps;) {
    const u32 chunk = std::min(kStepsPerSubmit, steps - done);
    // Chunks start on multiples of kStepsPerSubmit, as averageStart does, so
    // the weight is constant within one. The fence has signalled, so the
    // uniform is free to change.
    uniform.average = done >= from ? 1.0f / float(steps - from) : 0.0f;
    std::memcpy(params_.mapped, &uniform, sizeof uniform);
    if (chunk != recorded) {
      // Recorded once per chunk length and resubmitted: the state lives on
      // the device, so every chunk is the same commands.
      check(vkResetCommandBuffer(steps_, 0), "reset");
      const VkCommandBufferBeginInfo reuse{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      check(vkBeginCommandBuffer(steps_, &reuse), "begin");
      vkCmdBindDescriptorSets(steps_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set_, 0, nullptr);
      for (u32 s = 0; s < chunk; ++s)
        for (VkPipeline pass : passes_) {
          vkCmdBindPipeline(steps_, VK_PIPELINE_BIND_POINT_COMPUTE, pass);
          vkCmdDispatch(steps_, groups, groups, batch.tiles);
          computeBarrier(steps_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }
      check(vkEndCommandBuffer(steps_), "end");
      recorded = chunk;
    }
    submit(steps_);
    done += chunk;
  }

  check(vkResetCommandBuffer(readback_, 0), "reset");
  check(vkBeginCommandBuffer(readback_, &begin), "begin");
  computeBarrier(readback_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  const VkBuffer sources[4] = {terrain_.buffer, water_.buffer, sediment_.buffer, scratch_.buffer};
  for (u32 i = 0; i < 4; ++i) {
    const VkBufferCopy region{0, i * scalar, scalar};
    vkCmdCopyBuffer(readback_, sources[i], results_.buffer, 1, &region);
  }
  const VkBufferCopy dischargeRegion{0, 4 * scalar, 2 * scalar};
  vkCmdCopyBuffer(readback_, discharge_.buffer, results_.buffer, 1, &dischargeRegion);
  computeBarrier(readback_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(readback_), "end");
  submit(readback_);

  const auto* out = static_cast<const float*>(results_.mapped);
  std::memcpy(batch.water.data(), out + n, scalar);
  std::memcpy(batch.sediment.data(), out + 2 * n, scalar);
  batch.discharge.resize(n * 2);
  std::memcpy(batch.discharge.data(), out + 4 * n, 2 * scalar);
  // The last thermal change belongs to the ground, as in simulate().
  for (size_t c = 0; c < n; ++c) batch.terrain[c] = out[c] + out[3 * n + c];
  lastGpuMs_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

} // namespace cms::erosion
