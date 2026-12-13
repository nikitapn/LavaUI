// Wax volumes: the buffers of each one and the compute passes that make its
// surface every frame — the GPU fluid simulation (shaders/fluid_*) or the
// lamp model's bones (volume_blobs.comp), then surface nets (volume_field,
// volume_cells, volume_quads) — and, on RT GPUs, the BLAS over that surface.
// The renderer draws the result from the indirect command the quad pass
// writes; nothing here records a draw.

#pragma once

// Included by renderer_internal.hpp, after gpu.hpp.

namespace lf {

struct WaxVolumes {
  explicit WaxVolumes(Gpu &gpu) : gpu(gpu) {}
  WaxVolumes(const WaxVolumes &) = delete;
  WaxVolumes &operator=(const WaxVolumes &) = delete;
  /// Every volume's buffers, the pipelines and the layouts.
  ~WaxVolumes();

  Gpu &gpu;
  /// One set per volume, all its buffers as storage buffers; a push
  /// constant (VolumePush) per dispatch.
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline volumeField = VK_NULL_HANDLE;
  VkPipeline volumeCells = VK_NULL_HANDLE;
  VkPipeline volumeQuads = VK_NULL_HANDLE;
  VkPipeline fluidInit = VK_NULL_HANDLE;
  VkPipeline fluidClear = VK_NULL_HANDLE;
  VkPipeline fluidP2G = VK_NULL_HANDLE;
  VkPipeline fluidNormalize = VK_NULL_HANDLE;
  VkPipeline fluidSmooth = VK_NULL_HANDLE;
  VkPipeline fluidForces = VK_NULL_HANDLE;
  VkPipeline fluidPressure = VK_NULL_HANDLE;
  VkPipeline fluidProject = VK_NULL_HANDLE;
  VkPipeline fluidG2P = VK_NULL_HANDLE;
  VkPipeline fluidBin = VK_NULL_HANDLE;
  VkPipeline fluidPbfLambda = VK_NULL_HANDLE;
  VkPipeline fluidPbfDelta = VK_NULL_HANDLE;
  VkPipeline fluidPbfApply = VK_NULL_HANDLE;
  VkPipeline fluidStNormal = VK_NULL_HANDLE;
  VkPipeline fluidStForce = VK_NULL_HANDLE;
  VkPipeline volumeBlobs = VK_NULL_HANDLE;
  /// By the handle `add` returned.
  std::map<uint32_t, Volume> volumes;
  uint32_t next = 1;

  /// A compute pass: its file (for hot reload), its embedded SPIR-V and
  /// the pipeline it fills.
  struct ComputeShaderDesc {
    const char *file;
    const uint32_t *code;
    size_t bytes;
    VkPipeline WaxVolumes::*pipeline;
  };
  /// In shaders.cpp, beside the SPIR-V.
  static const std::vector<ComputeShaderDesc> &computeShaders();

  /// The layouts, the pool and every compute pipeline.
  bool create(char *error, size_t cap);
  /// Room for a volume of this many cells along each axis (2…256): its
  /// handle, never 0, or 0 with a reason in `error`.
  uint32_t add(uint32_t x, uint32_t y, uint32_t z, char *error, size_t cap);
  uint32_t clone(const WaxVolumes &source, uint32_t handle, char *error, size_t cap);
  /// Frees a volume once the GPU is done with it; unknown handles are ignored.
  void remove(uint32_t handle);

  /// Steps the GPU FLIP/PIC fluid simulation for `v` — or, given bones,
  /// samples their field instead — and extracts its surface-nets mesh,
  /// before the render pass. `row` is its row of the instance table.
  void record(VkCommandBuffer cmd, Volume &v, const LFVolume &in, uint32_t row);
  /// Sizes this frame's wax BLAS from the last index count read back, grows
  /// its buffers if that needs more, and zeroes the indices it will read.
  void planBlas(VkCommandBuffer cmd, Volume &v);
  /// Rebuilds the wax BLAS over this frame's surface, and copies the index
  /// count the quad pass wrote back for the next frame's sizing.
  void buildBlas(VkCommandBuffer cmd, Volume &v);

  /// Recompiles the compute shaders among `changed` (all of them when
  /// volume_common.glsl changed) from `shaderDir`: the number reloaded.
  int reload(const std::set<std::string> &changed, const std::string &shaderDir);

private:
  bool createComputePipeline(const uint32_t *code, size_t bytes, VkPipeline &out);
  bool makeVolume(Volume &v, char *error, size_t cap);
  void releaseVolume(Volume &v);
  VkAccelerationStructureGeometryKHR geometry(const Volume &v) const;
  static VkAccelerationStructureBuildGeometryInfoKHR buildInfo(
    const VkAccelerationStructureGeometryKHR &geom);
};

}  // namespace lf
