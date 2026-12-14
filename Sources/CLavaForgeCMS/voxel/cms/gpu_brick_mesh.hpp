#pragma once

// BrickMesher on the GPU: uniform levels and the adaptive cut.
//
// Two passes over the stored field:
//   brick_classify -- one thread per cell of each job, appends surface cells
//   brick_cells    -- one thread per surface cell: contour, link, fan
// A job is one node of the cut, meshed as 8^3 cells at its own stride: the
// same BrickCut the CPU mesher uses. In an adaptive cut the levels go up too,
// so a face shared with a finer neighbour is contoured at its stride.
//
// Each job has 27 neighbour entries at its own scale. Coarse jobs can
// descend from those entries to the original fine bricks. The device-local
// brick pool mirrors the field's slots and receives incremental edits.
//
// Like BrickMesher, it keeps one mesh per block of the cut and remeshes only
// the blocks an edit reached or whose (neighbour's) level changed: those go
// up as the job list, the cells pass tags every triangle with its job, and
// only the new triangles come back. A camera move then costs the blocks that
// changed, not the whole terrain. mesh() is the assembled result, in the
// layout BrickMesher::mesh() has; forEachCachedBrick / changedNodes mirror
// BrickMesher so a caller can split the mesh per block either way.
//
// All buffers are private to this mesher. Each submit finishes at its own
// fence before buffers can be replaced. The renderer uses the CPU readback.
//
// Depends on a bare compute context rather than Vulkan, so it also runs
// headless in the tests.

#include <array>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "voxel/cms/brick_cut.hpp"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/loops.hpp"
#include "voxel/cms/field.hpp"

namespace cms {

struct ComputeContext {
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice         device = VK_NULL_HANDLE;
  VkQueue          queue = VK_NULL_HANDLE;
  u32              queueFamily = 0;
  std::string      shaderDir = "shaders";
  std::mutex* queueMutex = nullptr;
};

// One output vertex: the same 32 bytes as Mesh3D::Vertex.
struct GpuMeshVertex {
  float position[3];
  float normal[3];
  float texCoord[2];
};
static_assert(sizeof(GpuMeshVertex) == 32);

class GpuBrickMesher {
public:
  explicit GpuBrickMesher(const ComputeContext& ctx);
  ~GpuBrickMesher();
  GpuBrickMesher(const GpuBrickMesher&) = delete;
  GpuBrickMesher& operator=(const GpuBrickMesher&) = delete;

  // Same meaning as BrickMesher::setUniformLevel / setLod.
  void setUniformLevel(int level) {
    if (level == cut_.uniformLevel()) return;
    cut_.setUniformLevel(level);
    cache_.clear();
  }
  int  uniformLevel() const { return cut_.uniformLevel(); }
  void setLod(bool on, float normalAngleDeg = kNormalAngleThresholdDeg) {
    if (on == cut_.lod() && normalAngleDeg == cut_.lodAngleDeg()) return;
    cut_.setLod(on, normalAngleDeg);
    cache_.clear();
  }
  bool lod() const { return cut_.lod(); }
  void setDualContour(bool on) {
    if (on == dualContour_) return;
    dualContour_ = on;
    cache_.clear();
    mesh_.reset();
  }
  bool dualContour() const { return dualContour_; }
  const BrickCut& cut() const { return cut_; }
  void setView(const std::optional<LodView>& view) { cut_.setView(view); }
  // The camera moved: re-choose the cut and remesh. No field upload.
  void refreshView(const BrickField& field);

  void rebuild(const BrickField& field);
  // Upload the bricks overlapping [lo, hi] (plus a cell) and remesh.
  void update(const BrickField& field, const vec3& lo, const vec3& hi);

  const ShadedMesh& mesh() const {
    if (!mesh_) mesh_ = assembleFlatMesh(*this);
    return *mesh_;
  }
  // Copy of mesh(), for the tests.
  void readMesh(ShadedMesh& out) const { out = mesh(); }
  // Same meaning as BrickMesher's.
  const std::vector<u32>& changedNodes() const { return changed_; }
  template <class Fn>
  void forEachCachedBrick(Fn&& fn) const {
    for (const auto& [node, c] : cache_) fn(node, c.shaded, c.version);
  }
  size_t cachedBricks() const { return cache_.size(); }

