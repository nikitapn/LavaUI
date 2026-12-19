#pragma once

// Vulkan compute backend for LayeredFlow (Phase H1: GPU 2.5D Multi-Layer SWE).
// Keeps all tile geometry, layers, and portal fluxes GPU-resident across ticks;
// reads back only a 32-byte summary per active tile (plus optional DropEvents).

#include "voxel/cms/compute_context.hpp"
#include "voxel/cms/gpu_buffer.hpp"
#include "voxel/cms/layered_flow.hpp"

#include <vector>

namespace cms {

class GpuLayeredFlow {
public:
  explicit GpuLayeredFlow(const ComputeContext& ctx, u32 maxDrops = kMaxDrops);
  ~GpuLayeredFlow();
  GpuLayeredFlow(const GpuLayeredFlow&) = delete;
  GpuLayeredFlow& operator=(const GpuLayeredFlow&) = delete;

  void advance(LayeredFlow& flow, u32 ticks);
  void download(const LayeredFlow& flow, const std::vector<u32>& tileIds);
  void releaseStorage();

  float  lastGpuMs() const { return lastGpuMs_; }
  size_t lastReadbackBytes() const { return lastReadbackBytes_; }
  size_t deviceBytes() const { return deviceBytes_; }

private:
  using Buffer = GpuBuffer;
  using Memory = GpuMemory;

  static constexpr u32 kPasses = 7;
  static constexpr u32 kBindings = 12; // 0: UBO, 1..11: SSBOs (11: cross-face seams)
  static constexpr u32 kMaxDrops = 16384;

  void make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory mem);
  void destroy(Buffer& b);
  void reserve(u32 tileCount);
  void ensureSeams(u32 seamCount);
  void ensureStaging(VkDeviceSize bytes);
  void ensureReadback(VkDeviceSize bytes);
  void bindAll();
  void submit(VkCommandBuffer cmd);
  void tick(LayeredFlow& flow);

  ComputeContext ctx_;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkPipeline passes_[kPasses] = {};
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkDescriptorSet set_ = VK_NULL_HANDLE;
  VkCommandPool cmdPool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;

  Buffer params_;
  Buffer device_[kBindings]; // indices 1..10 used
  Buffer staging_;
  Buffer readback_;

  u32 capacity_ = 0;
  u32 seamCapacity_ = 0;
  u32 uploaded_ = 0;
  u32 maxDrops_ = kMaxDrops;
  VkDeviceSize deviceBytes_ = 0;
  size_t lastReadbackBytes_ = 0;
  float lastGpuMs_ = 0.0f;
};

} // namespace cms
