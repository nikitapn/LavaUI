#pragma once

// Vulkan compute backend for LayeredFlow (Phase H1: GPU 2.5D Multi-Layer SWE).
// Keeps all tile geometry, layers, and portal fluxes GPU-resident across ticks;
// reads back only a 32-byte summary per active tile (plus optional DropEvents).

#include "voxel/cms/compute_context.hpp"
#include "voxel/cms/gpu_buffer.hpp"
#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/layered_flow.hpp"
#include "voxel/cms/volume_surface.hpp"

#include <array>
#include <functional>
#include <memory>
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

  // Records more meshing into a publication ahead of the 2.5D water's:
  // (command buffer, publication, its size, vertex budget, index budget,
  // index region's word offset). GpuMpmSplash::recordSurface fits.
  using DrawRecorder = std::function<void(VkCommandBuffer, VkBuffer, VkDeviceSize, u32, u32, u32)>;

  // The 2.5D water's surface mesh and optical grid, built on the GPU from
  // the resident tiles into a new publication (shaders/layered_mesh.comp),
  // so a flood is drawn without downloading it. Call after advance, on the
  // same thread. `grid` gives the optical grid's layout (its rgba is
  // ignored); `splash`, if set, records the splash surface first. Tiles
  // further than `lodNear` metres from `eye` draw plain open water with
  // coarser quads, one level per doubling of distance (0: full detail).
  // Null when there is nothing to draw or a budget was outgrown, after which
  // the budgets grow: the caller meshes on the CPU for that step.
  std::unique_ptr<GpuFloodDraw> draw(const LayeredFlow& flow, const VolumeGrid& grid, const DrawRecorder& splash,
                                     u32 graphicsFamily, const vec3& eye = vec3(0.0f), float lodNear = 0.0f);
  // The splash solver's surface map, written on the device from the resident
  // tiles (layered_mesh.comp's P_SURF) into `target`, a buffer of the same
  // VkDevice (GpuMpmSplash::surfaceMapTarget): nx x nz texels of (floor,
  // surface, vx, vz) from column (gx0, gz0). False when the tiles are not
  // resident: the caller samples them on the CPU instead.
  //
  // On a planet `frame` places the window: cells of `cell` metres in the
  // optical map's projection (gnomonic around the unit `centre`, axes
  // `t1`, `t2`), from cell (gx0, gz0); floor and surface are elevations
  // over the datum and the velocity is along t1 and t2.
  struct PlanetFrame {
    vec3 centre, t1, t2;
    float cell = 1.0f;
  };
  bool fillSurfaceMap(const LayeredFlow& flow, VkBuffer target, i32 gx0, i32 gz0, u32 nx, u32 nz,
                      const PlanetFrame* frame = nullptr);
  // Copies a publication back to the host, for tests and diagnostics.
  void readDraw(const GpuFloodDraw& draw, std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices,
                std::vector<u8>& grid);

  float  lastGpuMs() const { return lastGpuMs_; }
  size_t lastReadbackBytes() const { return lastReadbackBytes_; }
  size_t deviceBytes() const { return deviceBytes_; }

private:
  using Buffer = GpuBuffer;
  using Memory = GpuMemory;

  static constexpr u32 kPasses = 7;
  static constexpr u32 kBindings = 13; // 0: UBO, 1..12: SSBOs (12: cross-face seams)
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
  static constexpr u32 kStrides = 4;      // local steps up to 1 << (kStrides - 1) substeps long
  static constexpr u32 kStrideShift = 28; // layered_flow.comp's, in the awake flags
  void planLocalSteps(const LayeredFlow& flow, std::vector<u32>& active, std::vector<u32>& awakeFlags, u32& substeps,
                      std::array<u32, kStrides>& runCount) const;
  void initMesh();
  void submitSignal(VkCommandBuffer cmd, VkSemaphore signal);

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
  Buffer device_[kBindings]; // indices 1..12 used
  Buffer staging_;
  Buffer readback_;

  // layered_mesh.comp: its own descriptor set over the solver's buffers.
  VkDescriptorSetLayout meshSetLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout meshPipeLayout_ = VK_NULL_HANDLE;
  VkPipeline meshPasses_[3] = {}; // mesh, optical grid, splash surface map
  VkDescriptorPool meshPool_ = VK_NULL_HANDLE;
  VkDescriptorSet meshSet_ = VK_NULL_HANDLE;
  Buffer meshParams_;
  Buffer meshList_;
  u32 vertexBudget_ = 1u << 20;
  u32 indexBudget_ = 3u << 19;
  VkDeviceSize maxRange_ = 0;

  u32 capacity_ = 0;
  u32 seamCapacity_ = 0;
  u32 uploaded_ = 0;
  u32 maxDrops_ = kMaxDrops;
  VkDeviceSize deviceBytes_ = 0;
  size_t lastReadbackBytes_ = 0;
  float lastGpuMs_ = 0.0f;
};

} // namespace cms
