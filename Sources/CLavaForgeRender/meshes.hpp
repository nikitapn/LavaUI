// Meshes and their ray-tracing structures: vertex/index buffers and per-mesh
// BLAS by handle, plus the per-buffer TLAS rebuilt over the frame's opaque
// meshes, wax volumes and glass on RT GPUs.

#pragma once

// Included by renderer_internal.hpp, after gpu.hpp and the shared types.

namespace lf {

/// Per-buffer TLAS for hardware VK_KHR_ray_query shadows & RTAO.
struct Tlas {
  VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
  Allocation buffer;
  Allocation scratch;
  Allocation instances;
  uint32_t capacity = 0;
};

struct MeshStore {
  explicit MeshStore(Gpu &gpu) : gpu(gpu) {}
  MeshStore(const MeshStore &) = delete;
  MeshStore &operator=(const MeshStore &) = delete;
  /// Every mesh's BLAS and vertex/index buffers.
  ~MeshStore();

  Gpu &gpu;
  /// By the handle `add` returned.
  std::map<uint32_t, Mesh> meshes;
  uint32_t next = 1;

  /// Uploads a mesh (and builds its BLAS on RT GPUs): its handle, never 0,
  /// or 0 with a reason in `error`.
  uint32_t add(const LFVertex *vertices, uint32_t vertexCount,
               const uint32_t *indices, uint32_t indexCount,
               char *error, size_t cap);
  /// Frees a mesh once the GPU is done with it; unknown handles are ignored.
  void remove(uint32_t handle);
  const Mesh *find(uint32_t handle) const;

  /// Populates `tlas` from the frame's opaque meshes, wax volumes and glass,
  /// grows and rebinds `sceneSet` binding 3 if needed, builds the TLAS into
  /// `cmd`, and emits the barrier before fragment shaders trace against it.
  void buildTlas(VkCommandBuffer cmd, Tlas &tlas, VkDescriptorSet sceneSet,
                 const GpuInstance *rows, const GpuMaterial *mats,
                 const Frame &frame, bool volumesDrawn);
  void destroyTlas(Tlas &tlas);

private:
  bool buildBlas(Mesh &mesh);
  void destroyBlas(Mesh &mesh);
  bool ensureTlas(Tlas &tlas, VkDescriptorSet sceneSet, uint32_t instanceCount);
};

}  // namespace lf
