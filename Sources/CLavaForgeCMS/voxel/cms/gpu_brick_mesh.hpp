#pragma once

// BrickMesher on the GPU: uniform levels and the adaptive cut.
//
// Two passes over the stored field, no octree and no face table:
//   brick_classify -- one thread per cell of each job, appends surface cells
//   brick_cells    -- one thread per surface cell: contour, link, fan
// A job is one node of the cut, meshed as 8^3 cells at its own stride: the
// same BrickCut the CPU mesher uses. In an adaptive cut the levels go up too,
// so a face shared with a finer neighbour is contoured at its stride.
//
// The field lives in device-local memory: a dense page table over the finest
// brick grid (which replaces findLeaf) and the Brick array byte for byte, both
// sent through one staging buffer. update() sends only the bricks an edit
// reached; the page table is small and goes up whole.
//
// The mesh stays on the GPU. vertexBuffer() is a non-indexed triangle list in
// Mesh3D::Vertex layout that a renderer binds directly; readMesh() copies it
// back into a ShadedMesh for the tests, which compare it against BrickMesher.
//
// Synchronisation: every submit is queued behind earlier vertex reads of the
// output and ends visible to vertex input, and the call returns once the GPU is
// done. Drawing the buffer in a later submit on the same queue needs nothing
// more. A buffer that has to grow waits for the queue to go idle first, so a
// frame still in flight never reads a freed buffer.
//
// Depends on a bare compute context rather than Vulkan, so it also runs
// headless in the tests.

#include <functional>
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
  void setUniformLevel(int level) { cut_.setUniformLevel(level); }
  int  uniformLevel() const { return cut_.uniformLevel(); }
  void setLod(bool on, float normalAngleDeg = kNormalAngleThresholdDeg) {
    cut_.setLod(on, normalAngleDeg);
  }
  bool lod() const { return cut_.lod(); }
  const BrickCut& cut() const { return cut_; }
  void setView(const std::optional<LodView>& view) { cut_.setView(view); }
  // The camera moved: re-choose the cut and remesh. No field upload.
  void refreshView(const BrickField& field);

  void rebuild(const BrickField& field);
  // Upload the bricks overlapping [lo, hi] (plus a cell) and remesh.
  void update(const BrickField& field, const vec3& lo, const vec3& hi);

  // Triangle list, 3 * stats().tris vertices of GpuMeshVertex. The handle
  // changes when the buffer grows, so read it again after every call.
  VkBuffer vertexBuffer() const { return verts_.buffer; }
  u32      vertexCount() const { return stats_.tris * 3; }
  // Copy the mesh back, in the layout BrickMesher::mesh() has.
  void     readMesh(ShadedMesh& out);

  // bricks = jobs in the cut, remeshed = jobs meshed (all of them, for now).
  const MeshStats& stats() const { return stats_; }
  float lastUploadMs() const { return lastUploadMs_; } // CPU side: page table + staging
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

  void ensure(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory);
  void destroy(Buffer& b);
  void writeDescriptors();
  // lo/hi null: every brick. An empty box (lo > hi): none, just the tables.
  void stageField(const BrickField& field, const vec3* lo, const vec3* hi);
  void selectJobs(const BrickField& field); // from cut_
  void run(const BrickField& field);
  void submit(const std::function<void(VkCommandBuffer)>& record);

  ComputeContext ctx_;
  bool           graphicsQueue_ = false; // vertex-stage barriers are legal
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout      pipeLayout_ = VK_NULL_HANDLE;
  VkPipeline            classifyPipe_ = VK_NULL_HANDLE;
  VkPipeline            cellsPipe_ = VK_NULL_HANDLE;
  VkDescriptorPool      descPool_ = VK_NULL_HANDLE;
  VkDescriptorSet       set_ = VK_NULL_HANDLE;
  VkCommandPool         cmdPool_ = VK_NULL_HANDLE;
  VkCommandBuffer       cmd_ = VK_NULL_HANDLE;
  VkFence               fence_ = VK_NULL_HANDLE;
  bool                  descriptorsDirty_ = true;

  // Device-local: pages_, bricks_, jobs_, cells_, verts_, levels_.
  Buffer params_, pages_, bricks_, jobs_, cells_, counters_, verts_, levels_;
  Buffer staging_, readback_;
  std::vector<Copy> copies_; // staged this call, recorded ahead of pass 1

  BrickCut cut_;
  std::vector<ivec4> jobList_; // base fine cell, stride

  MeshStats  stats_;
  float lastUploadMs_ = 0.0f;
  float lastGpuMs_ = 0.0f;
};

} // namespace cms
