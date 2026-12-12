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
               char *error, size_t cap);
  /// Forgets a mesh now and frees it once every frame submitted so far has
  /// finished; unknown handles are ignored. Never waits.
  void remove(uint32_t handle);
  const Mesh *find(uint32_t handle) const;

  /// Between these, `add` records its copies and BLAS build into one command
  /// buffer, and endBatch submits that once and waits once. A voxel LOD
  /// refresh replaces dozens of chunk meshes at a time; one submit-and-wait
  /// each (three per mesh) froze the frame. Meshes added in a batch must not
  /// be drawn before endBatch. On failure endBatch drops them and says false.
  void beginBatch();
  bool endBatch();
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
  /// Removed meshes' resources, with the fence that says the GPU is past them.
  struct Retired {
    std::vector<Allocation> buffers;
    std::vector<VkAccelerationStructureKHR> structures;
    VkFence fence = VK_NULL_HANDLE;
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
    std::vector<Allocation> transient; // staging and scratch, freed at the end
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
