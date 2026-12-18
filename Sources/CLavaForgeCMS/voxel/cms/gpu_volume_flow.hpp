#pragma once

// VolumeFlow's substeps on a Vulkan compute queue (W6), pass by pass as
// shaders/volume_flow.comp lays them out. The device retains cell water,
// velocity and pressure. Per-brick summaries drive CPU halo expansion,
// statistics and surface selection. Sparse trades feed the lakes.
//
// Water is fixed point on the device, a whole number of kQuantum m³, and
// the CPU keeps it so too (VolumeFlow::Settings::quantum), so every
// transfer is exact on both and the books still balance to the cubic
// micrometre. Velocities and pressures are float: results match the CPU
// reference to rounding, not bit for bit.
//
// Differences from the CPU reference, by design:
// - Transport speed and the final pressure residual feed the next tick's
//   CFL and multigrid budgets without waiting between substeps.
// - Sealed bodies are found by relaxing a distance to air or a reservoir a
//   few steps per substep, so a newly sealed chamber takes some substeps
//   to be held as one.

#include "voxel/cms/compute_context.hpp"
#include "voxel/cms/gpu_buffer.hpp"
#include "voxel/cms/volume_surface.hpp"
#include <memory>

namespace cms {

// An immutable publication. The graphics queue waits on ready before
// reading it, then retains the allocation through the last draw fence.
struct GpuFloodDraw {
  VkDevice device;
  VmaAllocator allocator; // the renderer's: it releases this draw
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  VkSemaphore ready = VK_NULL_HANDLE;
  VolumeGrid grid;
  u32 indexOffset = 0, gridOffset = 0;
  GpuFloodDraw(VkDevice d, VmaAllocator a) : device(d), allocator(a) {}
  GpuFloodDraw(const GpuFloodDraw&) = delete;
  ~GpuFloodDraw();
};

class GpuVolumeFlow {
public:
  static constexpr double kQuantum = 1.0 / (1 << 24); // m³

  explicit GpuVolumeFlow(const ComputeContext& ctx, bool allowSubgroups = true);
  ~GpuVolumeFlow();
  GpuVolumeFlow(const GpuVolumeFlow&) = delete;
  GpuVolumeFlow& operator=(const GpuVolumeFlow&) = delete;

  // VolumeFlow::advance with useGpu(this).
  void advance(VolumeFlow& flow, u32 ticks);
  void releaseStorage();
  // Immediately after advance, on the solver worker. Null selects CPU
  // publication when the current sparse domain or output budget is insufficient.
  std::unique_ptr<GpuFloodDraw> draw(const VolumeFlow& flow, vec3 focus, u32 graphicsFamily);
  float lastGpuMs() const { return lastGpuMs_; }
  size_t lastReadbackBytes() const { return lastReadbackBytes_; }
  // Bricks whose cells came back to the CPU, ever: summaries excluded.
  size_t downloadedBricks() const { return downloadedBricks_; }
  size_t deviceBytes() const { return deviceBytes_; }

private:
  using Buffer = GpuBuffer;
  using Memory = GpuMemory;
  void make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory,
            u32 otherFamily = VK_QUEUE_FAMILY_IGNORED);
  void destroy(Buffer& b);
  void ensureCmds(u32 count);
  void submit(u32 count, VkSemaphore signal = VK_NULL_HANDLE);
  friend class VolumeFlow;
  void ensureReadback(VkDeviceSize bytes);
  void download(const VolumeFlow& flow, const std::vector<u32>& ids);
  void reserve(u32 bricks);
  void bindAll(); // every binding's buffer into the descriptor set
  void tick(VolumeFlow& flow);

  ComputeContext ctx_;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  static constexpr u32 kPasses = 20, kBindings = 24; // plus one transient draw binding
  VkPipeline surface_[3] = {};
  u32 maxRange_ = 0;
  u32 vertexBudget_ = 32768, indexBudget_ = 196608;
  VkPipeline passes_[kPasses] = {};
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkDescriptorSet set_ = VK_NULL_HANDLE;
  VkCommandPool cmdPool_ = VK_NULL_HANDLE;
  std::vector<VkCommandBuffer> cmds_;
  VkFence fence_ = VK_NULL_HANDLE;
  u32 maxGroups_ = 65535;

  // Bindings 1..20 of shaders/volume_flow.comp, then the host's.
  Buffer params_;
  Buffer device_[kBindings];
  Buffer staging_, readback_;
  u32 capacity_ = 0;   // bricks the device buffers hold
  u32 uploaded_ = 0;   // bricks the device has seen
  float lastGpuMs_ = 0;
  size_t deviceBytes_ = 0, lastReadbackBytes_ = 0, downloadedBricks_ = 0;
  // Reservoir cells' targets and depths (volume_flow.comp's Reservoir): one
  // slot of 512 per brick that has any, held while it does, so a flood
  // with no lake under it pays nothing for them. By brick id: the slot, -1
  // for none, and whether its last upload had reservoir cells.
  Buffer pool_;
  u32 poolSlots_ = 0; // slots pool_ holds
  u32 slotsUsed_ = 0; // high-water mark of handed-out slots
  std::vector<i32> slotOf_, freeSlots_;
  std::vector<u8> reservoir_;
  void ensurePool(u32 slots);
  // Islands (Settings::islandTicks), by brick id: this tick's island, or
  // none for bricks with neither water nor reservoir cells; whether its
  // island is asleep; calm ticks in a row; its water at its last summary,
  // in quanta, which an asleep brick still holds.
  std::vector<u32> islandOf_;
  std::vector<u8> asleep_;
  std::vector<u16> calm_;
  std::vector<u64> mass_;
  u32 islandCount_ = 0;
  struct IslandMotion {
    double peak = 0, energy = 0, mass = 0, drift = 0;
  };
};

} // namespace cms
