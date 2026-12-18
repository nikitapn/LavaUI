#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/parallel.hpp"
#include "voxel/cms/trace_memory.hpp"

#include "spv/volume_flow.h"
#include "spv/volume_surface.h"
#include "spv/volume_restrict.h"
#include "tracy/Tracy.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace cms {
namespace {

// Pass ids, as shaders/volume_flow.comp numbers them.
enum Pass : u32 {
  P_ADVECT, P_CLASSIFY, P_ANCHOR, P_ASSEMBLE, P_SOR,
  P_MG_RESTRICT, P_MG_COARSE, P_MG_PROLONG,
  P_CORRECT, P_EXTRAP_INIT, P_EXTRAP_FIND, P_EXTRAP_SET, P_SPILL, P_OUT, P_MOVE,
  P_SETTLE_FIND, P_SETTLE_MOVE, P_EXCHANGE, P_MEASURE, P_SUMMARY,
};
constexpr u32 kCells = VolumeFlow::cells;
// Four solver counters, event count, dispersed low/high, six words per active
// brick, then room for eight (cell, amount) trades per brick on average.
constexpr VkDeviceSize summaryBytes(u32 count) { return (7 + 22 * count) * sizeof(u32); }
constexpr u32 kAnchorPasses = 8;
constexpr u32 kUnanchored = 255u << 16;
// 2-level Galerkin Multigrid V-cycles per substep (8³ fine + 2³ coarse per brick).
constexpr u32 kMgConvergedCycles = 2;
constexpr u32 kMgCycles = 4;
constexpr u32 kMgColdCycles = 8;
constexpr u32 kMgFineSmooth = 4;
constexpr u32 kMgCoarseSweeps = 24;
constexpr u32 kCoarseBricksPerGroup = 16; // four cells per brick per colour
constexpr float kSorOmega = 1.6f;

// Bytes of each binding, per brick: shaders/volume_flow.comp.
enum Binding : u32 {
  B_NEAR = 1, B_KEYS, B_GEO, B_BOUND, B_DEPTH, B_WATER, B_WATER_NEXT, B_U, B_ADVECTED, B_TMP, B_FLAGS,
  B_SOLVE, B_PRESSURE, B_OUT, B_EXCH, B_DROP, B_STATS, B_ACTIVE, B_CMAT, B_CVEC, B_CROSS, B_EDGE,
  B_CGRADED,
};
// Tmp, Out and Drop have no buffer of their own: each is only live while
// Solve is not, so all four bind one scratch buffer (volume_flow.comp's
// Tmp), which cut 32 of the solver's ~130 bytes a cell. Bound and Depth
// bind the reservoir pool (pool_), sized by bricks that have reservoir
// cells rather than by all of them.
bool aliased(u32 binding) { return binding == B_TMP || binding == B_OUT || binding == B_DROP; }
bool pooled(u32 binding) { return binding == B_BOUND || binding == B_DEPTH; }
bool shared(u32 binding) { return aliased(binding) || pooled(binding); }
constexpr u32 B_SCRATCH = B_SOLVE;
// One reservoir slot: (target water, depth bits) per cell.
constexpr VkDeviceSize kSlotBytes = VkDeviceSize(VolumeFlow::cells) * 8;
// The host's flag bits (volume_flow.comp): reservoir, runoff, film.
constexpr u32 kBound = 1u << 24, kRunoff = 1u << 25, kFilm = 1u << 26;

VkDeviceSize perBrick(u32 binding) {
  switch (binding) {
    case B_NEAR: return 27 * 4;
    case B_KEYS: return 16;
    case B_ACTIVE: return 4;
    case B_CMAT: return 8 * 16;
    case B_CVEC: return 8 * 8;
    case B_CROSS: return 6 * 16;     // ivec4 per side
    case B_EDGE: return 3 * 64 * 8;  // vec2 per axis and tangential cell
    case B_CGRADED: return 8 * 3 * 16; // vec4 per coarse cell and axis
    case B_U: case B_ADVECTED: case B_SOLVE: return kCells * 16;
    case B_GEO: return kCells * 8;
    case B_TMP: case B_OUT: case B_DROP: return 0; // in B_SOLVE's (aliased)
    case B_BOUND: case B_DEPTH: return 0;          // in pool_ (pooled)
    default: return kCells * 4;
  }
}

struct Params {
  u32 bricks, iterations;
  float dtScale;
  float lifetime;
  float h, dt, drag, quantum;
  float gravity[4];
  float speedLimit, tolerance, thetaMin, omega;
  float airDrag, pad[3]; // std140: the block rounds up to 16 bytes
};

void check(VkResult r, const char* what) {
  if (r != VK_SUCCESS) throw std::runtime_error(std::string("GpuVolumeFlow: ") + what + " failed (" + std::to_string(r) + ")");
}

void barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags srcAccess, VkPipelineStageFlags dst,
             VkAccessFlags dstAccess) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = srcAccess;
  mb.dstAccessMask = dstAccess;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

} // namespace

GpuVolumeFlow::GpuVolumeFlow(const ComputeContext& ctx, bool allowSubgroups) : ctx_(ctx) {
  ZoneScopedN("GpuVolumeFlow init");
  VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
  VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &subgroup};
  vkGetPhysicalDeviceProperties2(ctx_.physical, &props);
  const auto& limits = props.properties.limits;
  if (limits.maxPerStageDescriptorStorageBuffers < kBindings ||
      limits.maxDescriptorSetStorageBuffers < kBindings || limits.maxComputeWorkGroupInvocations < kCells)
    throw std::runtime_error("GpuVolumeFlow: insufficient compute limits for volume extraction");
  VkDescriptorSetLayoutBinding b[kBindings + 1]{};
  for (u32 i = 0; i <= kBindings; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = kBindings + 1;
  li.pBindings = b;
  check(vkCreateDescriptorSetLayout(ctx_.device, &li, nullptr, &setLayout_), "set layout");
  const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 52};
  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &setLayout_;
  pl.pushConstantRangeCount = 1;
  pl.pPushConstantRanges = &push;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &pipeLayout_), "pipeline layout");

  maxGroups_ = props.properties.limits.maxComputeWorkGroupCount[0];
  const bool subgroupReduce = allowSubgroups && (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
                              (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT);
  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = sizeof cms_volume_flow_spv;
  mi.pCode = cms_volume_flow_spv;
  VkShaderModule module = VK_NULL_HANDLE;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &module), "shader module");
  VkShaderModule reduction = VK_NULL_HANDLE;
  if (subgroupReduce) {
    mi.codeSize = sizeof cms_volume_restrict_spv;
    mi.pCode = cms_volume_restrict_spv;
    const VkResult r = vkCreateShaderModule(ctx_.device, &mi, nullptr, &reduction);
    if (r != VK_SUCCESS) vkDestroyShaderModule(ctx_.device, module, nullptr);
    check(r, "subgroup reduction module");
  }
  // PASS and local_size_{x,y,z}. Fine SOR covers half the x coordinates
  // per colour. Coarse SOR packs several bricks into one linear group.
  constexpr VkSpecializationMapEntry entries[] = {
    {0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4},
  };
  for (u32 pass = 0; pass < kPasses; ++pass) {
    std::array<u32, 4> values{pass, 8, 8, 8};
    if (pass == P_MG_RESTRICT) values = {pass, 4, 4, 4};
    if (pass == P_SUMMARY) values = {pass, 8, 8, 1};
    if (pass == P_SOR) values = {pass, 4, 8, 8};
    if (pass == P_MG_COARSE) values = {pass, 4 * kCoarseBricksPerGroup, 1, 1};
    VkSpecializationInfo spec{4, entries, sizeof(values), values.data()};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    const bool useReductionModule = pass == P_MG_RESTRICT && subgroupReduce;
    ci.stage.module = useReductionModule ? reduction : module;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = useReductionModule ? nullptr : &spec;
    ci.layout = pipeLayout_;
    const VkResult r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &passes_[pass]);
    if (r != VK_SUCCESS) {
      vkDestroyShaderModule(ctx_.device, reduction, nullptr);
      vkDestroyShaderModule(ctx_.device, module, nullptr);
    }
    check(r, "pipeline");
  }
  vkDestroyShaderModule(ctx_.device, reduction, nullptr);
  vkDestroyShaderModule(ctx_.device, module, nullptr);

  maxRange_ = props.properties.limits.maxStorageBufferRange;
  mi.codeSize = sizeof cms_volume_surface_spv;
  mi.pCode = cms_volume_surface_spv;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &module), "surface module");
  for (u32 pass = 0; pass < 3; ++pass) {
    VkSpecializationInfo spec{1, entries, sizeof(pass), &pass};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = pipeLayout_;
    const auto r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &surface_[pass]);
    if (r != VK_SUCCESS) vkDestroyShaderModule(ctx_.device, module, nullptr);
    check(r, "surface pipeline");
  }
  vkDestroyShaderModule(ctx_.device, module, nullptr);

  const VkDescriptorPoolSize sizes[2] = {
    {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBindings},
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
  ensureCmds(1);
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  check(vkCreateFence(ctx_.device, &fi, nullptr, &fence_), "fence");
  make(params_, sizeof(Params), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
}

GpuVolumeFlow::~GpuVolumeFlow() {
  if (!ctx_.device) return;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    vkQueueWaitIdle(ctx_.queue);
  }
  for (auto& b : device_) destroy(b);
  for (Buffer* b : {&params_, &staging_, &readback_, &pool_}) destroy(*b);
  vkDestroyFence(ctx_.device, fence_, nullptr);
  vkDestroyCommandPool(ctx_.device, cmdPool_, nullptr);
  vkDestroyDescriptorPool(ctx_.device, descPool_, nullptr);
  for (VkPipeline p : surface_) vkDestroyPipeline(ctx_.device, p, nullptr);
  for (VkPipeline p : passes_) vkDestroyPipeline(ctx_.device, p, nullptr);
  vkDestroyPipelineLayout(ctx_.device, pipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, setLayout_, nullptr);
}

