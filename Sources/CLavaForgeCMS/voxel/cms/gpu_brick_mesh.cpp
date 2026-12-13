#include "voxel/cms/gpu_brick_mesh.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <stdexcept>

#include "spv/brick_cells.h"
#include "spv/brick_classify.h"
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

// brick_store.glsl reads the pool as the C++ Brick array, byte for byte.
static_assert(offsetof(Brick, scale) == 0);
static_assert(offsetof(Brick, flags) == 4);
static_assert(offsetof(Brick, occupied) == 8);
static_assert(offsetof(Brick, corner) == 16);
static_assert(offsetof(Brick, edge) == 16 + kBrickVol);
static_assert(sizeof(Brick) == 16 + kBrickVol + 3 * kBrickVol * sizeof(HermiteEdge));
static_assert(sizeof(Brick) % 8 == 0, "std430 array stride of a struct with a uvec2");

// brick_cells.comp writes eight floats per vertex in this order.
static_assert(offsetof(GpuMeshVertex, position) == 0);
static_assert(offsetof(GpuMeshVertex, normal) == 12);
static_assert(offsetof(GpuMeshVertex, texCoord) == 24);

struct GpuPage {
  u32   slot;
  float value;
};

struct GpuParams {
  vec4  domain; // lo, hi, cosFeatureLo, cosCrease
  ivec4 grid;   // cellDepth, cellsPerSide, bricksPerSide, 0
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
  ensure(pages_, 256, kUploaded, Memory::Device);
  ensure(bricks_, sizeof(Brick), kUploaded, Memory::Device);
  ensure(jobs_, 256, kUploaded, Memory::Device);
  ensure(cells_, 256, kSsbo, Memory::Device);
  ensure(counters_, sizeof(GpuCounters), kSsbo, Memory::Readback);
  ensure(verts_, 256, kVertexOut, Memory::Device);
  ensure(levels_, 256, kUploaded, Memory::Device);
  ensure(tags_, 256, kSsbo | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Device);
  ensure(jobStats_, 256, kSsbo | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
         Memory::Device);
}