  // bricks = blocks with triangles, remeshed = blocks meshed by the last call.
  const MeshStats& stats() const { return stats_; }
  float lastUploadMs() const { return lastUploadMs_; } // CPU side: neighbours + staging
  float lastGpuMs() const { return lastGpuMs_; }       // copies + both passes, to the fence

private:
  enum class Memory { Device, Upload, Readback };
  struct Buffer {
    VkBuffer       buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void*          mapped = nullptr;
    VkDeviceSize   size = 0;
  };
  struct Copy {
    VkBuffer     dst;
    VkBufferCopy region;
  };

  // One block's mesh and its share of the stats, as BrickMesher keeps them.
  struct Cached {
    u64 version = 0;
    ShadedMesh shaded;
    u32 cells = 0, faces = 0, segs = 0, loops = 0, openLoops = 0;
  };

  void ensure(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory);
  void destroy(Buffer& b);
  void writeDescriptors();
  // lo/hi null: every brick. An empty box (lo > hi): none, just the tables.
  void stageField(const BrickField& field, const vec3* lo, const vec3* hi);
  // From cut_: every block of the cut, and as jobs the ones that are stale
  // (see BrickCut::staleAround) or overlap [lo, hi].
  void selectJobs(const BrickField& field,
                  const vec3* lo, const vec3* hi);
  // Mesh the jobs into meshed_, one Cached per job.
  void run(const BrickField& field);
  // The jobs' meshes and the reused blocks become the cache.
  void commit();
  void remesh(const BrickField& field,
              const vec3* lo, const vec3* hi, const vec3* stageLo, const vec3* stageHi);
  void submit(const std::function<void(VkCommandBuffer)>& record);

  ComputeContext ctx_;
  bool           graphicsQueue_ = false; // vertex-stage barriers are legal
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout      pipeLayout_ = VK_NULL_HANDLE;
  VkPipeline            classifyPipe_ = VK_NULL_HANDLE;
  VkPipeline            cellsPipe_ = VK_NULL_HANDLE;
  VkPipeline            dcClassifyPipe_ = VK_NULL_HANDLE;
  VkPipeline            dcEdgesPipe_ = VK_NULL_HANDLE;
  bool                  dualContour_ = false;
  VkDescriptorPool      descPool_ = VK_NULL_HANDLE;
  VkDescriptorSet       set_ = VK_NULL_HANDLE;
  VkCommandPool         cmdPool_ = VK_NULL_HANDLE;
  VkCommandBuffer       cmd_ = VK_NULL_HANDLE;
  VkFence               fence_ = VK_NULL_HANDLE;
  bool                  descriptorsDirty_ = true;

  // Device-local: neighbours_, bricks_, jobs_, cells_, verts_, children_, tags_,
  // jobStats_. tags_: the job of each output triangle. jobStats_: per job
  // cells, faces, segs, loops, openLoops (8 words a job).
  Buffer params_, neighbours_, bricks_, jobs_, cells_, counters_, verts_, children_, tags_, jobStats_;
  Buffer staging_, readback_;
  std::vector<Copy> copies_; // staged this call, recorded ahead of pass 1

  BrickCut cut_;
  HashMap<u64, u32> uploaded_; // generated content version -> device slot
  std::vector<std::array<i64, 4>> jobList_; // base fine cell, stride
  std::vector<u32>   jobNodes_; // the node of each job
  std::vector<u32>   selected_; // every block of the cut, in cut order
  std::vector<u8>    reuse_;    // per selected_: keep its cached mesh
  std::vector<Cached> meshed_;  // per job, from run()

  HashMap<u32, Cached> cache_;
  std::vector<u32> changed_;
  // Disjoint from BrickMesher's versions: a caller keyed by version never
  // mistakes one mesher's block for the other's.
  u64 nextVersion_ = u64(1) << 62;
  mutable std::optional<ShadedMesh> mesh_;

  MeshStats  stats_;
  float lastUploadMs_ = 0.0f;
  float lastGpuMs_ = 0.0f;
};

} // namespace cms
