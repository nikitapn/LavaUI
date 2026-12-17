#include "voxel/cms/gpu_brick_mesh.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <stdexcept>

#include "spv/brick_cells.h"
#include "spv/brick_classify.h"
#include "spv/brick_dc_classify.h"
#include "spv/brick_dc_edges.h"
#include "tracy/Tracy.hpp"

namespace cms {
namespace {

using Clock = std::chrono::high_resolution_clock;

float msSince(Clock::time_point t) {
  return std::chrono::duration<float, std::milli>(Clock::now() - t).count();
}

void check(VkResult r, const char* what) {
  if (r != VK_SUCCESS) throw std::runtime_error(std::string("GpuBrickMesher: ") + what);
}

// Keep the dense shader ABI local to uploads. No dense CPU copy survives
// staging, and a cached CPU brick need not have a GPU allocation at all.
struct DeviceBrick {
  float scale;
  u32 flags;
  u64 occupied;
  std::array<i8, kBrickVol> corner;
  std::array<HermiteEdge, 3 * kBrickVol> edge;
};
static_assert(offsetof(DeviceBrick, scale) == 0);
static_assert(offsetof(DeviceBrick, flags) == 4);
static_assert(offsetof(DeviceBrick, occupied) == 8);
static_assert(offsetof(DeviceBrick, corner) == 16);
static_assert(offsetof(DeviceBrick, edge) == 16 + kBrickVol);
static_assert(sizeof(DeviceBrick) == 16 + kBrickVol + 3 * kBrickVol * sizeof(HermiteEdge));
static_assert(sizeof(DeviceBrick) % 8 == 0, "std430 array stride of a struct with a uvec2");

// brick_cells.comp writes eight floats per vertex in this order.
static_assert(offsetof(GpuMeshVertex, position) == 0);
static_assert(offsetof(GpuMeshVertex, normal) == 12);
static_assert(offsetof(GpuMeshVertex, texCoord) == 24);

// Matches Entry in brick_store.glsl. Internal entries aggregate occupancy
// so classify can stop at an aligned coarse cell rather than scan its volume.
struct Entry {
  u32 slot = ~0u;
  float value = 0;
  u32 child = ~0u;
  u32 level = 0;
};
static_assert(sizeof(Entry) == 16);

struct GpuParams {
  vec4  domain; // lo, hi, cosFeatureLo, cosCrease
  ivec4 grid;   // cellDepth, generated, fixed-point feature slope, unused
  uvec4 counts; // jobCount, cellCapacity, triCapacity, mixed cut
};
static_assert(sizeof(GpuParams) == 48);

struct GpuCounters {
  u32 cells, tris, faces, segs, loops, openLoops, pad0, pad1;
};
static_assert(sizeof(GpuCounters) == 32);

constexpr u32 kGroup = 64;        // local_size_x of both passes
constexpr u32 kTrisPerCell = 8;   // first guess; the cells pass reruns if short
constexpr u32 kBindings = 10;
constexpr u32 kJobStatWords = 8; // cells, faces, segs, loops, openLoops, pad x3

constexpr VkBufferUsageFlags kSsbo = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
constexpr VkBufferUsageFlags kUploaded = kSsbo | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
constexpr VkBufferUsageFlags kVertexOut =
  kSsbo | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

} // namespace

GpuBrickMesher::GpuBrickMesher(const ComputeContext& ctx) : ctx_(ctx) {
  VkPhysicalDeviceFeatures features{};
  vkGetPhysicalDeviceFeatures(ctx.physical, &features);
  if (!features.shaderInt64) throw std::runtime_error("GPU brick meshing requires shaderInt64");
  u32 nFamilies = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical, &nFamilies, nullptr);
  std::vector<VkQueueFamilyProperties> families(nFamilies);
  vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical, &nFamilies, families.data());
  graphicsQueue_ = ctx_.queueFamily < nFamilies
                && (families[ctx_.queueFamily].queueFlags & VK_QUEUE_GRAPHICS_BIT);

  VkDescriptorSetLayoutBinding b[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                 : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = kBindings;
  li.pBindings = b;
  check(vkCreateDescriptorSetLayout(ctx_.device, &li, nullptr, &setLayout_), "set layout");

  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &setLayout_;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &pipeLayout_), "pipeline layout");

  const auto pipeline = [&](const char* name, const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes;
    mi.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &mod), name);
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.layout = pipeLayout_;
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &p);
    vkDestroyShaderModule(ctx_.device, mod, nullptr);
    check(r, name);
    return p;
  };
  classifyPipe_ = pipeline("brick_classify", cms_brick_classify_spv, sizeof cms_brick_classify_spv);
  cellsPipe_ = pipeline("brick_cells", cms_brick_cells_spv, sizeof cms_brick_cells_spv);
  dcClassifyPipe_ = pipeline("brick_dc_classify", cms_brick_dc_classify_spv, sizeof cms_brick_dc_classify_spv);
  dcEdgesPipe_ = pipeline("brick_dc_edges", cms_brick_dc_edges_spv, sizeof cms_brick_dc_edges_spv);

  VkDescriptorPoolSize sizes[2] = {
    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBindings - 1},
  };
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 1;
  dp.poolSizeCount = 2;
  dp.pPoolSizes = sizes;
  check(vkCreateDescriptorPool(ctx_.device, &dp, nullptr, &descPool_), "descriptor pool");
  VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  da.descriptorPool = descPool_;
  da.descriptorSetCount = 1;
  da.pSetLayouts = &setLayout_;
  check(vkAllocateDescriptorSets(ctx_.device, &da, &set_), "descriptor set");

  VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cp.queueFamilyIndex = ctx_.queueFamily;
  check(vkCreateCommandPool(ctx_.device, &cp, nullptr, &cmdPool_), "command pool");
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = cmdPool_;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = 1;
  check(vkAllocateCommandBuffers(ctx_.device, &ca, &cmd_), "command buffer");
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  check(vkCreateFence(ctx_.device, &fi, nullptr, &fence_), "fence");

  // Every binding needs a live buffer before the set can be written.
  ensure(params_, sizeof(GpuParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
  ensure(neighbours_, 256, kUploaded, Memory::Device);
  ensure(bricks_, sizeof(DeviceBrick), kUploaded, Memory::Device);
  ensure(jobs_, 256, kUploaded, Memory::Device);
  ensure(cells_, 256, kSsbo, Memory::Device);
  ensure(counters_, sizeof(GpuCounters), kSsbo, Memory::Readback);
  ensure(verts_, 256, kVertexOut, Memory::Device);
  ensure(children_, 256, kUploaded, Memory::Device);
  ensure(tags_, 256, kSsbo | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Device);
  ensure(jobStats_, 256, kSsbo | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
         Memory::Device);
}

GpuBrickMesher::~GpuBrickMesher() {
  if (!ctx_.device) return;
  for (Buffer* b : {&params_, &neighbours_, &bricks_, &jobs_, &cells_, &counters_, &verts_,
                    &children_, &tags_, &jobStats_, &staging_, &readback_})
    destroy(*b);
  vkDestroyFence(ctx_.device, fence_, nullptr);
  vkDestroyCommandPool(ctx_.device, cmdPool_, nullptr);
  vkDestroyDescriptorPool(ctx_.device, descPool_, nullptr);
  vkDestroyPipeline(ctx_.device, classifyPipe_, nullptr);
  vkDestroyPipeline(ctx_.device, cellsPipe_, nullptr);
  vkDestroyPipeline(ctx_.device, dcClassifyPipe_, nullptr);
  vkDestroyPipeline(ctx_.device, dcEdgesPipe_, nullptr);
  vkDestroyPipelineLayout(ctx_.device, pipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, setLayout_, nullptr);
}

// Device: device-local, reached only by copies and shaders. Upload: host
// visible and coherent, written by the CPU. Readback: the same but preferring
// HOST_CACHED -- plain host-visible memory is usually write-combined, and CPU
// reads from it crawl (the vertex readback used to be 626 ms of a 676 ms
// rebuild at 339k triangles).
//
// Grows by half again so a slowly growing pool does not reallocate on every
// stroke. The previous compute fence has already signalled. The renderer
// uploads its own copies and never references these private buffers.
void GpuBrickMesher::ensure(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage,
                            Memory memory) {
  if (b.size >= bytes) return;
  destroy(b);
  const VkDeviceSize size = b.size == 0 && bytes <= 256 ? bytes : bytes + bytes / 2;

  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = size;
  bi.usage = usage;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  check(vkCreateBuffer(ctx_.device, &bi, nullptr, &b.buffer), "buffer");
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(ctx_.device, b.buffer, &req);
  VkPhysicalDeviceMemoryProperties props;
  vkGetPhysicalDeviceMemoryProperties(ctx_.physical, &props);
  const auto pick = [&](VkMemoryPropertyFlags flags) {
    for (u32 i = 0; i < props.memoryTypeCount; ++i)
      if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
        return i;
    return ~0u;
  };
  const VkMemoryPropertyFlags host =
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  u32 type = ~0u;
  switch (memory) {
    case Memory::Device:   type = pick(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); break;
    case Memory::Upload:   type = pick(host); break;
    case Memory::Readback:
      type = pick(host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
      if (type == ~0u) type = pick(host);
      break;
  }
  if (type == ~0u) throw std::runtime_error("GpuBrickMesher: no suitable memory type");
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  check(vkAllocateMemory(ctx_.device, &ai, nullptr, &b.memory), "memory");
  check(vkBindBufferMemory(ctx_.device, b.buffer, b.memory, 0), "bind");
  if (memory != Memory::Device)
    check(vkMapMemory(ctx_.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped), "map");
  b.size = size;
  descriptorsDirty_ = true;
}

void GpuBrickMesher::destroy(Buffer& b) {
  if (b.mapped) vkUnmapMemory(ctx_.device, b.memory);
  if (b.buffer) vkDestroyBuffer(ctx_.device, b.buffer, nullptr);
  if (b.memory) vkFreeMemory(ctx_.device, b.memory, nullptr);
  b = Buffer{};
}

void GpuBrickMesher::writeDescriptors() {
  if (!descriptorsDirty_) return;
  const Buffer* bufs[kBindings] = {&params_, &neighbours_, &bricks_, &jobs_, &cells_, &counters_,
                                   &verts_, &children_, &tags_, &jobStats_};
  VkDescriptorBufferInfo info[kBindings];
  VkWriteDescriptorSet w[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    info[i] = {bufs[i]->buffer, 0, VK_WHOLE_SIZE};
    w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[i].dstSet = set_;
    w[i].dstBinding = i;
    w[i].descriptorCount = 1;
    w[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                 : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kBindings, w, 0, nullptr);
  descriptorsDirty_ = false;
}

// Everything the passes read, into one staging buffer, and the copies that
// move it into the device-local buffers. The copies are recorded ahead of
// pass 1 in the same submit.
//
// Baked uploads use field slots directly. For generated fields the device
// pool covers the cut and its ring, independent of the host LRU budget.
void GpuBrickMesher::stageField(const BrickField& field, const vec3* lo, const vec3* hi) {
  ZoneScopedN("GPU brick mesh stage");
  std::vector<Entry> neighbours;
  neighbours.reserve(jobNodes_.size() * 27);
  std::vector<Entry> children;
  HashMap<u32, Entry> shared;

  // Generated jobs use their own scale and at most one finer level
  // for stitching. Baked jobs still need all the way down to fine slots.
  const auto entry = [&](u32 i) {
    const FieldNode& n = field.nodes()[i];
    Entry e;
    e.slot = n.brick;
    if (!n.hasBrick() && n.uniform) {
      const i64 stride = field.brickStride(n.depth);
      e.value = field.cornerValue(n.index * (stride * kBrickCells), stride);
    }
    if (dualContour_) {
      const u8 lvl = cut_.levelOfBrick(n.index * field.brickStride(n.depth));
      e.level = u32(lvl) | (u32(n.depth) << 8);
    }
    return e;
  };
  const auto encode = [&](auto&& self, u32 i) -> Entry {
    const FieldNode& n = field.nodes()[i];
    if (n.isLeaf()) return entry(i);
    if (auto it = shared.find(i); it != shared.end()) return it->second;
    Entry e = entry(i);
    e.child = u32(children.size());
    children.resize(children.size() + 8);
    for (u32 k = 0; k < 8; ++k) {
      const Entry c = field.generated() ? entry(n.child0 + k) : self(self, n.child0 + k);
      children[e.child + k] = c;
      if (!field.generated() && c.slot != ~0u && (c.child != ~0u || field.bricks()[c.slot].occupied))
        e.slot = 0; // baked internal node: some descendant is occupied
    }
    shared.emplace(i, e);
    if (dualContour_) {
      const u8 lvl = cut_.levelOfBrick(n.index * field.brickStride(n.depth));
      e.level = u32(lvl) | (u32(n.depth) << 8);
    }
    return e;
  };
  for (u32 job : jobNodes_) {
    const FieldNode& n = field.nodes()[job];
    const i64 span = field.brickStride(n.depth);
    for (int z = -1; z <= 1; ++z)
      for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
          // Probe the touching side. By 2:1 balance, all touching children
          // of a split face/edge neighbour have the same level.
          const auto probe = (n.index * span + LatticeIndex(x < 0 ? -1 : x * span,
                                                           y < 0 ? -1 : y * span,
                                                           z < 0 ? -1 : z * span))
                                 .clamped(cut_.grid() - 1);
          const u8 cutLevel = cut_.levelOfBrick(probe);
          u32 i = 0;
          for (int d = 0; d < n.depth && !field.nodes()[i].isLeaf(); ++d)
            i = field.nodes()[i].child0 + probe.octant(field.brickDepth() - d - 1);
          Entry e = encode(encode, i);
          if (!dualContour_) {
            e.level = u32(cutLevel);
          } else if (field.generated() && cutLevel <= n.depth) {
            // Keep the depth-d brick in e.slot for S-stride queries, and stash
            // the depth-(d-1) brick slot in e.child for 2*S-stride QEF solves
            // so a fine job reads the exact same coarse bricks as its coarse
            // neighbour (flagged by cutLevel <= jobDepth).
            u32 parentBrick = ~0u;
            if (n.depth > 0) {
              u32 pi = 0;
              for (int d = 0; d < n.depth - 1 && !field.nodes()[pi].isLeaf(); ++d)
                pi = field.nodes()[pi].child0 + probe.octant(field.brickDepth() - d - 1);
              parentBrick = field.nodes()[pi].brick;
            }
            e.child = parentBrick;
            e.level = u32(cutLevel) | (u32(field.nodes()[i].depth) << 8);
          } else if (e.child == ~0u) {
            e.level = u32(cutLevel) | (u32(field.nodes()[i].depth) << 8);
          }
          neighbours.push_back(e);
        }
  }

  const auto& src = field.bricks();
  const VkDeviceSize poolBefore = bricks_.size;
  std::vector<u32> slots;
  std::vector<u32> sources; // device slot -> CPU slot
  if (field.generated()) {
    // Retain existing device offsets where possible. CPU eviction moves
    // slots but a brick's version stays unique until the next rebuild.
    for (const Brick& b : src)
      if (field.pinned(b)) sources.push_back(~0u);
  }
  const auto count = field.generated() ? sources.size() : src.size();
  ensure(bricks_, std::max<size_t>(count, 1) * sizeof(DeviceBrick), kUploaded, Memory::Device);
  const bool full = !lo || !hi || bricks_.size != poolBefore;
  if (field.generated()) {
    std::vector<u32> missing;
    for (u32 i = 0; i < src.size(); ++i) {
      if (!field.pinned(src[i])) continue;
      const auto it = uploaded_.find(src[i].version);
      if (!full && it != uploaded_.end() && it->second < count)
        sources[it->second] = i;
      else
        missing.push_back(i);
    }
    uploaded_.clear();
    std::vector<u32> deviceSlot(src.size(), ~0u);
    for (u32 slot = 0; slot < count; ++slot) {
      if (sources[slot] == ~0u) {
        sources[slot] = missing.back();
        missing.pop_back();
        slots.push_back(slot);
      }
      deviceSlot[sources[slot]] = slot;
      uploaded_.emplace(src[sources[slot]].version, slot);
    }
    for (auto* table : {&neighbours, &children})
      for (Entry& e : *table)
        if (e.slot != ~0u) e.slot = deviceSlot[e.slot];
    if (dualContour_) {
      for (size_t k = 0; k < neighbours.size(); ++k) {
        Entry& e = neighbours[k];
        const u8 jobDepth = field.nodes()[jobNodes_[k / 27]].depth;
        if ((e.level & 0xffu) <= jobDepth && e.child != ~0u)
          e.child = deviceSlot[e.child];
      }
    }
  } else if (full) {
    for (u32 i = 0; i < src.size(); ++i) slots.push_back(i);
  } else {
    const auto& nodes = field.nodes();
    for (u32 i = 0; i < static_cast<u32>(nodes.size()); ++i) {
      if (!nodes[i].hasBrick()) continue;
      vec3 nlo, nhi;
      field.nodeBounds(i, nlo, nhi);
      if (hlslpp::any(nhi < *lo) || hlslpp::any(nlo > *hi)) continue;
      slots.push_back(nodes[i].brick);
    }
  }

  const VkDeviceSize brickBytes = slots.size() * sizeof(DeviceBrick);
  const VkDeviceSize bytes = (neighbours.size() + children.size()) * sizeof(Entry)
                           + jobList_.size() * sizeof(jobList_[0]) + brickBytes;
  ensure(staging_, std::max<VkDeviceSize>(bytes, 1), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);

  auto* out = static_cast<u8*>(staging_.mapped);
  copies_.clear();
  VkDeviceSize at = 0;
  const auto stage = [&](Buffer& buffer, const auto& values) {
    if (values.empty()) return;
    const VkDeviceSize size = values.size() * sizeof(values[0]);
    ensure(buffer, size, kUploaded, Memory::Device);
    std::memcpy(out + at, values.data(), size);
    copies_.push_back({buffer.buffer, {at, 0, size}});
    at += size;
  };
  stage(neighbours_, neighbours);
  stage(children_, children);
  stage(jobs_, jobList_);
  // Runs of consecutive slots go up as one region; a full upload is one copy.
  for (size_t i = 0; i < slots.size();) {
    size_t j = i + 1;
    while (j < slots.size() && slots[j] == slots[j - 1] + 1) ++j;
    const VkDeviceSize bytes = (j - i) * sizeof(DeviceBrick);
    for (size_t k = i; k < j; ++k) {
      const auto& b = src[field.generated() ? sources[slots[k]] : slots[k]];
      DeviceBrick dense{b.scale, b.flags, b.occupied, b.corner, {}};
      b.edge.expand(dense.edge);
      std::memcpy(out + at + (k - i) * sizeof(DeviceBrick), &dense, sizeof dense);
    }
    copies_.push_back({bricks_.buffer, {at, VkDeviceSize(slots[i]) * sizeof(DeviceBrick), bytes}});
    at += bytes;
    i = j;
  }
}

// Every block of the cut is kept in selected_; the stale ones that hold any
// brick become jobs. A block without bricks cannot contain surface at any
// stride, so it is cached empty without a job.
void GpuBrickMesher::selectJobs(const BrickField& field,
                                const vec3* lo, const vec3* hi) {
  ZoneScopedN("GPU brick mesh select");
  jobList_.clear();
  jobNodes_.clear();
  selected_.clear();
  stats_.minLevel = 255;
  stats_.maxLevel = 0;
  const auto& nodes = field.nodes();
  cut_.forEachBlock(field, [&](u32 idx, LatticeIndex) { selected_.push_back(idx); });
  reuse_.assign(selected_.size(), 0);
  for (size_t k = 0; k < selected_.size(); ++k) {
    const u32 idx = selected_[k];
    const FieldNode& n = nodes[idx];
    stats_.minLevel = std::min(stats_.minLevel, u32(n.depth));
    stats_.maxLevel = std::max(stats_.maxLevel, u32(n.depth));
    bool dirty = cut_.blockStale(idx);
    if (!dirty && lo && hi) {
      vec3 nlo, nhi;
      field.nodeBounds(idx, nlo, nhi);
      dirty = !(hlslpp::any(nhi < *lo) || hlslpp::any(nlo > *hi));
    }
    if (!dirty && cache_.find(idx) != cache_.end()) {
      reuse_[k] = 1;
      continue;
    }
    if (field.generated() ? !n.hasBrick() : n.bricksBelow == 0) continue; // meshed empty in commit()
    const i64 stride = field.brickStride(n.depth);
    const auto base = n.index * (stride * kBrickCells);
    jobList_.push_back({base.x, base.y, base.z, stride});
    jobNodes_.push_back(idx);
  }
  if (stats_.minLevel == 255) stats_.minLevel = 0;
}

// One synchronous submit. It starts behind every earlier use of these buffers
// on the queue -- including the vertex reads of frames still in flight, which
// is what makes overwriting the vertex buffer safe -- and ends with its writes
// visible to the host and to vertex input.
void GpuBrickMesher::submit(const std::function<void(VkCommandBuffer)>& record) {
  check(vkResetCommandBuffer(cmd_, 0), "reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "begin");

  const VkPipelineStageFlags vertexStages = graphicsQueue_
    ? VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : 0;
  const VkPipelineStageFlags work =
    VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  // Write-after-read only: an execution dependency is enough.
  vkCmdPipelineBarrier(cmd_, vertexStages | work, work, 0, 0, nullptr, 0, nullptr, 0, nullptr);

  vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set_, 0, nullptr);
  record(cmd_);

  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT
                   | (graphicsQueue_ ? VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT : 0);
  vkCmdPipelineBarrier(cmd_, work,
                       VK_PIPELINE_STAGE_HOST_BIT
                         | (graphicsQueue_ ? VK_PIPELINE_STAGE_VERTEX_INPUT_BIT : 0),
                       0, 1, &mb, 0, nullptr, 0, nullptr);
  check(vkEndCommandBuffer(cmd_), "end");
  check(vkResetFences(ctx_.device, 1, &fence_), "reset fence");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd_;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    check(vkQueueSubmit(ctx_.queue, 1, &si, fence_), "submit");
  }
  ZoneScopedN("GPU brick mesh wait fence");
  check(vkWaitForFences(ctx_.device, 1, &fence_, VK_TRUE, ~0ull), "wait");
}

void GpuBrickMesher::run(const BrickField& field) {
  ZoneScopedN("GPU brick mesh run");
  const u32 jobs = static_cast<u32>(jobList_.size());
  meshed_.assign(jobs, Cached{});
  const auto t0 = Clock::now();
  const VkDeviceSize statBytes = std::max<VkDeviceSize>(VkDeviceSize(jobs) * kJobStatWords * 4, 4);
  ensure(jobStats_, statBytes,
         kSsbo | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Device);
  constexpr u32 kDcEdgesPerJob = 1944u; // 3 * 8 * 9 * 9
  const u32 pass1PerJob = dualContour_ ? kDcEdgesPerJob : kBrickVol;
  const u32 cellCap = std::max<u32>(jobs * pass1PerJob, 1);
  ensure(cells_, cellCap * sizeof(u32), kSsbo, Memory::Device);

  auto* params = static_cast<GpuParams*>(params_.mapped);
  auto* counters = static_cast<GpuCounters*>(counters_.mapped);
  const auto writeParams = [&](u32 triCap) {
    *params = GpuParams{
      vec4(field.domainLo(), field.domainHi(),
           std::cos(float(hlslpp::radians(hlslpp::float1(kFeatureMinAngleDeg)))),
           std::cos(float(hlslpp::radians(hlslpp::float1(kMeshCreaseAngleDeg))))),
      ivec4(field.cellDepth(), field.generated() ? 1 : 0, featureSlope(field.extent()), 0),
      uvec4(jobs, cellCap, triCap, cut_.mixed() ? 1u : 0u),
    };
  };
  // A 1D dispatch is capped at 65535 groups; the shaders fold y back in.
  const auto dispatch = [](VkCommandBuffer cmd, u32 threads) {
    const u32 groups = (threads + kGroup - 1) / kGroup;
    const u32 gx = std::min(groups, 65535u);
    vkCmdDispatch(cmd, gx, (groups + gx - 1) / gx, 1);
  };

  // Uploads, then pass 1. Its count sizes the vertex buffer for pass 2.
  writeParams(0);
  *counters = GpuCounters{};
  writeDescriptors();
  submit([&](VkCommandBuffer cmd) {
    for (const Copy& c : copies_) vkCmdCopyBuffer(cmd, staging_.buffer, c.dst, 1, &c.region);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    if (jobs > 0) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        dualContour_ ? dcClassifyPipe_ : classifyPipe_);
      dispatch(cmd, jobs * pass1PerJob);
    }
  });
  copies_.clear();
  const u32 cells = std::min(counters->cells, cellCap);

  u32 triCap = std::max<u32>(cells * (dualContour_ ? 2u : kTrisPerCell), 1);
  for (int attempt = 0; attempt < 2 && cells > 0; ++attempt) {
    ensure(verts_, VkDeviceSize(triCap) * 3 * sizeof(GpuMeshVertex), kVertexOut, Memory::Device);
    ensure(tags_, VkDeviceSize(triCap) * sizeof(u32), kSsbo | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
           Memory::Device);
    writeParams(triCap);
    *counters = GpuCounters{cells, 0, 0, 0, 0, 0, 0, 0};
    writeDescriptors();
    submit([&](VkCommandBuffer cmd) {
      // Per-job stats start at zero on every attempt.
      vkCmdFillBuffer(cmd, jobStats_.buffer, 0, statBytes, 0);
      VkMemoryBarrier fb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      fb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      fb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           0, 1, &fb, 0, nullptr, 0, nullptr);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                        dualContour_ ? dcEdgesPipe_ : cellsPipe_);
      dispatch(cmd, cells);
    });
    if (counters->tris <= triCap) break;
    triCap = counters->tris; // exact now; the second run cannot overflow
  }
  const u32 tris = cells > 0 ? std::min(counters->tris, triCap) : 0;
  if (jobs == 0) {
    lastGpuMs_ = msSince(t0);
    return;
  }

  // Bring back only this call's triangles, their tags and the job stats.
  const VkDeviceSize vertBytes = VkDeviceSize(tris) * 3 * sizeof(GpuMeshVertex);
  const VkDeviceSize tagBytes = VkDeviceSize(tris) * sizeof(u32);
  ensure(readback_, std::max<VkDeviceSize>(vertBytes + tagBytes + statBytes, 1),
         VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Readback);
  {
    ZoneScopedN("GPU brick mesh readback");
    submit([&](VkCommandBuffer cmd) {
      if (cells == 0) vkCmdFillBuffer(cmd, jobStats_.buffer, 0, statBytes, 0);
      if (tris > 0) {
        const VkBufferCopy v{0, 0, vertBytes};
        vkCmdCopyBuffer(cmd, verts_.buffer, readback_.buffer, 1, &v);
        const VkBufferCopy t{0, vertBytes, tagBytes};
        vkCmdCopyBuffer(cmd, tags_.buffer, readback_.buffer, 1, &t);
      }
      if (cells == 0) {
        VkMemoryBarrier fb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        fb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        fb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &fb, 0, nullptr, 0, nullptr);
      }
      const VkBufferCopy st{0, vertBytes + tagBytes, statBytes};
      vkCmdCopyBuffer(cmd, jobStats_.buffer, readback_.buffer, 1, &st);
    });
  }
  lastGpuMs_ = msSince(t0);

  // Bucket the triangles by job: count, size, fill.
  ZoneNamedN(bucketZone, "GPU brick mesh bucket", true);
  const auto* base = static_cast<const u8*>(readback_.mapped);
  const auto* v = reinterpret_cast<const GpuMeshVertex*>(base);
  const auto* tags = reinterpret_cast<const u32*>(base + vertBytes);
  const auto* st = reinterpret_cast<const u32*>(base + vertBytes + tagBytes);
  std::vector<u32> count(jobs, 0);
  for (u32 t = 0; t < tris; ++t)
    if (tags[t] < jobs) ++count[tags[t]];
  for (u32 j = 0; j < jobs; ++j) {
    Cached& c = meshed_[j];
    const u32 n = count[j] * 3;
    c.shaded.positions.reserve(n);
    c.shaded.normals.reserve(n);
    c.cells = st[j * kJobStatWords + 0];
    c.faces = st[j * kJobStatWords + 1];
    c.segs = st[j * kJobStatWords + 2];
    c.loops = st[j * kJobStatWords + 3];
    c.openLoops = st[j * kJobStatWords + 4];
  }
  for (u32 t = 0; t < tris; ++t) {
    if (tags[t] >= jobs) continue;
    ShadedMesh& m = meshed_[tags[t]].shaded;
    for (u32 k = 0; k < 3; ++k) {
      const GpuMeshVertex& x = v[t * 3 + k];
      m.positions.push_back(vec3(x.position[0], x.position[1], x.position[2]));
      m.normals.push_back(vec3(x.normal[0], x.normal[1], x.normal[2]));
    }
  }
  for (Cached& c : meshed_) {
    c.shaded.indices.resize(c.shaded.positions.size());
    for (u32 i = 0; i < static_cast<u32>(c.shaded.indices.size()); ++i) c.shaded.indices[i] = i;
  }
}

