#pragma once

// VolumeFlow's substeps on a Vulkan compute queue (W6), pass by pass as
// shaders/volume_flow.comp lays them out. The CPU keeps everything between
// ticks: bricks, halos, reservoir classification, edits, pours, runoff and
// the trade with the lakes. Each tick uploads the bricks it changed, runs
// the tick's substeps on the device and reads the state back.
//
// Water is fixed point on the device, a whole number of kQuantum m³, and
// the CPU keeps it so too (VolumeFlow::Settings::quantum), so every
// transfer is exact on both and the books still balance to the cubic
// micrometre. Velocities and pressures are float: results match the CPU
// reference to rounding, not bit for bit.
//
// Differences from the CPU reference, by design:
// - A tick's substeps are counted before it starts, from the fastest face
//   at its start, and faces are held under a cell per substep.
// - Pressure iterations are recorded per substep up to a cap that follows
//   what the last tick needed (at most kIterations); once converged the
//   rest dispatch nothing, through indirect dispatch sizes.
// - Sealed bodies are found by relaxing a distance to air or a reservoir a
//   few steps per substep, so a newly sealed chamber takes some substeps
//   to be held as one.

#include "voxel/cms/compute_context.hpp"
#include "voxel/cms/volume_flow.hpp"

namespace cms {

class GpuVolumeFlow {
public:
  static constexpr double kQuantum = 1.0 / (1 << 24); // m³
  static constexpr u32 kIterations = 400; // as Settings::iterations

  explicit GpuVolumeFlow(const ComputeContext& ctx);
  ~GpuVolumeFlow();
  GpuVolumeFlow(const GpuVolumeFlow&) = delete;
  GpuVolumeFlow& operator=(const GpuVolumeFlow&) = delete;

  // VolumeFlow::advance with useGpu(this).
  void advance(VolumeFlow& flow, u32 ticks);
  float lastGpuMs() const { return lastGpuMs_; }
  size_t deviceBytes() const { return deviceBytes_; }

private:
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
  };
  enum class Memory { Device, Upload, Readback };
  void make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory);
  void destroy(Buffer& b);
  void ensureCmds(u32 count);
  void submit(u32 count);
  void reserve(u32 bricks);
  void tick(VolumeFlow& flow);

  ComputeContext ctx_;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  static constexpr u32 kPasses = 20, kBindings = 21;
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
  double fastest_ = 0; // m/s at the end of the last tick
  double prevDt_ = 0;  // dt of the previous tick, to rescale warm-started π
  float lastGpuMs_ = 0;
  size_t deviceBytes_ = 0;
};

} // namespace cms
