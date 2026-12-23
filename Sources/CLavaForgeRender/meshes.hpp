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
  /// or 0 with a reason in `error`. Outside a batch it waits for the GPU;
  /// inside one the work waits for endBatch.
  uint32_t add(const LFVertex *vertices, uint32_t vertexCount,
               const uint32_t *indices, uint32_t indexCount,
               char *error, size_t cap, bool buildBlas = true);
  /// Makes simpler versions of a mesh just added from the same vertices, to
  /// draw it with far away. It keeps none when it cannot get simpler.
  void addLevels(uint32_t handle, const LFVertex *vertices, uint32_t vertexCount,
                 const uint32_t *indices, uint32_t indexCount);
  /// Forgets a mesh now and frees it once every frame submitted so far has
  /// finished; unknown handles are ignored. Never waits.
  void remove(uint32_t handle);
  const Mesh *find(uint32_t handle) const;

  /// Record all copies and BLAS builds in one submission. Handles can be
  /// drawn on this queue after a successful endBatch. A failed submit
  /// drops every mesh in this batch.
  void beginBatch();
  /// Leave staging space bounded when the renderer falls behind.
  bool tryBeginUpload();
  bool endBatch(bool wait = true);
  /// Frees removed meshes whose frames have retired. Call before each frame.
  void collectRetired();

  /// Populates `tlas` from the frame's opaque meshes, wax volumes and glass,
  /// grows and rebinds `sceneSet` binding 3 if needed, builds the TLAS into
  /// `cmd`, and emits the barrier before fragment shaders trace against it.
  void buildTlas(VkCommandBuffer cmd, Tlas &tlas, VkDescriptorSet sceneSet,
                 const GpuInstance *rows, const GpuMaterial *mats,
                 const Frame &frame, bool volumesDrawn);
  void destroyTlas(Tlas &tlas);

private:
  /// Removed meshes or upload resources, held until their fence signals.
  struct Retired {
    std::vector<Allocation> buffers;
    std::vector<std::shared_ptr<void>> floodOwners;
    std::vector<VkAccelerationStructureKHR> structures;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
  };
  /// A BLAS build recorded at endBatch, after every copy it reads.
  struct PendingBuild {
    uint32_t handle = 0;
    VkAccelerationStructureGeometryKHR geometry{};
    VkAccelerationStructureBuildGeometryInfoKHR info{};
    VkAccelerationStructureBuildRangeInfoKHR range{};
  };
  struct Batch {
    bool active = false;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    std::vector<Allocation> transient; // staging and scratch until the fence
    std::vector<PendingBuild> builds;
    std::vector<uint32_t> added;
  };

  /// Creates the mesh's BLAS and queues its build in the batch.
  bool prepareBlas(uint32_t handle, Mesh &mesh);
  void destroyBlas(Mesh &mesh);
  void retire(Mesh &mesh);
  void freeRetired(Retired &r);

  Batch batch;
  Retired unfenced;            // removed since the last collectRetired
  std::vector<Retired> retired; // fenced, oldest first
  bool ensureTlas(Tlas &tlas, VkDescriptorSet sceneSet, uint32_t instanceCount);
};

}  // namespace lf
