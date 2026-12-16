#pragma once

// simulate() from erosion_tile.hpp on a Vulkan compute queue: the same six
// passes per step, one dispatch each, over every tile of a batch at once.
// State stays on the device for the whole run. Submissions are split into
// chunks of steps, so a long bake never holds the queue for seconds and a
// shared queue stays responsive. Results match the CPU reference to float
// rounding, not bit for bit: the device may fuse and round differently.

#include "voxel/cms/compute_context.hpp"
#include "voxel/cms/erosion_tile.hpp"

namespace cms::erosion {

class GpuTileEroder {
public:
  explicit GpuTileEroder(const ComputeContext& ctx);
  ~GpuTileEroder();
  GpuTileEroder(const GpuTileEroder&) = delete;
  GpuTileEroder& operator=(const GpuTileEroder&) = delete;

  // Overwrites terrain, water and sediment with the state after `steps`.
  void simulate(TileBatch& batch, const TileParams& params, u32 steps);
  float lastGpuMs() const { return lastGpuMs_; }

private:
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
  };
  enum class Memory { Device, Upload, Readback };
  void ensure(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory);
  void destroy(Buffer& b);
  void submit(VkCommandBuffer cmd);

  ComputeContext ctx_;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkPipeline passes_[6] = {};
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkDescriptorSet set_ = VK_NULL_HANDLE;
  VkCommandPool cmdPool_ = VK_NULL_HANDLE;
  VkCommandBuffer upload_ = VK_NULL_HANDLE, steps_ = VK_NULL_HANDLE, readback_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;

  // Bindings 0..9 in shaders/erosion_tile.comp order.
  Buffer params_, terrain_, water_, sediment_, metric_, inflow_, flux_, velocity_, scratch_, discharge_;
  Buffer staging_, results_;
  float lastGpuMs_ = 0.0f;
};

} // namespace cms::erosion