// While growing (reserve), the old buffers stay alive until the new ones
// hold their copy: the error names what was asked for and what is in use.
void GpuVolumeFlow::make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory memory, u32 otherFamily) {
  createBuffer(ctx_, b, bytes, usage, memory, "GpuVolumeFlow", otherFamily);
}

void GpuVolumeFlow::destroy(Buffer& b) { destroyBuffer(ctx_, b); }

void GpuVolumeFlow::ensureCmds(u32 count) {
  if (count <= cmds_.size()) return;
  const u32 add = count - u32(cmds_.size());
  const size_t base = cmds_.size();
  cmds_.resize(count, VK_NULL_HANDLE);
  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = cmdPool_;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = add;
  check(vkAllocateCommandBuffers(ctx_.device, &ca, cmds_.data() + base), "command buffers");
}

void GpuVolumeFlow::submit(u32 count, VkSemaphore signal) {
  ZoneScopedN("GpuVolumeFlow submit");
  check(vkResetFences(ctx_.device, 1, &fence_), "reset fence");
  // Submit one command buffer per substep so no single vkQueueSubmit carries
  // tens of thousands of dispatches and graphics work can interleave cleanly.
  for (u32 i = 0; i < count; ++i) {
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmds_[i];
    if (signal && i + 1 == count) {
      si.signalSemaphoreCount = 1;
      si.pSignalSemaphores = &signal;
    }
    ZoneScopedN("GpuVolumeFlow queue submit");
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    check(vkQueueSubmit(ctx_.queue, 1, &si, i + 1 == count ? fence_ : VK_NULL_HANDLE), "submit");
  }
  {
    ZoneScopedN("GpuVolumeFlow wait fence");
    check(vkWaitForFences(ctx_.device, 1, &fence_, VK_TRUE, ~0ull), "wait");
  }
}

namespace {

// What a solve keeps between substeps: copied when the buffers grow. The
// rest is scratch, rebuilt every substep.
bool preserved(u32 binding) {
  switch (binding) {
    case B_NEAR: case B_KEYS: case B_GEO: case B_CROSS: case B_EDGE:
    case B_WATER: case B_U: case B_PRESSURE: case B_FLAGS:
      return true;
    default:
      return false;
  }
}

VkDeviceSize bindingBytes(u32 binding, u32 capacity) {
  return binding == B_STATS ? summaryBytes(capacity) : perBrick(binding) * capacity;
}

// Device-local memory the process may still take, by VK_EXT_memory_budget
// where the device has it (the renderer's allocator asks for it), else
// VMA's own estimate. The renderer's meshes and textures come out of it too.
VkDeviceSize deviceRoom(VmaAllocator allocator) {
  const VkPhysicalDeviceMemoryProperties* props = nullptr;
  vmaGetMemoryProperties(allocator, &props);
  VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
  vmaGetHeapBudgets(allocator, budgets);
  VkDeviceSize room = 0;
  for (u32 h = 0; props && h < props->memoryHeapCount; ++h)
    if (props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT && budgets[h].budget > budgets[h].usage)
      room += budgets[h].budget - budgets[h].usage;
  return room;
}

// Left for the renderer, whose meshes grow as the camera moves.
constexpr VkDeviceSize kRendererHeadroom = VkDeviceSize(384) << 20;

} // namespace

// Room for `slots` reservoir slots. A new pool starts empty: the caller
// stages every slot again (tick).
void GpuVolumeFlow::ensurePool(u32 slots) {
  if (slots <= poolSlots_ && pool_.buffer) return;
  const u32 want = std::max(slots, poolSlots_ + poolSlots_ / 2);
  const VkDeviceSize before = pool_.size;
  destroy(pool_);
  make(pool_, kSlotBytes * want, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
       Memory::Resident);
  poolSlots_ = want;
  deviceBytes_ = deviceBytes_ - before + pool_.size;
  bindAll();
}

void GpuVolumeFlow::bindAll() {
  VkDescriptorBufferInfo info[kBindings];
  VkWriteDescriptorSet writes[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    const Buffer& buf = i == 0 ? params_ : pooled(i) ? pool_ : device_[aliased(i) ? B_SCRATCH : i];
    info[i] = {buf.buffer, 0, buf.size};
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = set_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kBindings, writes, 0, nullptr);
}