void GpuBrickMesher::commit() {
  ZoneScopedN("GPU brick mesh commit");
  HashMap<u32, Cached> next;
  next.reserve(selected_.size());
  changed_.clear();
  u32 remeshed = 0;
  size_t j = 0;
  for (size_t k = 0; k < selected_.size(); ++k) {
    const u32 node = selected_[k];
    if (reuse_[k]) {
      next.emplace(node, std::move(cache_.find(node)->second));
      continue;
    }
    // Cached even when empty, as BrickMesher does, so it is not redone on
    // every call. A job's mesh, or nothing for a block without bricks.
    Cached c;
    if (j < jobNodes_.size() && jobNodes_[j] == node) c = std::move(meshed_[j++]);
    c.version = nextVersion_++;
    ++remeshed;
    changed_.push_back(node);
    next.emplace(node, std::move(c));
  }
  for (const auto& [node, c] : cache_)
    if (next.find(node) == next.end()) changed_.push_back(node);
  cache_ = std::move(next);
  meshed_.clear();

  stats_.bricks = 0;
  stats_.cells = stats_.faces = stats_.segs = stats_.loops = stats_.openLoops = 0;
  mesh_.reset();
  size_t total = 0;
  for (const auto& [node, c] : cache_) {
    if (!c.shaded.positions.empty()) ++stats_.bricks;
    total += c.shaded.positions.size();
    stats_.cells += c.cells;
    stats_.faces += c.faces;
    stats_.segs += c.segs;
    stats_.loops += c.loops;
    stats_.openLoops += c.openLoops;
  }
  stats_.tris = static_cast<u32>(total / 3);
  stats_.remeshed = remeshed;
}