GpuBrickMesher::~GpuBrickMesher() {
  if (!ctx_.device) return;
  vkQueueWaitIdle(ctx_.queue);
  for (Buffer* b : {&params_, &pages_, &bricks_, &jobs_, &cells_, &counters_, &verts_,
                    &levels_, &tags_, &jobStats_, &staging_, &readback_})
    destroy(*b);
  vkDestroyFence(ctx_.device, fence_, nullptr);
  vkDestroyCommandPool(ctx_.device, cmdPool_, nullptr);
  vkDestroyDescriptorPool(ctx_.device, descPool_, nullptr);
  vkDestroyPipeline(ctx_.device, classifyPipe_, nullptr);
  vkDestroyPipeline(ctx_.device, cellsPipe_, nullptr);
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
// stroke. Contents do not survive a grow, and the old buffer may still be read
// by a frame in flight, so a grow waits for the queue first.
void GpuBrickMesher::ensure(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage,
                            Memory memory) {
  if (b.size >= bytes) return;
  if (b.buffer) vkQueueWaitIdle(ctx_.queue);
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
  const Buffer* bufs[kBindings] = {&params_, &pages_, &bricks_, &jobs_, &cells_, &counters_,
                                   &verts_, &levels_, &tags_, &jobStats_};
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
// Pages: one per finest brick. A homogeneous leaf above brickDepth fills
// every page it covers with its value -- any of its corners reads the same.
// Bricks: a full copy on rebuild or when the device pool had to be
// reallocated; otherwise only the bricks whose nodes overlap the edit. Slots a
// stroke appended belong to nodes it reached, so they are in that set too.
// Slot indices are the field's own.
void GpuBrickMesher::stageField(const BrickField& field, const vec3* lo, const vec3* hi) {
  ZoneScopedN("GPU brick mesh stage");
  const int bps = 1 << field.brickDepth();
  const size_t pageCount = size_t(bps) * size_t(bps) * size_t(bps);
  std::vector<GpuPage> pages(pageCount);
  for (const FieldNode& n : field.nodes()) {
    if (!n.isLeaf()) continue;
    const int span = 1 << (field.brickDepth() - int(n.depth));
    const ivec3 o = n.index * span;
    GpuPage pg{~0u, 0.0f};
    if (n.hasBrick()) pg.slot = n.brick;
    else pg.value = field.cornerValue(n.index * (1 << (field.cellDepth() - int(n.depth))));
    for (int z = o.z; z < int(o.z) + span; ++z)
      for (int y = o.y; y < int(o.y) + span; ++y)
        for (int x = o.x; x < int(o.x) + span; ++x)
          pages[size_t((z * bps + y) * bps + x)] = pg;
  }

  const auto& src = field.bricks();
  const VkDeviceSize poolBefore = bricks_.size;
  ensure(pages_, pageCount * sizeof(GpuPage), kUploaded, Memory::Device);
  ensure(bricks_, std::max<size_t>(src.size(), 1) * sizeof(Brick), kUploaded, Memory::Device);
  const bool full = !lo || !hi || bricks_.size != poolBefore;
  std::vector<u32> slots;
  if (full) {
    slots.resize(src.size());
    for (u32 i = 0; i < static_cast<u32>(src.size()); ++i) slots[i] = i;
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

  const VkDeviceSize pageBytes = pageCount * sizeof(GpuPage);
  const VkDeviceSize brickBytes = slots.size() * sizeof(Brick);
  const VkDeviceSize jobBytes = jobList_.size() * sizeof(ivec4);
  // One byte per brick, padded to whole words; only a mixed cut reads them.
  const VkDeviceSize levelBytes = cut_.mixed() ? (pageCount + 3) / 4 * 4 : 0;
  ensure(staging_, std::max<VkDeviceSize>(pageBytes + brickBytes + jobBytes + levelBytes, 1),
         VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
  ensure(jobs_, std::max<VkDeviceSize>(jobBytes, 1), kUploaded, Memory::Device);
  ensure(levels_, std::max<VkDeviceSize>(levelBytes, 4), kUploaded, Memory::Device);

  auto* out = static_cast<u8*>(staging_.mapped);
  copies_.clear();
  VkDeviceSize at = 0;
  std::memcpy(out + at, pages.data(), pageBytes);
  copies_.push_back({pages_.buffer, {at, 0, pageBytes}});
  at += pageBytes;
  // Runs of consecutive slots go up as one region; a full upload is one copy.
  for (size_t i = 0; i < slots.size();) {
    size_t j = i + 1;
    while (j < slots.size() && slots[j] == slots[j - 1] + 1) ++j;
    const VkDeviceSize bytes = (j - i) * sizeof(Brick);
    for (size_t k = i; k < j; ++k)
      std::memcpy(out + at + (k - i) * sizeof(Brick), &src[slots[k]], sizeof(Brick));
    copies_.push_back({bricks_.buffer, {at, VkDeviceSize(slots[i]) * sizeof(Brick), bytes}});
    at += bytes;
    i = j;
  }
  if (jobBytes > 0) {
    std::memcpy(out + at, jobList_.data(), jobBytes);
    copies_.push_back({jobs_.buffer, {at, 0, jobBytes}});
    at += jobBytes;
  }
  if (levelBytes > 0) {
    std::memset(out + at, 0, levelBytes);
    std::memcpy(out + at, cut_.levels().data(), cut_.levels().size());
    copies_.push_back({levels_.buffer, {at, 0, levelBytes}});
  }
}

// Every block of the cut is kept in selected_; the stale ones that hold any
// brick become jobs. A block without bricks cannot contain surface at any
// stride, so it is cached empty without a job.
void GpuBrickMesher::selectJobs(const BrickField& field, const std::vector<u8>& before,
                                const vec3* lo, const vec3* hi) {
  ZoneScopedN("GPU brick mesh select");
  jobList_.clear();
  jobNodes_.clear();
  selected_.clear();
  stats_.minLevel = 255;
  stats_.maxLevel = 0;
  const auto& nodes = field.nodes();
  cut_.forEachBlock(field, [&](u32 idx, ivec3) { selected_.push_back(idx); });
  std::vector<u8> stale;
  if (!before.empty()) stale = cut_.staleAround(before);
  reuse_.assign(selected_.size(), 0);
  for (size_t k = 0; k < selected_.size(); ++k) {
    const u32 idx = selected_[k];
    const FieldNode& n = nodes[idx];
    stats_.minLevel = std::min(stats_.minLevel, u32(n.depth));
    stats_.maxLevel = std::max(stats_.maxLevel, u32(n.depth));
    const int span = 1 << (field.brickDepth() - int(n.depth));
    bool dirty = before.empty() || cut_.blockStale(stale, n.index * span, span);
    if (!dirty && lo && hi) {
      vec3 nlo, nhi;
      field.nodeBounds(idx, nlo, nhi);
      dirty = !(hlslpp::any(nhi < *lo) || hlslpp::any(nlo > *hi));
    }
    if (!dirty && cache_.find(idx) != cache_.end()) {
      reuse_[k] = 1;
      continue;
    }
    if (n.bricksBelow == 0) continue; // meshed empty in commit()
    const ivec3 base = n.index * (1 << (field.cellDepth() - int(n.depth)));
    jobList_.emplace_back(base, field.brickStride(n.depth));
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
  check(vkQueueSubmit(ctx_.queue, 1, &si, fence_), "submit");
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
  const u32 cellCap = std::max<u32>(jobs * kBrickVol, 1);
  ensure(cells_, cellCap * sizeof(u32), kSsbo, Memory::Device);

  auto* params = static_cast<GpuParams*>(params_.mapped);
  auto* counters = static_cast<GpuCounters*>(counters_.mapped);
  const auto writeParams = [&](u32 triCap) {
    *params = GpuParams{
      vec4(field.domainLo(), field.domainHi(),
           std::cos(float(hlslpp::radians(hlslpp::float1(kFeatureMinAngleDeg)))),
           std::cos(float(hlslpp::radians(hlslpp::float1(kMeshCreaseAngleDeg))))),
      ivec4(field.cellDepth(), field.cellsPerSide(), 1 << field.brickDepth(), 0),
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
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, classifyPipe_);
      dispatch(cmd, jobs * kBrickVol);
    }
  });
  copies_.clear();
  const u32 cells = std::min(counters->cells, cellCap);

  u32 triCap = std::max<u32>(cells * kTrisPerCell, 1);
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
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cellsPipe_);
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
  ZoneScopedN("GPU brick mesh bucket");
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
  size_t total = 0;
  for (const auto& [node, c] : cache_) total += c.shaded.positions.size();
  mesh_.positions.clear();
  mesh_.normals.clear();
  mesh_.indices.clear();
  mesh_.positions.reserve(total);
  mesh_.normals.reserve(total);
  for (const auto& [node, c] : cache_) {
    if (!c.shaded.positions.empty()) ++stats_.bricks;
    mesh_.positions.insert(mesh_.positions.end(), c.shaded.positions.begin(), c.shaded.positions.end());
    mesh_.normals.insert(mesh_.normals.end(), c.shaded.normals.begin(), c.shaded.normals.end());
    stats_.cells += c.cells;
    stats_.faces += c.faces;
    stats_.segs += c.segs;
    stats_.loops += c.loops;
    stats_.openLoops += c.openLoops;
  }
  mesh_.indices.resize(mesh_.positions.size());
  for (u32 i = 0; i < static_cast<u32>(mesh_.indices.size()); ++i) mesh_.indices[i] = i;
  stats_.tris = static_cast<u32>(mesh_.positions.size() / 3);
  stats_.remeshed = remeshed;
}

void GpuBrickMesher::remesh(const BrickField& field, const std::vector<u8>& before,
                            const vec3* lo, const vec3* hi,
                            const vec3* stageLo, const vec3* stageHi) {
  const auto t0 = Clock::now();
  selectJobs(field, before, lo, hi);
  stageField(field, stageLo, stageHi);
  lastUploadMs_ = msSince(t0);
  run(field);
  commit();
}

void GpuBrickMesher::rebuild(const BrickField& field) {
  ZoneScopedN("GPU brick mesh rebuild");
  cache_.clear();
  cut_.rebuild(field);
  remesh(field, {}, nullptr, nullptr, nullptr, nullptr);
}

void GpuBrickMesher::refreshView(const BrickField& field) {
  ZoneScopedN("GPU brick mesh view");
  if (!cut_.matches(field)) {
    rebuild(field);
    return;
  }
  const std::vector<u8> before = cut_.levels();
  cut_.recut(field);
  const vec3 none0(1e30f), none1(-1e30f); // empty: the field did not change
  remesh(field, before, nullptr, nullptr, &none0, &none1);
}

void GpuBrickMesher::update(const BrickField& field, const vec3& lo, const vec3& hi) {
  ZoneScopedN("GPU brick mesh update");
  if (!cut_.matches(field)) {
    rebuild(field);
    return;
  }
  const vec3 a = lo - vec3(field.cellSize());
  const vec3 b = hi + vec3(field.cellSize());
  const std::vector<u8> before = cut_.levels();
  cut_.update(field, a, b);
  remesh(field, before, &a, &b, &a, &b);
}

} // namespace cms