// Grow on the device. CPU mirrors can be many ticks behind.
//
// Every buffer stays in VRAM (GpuMemory::Resident). Past the budget VMA
// would place them in system memory, and the solver reads every cell each
// substep: a 23 M-cell pour on a 6 GB card went from 0.75 s a tick to
// 10-21 s that way. So the growth is sized to what fits, and a flood that
// cannot fit stops with an error instead of crawling.
void GpuVolumeFlow::reserve(u32 bricks) {
  if (bricks <= capacity_) return;
  ZoneScopedN("GpuVolumeFlow reserve");
  ZoneValue(bricks);
  if (bricks > maxGroups_) throw std::runtime_error("GpuVolumeFlow: too many bricks for one dispatch");
  // submit() waits synchronously on fence_ before returning, so our own
  // buffers and descriptor set are already idle here; do not call
  // vkDeviceWaitIdle() on the shared device from the flood worker thread.
  const auto total = [](u32 capacity) {
    VkDeviceSize bytes = 0;
    for (u32 i = 1; i < kBindings; ++i) bytes += bindingBytes(i, capacity);
    return bytes;
  };
  // Scratch goes first and each kept buffer is replaced on its own, so the
  // peak is the new set plus the largest old buffer still to copy, not
  // both sets at once.
  VkDeviceSize largestKept = 0;
  for (u32 i = 1; i < kBindings; ++i)
    if (preserved(i)) largestKept = std::max(largestKept, device_[i].size);
  const VkDeviceSize room = deviceRoom(ctx_.allocator) + deviceBytes_;
  const VkDeviceSize usable = room > kRendererHeadroom + largestKept ? room - kRendererHeadroom - largestKept : 0;
  u32 capacity = std::min(maxGroups_, std::max(bricks, capacity_ + capacity_ / 2));
  // Near the budget, grow only as far as fits.
  if (total(capacity) > usable) capacity = std::max(bricks, u32(std::min<VkDeviceSize>(capacity, usable / total(1))));
  if (total(capacity) > usable) {
    constexpr double kMiB = 1024.0 * 1024.0;
    char text[256];
    std::snprintf(text, sizeof text,
                  "GpuVolumeFlow: %u bricks need %.0f MiB of VRAM and %.0f MiB is free; the flood stops "
                  "rather than run from system memory",
                  bricks, double(total(bricks) + largestKept + kRendererHeadroom) / kMiB, double(room) / kMiB);
    throw std::runtime_error(text);
  }
  constexpr VkBufferUsageFlags storage =
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  const auto count = [&] {
    deviceBytes_ = 0;
    for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
    deviceBytes_ += pool_.size;
  };
  const u32 copied = uploaded_;
  try {
    for (u32 i = 1; i < kBindings; ++i)
      if (!preserved(i)) destroy(device_[i]);  // aliased ones hold none
    for (u32 i = 1; i < kBindings; ++i) {
      if (!preserved(i)) continue;
      Buffer old;
      std::swap(old, device_[i]);
      try {
        make(device_[i], bindingBytes(i, capacity), storage, Memory::Resident);
      } catch (...) {
        std::swap(old, device_[i]);
        throw;
      }
      if (copied && old.buffer) {
        const auto cmd = cmds_.front();
        check(vkResetCommandBuffer(cmd, 0), "resize reset");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &begin), "resize begin");
        barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy copy{0, 0, perBrick(i) * copied};
        vkCmdCopyBuffer(cmd, old.buffer, device_[i].buffer, 1, &copy);
        check(vkEndCommandBuffer(cmd), "resize end");
        try {
          submit(1);
        } catch (...) {
          std::swap(old, device_[i]);
          destroy(old);
          throw;
        }
      }
      destroy(old);
    }
    for (u32 i = 1; i < kBindings; ++i)
      if (!preserved(i) && !shared(i)) make(device_[i], bindingBytes(i, capacity), storage, Memory::Resident);
  } catch (...) {
    // The budget moved under us (the renderer allocated meanwhile). Kept
    // buffers hold their data at either size; scratch comes back at the
    // old capacity, so the flood stays usable at the size it had.
    try {
      for (u32 i = 1; i < kBindings; ++i)
        if (!device_[i].buffer && !shared(i) && capacity_)
          make(device_[i], bindingBytes(i, capacity_), storage, Memory::Device);
    } catch (...) {
    }
    count();
    bindAll();
    throw;
  }
  count();
  ensurePool(std::max(poolSlots_, 1u)); // bound even with no reservoir
  // Uploads: near, keys, geo, bound, depth, water, u, pressure, flags, active list.
  VkDeviceSize up = 0;
  for (u32 i : {B_NEAR, B_KEYS, B_GEO, B_WATER, B_U, B_PRESSURE, B_FLAGS, B_CROSS, B_EDGE, B_ACTIVE})
    up += perBrick(i);
  up += kSlotBytes; // at most a reservoir slot each
  make(staging_, up * capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
  // Reserve just the compact transfer. Only CPU access or a dense
  // exchange warrants a larger host allocation.
  ensureReadback(summaryBytes(capacity));
  capacity_ = capacity;
  bindAll();
}

GpuFloodDraw::~GpuFloodDraw() {
  vkDestroySemaphore(device, ready, nullptr);
  destroyBuffer(allocator, buffer, allocation);
}