void GpuBrickMesher::remesh(const BrickField& field,
                            const vec3* lo, const vec3* hi,
                            const vec3* stageLo, const vec3* stageHi) {
  const auto t0 = Clock::now();
  selectJobs(field, lo, hi);
  stageField(field, stageLo, stageHi);
  lastUploadMs_ = msSince(t0);
  run(field);
  commit();
}

void GpuBrickMesher::rebuild(const BrickField& field) {
  ZoneScopedN("GPU brick mesh rebuild");
  cache_.clear();
  cut_.rebuild(field);
  remesh(field, nullptr, nullptr, nullptr, nullptr);
}

void GpuBrickMesher::refreshView(const BrickField& field) {
  ZoneScopedN("GPU brick mesh view");
  if (!cut_.matches(field)) {
    rebuild(field);
    return;
  }
  cut_.recut(field);
  const vec3 none0(1e30f), none1(-1e30f); // empty: the field did not change
  remesh(field, nullptr, nullptr, &none0, &none1);
}

void GpuBrickMesher::update(const BrickField& field, const vec3& lo, const vec3& hi) {
  ZoneScopedN("GPU brick mesh update");
  if (!cut_.matches(field)) {
    rebuild(field);
    return;
  }
  const auto [a, b] = field.updateBounds(lo - vec3(field.cellSize()), hi + vec3(field.cellSize()));
  cut_.update(field, a, b);
  remesh(field, &a, &b, &a, &b);
}

} // namespace cms