std::unique_ptr<GpuFloodDraw> GpuVolumeFlow::draw(const VolumeFlow& flow, vec3 focus, u32 graphicsFamily) {
  ZoneScopedN("GpuVolumeFlow surface");
  const u32 count = u32(flow.brickCount());
  if (!count || flow.gpu_ != this || count != uploaded_) return {};
  auto out = std::make_unique<GpuFloodDraw>(ctx_.device, ctx_.allocator);
  out->grid = volumeGridLayout(flow, 256, focus);
  const auto& grid = out->grid;
  if (!grid.width) return {};

  // Match volumeSurface's edge owners, plus one negative halo for
  // the four dual vertices of each quad. The solver reuploads its
  // active list before the next tick, so we can reuse that binding.
  auto* marks = static_cast<u32*>(staging_.mapped);
  std::fill_n(marks, count, 0u);
  const auto below = [&](u32 id, u32 flag) {
    for (int z = 0; z <= 1; ++z)
      for (int y = 0; y <= 1; ++y)
        for (int x = 0; x <= 1; ++x) {
          const auto n = flow.bricks_[id].near[x + 3 * (y + 3 * z)];
          if (n != VolumeFlow::none) marks[n] |= flag;
        }
  };
  // A coarser brick is never meshed (volume_surface.comp, cell()): what
  // a fine brick has no neighbour for, a coarser one may still cover.
  const bool leveled = flow.leveled();
  const auto covered = [&](u32 id, int x, int y, int z) {
    const auto& k = flow.bricks_[id].key;
    return leveled && flow.covering({k[0] + x, k[1] + y, k[2] + z}) != VolumeFlow::none;
  };
  for (u32 id = 0; id < count; ++id) {
    if (flow.bricks_[id].level > 0 || !flow.hasWater(id)) continue;
    below(id, 1);
    // An unallocated edge owner is virtual air. Its only possible
    // crossing is into an allocated positive neighbour. Delegate the
    // shared face to that neighbour, including diagonal rock extensions.
    const auto& b = flow.bricks_[id];
    if (!b.haloed) {
      for (int z = -1; z <= 0; ++z)
        for (int y = -1; y <= 0; ++y)
          for (int x = -1; x <= 0; ++x) {
            if (b.near[13+x+3*y+9*z] != VolumeFlow::none || covered(id, x, y, z)) continue;
            for (int axis = 0; axis < 3; ++axis) {
              constexpr int stride[] = {1, 3, 9};
              const u32 n = b.near[13 + x + 3*y + 9*z + stride[axis]];
              if (n != VolumeFlow::none) marks[n] |= 4u << axis;
            }
          }
    }
  }
  for (u32 id = 0; id < count; ++id)
    if (marks[id] & 1) below(id, 2);
  // Per level-0 brick, the coarser brick over each missing neighbour.
  const VkDeviceSize coverOffset = (VkDeviceSize(count) * 4 + 15) & ~VkDeviceSize(15);
  if (leveled) {
    auto* cover = reinterpret_cast<i32*>(static_cast<u8*>(staging_.mapped) + coverOffset);
    parallelFor(count, [&](size_t id) {
      const auto& b = flow.bricks_[id];
      for (int n = 0; n < 27; ++n) {
        const int x = n % 3 - 1, y = n / 3 % 3 - 1, z = n / 9 - 1;
        u32 c = VolumeFlow::none;
        if (b.level == 0 && b.near[n] == VolumeFlow::none) c = flow.covering({b.key[0] + x, b.key[1] + y, b.key[2] + z});
        cover[27 * id + n] = c == VolumeFlow::none ? -1 : i32(c);
      }
    });
  }

  // The indirect command begins at byte zero. Only the 32-byte header
  // comes back to the worker to reject overflow before publication.
  out->indexOffset = 32 + vertexBudget_ * 32;
  out->gridOffset = out->indexOffset + indexBudget_ * 4;
  const VkDeviceSize size = out->gridOffset + VkDeviceSize(grid.width) * grid.height * 4;
  if (size > maxRange_) return {};
  Buffer storage;
  try {
    make(storage, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
         VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
         VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Device, graphicsFamily);
  } catch (const std::runtime_error&) {
    destroy(storage);
    return {};
  }
  out->buffer = storage.buffer;
  out->allocation = storage.allocation;
  VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  check(vkCreateSemaphore(ctx_.device, &sem, nullptr, &out->ready), "surface semaphore");
  VkDescriptorBufferInfo info{out->buffer, 0, size};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = set_;
  write.dstBinding = kBindings;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &info;
  vkUpdateDescriptorSets(ctx_.device, 1, &write, 0, nullptr);

  struct Push {
    i32 origin[3];
    float h;
    u32 cells[3], tiles, width, vertices, indices, gridWord, leveled;
  };
  const Push push{{i32(grid.origin[0]), i32(grid.origin[1]), i32(grid.origin[2])}, float(flow.spacing()),
                  {grid.cells[0], grid.cells[1], grid.cells[2]}, grid.tiles, grid.width,
                  vertexBudget_, indexBudget_, (out->gridOffset - 32) / 4, leveled ? 1u : 0u};
  const auto cmd = cmds_.front();
  check(vkResetCommandBuffer(cmd, 0), "surface reset");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &begin), "surface begin");
  const u32 header[8] = {0, 1};
  vkCmdUpdateBuffer(cmd, out->buffer, 0, sizeof(header), header);
  vkCmdFillBuffer(cmd, out->buffer, out->gridOffset, VK_WHOLE_SIZE, 0);
  const VkBufferCopy ids{0, 0, count * sizeof(u32)};
  vkCmdCopyBuffer(cmd, staging_.buffer, device_[B_ACTIVE].buffer, 1, &ids);
  if (leveled) {
    const VkBufferCopy cover{coverOffset, 0, VkDeviceSize(count) * 27 * sizeof(i32)};
    vkCmdCopyBuffer(cmd, staging_.buffer, device_[B_EXCH].buffer, 1, &cover);
  }
  barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set_, 0, nullptr);
  vkCmdPushConstants(cmd, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
  for (const auto pipeline : surface_) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdDispatch(cmd, count, 1, 1);
    barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
  }
  const VkBufferCopy counters{0, 0, sizeof(header)};
  vkCmdCopyBuffer(cmd, out->buffer, readback_.buffer, 1, &counters);
  barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd), "surface end");
  submit(1, out->ready);
  const auto* result = static_cast<const u32*>(readback_.mapped);
  if (result[0] > indexBudget_ || result[5] > vertexBudget_) {
    indexBudget_ = std::max(indexBudget_, std::min(12u << 20, result[0] + result[0] / 2));
    vertexBudget_ = std::max(vertexBudget_, std::min(2u << 20, result[5] + result[5] / 2));
    return {};
  }
  return out;
}

void GpuVolumeFlow::releaseStorage() {
  // Called between synchronous submissions, with a complete CPU snapshot.
  for (auto& b : device_) destroy(b);
  destroy(staging_);
  destroy(readback_);
  destroy(pool_);
  capacity_ = uploaded_ = 0;
  deviceBytes_ = 0;
  // Every brick comes back as an upload: no slot, island or calm survives.
  poolSlots_ = slotsUsed_ = 0;
  slotOf_.clear();
  freeSlots_.clear();
  reservoir_.clear();
  islandOf_.clear();
  asleep_.clear();
  calm_.clear();
  mass_.clear();
}

void GpuVolumeFlow::ensureReadback(VkDeviceSize bytes) {
  if (readback_.size < bytes)
    make(readback_, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Readback);
}

void GpuVolumeFlow::download(const VolumeFlow& flow, const std::vector<u32>& ids) {
  if (ids.empty()) return;
  // Cap mapped scratch at 12 MiB even when evicting a mountain-sized
  // flood. The previous publication already owns its own immutable copy.
  constexpr size_t batch = 1024;
  if (ids.size() > batch) {
    for (size_t k = 0; k < ids.size(); k += batch)
      download(flow, {ids.begin()+k, ids.begin()+std::min(ids.size(), k+batch)});
    return;
  }
  ZoneScopedN("GpuVolumeFlow snapshot");
  ensureReadback((perBrick(B_WATER) + perBrick(B_U) + perBrick(B_PRESSURE) + perBrick(B_EDGE)) * ids.size());
  const auto cmd = cmds_.front();
  check(vkResetCommandBuffer(cmd, 0), "snapshot reset");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd, &begin), "snapshot begin");
  barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  VkDeviceSize offset = 0;
  for (u32 binding : {B_WATER, B_U, B_PRESSURE, B_EDGE}) {
    const auto stride = perBrick(binding);
    std::vector<VkBufferCopy> regions;
    for (u32 id : ids) {
      if (!regions.empty() && regions.back().srcOffset + regions.back().size == stride * id)
        regions.back().size += stride;
      else
        regions.push_back({stride * id, offset, stride});
      offset += stride;
    }
    vkCmdCopyBuffer(cmd, device_[binding].buffer, readback_.buffer, u32(regions.size()), regions.data());
  }
  barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd), "snapshot end");
  submit(1);
  lastReadbackBytes_ += offset;
  downloadedBricks_ += ids.size();
  const auto* water = static_cast<const i32*>(readback_.mapped);
  const auto* velocity = reinterpret_cast<const float*>(water + ids.size()*kCells);
  const auto* pressure = velocity + 4*ids.size()*kCells;
  const auto* edges = pressure + ids.size()*kCells;
  parallelFor(ids.size(), [&](size_t k) {
    auto& b = flow.bricks_[ids[k]];
    for (u32 c = 0; c < kCells; ++c) {
      const auto i = k*kCells + c;
      b.water[c] = double(water[i]) * kQuantum;
      for (int a = 0; a < 3; ++a) b.u[a][c] = velocity[4*i+a];
      b.age[c] = velocity[4*i+3];
      b.pressure[c] = pressure[i];
    }
    for (int a = 0; a < 3; ++a)
      for (u32 e = 0; e < 64; ++e) b.edge[a][e] = edges[k * 3 * 64 * 2 + 2 * (a * 64 + e)];
    b.deviceOnly = false;
  });
}

void GpuVolumeFlow::advance(VolumeFlow& flow, u32 ticks) {
  if (flow.set_.quantum != kQuantum)
    throw std::invalid_argument("GpuVolumeFlow needs Settings::quantum = GpuVolumeFlow::kQuantum");
  lastReadbackBytes_ = 0;
  const auto start = std::chrono::steady_clock::now();
  for (u32 t = 0; t < ticks; ++t) tick(flow);
  if (!flow.resident_) flow.syncCells();
  lastGpuMs_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void GpuVolumeFlow::tick(VolumeFlow& flow) {
  ZoneScopedN("GpuVolumeFlow tick");
  using Brick = VolumeFlow::Brick;
  auto& bricks = flow.bricks_;
  const auto& set = flow.set_;
  const double h = set.spacing, q = kQuantum;

  // The CPU's part first: halos, new bricks, classification.
  flow.stats_.liquid = 0; // also reset when no active bricks remain
  flow.allocate();
  traceResident("flood allocate");
  const u32 count = u32(bricks.size());
  ZoneValue(count);
  if (!count) return;
  reserve(count);
  traceResident("flood reserve");
  for (u32 id = uploaded_; id < count; ++id) bricks[id].dirty = true;

  // Upload the changed bricks.
  std::vector<u32> dirty;
  for (u32 id = 0; id < count; ++id)
    if (bricks[id].dirty) dirty.push_back(id);
  // Use the fastest face with a nonempty donor at the last exchange.
  const auto& gv = flow.gravity_.vector;
  const double g = flow.gravity_.toward > 0 ? flow.gravity_.toward
                                            : std::sqrt(gv[0] * gv[0] + gv[1] * gv[1] + gv[2] * gv[2]);
  const double dtMax = set.cfl * h / (flow.transportSpeed_ * 1.25 + std::sqrt(g * h) + 1e-9);
  const u32 substeps = std::max(1u, u32(std::ceil(set.tick / dtMax - 1e-9)));
  const double dt = set.tick / substeps;

  // A cold solve starts from rest's pressure, not zero (seedPressure).
  // The first substep rescales what it uploads by dt / previousDt_.
  if (flow.coldPressure_) {
    std::vector<u32> fresh;
    for (u32 id : dirty)
      if (!bricks[id].deviceOnly) fresh.push_back(id);
    flow.seedPressure(fresh, flow.previousDt_ > 0.0 ? flow.previousDt_ : dt);
  }

  // Reservoir slots. Only an upload changes whether a brick has reservoir
  // cells, so only dirty bricks gain or lose one; bricks past the end
  // (removed) give theirs back.
  for (u32 id = count; id < slotOf_.size(); ++id)
    if (slotOf_[id] >= 0) freeSlots_.push_back(slotOf_[id]);
  slotOf_.resize(count, -1);
  reservoir_.resize(count, 0);
  for (u32 id : dirty) {
    const auto& boundary = bricks[id].boundary;
    reservoir_[id] = std::any_of(boundary.begin(), boundary.end(), [](auto x) { return x != 0; });
    i32& slot = slotOf_[id];
    if (reservoir_[id] && slot < 0) {
      if (!freeSlots_.empty()) {
        slot = freeSlots_.back();
        freeSlots_.pop_back();
      } else {
        slot = i32(slotsUsed_++);
      }
    } else if (!reservoir_[id] && slot >= 0) {
      freeSlots_.push_back(slot);
      slot = -1;
    }
  }
  // A grown pool starts empty: every slot is staged again.
  const bool regrown = slotsUsed_ > poolSlots_;
  ensurePool(std::max(slotsUsed_, 1u));
  std::vector<u32> pooledIds;
  if (regrown) {
    for (u32 id = 0; id < count; ++id)
      if (slotOf_[id] >= 0) pooledIds.push_back(id);
  } else {
    for (u32 id : dirty)
      if (slotOf_[id] >= 0) pooledIds.push_back(id);
  }

  auto* staged = static_cast<u8*>(staging_.mapped);
  struct Section {
    u32 binding;
    VkDeviceSize offset;
  };
  std::vector<Section> sections;
  VkDeviceSize offset = 0;
  for (u32 binding : {B_NEAR, B_KEYS, B_GEO, B_WATER, B_U, B_PRESSURE, B_FLAGS, B_CROSS, B_EDGE}) {
    sections.push_back({binding, offset});
    offset += perBrick(binding) * dirty.size();
  }
  const VkDeviceSize poolOffset = offset;
  offset += kSlotBytes * pooledIds.size();
  const auto at = [&](u32 section, size_t k) { return staged + sections[section].offset + perBrick(sections[section].binding) * k; };
  {
    ZoneScopedN("GpuVolumeFlow stage");
    ZoneValue(dirty.size());
    parallelFor(dirty.size(), [&](size_t k) {
      Brick& b = bricks[dirty[k]];
      b.hasBound = b.hasOpenNonBound = false;
      if (!b.deviceOnly) {
        b.wetCount = 0;
        b.moving = false;
      }
      auto* near = reinterpret_cast<i32*>(at(0, k));
      for (u32 n = 0; n < 27; ++n) near[n] = b.near[n] == VolumeFlow::none ? -1 : i32(b.near[n]);
      // The brick itself, which no lookup needs: its reservoir slot.
      near[13] = slotOf_[dirty[k]];
      auto* key = reinterpret_cast<i32*>(at(1, k));
      key[0] = b.key[0], key[1] = b.key[1], key[2] = b.key[2], key[3] = b.level;
      auto* geo = reinterpret_cast<u32*>(at(2, k));
      auto* water = reinterpret_cast<i32*>(at(3, k));
      auto* u = reinterpret_cast<float*>(at(4, k));
      auto* pressure = reinterpret_cast<float*>(at(5, k));
      auto* flags = reinterpret_cast<u32*>(at(6, k));
      // Sides with no same-level brick (volume_flow.comp, Cross): finer
      // bricks by tangential halves, or the coarser brick and the quarter
      // of its side this one faces.
      auto* cross = reinterpret_cast<i32*>(at(7, k));
      for (int axis = 0; axis < 3; ++axis)
        for (int dir : {-1, 1}) {
          i32* side = cross + 4 * (axis * 2 + (dir > 0 ? 1 : 0));
          side[0] = side[1] = side[2] = side[3] = -1;
          const int ni = 13 + dir * (axis == 0 ? 1 : axis == 1 ? 3 : 9);
          if (b.near[ni] != VolumeFlow::none) continue;
          const int s = (axis + 1) % 3, t = (axis + 2) % 3;
          const i32 span = 1 << b.level, half = span >> 1;
          bool finer = false;
          if (b.level > 0)
            for (u32 q = 0; q < 4; ++q) {
              std::array<i32, 3> key = b.key;
              key[axis] += dir > 0 ? span : -half;
              key[s] += q & 1 ? half : 0;
              key[t] += q & 2 ? half : 0;
              const u32 f = flow.findAt(u8(b.level - 1), key);
              side[q] = f == VolumeFlow::none ? -1 : i32(f);
              finer = finer || f != VolumeFlow::none;
            }
          if (finer || b.level >= VolumeFlow::kMaxLevel) continue;
          std::array<i32, 3> at = b.key, ckey;
          at[axis] += dir > 0 ? span : -1;
          for (int a = 0; a < 3; ++a) ckey[a] = at[a] & ~(2 * span - 1);
          const u32 c = flow.findAt(u8(b.level + 1), ckey);
          if (c == VolumeFlow::none) continue;
          side[0] = -2 - i32(c);
          side[1] = (b.key[s] - ckey[s] >= span ? 1 : 0) | (b.key[t] - ckey[t] >= span ? 2 : 0);
        }
      auto* edges = reinterpret_cast<float*>(at(8, k));
      for (u32 c = 0; c < kCells; ++c) {
        if (b.open[c] > 0) {
          b.hasBound |= b.boundary[c] != 0;
          b.hasOpenNonBound |= !b.boundary[c];
          if (!b.deviceOnly) {
            b.wetCount += b.water[c] > 0 && !b.boundary[c];
            b.moving |= b.u[0][c] != 0 || b.u[1][c] != 0 || b.u[2][c] != 0;
          }
        }
        // VolumeFlow::geoStep values: open and x aperture, then y and z.
        geo[2 * c] = VolumeFlow::geoBits(b.open[c]) | VolumeFlow::geoBits(b.area[0][c]) << 16;
        geo[2 * c + 1] = VolumeFlow::geoBits(b.area[1][c]) | VolumeFlow::geoBits(b.area[2][c]) << 16;
        // Boundary targets are fixed between reclassifications (the
        // reservoir slot, staged below).
        const i32 units = !b.deviceOnly || b.boundary[c] ? i32(std::llround(b.water[c] / q)) : 0;
        u32 host = b.boundary[c] ? kBound : 0;
        if (flow.runoff_ && !b.boundary[c] && b.open[c] > 0 && b.level == 0) {
          if (auto key = flow.runoffKey({dirty[k], c})) {
            b.source[c] = *key;
            host |= kRunoff;
          }
        }
        if (flow.filmLifetime() > 0 && !b.boundary[c] && b.open[c] > 0 && !host && b.level == 0 &&
            flow.exposedFilm({dirty[k], c}))
          host |= kFilm;
        flags[c] = kUnanchored | host;
        if (b.deviceOnly) continue;
        water[c] = units;
        if (c < 64)
          for (int a = 0; a < 3; ++a) edges[2 * (a * 64 + c)] = float(b.edge[a][c]), edges[2 * (a * 64 + c) + 1] = 0;
        for (int a = 0; a < 3; ++a) u[4 * c + a] = float(b.u[a][c]);
        u[4 * c + 3] = b.age[c];
        pressure[c] = float(b.pressure[c]);
      }
    });
  }
  // Reservoir cells' targets and depths, by slot.
  parallelFor(pooledIds.size(), [&](size_t j) {
    const Brick& b = bricks[pooledIds[j]];
    auto* slot = reinterpret_cast<i32*>(staged + poolOffset + kSlotBytes * j);
    for (u32 c = 0; c < kCells; ++c) {
      slot[2 * c] = b.boundary[c] ? i32(std::llround(b.water[c] / q)) : 0;
      slot[2 * c + 1] = std::bit_cast<i32>(b.boundary[c] ? b.depth[c] : 0.0f);
    }
  });


  // Dispatch only bricks that can participate in flow this tick: open bricks
  // holding solver water, velocity, or reservoir cells adjacent to open
  // non-reservoir space, plus a halo of open neighbours wide enough for the
  // tick's substeps. Completely solid or dry bricks outside the halo stay idle.
  std::vector<u8> mark(count, 0);
  for (u32 id = 0; id < count; ++id) {
    const auto& b = bricks[id];
    if (b.wetCount || b.moving || (b.hasBound && b.hasOpenNonBound)) {
      mark[id] = 1;
    } else if (b.hasBound) {
      for (u32 nb : b.near) {
        if (nb != VolumeFlow::none && bricks[nb].hasOpenNonBound) {
          mark[id] = 1;
          break;
        }
      }
    }
  }
  const u32 haloRings = substeps > 6 ? 2u : 1u;
  // Bricks across a level change, which `near` does not list: over each
  // of the 26 neighbouring positions, the coarser brick, or the finer ones
  // in it. Edges and corners too, as `near` has them: water crosses a
  // brick beside a coarse one into the brick diagonal to it.
  const auto acrossLevels = [&](u32 id, auto&& visit) {
    const Brick& b = bricks[id];
    const i32 span = 1 << b.level, half = span >> 1;
    for (int dz = -1; dz <= 1; ++dz)
      for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
          if ((dx | dy | dz) == 0) continue;
          if (b.near[u32((dx + 1) + 3 * ((dy + 1) + 3 * (dz + 1)))] != VolumeFlow::none) continue;
          const std::array<i32, 3> at{b.key[0] + dx * span, b.key[1] + dy * span, b.key[2] + dz * span};
          if (b.level > 0)
            for (u32 q = 0; q < 8; ++q) {
              const std::array<i32, 3> key{at[0] + (q & 1 ? half : 0), at[1] + (q & 2 ? half : 0), at[2] + (q & 4 ? half : 0)};
              if (const u32 f = flow.findAt(u8(b.level - 1), key); f != VolumeFlow::none) visit(f);
            }
          if (b.level < VolumeFlow::kMaxLevel) {
            std::array<i32, 3> probe = at, ckey;
            for (int a = 0; a < 3; ++a) {
              const int d = a == 0 ? dx : a == 1 ? dy : dz;
              if (d < 0) probe[a] = b.key[a] - 1; // the nearest level-0 brick on that side
              ckey[a] = probe[a] & ~(2 * span - 1);
            }
            if (const u32 c = flow.findAt(u8(b.level + 1), ckey); c != VolumeFlow::none) visit(c);
          }
        }
  };
  const bool leveled = flow.leveled();
  const auto neighbours = [&](u32 id, auto&& visit) {
    for (u32 n = 0; n < 27; ++n)
      if (const u32 nb = bricks[id].near[n]; nb != VolumeFlow::none && nb != id) visit(nb);
    if (leveled) acrossLevels(id, visit);
  };

  // Islands (docs/forge-water.md#islands): bodies of water, joined through
  // neighbouring bricks, each asleep or awake as a whole. An asleep island
  // leaves the active list; its water and summary stay as its last tick
  // left them.
  const u32 sleepAfter = set.islandTicks;
  islandOf_.assign(count, VolumeFlow::none);
  asleep_.resize(count, 0);
  calm_.resize(count, 0);
  mass_.resize(count, 0);
  islandCount_ = 0;
  {
    ZoneScopedN("GpuVolumeFlow islands");
    // Union-find over bricks holding water or reservoir cells.
    std::vector<u32> parent(count);
    const auto root = [&](u32 x) {
      while (parent[x] != x) x = parent[x] = parent[parent[x]];
      return x;
    };
    const auto held = [&](u32 id) { return bricks[id].wetCount > 0 || bricks[id].hasBound; };
    for (u32 id = 0; id < count; ++id) parent[id] = id;
    for (u32 id = 0; id < count; ++id) {
      if (!held(id)) continue;
      neighbours(id, [&](u32 nb) {
        if (!held(nb)) return;
        const u32 a = root(id), b = root(nb);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
      });
    }
    std::vector<u32> label(count, VolumeFlow::none);
    for (u32 id = 0; id < count; ++id) {
      if (!held(id)) continue;
      u32& l = label[root(id)];
      if (l == VolumeFlow::none) l = islandCount_++;
      islandOf_[id] = l;
    }
    // An island sleeps when every brick of it has been calm long enough
    // and none changed on the host (a pour, an edit, a regrid).
    std::vector<u8> sleepy(islandCount_, sleepAfter > 0 ? 1 : 0);
    for (u32 id = 0; id < count; ++id)
      if (const u32 l = islandOf_[id]; l != VolumeFlow::none && (calm_[id] < sleepAfter || bricks[id].dirty)) sleepy[l] = 0;
    for (u32 id : dirty) calm_[id] = 0;
    for (u32 id = 0; id < count; ++id) {
      const u32 l = islandOf_[id];
      asleep_[id] = l != VolumeFlow::none && sleepy[l];
      if (asleep_[id]) mark[id] = 0;
    }
  }
  const auto wakeIsland = [&](u32 island, std::vector<u8>& sources) {
    for (u32 id = 0; id < count; ++id)
      if (islandOf_[id] == island) asleep_[id] = 0, calm_[id] = 0, sources[id] = 1;
  };
  // The halo is as far as awake water can reach in a tick, so an island it
  // would take in wakes first: sleeping water never borders moving water.
  std::vector<u8> sources = mark;
  for (bool woke = true; woke;) {
    woke = false;
    mark = sources;
    for (u32 ring = 0; ring < haloRings; ++ring) {
      std::vector<u8> next = mark;
      for (u32 id = 0; id < count; ++id) {
        if (!mark[id]) continue;
        neighbours(id, [&](u32 nb) {
          if (bricks[nb].hasOpenNonBound || bricks[nb].hasBound) next[nb] = 1;
        });
      }
      mark = std::move(next);
    }
    for (u32 id = 0; id < count; ++id) {
      if (!mark[id] || !asleep_[id]) continue;
      woke = true;
      wakeIsland(islandOf_[id], sources);
    }
  }
  flow.stats_.islands = islandCount_;
  flow.stats_.sleeping = 0;
  for (u32 id = 0; id < count; ++id) flow.stats_.sleeping += asleep_[id];
  std::vector<u32> active;
  active.reserve(count);
  for (u32 id = 0; id < count; ++id)
    if (mark[id]) active.push_back(id);
  const u32 activeCount = u32(active.size());
  ZoneValue(activeCount);
  // Asleep bricks' water, as their last summary had it.
  u64 asleepMass = 0;
  size_t asleepWet = 0;
  for (u32 id = 0; id < count; ++id)
    if (asleep_[id]) asleepMass += mass_[id], asleepWet += bricks[id].wetCount;
  if (!activeCount) {
    flow.gpuStored_ = double(asleepMass) * q;
    flow.gpuMax_ = flow.gpuRms_ = 0;
    flow.stats_.liquid = asleepWet;
  }
  if (activeCount == 0 && dirty.empty()) {
    flow.transportSpeed_ = 0;
    return;
  }

  const VkDeviceSize activeOffset = offset;
  if (activeCount > 0) std::memcpy(staged + activeOffset, active.data(), sizeof(u32) * activeCount);

  // A fresh upload can be just a new dry neighbour. Only an actual
  // pressure invalidation pays for a cold start. Keep the full warm
  // budget when dt changes or when the previous solve was difficult.
  const bool cold = flow.coldPressure_;
  const u32 warmCycles = !cold && flow.convergedTicks_ >= 2 && dt == flow.previousDt_
      ? kMgConvergedCycles : kMgCycles;
  const u32 firstCycles = cold ? kMgColdCycles : warmCycles;
  const u32 sorIterations = (firstCycles + (substeps - 1) * warmCycles) * (2 * kMgFineSmooth);
  Params params{};
  params.bricks = activeCount;
  params.iterations = warmCycles * (2 * kMgFineSmooth);
  params.dtScale = flow.previousDt_ > 0.0 ? float(dt / flow.previousDt_) : 1.0f;
  params.lifetime = float(flow.filmLifetime());
  params.h = float(h);
  params.dt = float(dt);
  params.drag = float(set.drag);
  params.quantum = float(q);
  for (int a = 0; a < 3; ++a) params.gravity[a] = float(flow.gravity_.vector[a]);
  params.gravity[3] = float(flow.gravity_.toward);
  // Never more than a cell per substep, whatever the safety net allows.
  params.speedLimit = float(std::min(set.speedLimit, h / dt));
  params.tolerance = float(std::max(set.tolerance, 1e-6));
  params.thetaMin = 0.01f;
  params.omega = kSorOmega;
  params.airDrag = float(flow.airDrag());
  std::memcpy(params_.mapped, &params, sizeof params);

  const u32 cmdCount = activeCount > 0 ? substeps : 1u;
  ensureCmds(cmdCount);
  {
    ZoneScopedN("GpuVolumeFlow record");
    ZoneValue(substeps);
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    for (u32 s = 0; s < cmdCount; ++s) {
      VkCommandBuffer cmd = cmds_[s];
      check(vkResetCommandBuffer(cmd, 0), "reset");
      check(vkBeginCommandBuffer(cmd, &begin), "begin");
      if (s == 0) {
        for (size_t sec = 0; sec < sections.size(); ++sec) {
          const u32 binding = sections[sec].binding;
          std::vector<VkBufferCopy> regions;
          regions.reserve(dirty.size());
          for (size_t k = 0; k < dirty.size(); ++k) {
            // Halo growth dirties neighbours' topology without changing
            // their water or warm start. Never upload a stale CPU cache.
            if (bricks[dirty[k]].deviceOnly &&
                (binding == B_WATER || binding == B_U || binding == B_PRESSURE || binding == B_EDGE)) continue;
            regions.push_back({sections[sec].offset + perBrick(binding) * k, perBrick(binding) * dirty[k], perBrick(binding)});
          }
          if (!regions.empty())
            vkCmdCopyBuffer(cmd, staging_.buffer, device_[binding].buffer, u32(regions.size()), regions.data());
        }
        if (!pooledIds.empty()) {
          std::vector<VkBufferCopy> regions(pooledIds.size());
          for (size_t j = 0; j < pooledIds.size(); ++j)
            regions[j] = {poolOffset + kSlotBytes * j, kSlotBytes * VkDeviceSize(slotOf_[pooledIds[j]]), kSlotBytes};
          vkCmdCopyBuffer(cmd, staging_.buffer, pool_.buffer, u32(regions.size()), regions.data());
        }
        if (activeCount > 0) {
          const VkBufferCopy activeCopy{activeOffset, 0, sizeof(u32) * activeCount};
          vkCmdCopyBuffer(cmd, staging_.buffer, device_[B_ACTIVE].buffer, 1, &activeCopy);
        }
        // Settling gathers from all six neighbours, and moving from their
        // outflow. Inactive bricks never run SETTLE_FIND or OUT, and the
        // scratch holds the last surface pass's samples.
        vkCmdFillBuffer(cmd, device_[B_SCRATCH].buffer, 0, perBrick(B_SCRATCH) * count, 0);
        vkCmdFillBuffer(cmd, device_[B_EXCH].buffer, 0, perBrick(B_EXCH) * count, 0);
        vkCmdFillBuffer(cmd, device_[B_STATS].buffer, 0, 28, 0);
        vkCmdFillBuffer(cmd, device_[B_CMAT].buffer, 0, perBrick(B_CMAT) * count, 0);
        vkCmdFillBuffer(cmd, device_[B_CVEC].buffer, 0, perBrick(B_CVEC) * count, 0);
        vkCmdFillBuffer(cmd, device_[B_CGRADED].buffer, 0, perBrick(B_CGRADED) * count, 0);
        barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      }
      if (activeCount > 0) {
        const auto after = [&] {
          barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        };
        const auto dispatch = [&](u32 pass, u32 slot = 0) {
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[pass]);
          vkCmdPushConstants(cmd, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof slot, &slot);
          vkCmdDispatch(cmd, activeCount, pass == P_MG_RESTRICT ? 8 : 1, 1);
          after();
        };
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set_, 0, nullptr);
        dispatch(P_ADVECT);
        dispatch(P_CLASSIFY, s == 0 ? 1u : 0u);
        const u32 anchorPasses = (!dirty.empty() && s == 0) ? kAnchorPasses : 2u;
        for (u32 k = 0; k < anchorPasses; ++k) dispatch(P_ANCHOR);
        dispatch(P_ASSEMBLE);
        // Keep the first and last sweeps pure Gauss-Seidel to damp overshoot.
        const auto rbSweep = [&](u32 pass, u32 sweeps, bool pureFirst, bool pureLast) {
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[pass]);
          const u32 groups = pass == P_MG_COARSE
              ? (activeCount + kCoarseBricksPerGroup - 1) / kCoarseBricksPerGroup : activeCount;
          for (u32 k = 0; k < sweeps; ++k) {
            const bool pure = (pureFirst && k == 0) || (pureLast && k + 1 == sweeps);
            const u32 base = pure ? 0u : 2u;
            for (u32 color = 0; color < 2; ++color) {
              const u32 slot = base | color;
              vkCmdPushConstants(cmd, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof slot, &slot);
              vkCmdDispatch(cmd, groups, 1, 1);
              after();
            }
          }
        };
        const u32 cycles = s == 0 ? firstCycles : warmCycles;
        for (u32 cyc = 0; cyc < cycles; ++cyc) {
          rbSweep(P_SOR, kMgFineSmooth, cyc == 0, false);
          dispatch(P_MG_RESTRICT);
          rbSweep(P_MG_COARSE, kMgCoarseSweeps, true, true);
          dispatch(P_MG_PROLONG);
          rbSweep(P_SOR, kMgFineSmooth, false, cyc + 1 == cycles);
        }
        // The residual before extrapolation reuses the solve's scratch.
        if (s + 1 == cmdCount) dispatch(P_MEASURE, 1);
        dispatch(P_CORRECT);
        dispatch(P_EXTRAP_INIT);
        for (u32 layer = 0; layer < 2; ++layer) {
          dispatch(P_EXTRAP_FIND);
          dispatch(P_EXTRAP_SET);
        }
        dispatch(P_SPILL);
        dispatch(P_OUT);
        dispatch(P_MOVE);
        dispatch(P_SETTLE_FIND);
        dispatch(P_SETTLE_MOVE);
        dispatch(P_EXCHANGE);
        if (s + 1 == cmdCount) {
          dispatch(P_MEASURE);
          if (flow.runoff_ || flow.filmLifetime() > 0) dispatch(P_EXCHANGE, substeps);
          dispatch(P_SUMMARY);
          barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_TRANSFER_READ_BIT);
          const VkBufferCopy statCopy{0, 0, summaryBytes(activeCount)};
          vkCmdCopyBuffer(cmd, device_[B_STATS].buffer, readback_.buffer, 1, &statCopy);
          barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                  VK_ACCESS_HOST_READ_BIT);
        }
      }
      check(vkEndCommandBuffer(cmd), "end");
    }
  }
  submit(cmdCount);
  for (u32 id : dirty) bricks[id].dirty = false;
  uploaded_ = count;
  if (activeCount == 0) {
    flow.transportSpeed_ = 0;
    return;
  }

  ZoneNamedN(summaryZone, "GpuVolumeFlow summaries", true);
  lastReadbackBytes_ += summaryBytes(activeCount);
  const auto* stats = static_cast<const u32*>(readback_.mapped);
  const u32 events = stats[4];
  flow.dispersed_ += double((u64(stats[6]) << 32) | stats[5]) * q;
  double mass = 0, energy = 0;
  flow.gpuMax_ = 0;
  // Each awake island's motion this tick (Settings::islandTicks).
  std::vector<IslandMotion> motion(islandCount_);
  for (u32 k = 0; k < activeCount; ++k) {
    Brick& b = bricks[active[k]];
    const auto* row = stats + 7 + 6*k;
    const u64 units = (u64(row[1]) << 32) | row[0];
    mass += double(units);
    if (const u32 island = islandOf_[active[k]]; island != VolumeFlow::none) {
      auto& m = motion[island];
      m.peak = std::max(m.peak, double(std::bit_cast<float>(row[4])));
      m.energy += std::bit_cast<float>(row[5]);
      m.mass += double(units);
      m.drift += double(units) - double(mass_[active[k]]);
    }
    mass_[active[k]] = units;
    b.wetCount = row[2];
    b.moving = (row[3] & 1u) != 0;
    b.gpuSettled = (row[3] & 2u) == 0;
    b.gpuCore = (row[3] & 6u) == 0;
    b.deviceOnly = true;
    flow.stats_.liquid += b.wetCount;
    if (const double peak = std::bit_cast<float>(row[4]); peak > flow.gpuMax_) {
      flow.gpuMax_ = peak;
      const double side = VolumeFlow::side * h * double(1 << b.level);
      for (int a = 0; a < 3; ++a) flow.fastestAt_[size_t(a)] = (b.key[size_t(a)] * VolumeFlow::side * h) + 0.5 * side;
    }
    energy += std::bit_cast<float>(row[5]);
  }
  flow.gpuRms_ = mass > 0 ? std::sqrt(energy / mass) : 0;
  flow.gpuStored_ = (mass + double(asleepMass)) * q;
  flow.stats_.liquid += asleepWet;
  // Calm awake islands count up; any motion starts them over.
  for (u32 id = 0; id < count; ++id) {
    const u32 l = islandOf_[id];
    if (l == VolumeFlow::none || asleep_[id]) continue;
    const auto& m = motion[l];
    const bool still = m.peak < set.islandPeak && (m.mass <= 0 || std::sqrt(m.energy / m.mass) < set.islandRms) &&
                       std::abs(m.drift) <= set.islandDrift * m.mass + 64;
    calm_[id] = still ? u16(std::min<u32>(calm_[id] + 1u, 0xFFFFu)) : u16(0);
  }
  flow.summarized_ = true;
  flow.transportSpeed_ = std::bit_cast<float>(stats[3]);
  const double error = std::bit_cast<float>(stats[1]);
  const double rhs = std::bit_cast<float>(stats[2]);
  const double residual = error / std::max(rhs, 1e-12);
  // Require both relative convergence and a small absolute flux error.
  // A single large RHS at a reservoir must not mask a poor local solve.
  const bool converged = residual < 1e-4 && error < 1e-3 * h && !stats[0];
  flow.convergedTicks_ = converged ? (cold ? 1u : std::min(flow.convergedTicks_ + 1, 2u)) : 0u;
  flow.coldPressure_ = false;
  flow.previousDt_ = dt;
  auto& st = flow.stats_;
  st.substeps += substeps;
  st.limited += stats[0];
  st.iterations += sorIterations;
  st.residual = std::max(st.residual, residual);

  const auto trade = [&](u32 i, i32 units) {
    const double amount = double(units) * q;
    flow.exchange_[bricks[i / kCells].source[i % kCells]] += amount;
    flow.exchanged_ += amount;
  };
  if (events <= activeCount * 8) {
    const auto* list = stats + 7 + 6*activeCount;
    for (u32 i = 0; i < events; ++i) trade(list[2*i], std::bit_cast<i32>(list[2*i+1]));
  } else {
    // A broad spill may exceed the compact list. Recover every trade
    // from the original signed field without downloading the solver.
    ensureReadback(perBrick(B_EXCH) * count);
    const auto cmd = cmds_.front();
    check(vkResetCommandBuffer(cmd, 0), "exchange reset");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd, &begin), "exchange begin");
    const VkBufferCopy copy{0, 0, perBrick(B_EXCH)*count};
    vkCmdCopyBuffer(cmd, device_[B_EXCH].buffer, readback_.buffer, 1, &copy);
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    check(vkEndCommandBuffer(cmd), "exchange end");
    submit(1);
    lastReadbackBytes_ += copy.size;
    const auto* amounts = static_cast<const i32*>(readback_.mapped);
    for (u32 i = 0; i < count*kCells; ++i)
      if (amounts[i] < 0 || (amounts[i] && bricks[i/kCells].boundary[i%kCells])) trade(i, amounts[i]);
  }
}

} // namespace cms
