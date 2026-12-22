#include "voxel/cms/gpu_layered_flow.hpp"
#include "voxel/cms/parallel.hpp"
#include "spv/layered_flow.h"
#include "spv/layered_mesh.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

namespace cms {
namespace {

enum Pass : u32 {
  P_HEAD = 0,
  P_FLUX = 1,
  P_SCALE = 2,
  P_ADVECT = 3,
  P_SUMMARY = 4,
  P_SEAM_FLUX = 5,
  P_SEAM_ADVECT = 6,
};

enum Binding : u32 {
  B_META = 1,
  B_AREA = 2,
  B_LAYER_GEO = 3,
  B_LAYER_STATE = 4,
  B_BOUNDARY = 5,
  B_PORTAL_GEO = 6,
  B_PORTAL_FLUX = 7,
  B_ACTIVE = 8,
  B_SUMMARY = 9,
  B_PORTAL_PREV = 10, // the fluxes at the start of a substep (momentum advection)
  B_DROPS = 11,
  B_SEAMS = 12,
};

struct GpuSeamPortal {
  u32 ids[4];   // tileA, tileB, colA | (colB<<16), layerA | (layerB<<4) | (flags<<8) | (color<<16)
  float geom[4];  // sillY, lintelY, aperture, fluxQ
  float extra[4]; // spacing, uintBitsToFloat(portalId), 0, 0
};
static_assert(sizeof(GpuSeamPortal) == 48);

struct GpuPush {
  u32 substep;
  u32 seamStart;
  u32 seamEnd;
};
static_assert(sizeof(GpuPush) == 12);

// layered_mesh.comp's MeshParams (std140; all scalars and 4-vectors).
struct GpuMeshParams {
  u32 wetTiles, vertexBudget, indexBudget, indexWord;
  u32 gridWord, gridWidth, walls, planet;
  i32 gridOrigin[4];
  u32 gridCells[4];
  float spacing, quantum, radius;
  u32 faceCells;
  float eye[4]; // xyz: LOD centre, w: full-detail distance (0: no LOD)
  float gridCell[4]; // x: optical map cell (m), y: its log2 in columns
  float mapC[4];     // planet map: centre, datum radius
  float mapT1[4], mapT2[4]; // its unit tangent axes
};
static_assert(sizeof(GpuMeshParams) == 160);

constexpr u32 kMeshBindings = 9; // 0: params, 1..6: solver buffers, 7: wet list, 8: publication

constexpr u32 kCols = LayeredFlow::kTileCols;
constexpr u32 kLayers = kCols * LayeredFlow::kMaxLayers;
constexpr u32 kPortals = 2 * kCols * LayeredFlow::kMaxPortals;

struct GpuTileMeta {
  i32 near[4];
  i32 key[4];
  float metric[4]; // spacing, colArea, ox, oz
};
static_assert(sizeof(GpuTileMeta) == 48);

struct GpuDropEvent {
  float posQ[4];
  float velSrc[4];
};
static_assert(sizeof(GpuDropEvent) == 32);

struct GpuParams {
  u32 activeTiles, substeps, emitDrops, maxDrops;
  float dt, gravity, drag, manning2;
  float alpha, delta, dropThreshold, orificeCd;
  float speedLimit, quantum, invQuantum;
  u32 totalTiles;
  float maxWaveBudget, filmRate, filmDepth, filmSpeed;
  u32 advect, pad0, pad1, pad2;
};
static_assert(sizeof(GpuParams) == 96);

VkDeviceSize perTile(u32 b) {
  switch (b) {
    case B_META:        return sizeof(GpuTileMeta);
    case B_AREA:        return VkDeviceSize(kCols) * sizeof(float);
    case B_LAYER_GEO:   return VkDeviceSize(kLayers) * 16;
    case B_LAYER_STATE: return VkDeviceSize(kLayers) * 16;
    case B_BOUNDARY:    return VkDeviceSize(kLayers) * 16;
    case B_PORTAL_GEO:  return VkDeviceSize(kPortals) * 16;
    case B_PORTAL_FLUX: return VkDeviceSize(kPortals) * 4;
    case B_ACTIVE:      return 2 * sizeof(u32); // activeList[] + awakeFlag[]
    case B_SUMMARY:     return 8 * sizeof(u32);
    case B_PORTAL_PREV: return VkDeviceSize(kPortals) * 4;
    default:            return 0;
  }
}

bool preserved(u32 b) {
  return b >= B_META && b <= B_PORTAL_FLUX;
}

VkDeviceSize summaryBytes(u32 tiles) { return (8 + 8 * VkDeviceSize(tiles)) * sizeof(u32); }

void check(VkResult r, const char* what) {
  if (r != VK_SUCCESS)
    throw std::runtime_error(std::string("GpuLayeredFlow: ") + what + " failed (" + std::to_string(r) + ")");
}

void barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags srcAccess,
             VkPipelineStageFlags dst, VkAccessFlags dstAccess) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = srcAccess;
  mb.dstAccessMask = dstAccess;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

} // namespace

GpuLayeredFlow::GpuLayeredFlow(const ComputeContext& ctx, u32 maxDrops)
    : ctx_(ctx), maxDrops_(std::max(maxDrops, 1u)) {
  VkDescriptorSetLayoutBinding b[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = kBindings;
  li.pBindings = b;
  check(vkCreateDescriptorSetLayout(ctx_.device, &li, nullptr, &setLayout_), "set layout");

  const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GpuPush)};
  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &setLayout_;
  pl.pushConstantRangeCount = 1;
  pl.pPushConstantRanges = &push;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &pipeLayout_), "pipeline layout");

  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = sizeof(cms_layered_flow_spv);
  mi.pCode = cms_layered_flow_spv;
  VkShaderModule mod = VK_NULL_HANDLE;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &mod), "shader module");

  constexpr VkSpecializationMapEntry entry{0, 0, sizeof(u32)};
  for (u32 pass = 0; pass < kPasses; ++pass) {
    VkSpecializationInfo spec{1, &entry, sizeof(pass), &pass};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = pipeLayout_;
    const VkResult r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &passes_[pass]);
    if (r != VK_SUCCESS) vkDestroyShaderModule(ctx_.device, mod, nullptr);
    check(r, "pipeline");
  }
  vkDestroyShaderModule(ctx_.device, mod, nullptr);

  const VkDescriptorPoolSize sizes[2] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBindings - 1},
  };
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 1;
  dp.poolSizeCount = 2;
  dp.pPoolSizes = sizes;
  check(vkCreateDescriptorPool(ctx_.device, &dp, nullptr, &descPool_), "desc pool");

  VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  da.descriptorPool = descPool_;
  da.descriptorSetCount = 1;
  da.pSetLayouts = &setLayout_;
  check(vkAllocateDescriptorSets(ctx_.device, &da, &set_), "alloc desc set");

  VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cp.queueFamilyIndex = ctx_.queueFamily;
  check(vkCreateCommandPool(ctx_.device, &cp, nullptr, &cmdPool_), "cmd pool");

  VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ca.commandPool = cmdPool_;
  ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ca.commandBufferCount = 1;
  check(vkAllocateCommandBuffers(ctx_.device, &ca, &cmd_), "alloc cmd");

  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  check(vkCreateFence(ctx_.device, &fi, nullptr, &fence_), "fence");

  make(params_, sizeof(GpuParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
  make(device_[B_DROPS], VkDeviceSize(maxDrops_) * sizeof(GpuDropEvent),
       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Resident);
  make(device_[B_SEAMS], sizeof(GpuSeamPortal),
       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Resident);
  seamCapacity_ = 1;
  initMesh();
}

void GpuLayeredFlow::initMesh() {
  if (ctx_.physical) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx_.physical, &props);
    maxRange_ = props.limits.maxStorageBufferRange;
  }
  VkDescriptorSetLayoutBinding b[kMeshBindings]{};
  for (u32 i = 0; i < kMeshBindings; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = kMeshBindings;
  li.pBindings = b;
  check(vkCreateDescriptorSetLayout(ctx_.device, &li, nullptr, &meshSetLayout_), "mesh set layout");

  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &meshSetLayout_;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &meshPipeLayout_), "mesh pipeline layout");

  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = sizeof(cms_layered_mesh_spv);
  mi.pCode = cms_layered_mesh_spv;
  VkShaderModule mod = VK_NULL_HANDLE;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &mod), "mesh shader module");
  constexpr VkSpecializationMapEntry entry{0, 0, sizeof(u32)};
  for (u32 pass = 0; pass < 3; ++pass) {
    VkSpecializationInfo spec{1, &entry, sizeof(pass), &pass};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = meshPipeLayout_;
    const VkResult r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &meshPasses_[pass]);
    if (r != VK_SUCCESS) vkDestroyShaderModule(ctx_.device, mod, nullptr);
    check(r, "mesh pipeline");
  }
  vkDestroyShaderModule(ctx_.device, mod, nullptr);

  const VkDescriptorPoolSize sizes[2] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMeshBindings - 1},
  };
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 1;
  dp.poolSizeCount = 2;
  dp.pPoolSizes = sizes;
  check(vkCreateDescriptorPool(ctx_.device, &dp, nullptr, &meshPool_), "mesh desc pool");
  VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  da.descriptorPool = meshPool_;
  da.descriptorSetCount = 1;
  da.pSetLayouts = &meshSetLayout_;
  check(vkAllocateDescriptorSets(ctx_.device, &da, &meshSet_), "mesh desc set");
  make(meshParams_, sizeof(GpuMeshParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
}

GpuLayeredFlow::~GpuLayeredFlow() {
  if (!ctx_.device) return;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    vkQueueWaitIdle(ctx_.queue);
  }
  releaseStorage();
  destroy(meshParams_);
  destroy(meshList_);
  for (VkPipeline p : meshPasses_) vkDestroyPipeline(ctx_.device, p, nullptr);
  vkDestroyDescriptorPool(ctx_.device, meshPool_, nullptr);
  vkDestroyPipelineLayout(ctx_.device, meshPipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, meshSetLayout_, nullptr);
  destroy(device_[B_SEAMS]);
  destroy(device_[B_DROPS]);
  destroy(params_);
  vkDestroyFence(ctx_.device, fence_, nullptr);
  vkDestroyCommandPool(ctx_.device, cmdPool_, nullptr);
  vkDestroyDescriptorPool(ctx_.device, descPool_, nullptr);
  for (VkPipeline p : passes_) vkDestroyPipeline(ctx_.device, p, nullptr);
  vkDestroyPipelineLayout(ctx_.device, pipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, setLayout_, nullptr);
}

void GpuLayeredFlow::make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory mem) {
  createBuffer(ctx_, b, std::max<VkDeviceSize>(bytes, 64), usage, mem, "GpuLayeredFlow");
}

void GpuLayeredFlow::destroy(Buffer& b) { destroyBuffer(ctx_, b); }

void GpuLayeredFlow::releaseStorage() {
  for (u32 i = 1; i < B_DROPS; ++i) destroy(device_[i]);
  destroy(staging_);
  destroy(readback_);
  capacity_ = uploaded_ = 0;
  deviceBytes_ = device_[B_DROPS].size + device_[B_SEAMS].size;
}

void GpuLayeredFlow::ensureSeams(u32 seamCount) {
  if (seamCount <= seamCapacity_) return;
  const u32 newCap = std::max(seamCount, seamCapacity_ * 2u);
  destroy(device_[B_SEAMS]);
  make(device_[B_SEAMS], VkDeviceSize(newCap) * sizeof(GpuSeamPortal),
       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Resident);
  seamCapacity_ = newCap;
  deviceBytes_ = 0;
  for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
  if (capacity_ > 0) bindAll();
}

void GpuLayeredFlow::ensureStaging(VkDeviceSize bytes) {
  if (staging_.size >= bytes) return;
  const VkDeviceSize want = std::max(bytes, staging_.size + staging_.size / 2);
  make(staging_, want, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
}

void GpuLayeredFlow::ensureReadback(VkDeviceSize bytes) {
  if (readback_.size >= bytes) return;
  const VkDeviceSize want = std::max(bytes, readback_.size + readback_.size / 2);
  make(readback_, want, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Readback);
}

void GpuLayeredFlow::bindAll() {
  VkDescriptorBufferInfo info[kBindings]{};
  VkWriteDescriptorSet writes[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    const Buffer& buf = i == 0 ? params_ : device_[i];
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

void GpuLayeredFlow::submit(VkCommandBuffer cmd) {
  check(vkResetFences(ctx_.device, 1, &fence_), "reset fence");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    check(vkQueueSubmit(ctx_.queue, 1, &si, fence_), "submit");
  }
  check(vkWaitForFences(ctx_.device, 1, &fence_, VK_TRUE, ~0ull), "wait fence");
}

void GpuLayeredFlow::submitSignal(VkCommandBuffer cmd, VkSemaphore signal) {
  check(vkResetFences(ctx_.device, 1, &fence_), "reset fence");
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &signal;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    check(vkQueueSubmit(ctx_.queue, 1, &si, fence_), "submit");
  }
  check(vkWaitForFences(ctx_.device, 1, &fence_, VK_TRUE, ~0ull), "wait fence");
}

void GpuLayeredFlow::reserve(u32 tileCount) {
  if (tileCount <= capacity_) return;
  // An eighth to spare (at least 64 tiles). A tile is about 100 KiB of VRAM,
  // so growing by half left up to 200 MiB idle on a million columns.
  const u32 cap = tileCount + std::max(64u, tileCount / 8u);
  constexpr VkBufferUsageFlags storage =
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

  const u32 copied = uploaded_;
  for (u32 i = 1; i < B_DROPS; ++i) {
    const VkDeviceSize bytes = (i == B_SUMMARY) ? summaryBytes(cap) : perTile(i) * cap;
    Buffer old;
    std::swap(old, device_[i]);
    make(device_[i], bytes, storage, Memory::Resident);
    if (copied && old.buffer && preserved(i)) {
      check(vkResetCommandBuffer(cmd_, 0), "resize reset");
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(vkBeginCommandBuffer(cmd_, &bi), "resize begin");
      const VkBufferCopy cp{0, 0, perTile(i) * copied};
      vkCmdCopyBuffer(cmd_, old.buffer, device_[i].buffer, 1, &cp);
      check(vkEndCommandBuffer(cmd_), "resize end");
      submit(cmd_);
    }
    destroy(old);
  }
  capacity_ = cap;
  deviceBytes_ = 0;
  for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
  ensureReadback(summaryBytes(cap));
  bindAll();
}

void GpuLayeredFlow::download(const LayeredFlow& flow, const std::vector<u32>& tileIds) {
  if (tileIds.empty()) return;
  constexpr size_t kBatch = 512;
  if (tileIds.size() > kBatch) {
    for (size_t k = 0; k < tileIds.size(); k += kBatch)
      download(flow, {tileIds.begin() + k, tileIds.begin() + std::min(tileIds.size(), k + kBatch)});
    return;
  }

  const VkDeviceSize sState = perTile(B_LAYER_STATE);
  const VkDeviceSize sFlux = perTile(B_PORTAL_FLUX);
  const VkDeviceSize total = (sState + sFlux) * tileIds.size();
  ensureReadback(total);

  check(vkResetCommandBuffer(cmd_, 0), "dl reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "dl begin");

  barrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

  VkDeviceSize off = 0;
  for (u32 binding : {B_LAYER_STATE, B_PORTAL_FLUX}) {
    const VkDeviceSize stride = perTile(binding);
    std::vector<VkBufferCopy> regs;
    regs.reserve(tileIds.size());
    for (u32 id : tileIds) {
      if (!regs.empty() && regs.back().srcOffset + regs.back().size == stride * id)
        regs.back().size += stride;
      else
        regs.push_back({stride * id, off, stride});
      off += stride;
    }
    vkCmdCopyBuffer(cmd_, device_[binding].buffer, readback_.buffer, u32(regs.size()), regs.data());
  }
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd_), "dl end");
  submit(cmd_);
  lastReadbackBytes_ += off;

  const auto* base = static_cast<const u8*>(readback_.mapped);
  const auto* states = reinterpret_cast<const u32*>(base);
  const auto* fluxes = reinterpret_cast<const float*>(base + sState * tileIds.size());

  parallelFor(tileIds.size(), [&](size_t idx) {
    auto& t = flow.tiles_[tileIds[idx]];
    // Valid layers and portals fill a prefix of each column's slots
    // (extractColumn, rebuildPortalsRange), and the GPU leaves the rest
    // untouched: stop at the first invalid slot. Most columns have one layer
    // and one portal per axis, and writing all four of each was most of this
    // copy's cost, being memory-bound on the CPU-side tile structs.
    const u32* st = states + idx * kLayers * 4;
    for (u32 c = 0; c < kCols; ++c) {
      for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
        const u32 i = c * LayeredFlow::kMaxLayers + k;
        auto& L = t.layers[i];
        if (!(L.flags & LayeredFlow::kLayerValid)) break;
        L.waterQ = (u64(st[4 * i + 1]) << 32) | u64(st[4 * i + 0]);
        L.head = std::bit_cast<float>(st[4 * i + 2]);
        L.outScale = std::bit_cast<float>(st[4 * i + 3]);
      }
    }
    const float* fl = fluxes + idx * kPortals;
    for (u32 edge = 0; edge < 2 * kCols; ++edge) {
      for (u32 p = 0; p < LayeredFlow::kMaxPortals; ++p) {
        const u32 i = edge * LayeredFlow::kMaxPortals + p;
        auto& P = t.portals[i];
        if (!(P.flags & LayeredFlow::kPortalValid)) break;
        P.fluxQ = fl[i];
      }
    }
    t.deviceOnly = false;
    t.cpuHadWater = t.hasWater;
  });
}

void GpuLayeredFlow::advance(LayeredFlow& flow, u32 ticks) {
  lastReadbackBytes_ = 0;
  const auto start = std::chrono::steady_clock::now();
  u32 totalSubsteps = 0;
  for (u32 i = 0; i < ticks; ++i) {
    tick(flow);
    totalSubsteps += flow.stats_.substeps;
    flow.updateLiveLakes();
  }
  if (!flow.resident_) flow.syncToCpu();
  lastGpuMs_ = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
  flow.stats_.substeps = totalSubsteps;
  flow.stats_.lastTickMs = lastGpuMs_ / float(std::max(ticks, 1u));
}

// Choose how many substeps apart each active tile runs (its stride, a power
// of two), raise `substeps` to a multiple of the largest, order the tiles
// fastest first and store the strides in their awake flags.
void GpuLayeredFlow::planLocalSteps(const LayeredFlow& flow, std::vector<u32>& active, std::vector<u32>& awakeFlags,
                                    u32& substeps, std::array<u32, kStrides>& runCount) const {
  // What each tile needs on its own: from last tick's fastest wave there, a
  // quarter to spare. Water the CPU has touched since has no such measure.
  std::vector<u8> own(flow.tiles_.size(), 1u);
  for (u32 id : active) {
    const auto& t = flow.tiles_[id];
    own[id] = u8(t.dirtyState || t.dirtyGeo || !(t.wave > 0.0f) ? substeps
                                                                : std::min(substeps, flow.substepsFor(1.25 * t.wave)));
  }
  // And its neighbours': a wave crosses less than a tile in a tick.
  std::vector<u8> need = own;
  for (u32 id : active)
    for (u32 nb : flow.tiles_[id].near)
      if (nb != LayeredFlow::kNone) need[id] = std::max(need[id], own[nb]);
  for (const auto& S : flow.seams_) {
    if (S.tileA >= own.size() || S.tileB >= own.size()) continue;
    need[S.tileA] = std::max(need[S.tileA], own[S.tileB]);
    need[S.tileB] = std::max(need[S.tileB], own[S.tileA]);
  }

  std::array<u32, LayeredFlow::kMaxSubsteps + 1> tilesNeeding{};
  for (u32 id : active) ++tilesNeeding[need[id]];
  const auto strideFor = [](u32 steps, u32 needed, u32 maxLog) {
    u32 k = 0;
    while (k < maxLog && (steps >> (k + 1)) >= needed) ++k;
    return k;
  };
  // A larger largest stride rounds the fast tiles' substeps up: take the
  // cheapest. A substep is worth about 16 tiles in dispatches and barriers.
  u32 bestSteps = substeps, bestLog = 0;
  u64 bestCost = u64(active.size() + 16) * substeps;
  for (u32 k = 1; k < kStrides; ++k) {
    const u32 steps = (substeps + (1u << k) - 1u) >> k << k;
    if (steps > LayeredFlow::kMaxSubsteps) break;
    u64 cost = 16u * steps;
    for (u32 n = 1; n <= LayeredFlow::kMaxSubsteps; ++n)
      cost += u64(tilesNeeding[n]) * (steps >> strideFor(steps, n, k));
    if (cost < bestCost) bestCost = cost, bestSteps = steps, bestLog = k;
  }
  if (!bestLog) return;
  substeps = bestSteps;

  std::array<std::vector<u32>, kStrides> byStride;
  for (u32 id : active) byStride[strideFor(substeps, need[id], bestLog)].push_back(id);
  active.clear();
  for (u32 k = 0; k < kStrides; ++k) {
    for (u32 id : byStride[k]) {
      active.push_back(id);
      awakeFlags[id] = u32(active.size()) | (k << kStrideShift);
    }
    runCount[k] = u32(active.size());
  }
}

void GpuLayeredFlow::tick(LayeredFlow& flow) {
  flow.ensureHalos();
  const u32 count = u32(flow.tiles_.size());
  if (!count) return;
  reserve(count);

  std::vector<u32> dirtyGeo, dirtyState, dirtyFlux, active;
  std::vector<u32> awakeFlags(count, 0u);
  dirtyGeo.reserve(count);
  dirtyState.reserve(count);
  dirtyFlux.reserve(count);
  active.reserve(count);

  u64 asleepMassQ = 0;
  size_t asleepWet = 0;
  size_t sleepingCount = 0;
  for (u32 id = 0; id < count; ++id) {
    auto& t = flow.tiles_[id];
    if (id >= uploaded_) {
      t.dirtyGeo = true;
      t.dirtyState = true;
      t.dirtyFlux = true;
    }
    if (t.dirtyGeo) dirtyGeo.push_back(id);
    if (t.dirtyState && !t.deviceOnly) dirtyState.push_back(id);
    if (t.dirtyFlux) dirtyFlux.push_back(id);
    if (t.awake) {
      awakeFlags[id] = u32(active.size()) + 1u; // 0 = sleeping, activeIdx+1 = awake slot
      active.push_back(id);
    } else {
      ++sleepingCount;
      asleepMassQ += t.cachedMassQ;
      asleepWet += t.cachedWetCols;
    }
  }

  const u32 activeCount = u32(active.size());
  if (!activeCount && dirtyGeo.empty() && dirtyState.empty() && dirtyFlux.empty()) {
    flow.stats_.tiles = count;
    flow.stats_.activeTiles = 0;
    flow.stats_.sleepingTiles = sleepingCount;
    flow.stats_.wetColumns = asleepWet;
    flow.stats_.substeps = 0;
    flow.stats_.maxSpeed = 0.0;
    flow.gpuStoredQ_ = asleepMassQ;
    flow.summarized_ = true;
    return;
  }

  // Compute CFL substeps from last tick's max wave speed (or cold estimate).
  const auto& set = flow.set_;
  const double maxWaveBudget = set.cfl * set.spacing / (set.tick / double(LayeredFlow::kMaxSubsteps));
  double cMax = flow.lastWaveSpeed_;
  if (cMax <= 0.0) {
    double maxD = 1.0, maxRoofH = 0.0;
    for (u32 id : active) {
      const auto& t = flow.tiles_[id];
      for (u32 c = 0; c < kCols; ++c)
        for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
          const auto& L = t.layers[c * LayeredFlow::kMaxLayers + k];
          if (!(L.flags & LayeredFlow::kLayerValid)) continue;
          const double d = double(L.waterQ) * LayeredFlow::kQuantum / double(t.area[c]);
          maxD = std::max(maxD, d);
          if ((L.flags & LayeredFlow::kLayerRoofed) && (t.hasWater || t.hasBoundary))
            maxRoofH = std::max(maxRoofH, double(L.ceilY) - double(L.floorY));
        }
    }
    const double aEff = LayeredFlow::effectiveAlpha(maxRoofH, set.preissmannAlpha, set.gravity, maxWaveBudget);
    cMax = std::max(std::sqrt(set.gravity * maxD),
                    maxRoofH > 0.0 ? std::sqrt(set.gravity * maxRoofH / aEff) : 0.0);
  }
  const double dtMax = set.cfl * set.spacing / std::max(cMax, 1.0);
  u32 substeps = std::clamp(u32(std::ceil(set.tick / dtMax - 1e-9)), 1u, LayeredFlow::kMaxSubsteps);
  // Active tiles that run on a substep divisible by 1 << k, and no higher
  // power: the first runCount[k] of the list.
  std::array<u32, kStrides> runCount;
  runCount.fill(activeCount);
  if (set.localSteps && substeps > 1) planLocalSteps(flow, active, awakeFlags, substeps, runCount);
  const double dt = set.tick / double(substeps);

  const u32 seamCount = u32(flow.seams_.size());
  const bool uploadSeams = flow.dirtySeams_ && seamCount > 0;
  if (uploadSeams) ensureSeams(seamCount);

  // Stage dirty uploads + active list + per-tile awake flags + optional dirty cross-face seams.
  const VkDeviceSize geoBytes =
      (perTile(B_META) + perTile(B_AREA) + perTile(B_LAYER_GEO) + perTile(B_PORTAL_GEO) + perTile(B_BOUNDARY)) *
      dirtyGeo.size();
  const VkDeviceSize stateBytes = perTile(B_LAYER_STATE) * dirtyState.size();
  const VkDeviceSize fluxBytes = perTile(B_PORTAL_FLUX) * dirtyFlux.size();
  const VkDeviceSize activeBufBytes = VkDeviceSize(2 * count) * sizeof(u32);
  const VkDeviceSize seamBytes = uploadSeams ? VkDeviceSize(seamCount) * sizeof(GpuSeamPortal) : 0;
  ensureStaging(geoBytes + stateBytes + fluxBytes + activeBufBytes + seamBytes + 64);

  auto* staged = static_cast<u8*>(staging_.mapped);
  VkDeviceSize off = 0;
  const VkDeviceSize offMeta = off;       off += perTile(B_META) * dirtyGeo.size();
  const VkDeviceSize offArea = off;       off += perTile(B_AREA) * dirtyGeo.size();
  const VkDeviceSize offLGeo = off;       off += perTile(B_LAYER_GEO) * dirtyGeo.size();
  const VkDeviceSize offPGeo = off;       off += perTile(B_PORTAL_GEO) * dirtyGeo.size();
  const VkDeviceSize offBound = off;      off += perTile(B_BOUNDARY) * dirtyGeo.size();
  const VkDeviceSize offLState = off;     off += stateBytes;
  const VkDeviceSize offPFlux = off;      off += fluxBytes;
  const VkDeviceSize offActive = off;     off += activeBufBytes;
  const VkDeviceSize offSeams = off;

  parallelFor(dirtyGeo.size(), [&](size_t idx) {
    const auto& t = flow.tiles_[dirtyGeo[idx]];
    auto* m = reinterpret_cast<GpuTileMeta*>(staged + offMeta + idx * sizeof(GpuTileMeta));
    for (u32 s = 0; s < 4; ++s) m->near[s] = t.near[s] == LayeredFlow::kNone ? -1 : i32(t.near[s]);
    m->key[0] = t.key.face;
    m->key[1] = t.key.tx;
    m->key[2] = t.key.tz;
    m->key[3] = t.key.level | (t.stream ? 0x10000 : 0);
    m->metric[0] = float(t.spacing);
    m->metric[1] = float(t.colArea);
    m->metric[2] = float(double(t.key.tx * LayeredFlow::kTileSide) * t.spacing);
    m->metric[3] = float(double(t.key.tz * LayeredFlow::kTileSide) * t.spacing);

    std::memcpy(staged + offArea + idx * perTile(B_AREA), t.area.data(), perTile(B_AREA));

    auto* lg = reinterpret_cast<float*>(staged + offLGeo + idx * perTile(B_LAYER_GEO));
    auto* bi = reinterpret_cast<u32*>(staged + offBound + idx * perTile(B_BOUNDARY));
    for (u32 i = 0; i < kLayers; ++i) {
      const auto& L = t.layers[i];
      lg[4 * i + 0] = L.floorY;
      lg[4 * i + 1] = L.ceilY;
      lg[4 * i + 2] = L.boundaryHead;
      lg[4 * i + 3] = std::bit_cast<float>(L.flags);
      bi[4 * i + 0] = u32(L.boundaryTargetQ & 0xFFFFFFFFull);
      bi[4 * i + 1] = u32(L.boundaryTargetQ >> 32);
      bi[4 * i + 2] = 0;
      bi[4 * i + 3] = 0;
    }

    auto* pg = reinterpret_cast<float*>(staged + offPGeo + idx * perTile(B_PORTAL_GEO));
    for (u32 i = 0; i < kPortals; ++i) {
      const auto& P = t.portals[i];
      pg[4 * i + 0] = P.sillY;
      pg[4 * i + 1] = P.lintelY;
      pg[4 * i + 2] = P.aperture;
      const u32 packed = u32(P.layerA & 0xFu) | (u32(P.layerB & 0xFu) << 4u) | (u32(P.flags) << 8u);
      pg[4 * i + 3] = std::bit_cast<float>(packed);
    }
  });

  parallelFor(dirtyState.size(), [&](size_t idx) {
    const auto& t = flow.tiles_[dirtyState[idx]];
    auto* ls = reinterpret_cast<u32*>(staged + offLState + idx * perTile(B_LAYER_STATE));
    for (u32 i = 0; i < kLayers; ++i) {
      const auto& L = t.layers[i];
      ls[4 * i + 0] = u32(L.waterQ & 0xFFFFFFFFull);
      ls[4 * i + 1] = u32(L.waterQ >> 32);
      ls[4 * i + 2] = std::bit_cast<u32>(L.head);
      ls[4 * i + 3] = std::bit_cast<u32>(L.outScale);
    }
  });

  parallelFor(dirtyFlux.size(), [&](size_t idx) {
    const auto& t = flow.tiles_[dirtyFlux[idx]];
    auto* pf = reinterpret_cast<float*>(staged + offPFlux + idx * perTile(B_PORTAL_FLUX));
    for (u32 i = 0; i < kPortals; ++i) pf[i] = t.portals[i].fluxQ;
  });

  if (activeCount) std::memcpy(staged + offActive, active.data(), VkDeviceSize(activeCount) * sizeof(u32));
  std::memcpy(staged + offActive + VkDeviceSize(count) * sizeof(u32), awakeFlags.data(),
              VkDeviceSize(count) * sizeof(u32));
  if (uploadSeams) {
    auto* sm = reinterpret_cast<GpuSeamPortal*>(staged + offSeams);
    for (u32 i = 0; i < seamCount; ++i) {
      const auto& S = flow.seams_[i];
      sm[i].ids[0] = S.tileA;
      sm[i].ids[1] = S.tileB;
      sm[i].ids[2] = u32(S.colA) | (u32(S.colB) << 16u);
      sm[i].ids[3] = u32(S.layerA & 0xFu) | (u32(S.layerB & 0xFu) << 4u) |
                     (u32(S.flags) << 8u) | (u32(S.color) << 16u);
      sm[i].geom[0] = S.sillY;
      sm[i].geom[1] = S.lintelY;
      sm[i].geom[2] = S.aperture;
      sm[i].geom[3] = S.fluxQ;
      sm[i].extra[0] = S.spacing;
      sm[i].extra[1] = std::bit_cast<float>(S.portalId);
      sm[i].extra[2] = 0.0f;
      sm[i].extra[3] = 0.0f;
    }
  }

  GpuParams gp{};
  gp.activeTiles = activeCount;
  gp.substeps = substeps;
  gp.emitDrops = set.emitDrops ? 1u : 0u;
  gp.maxDrops = maxDrops_;
  gp.dt = float(dt);
  gp.gravity = float(set.gravity);
  gp.drag = float(set.drag);
  gp.manning2 = float(set.manning * set.manning);
  gp.alpha = float(set.preissmannAlpha);
  gp.delta = float(set.preissmannDelta);
  gp.dropThreshold = float(set.dropThreshold);
  gp.orificeCd = float(set.orificeCd);
  gp.speedLimit = float(set.speedLimit);
  gp.quantum = float(LayeredFlow::kQuantum);
  gp.invQuantum = float(1.0 / LayeredFlow::kQuantum);
  gp.totalTiles = count;
  gp.maxWaveBudget = float(maxWaveBudget);
  gp.filmRate = set.filmLifetime > 0.0 ? float(set.tick / set.filmLifetime) : 0.0f;
  gp.filmDepth = float(set.filmDepth);
  gp.filmSpeed = float(set.filmSpeed);
  gp.advect = set.advectMomentum ? 1u : 0u;
  std::memcpy(params_.mapped, &gp, sizeof(gp));

  // Record command buffer: sparse uploads -> 4-pass substep loop -> compact summary readback.
  check(vkResetCommandBuffer(cmd_, 0), "tick reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "tick begin");

  const auto copyDirty = [&](u32 binding, VkDeviceSize srcBase, const std::vector<u32>& ids) {
    if (ids.empty()) return;
    const VkDeviceSize stride = perTile(binding);
    std::vector<VkBufferCopy> regs;
    regs.reserve(ids.size());
    for (size_t k = 0; k < ids.size(); ++k) {
      const VkDeviceSize src = srcBase + stride * k;
      const VkDeviceSize dst = stride * ids[k];
      if (!regs.empty() && regs.back().srcOffset + regs.back().size == src &&
          regs.back().dstOffset + regs.back().size == dst)
        regs.back().size += stride;
      else
        regs.push_back({src, dst, stride});
    }
    vkCmdCopyBuffer(cmd_, staging_.buffer, device_[binding].buffer, u32(regs.size()), regs.data());
  };

  copyDirty(B_META, offMeta, dirtyGeo);
  copyDirty(B_AREA, offArea, dirtyGeo);
  copyDirty(B_LAYER_GEO, offLGeo, dirtyGeo);
  copyDirty(B_PORTAL_GEO, offPGeo, dirtyGeo);
  copyDirty(B_BOUNDARY, offBound, dirtyGeo);
  copyDirty(B_LAYER_STATE, offLState, dirtyState);
  copyDirty(B_PORTAL_FLUX, offPFlux, dirtyFlux);
  {
    const VkBufferCopy ac{offActive, 0, activeBufBytes};
    vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_ACTIVE].buffer, 1, &ac);
  }
  if (uploadSeams) {
    const VkBufferCopy smc{offSeams, 0, seamBytes};
    vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SEAMS].buffer, 1, &smc);
  }
  // Clear only the 32-byte summary header (never inactive tiles!).
  vkCmdFillBuffer(cmd_, device_[B_SUMMARY].buffer, 0, 32, 0);

  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

  u64 tileSteps = 0;
  if (activeCount) {
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set_, 0, nullptr);
    const auto dispatch = [&](u32 pass, u32 subIdx, u32 groups, u32 sStart = 0, u32 sEnd = 0) {
      const GpuPush pc{subIdx, sStart, sEnd};
      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[pass]);
      vkCmdPushConstants(cmd_, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
      vkCmdDispatch(cmd_, groups, 1, 1);
      barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };
    for (u32 s = 0; s < substeps; ++s) {
      const u32 running = runCount[s ? std::min(u32(std::countr_zero(s)), kStrides - 1u) : kStrides - 1u];
      tileSteps += running;
      if (!running) continue;
      dispatch(P_HEAD, s, running);
      dispatch(P_FLUX, s, running);
      if (seamCount) dispatch(P_SEAM_FLUX, s, (seamCount + 255u) / 256u, 0, seamCount);
      dispatch(P_SCALE, s, running);
      dispatch(P_ADVECT, s, running);
      if (seamCount && flow.seamColorOffsets_.size() > 1) {
        const u32 numColors = u32(flow.seamColorOffsets_.size()) - 1u;
        for (u32 color = 0; color < numColors; ++color) {
          const u32 c0 = flow.seamColorOffsets_[color];
          const u32 c1 = flow.seamColorOffsets_[color + 1u];
          if (c1 > c0) dispatch(P_SEAM_ADVECT, s, (c1 - c0 + 255u) / 256u, c0, c1);
        }
      }
    }
    dispatch(P_SUMMARY, 0, activeCount);
    if (seamCount) dispatch(P_SEAM_FLUX, 0xFFFFFFFFu, (seamCount + 255u) / 256u, 0, seamCount);

    barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy sc{0, 0, summaryBytes(activeCount)};
    vkCmdCopyBuffer(cmd_, device_[B_SUMMARY].buffer, readback_.buffer, 1, &sc);
    barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  }
  check(vkEndCommandBuffer(cmd_), "tick end");
  submit(cmd_);

  for (u32 id : dirtyGeo) flow.tiles_[id].dirtyGeo = false;
  for (u32 id : dirtyState) flow.tiles_[id].dirtyState = false;
  for (u32 id : dirtyFlux) flow.tiles_[id].dirtyFlux = false;
  if (uploadSeams) flow.dirtySeams_ = false;
  uploaded_ = count;

  if (!activeCount) {
    // Everything asleep: nothing ran, and the stats are the sleeping tiles'
    // (left as they were, they claimed the last awake tick's tiles forever).
    flow.gpuStoredQ_ = asleepMassQ;
    flow.summarized_ = true;
    flow.stats_.tiles = count;
    flow.stats_.activeTiles = 0;
    flow.stats_.sleepingTiles = sleepingCount;
    flow.stats_.wetColumns = asleepWet;
    flow.stats_.substeps = 0;
    flow.stats_.maxSpeed = 0.0;
    return;
  }

  flow.stats_.tileSteps = double(tileSteps) / (double(activeCount) * double(substeps));
  const VkDeviceSize sBytes = summaryBytes(activeCount);
  lastReadbackBytes_ += sBytes;
  const auto* sum = static_cast<const u32*>(readback_.mapped);
  const u32 dropCount = std::min(sum[0], maxDrops_);
  const u64 droppedThisTick = (u64(sum[2]) << 32) | u64(sum[1]);
  flow.droppedQ_ += droppedThisTick;
  flow.dispersedQ_ += (u64(sum[5]) << 32) | u64(sum[4]);
  flow.lastWaveSpeed_ = double(std::bit_cast<float>(sum[3]));

  u64 awakeMassQ = 0;
  size_t awakeWet = 0;
  double maxSpeed = 0.0;
  std::vector<u32> tradeTiles;
  for (u32 k = 0; k < activeCount; ++k) {
    const u32 tid = active[k];
    auto& t = flow.tiles_[tid];
    const u32* row = sum + 8 + 8 * k;
    const u64 mass = (u64(row[1]) << 32) | u64(row[0]);
    const u32 wetCols = row[2];
    const float maxFlux = std::bit_cast<float>(row[4]);
    const float speed = std::bit_cast<float>(row[5]);
    const float maxDh = std::bit_cast<float>(row[6]);
    t.wave = std::bit_cast<float>(row[3]);
    const u32 hasTrade = row[7];

    const bool hadWater = t.hasWater;
    awakeMassQ += mass;
    awakeWet += wetCols;
    maxSpeed = std::max(maxSpeed, double(speed));
    t.cachedMassQ = mass;
    t.cachedWetCols = wetCols;
    t.hasWater = mass > 0;
    t.deviceOnly = true;
    if (t.hasWater || hadWater) ++t.gen;
    if (hasTrade) tradeTiles.push_back(tid);

    if (set.sleepTicks > 0 && double(maxFlux) < set.sleepFlux && double(maxDh) < flow.calmHead(t.colArea)) {
      if (++t.calmTicks >= set.sleepTicks) {
        // A calm live zone goes back to its lake instead of sleeping
        // (LayeredFlow::updateSleepAndStats).
        if (t.hasLiveLake) {
          flow.liveLakeCalm_.push_back(tid);
          t.calmTicks = 0;
        } else {
          t.awake = false;
        }
      }
    } else {
      t.calmTicks = 0;
    }
  }

  // Read back DropEvents only if any were emitted.
  if (dropCount > 0) {
    const VkDeviceSize dBytes = VkDeviceSize(dropCount) * sizeof(GpuDropEvent);
    ensureReadback(dBytes);
    check(vkResetCommandBuffer(cmd_, 0), "drops reset");
    check(vkBeginCommandBuffer(cmd_, &bi), "drops begin");
    const VkBufferCopy dc{0, 0, dBytes};
    vkCmdCopyBuffer(cmd_, device_[B_DROPS].buffer, readback_.buffer, 1, &dc);
    barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    check(vkEndCommandBuffer(cmd_), "drops end");
    submit(cmd_);
    lastReadbackBytes_ += dBytes;
    const auto* ev = static_cast<const GpuDropEvent*>(readback_.mapped);
    flow.drops_.reserve(flow.drops_.size() + dropCount);
    for (u32 i = 0; i < dropCount; ++i) {
      const u32 waterQ = std::bit_cast<u32>(ev[i].posQ[3]);
      const u32 srcPortal = std::bit_cast<u32>(ev[i].velSrc[3]);
      vec3 dPos(ev[i].posQ[0], ev[i].posQ[1], ev[i].posQ[2]);
      vec3 dVel(ev[i].velSrc[0], ev[i].velSrc[1], ev[i].velSrc[2]);
      if (flow.isPlanet()) {
        if (srcPortal & (1u << 31u)) {
          // Cross-face seam drop event: locate midpoint and tangent from seams_[].
          const u32 sIdx = srcPortal & ~(1u << 31u);
          if (sIdx < flow.seams_.size()) {
            const auto& S = flow.seams_[sIdx];
            const auto& tA = flow.tiles_[S.tileA];
            const auto& tB = flow.tiles_[S.tileB];
            const double elev = double(ev[i].posQ[1]);
            const vec3 pA = flow.worldPos(tA.key, double(S.colA % LayeredFlow::kTileSide) + 0.5,
                                          double(S.colA / LayeredFlow::kTileSide) + 0.5, elev);
            const vec3 pB = flow.worldPos(tB.key, double(S.colB % LayeredFlow::kTileSide) + 0.5,
                                          double(S.colB / LayeredFlow::kTileSide) + 0.5, elev);
            const float v = ev[i].velSrc[0];
            const vec3 dir = v >= 0.0f ? (pB - pA) : (pA - pB);
            const float dLen = float(hlslpp::length(dir));
            dPos = 0.5f * (pA + pB);
            dVel = dLen > 1e-6f ? (dir / dLen) * std::abs(v) : vec3(0.0f);
          }
        } else {
          // Transform shader's (axis, col, elev, vTan) drop event into 3D planet space.
          const u32 edgeSlot = srcPortal / LayeredFlow::kMaxPortals;
          const u32 ownerTid = edgeSlot / (2u * LayeredFlow::kTileCols);
          const u32 rem = edgeSlot % (2u * LayeredFlow::kTileCols);
          const u32 axis = rem / LayeredFlow::kTileCols;
          const u32 colA = rem % LayeredFlow::kTileCols;
          const i32 lxA = i32(colA % LayeredFlow::kTileSide);
          const i32 lzA = i32(colA / LayeredFlow::kTileSide);
          const float vTan = axis == 0 ? ev[i].velSrc[0] : ev[i].velSrc[2];
          if (ownerTid < flow.tiles_.size())
            flow.portalDropPosVel(ownerTid, axis, lxA, lzA, ev[i].posQ[1], vTan, dPos, dVel);
        }
      }
      flow.drops_.push_back({dPos, dVel, waterQ, srcPortal});
    }
  }

  // Read back boundary trade counters only for tiles that actually traded with a reservoir.
  // P_HEAD(substep=0) zeroes boundaryInfo.zw on the GPU on the next tick, so no geometry
  // re-upload is needed.
  if (!tradeTiles.empty()) {
    const VkDeviceSize stride = perTile(B_BOUNDARY);
    ensureReadback(stride * tradeTiles.size());
    check(vkResetCommandBuffer(cmd_, 0), "trade reset");
    check(vkBeginCommandBuffer(cmd_, &bi), "trade begin");
    std::vector<VkBufferCopy> regs;
    regs.reserve(tradeTiles.size());
    for (size_t k = 0; k < tradeTiles.size(); ++k)
      regs.push_back({stride * tradeTiles[k], stride * k, stride});
    vkCmdCopyBuffer(cmd_, device_[B_BOUNDARY].buffer, readback_.buffer, u32(regs.size()), regs.data());
    barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    check(vkEndCommandBuffer(cmd_), "trade end");
    submit(cmd_);
    lastReadbackBytes_ += stride * tradeTiles.size();
    const auto* biData = static_cast<const u32*>(readback_.mapped);
    for (size_t k = 0; k < tradeTiles.size(); ++k) {
      const auto& t = flow.tiles_[tradeTiles[k]];
      const u32* row = biData + k * kLayers * 4;
      for (u32 i = 0; i < kLayers; ++i) {
        if (!(t.layers[i].flags & LayeredFlow::kLayerBoundary)) continue;
        const i64 tr = i64((u64(row[4 * i + 3]) << 32) | u64(row[4 * i + 2]));
        if (tr != 0) {
          flow.exchangeQ_[t.layers[i].reservoirKey] += tr;
          flow.exchangedQ_ += tr;
        }
        if (tr < 0 && set.liveLakeRadius > 0.0)
          flow.lakeInflow_[(u64(tradeTiles[k]) << 10) | u64(i)] += u64(-tr); // i = col * 4 + layer
      }
    }
  }

  flow.gpuStoredQ_ = awakeMassQ + asleepMassQ;
  flow.summarized_ = true;
  flow.stats_.tiles = count;
  flow.stats_.activeTiles = activeCount;
  flow.stats_.sleepingTiles = sleepingCount;
  flow.stats_.wetColumns = awakeWet + asleepWet;
  flow.stats_.substeps = substeps;
  flow.stats_.maxSpeed = maxSpeed;
}

std::unique_ptr<GpuFloodDraw> GpuLayeredFlow::draw(const LayeredFlow& flow, const VolumeGrid& grid,
                                                   const DrawRecorder& splash, u32 graphicsFamily, const vec3& eye,
                                                   float lodNear) {
  if (flow.gpu_ != this || !uploaded_ || !grid.map || !grid.width || !grid.height) return {};
  if (VkDeviceSize(grid.width) * 4 > 65536) return {}; // vkCmdUpdateBuffer's limit for the header row
  // Tiles made since the last tick are not on the device yet: they show up
  // next step. Dry tiles still feed their wet neighbours' corners.
  std::vector<u32> wet;
  const u32 resident = std::min<u32>(uploaded_, u32(flow.tiles_.size()));
  for (u32 id = 0; id < resident; ++id)
    if (flow.tiles_[id].hasWater) wet.push_back(id);
  if (wet.empty() && !splash) return {};
  constexpr u32 kMaxGroups = 65535; // maxComputeWorkGroupCount[0] guaranteed
  constexpr u32 kVertexCap = 4u << 20, kIndexCap = 6u << 20;
  if (wet.size() > kMaxGroups) return {};

  auto out = std::make_unique<GpuFloodDraw>(ctx_.device, ctx_.allocator);
  out->grid.origin = grid.origin;
  out->grid.cells = grid.cells;
  out->grid.tiles = grid.tiles;
  out->grid.width = grid.width;
  out->grid.height = grid.height;
  out->grid.cell = grid.cell;
  out->grid.map = grid.map;
  out->grid.shift = grid.shift;
  out->grid.header = grid.header;
  out->indexOffset = 32 + vertexBudget_ * 32;
  out->gridOffset = out->indexOffset + indexBudget_ * 4;
  const VkDeviceSize size = VkDeviceSize(out->gridOffset) + VkDeviceSize(grid.width) * grid.height * 4;
  if (maxRange_ && size > maxRange_) return {};
  GpuBuffer storage;
  try {
    createBuffer(ctx_, storage, size,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 Memory::Device, "GpuLayeredFlow draw", graphicsFamily);
  } catch (const std::runtime_error&) {
    destroy(storage);
    return {};
  }
  out->buffer = storage.buffer;
  out->allocation = storage.allocation;
  VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  check(vkCreateSemaphore(ctx_.device, &sem, nullptr, &out->ready), "draw semaphore");

  const VkDeviceSize listBytes = std::max<VkDeviceSize>(4, VkDeviceSize(wet.size()) * 4);
  if (meshList_.size < listBytes)
    make(meshList_, std::max(listBytes, meshList_.size * 2),
         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Resident);
  const VkDeviceSize wBytes = VkDeviceSize(wet.size()) * 4;
  ensureStaging(wBytes + 64);
  ensureReadback(32);
  if (wBytes) std::memcpy(staging_.mapped, wet.data(), wBytes);

  const auto& set = flow.set_;
  GpuMeshParams mp{};
  mp.wetTiles = u32(wet.size());
  mp.vertexBudget = vertexBudget_;
  mp.indexBudget = indexBudget_;
  mp.indexWord = out->indexOffset / 4;
  mp.gridWord = out->gridOffset / 4;
  mp.gridWidth = grid.width;
  mp.walls = flow.hasSolids() ? 1u : 0u;
  mp.planet = flow.isPlanet() ? 1u : 0u;
  for (int a = 0; a < 3; ++a) {
    mp.gridOrigin[a] = i32(grid.origin[a]);
    mp.gridCells[a] = grid.cells[a];
  }
  mp.spacing = float(set.spacing);
  mp.quantum = float(LayeredFlow::kQuantum);
  mp.radius = float(set.planetRadius);
  mp.faceCells = set.planetFaceTiles * u32(LayeredFlow::kTileSide);
  mp.eye[0] = float(eye.x);
  mp.eye[1] = float(eye.y);
  mp.eye[2] = float(eye.z);
  mp.eye[3] = std::max(lodNear, 0.0f);
  mp.gridCell[0] = float(grid.cell > 0.0 ? grid.cell : set.spacing);
  mp.gridCell[1] = float(grid.shift);
  const float radius = float(set.planetRadius);
  for (int i = 0; i < 3; ++i) {
    mp.mapC[i] = grid.header[1 + i];
    mp.mapT1[i] = radius > 0.0f ? grid.header[4 + i] / radius : 0.0f;
    mp.mapT2[i] = radius > 0.0f ? grid.header[7 + i] / radius : 0.0f;
  }
  mp.mapC[3] = radius;
  std::memcpy(meshParams_.mapped, &mp, sizeof(mp));

  // The solver's buffers move when they grow (reserve), so bind every call.
  VkDescriptorBufferInfo info[kMeshBindings]{};
  info[0] = {meshParams_.buffer, 0, meshParams_.size};
  constexpr u32 solver[6] = {B_META, B_AREA, B_LAYER_GEO, B_LAYER_STATE, B_PORTAL_GEO, B_PORTAL_FLUX};
  for (u32 i = 0; i < 6; ++i) info[1 + i] = {device_[solver[i]].buffer, 0, device_[solver[i]].size};
  info[7] = {meshList_.buffer, 0, meshList_.size};
  info[8] = {out->buffer, 0, size};
  VkWriteDescriptorSet writes[kMeshBindings]{};
  for (u32 i = 0; i < kMeshBindings; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = meshSet_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kMeshBindings, writes, 0, nullptr);

  check(vkResetCommandBuffer(cmd_, 0), "draw reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "draw begin");
  // The tick's last writes, from an earlier submission on this queue.
  barrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
  const u32 header[8] = {0, 1, 0, 0, 0, 0, 0, 0};
  vkCmdUpdateBuffer(cmd_, out->buffer, 0, sizeof(header), header);
  if (wBytes) {
    const VkBufferCopy c{0, 0, wBytes};
    vkCmdCopyBuffer(cmd_, staging_.buffer, meshList_.buffer, 1, &c);
  }
  // The map's header row, then every cell dry (-FLT_MAX): cells under no
  // wet column are written by nobody.
  const VkDeviceSize rowBytes = VkDeviceSize(grid.width) * 4;
  std::vector<float> headerRow(grid.width, 0.0f);
  std::memcpy(headerRow.data(), grid.header.data(), std::min<size_t>(sizeof(grid.header), rowBytes));
  vkCmdUpdateBuffer(cmd_, out->buffer, out->gridOffset, rowBytes, headerRow.data());
  vkCmdFillBuffer(cmd_, out->buffer, out->gridOffset + rowBytes, VK_WHOLE_SIZE, 0xFF7FFFFFu);
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  // The splash first; both append to the same counters.
  if (splash) splash(cmd_, out->buffer, size, vertexBudget_, indexBudget_, out->indexOffset / 4);
  if (!wet.empty()) {
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, meshPipeLayout_, 0, 1, &meshSet_, 0, nullptr);
    for (u32 pass = 0; pass < 2; ++pass) { // mesh, then optical grid
      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, meshPasses_[pass]);
      vkCmdDispatch(cmd_, u32(wet.size()), 1, 1);
    }
  }
  barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_TRANSFER_READ_BIT);
  const VkBufferCopy counters{0, 0, 32};
  vkCmdCopyBuffer(cmd_, out->buffer, readback_.buffer, 1, &counters);
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
          VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd_), "draw end");
  submitSignal(cmd_, out->ready);
  lastReadbackBytes_ += 32;

  const auto* counts = static_cast<const u32*>(readback_.mapped);
  const u32 indices = counts[0], vertices = counts[5];
  if (indices > indexBudget_ || vertices > vertexBudget_) {
    // Too big for this publication: grow for the next and let the CPU mesh this one.
    indexBudget_ = std::min(kIndexCap, std::max(indexBudget_, indices + indices / 2));
    vertexBudget_ = std::min(kVertexCap, std::max(vertexBudget_, vertices + vertices / 2));
    return {};
  }
  return out;
}

bool GpuLayeredFlow::fillSurfaceMap(const LayeredFlow& flow, VkBuffer target, i32 gx0, i32 gz0, u32 nx, u32 nz,
                                    const PlanetFrame* frame) {
  if (flow.gpu_ != this || !uploaded_ || target == VK_NULL_HANDLE || !nx || !nz) return false;
  if (flow.isPlanet() != (frame != nullptr)) return false;
  // Every resident level-0 tile over the window, dry ones too: a dry column
  // still gives a landing particle its floor.
  std::vector<u32> tiles;
  const u32 resident = std::min<u32>(uploaded_, u32(flow.tiles_.size()));
  const i32 side = LayeredFlow::kTileSide;
  const auto& set = flow.set_;
  // A planet tile is over the window when its centre is within the
  // window's half-diagonal and a tile's of the window's centre (in angle).
  double cosReach = 1.0;
  vec3 windowDir(0.0f);
  if (frame) {
    const double ma = (double(gx0) + 0.5 * double(nx)) * frame->cell / set.planetRadius;
    const double mb = (double(gz0) + 0.5 * double(nz)) * frame->cell / set.planetRadius;
    windowDir = hlslpp::normalize(frame->centre + frame->t1 * float(ma) + frame->t2 * float(mb));
    const double reach = (0.75 * double(std::max(nx, nz)) * frame->cell + 2.0 * side * set.spacing) / set.planetRadius;
    cosReach = std::cos(std::min(reach, 1.0));
  }
  for (u32 id = 0; id < resident; ++id) {
    const auto& key = flow.tiles_[id].key;
    if (key.level != 0) continue;
    if (frame) {
      vec3 datum, up;
      flow.columnRay(key, 0.5 * side, 0.5 * side, datum, up);
      if (double(hlslpp::dot(up, windowDir)) < cosReach) continue;
    } else {
      const i32 x0 = key.tx * side, z0 = key.tz * side;
      if (x0 + side <= gx0 || x0 >= gx0 + i32(nx) || z0 + side <= gz0 || z0 >= gz0 + i32(nz)) continue;
    }
    tiles.push_back(id);
  }
  if (tiles.size() > 65535) return false;

  const VkDeviceSize mapBytes = VkDeviceSize(nx) * nz * 16;
  const VkDeviceSize listBytes = std::max<VkDeviceSize>(4, VkDeviceSize(tiles.size()) * 4);
  if (meshList_.size < listBytes)
    make(meshList_, std::max(listBytes, meshList_.size * 2),
         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Memory::Resident);
  ensureStaging(listBytes + 64);
  if (!tiles.empty()) std::memcpy(staging_.mapped, tiles.data(), tiles.size() * 4);

  GpuMeshParams mp{};
  mp.wetTiles = u32(tiles.size());
  mp.gridWord = 0;
  mp.gridOrigin[0] = gx0;
  mp.gridOrigin[2] = gz0;
  mp.gridCells[0] = nx;
  mp.gridCells[2] = nz;
  mp.spacing = float(flow.set_.spacing);
  mp.quantum = float(LayeredFlow::kQuantum);
  if (frame) {
    mp.planet = 1u;
    mp.radius = float(set.planetRadius);
    mp.faceCells = set.planetFaceTiles * u32(side);
    mp.gridCell[0] = frame->cell;
    for (u32 i = 0; i < 3; ++i) {
      mp.mapC[i] = frame->centre[i];
      mp.mapT1[i] = frame->t1[i];
      mp.mapT2[i] = frame->t2[i];
    }
    mp.mapC[3] = float(set.planetRadius);
  }
  std::memcpy(meshParams_.mapped, &mp, sizeof(mp));

  VkDescriptorBufferInfo info[kMeshBindings]{};
  info[0] = {meshParams_.buffer, 0, meshParams_.size};
  constexpr u32 solver[6] = {B_META, B_AREA, B_LAYER_GEO, B_LAYER_STATE, B_PORTAL_GEO, B_PORTAL_FLUX};
  for (u32 i = 0; i < 6; ++i) info[1 + i] = {device_[solver[i]].buffer, 0, device_[solver[i]].size};
  info[7] = {meshList_.buffer, 0, meshList_.size};
  info[8] = {target, 0, mapBytes};
  VkWriteDescriptorSet writes[kMeshBindings]{};
  for (u32 i = 0; i < kMeshBindings; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = meshSet_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kMeshBindings, writes, 0, nullptr);

  check(vkResetCommandBuffer(cmd_, 0), "surf map reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "surf map begin");
  // The tick's writes, and the splash solver's reads of the previous map.
  barrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
  // Columns no tile covers read as no water and no floor, as on the CPU.
  constexpr float kNoSurface = -1e9f;
  vkCmdFillBuffer(cmd_, target, 0, mapBytes, std::bit_cast<u32>(kNoSurface));
  if (!tiles.empty()) {
    const VkBufferCopy c{0, 0, tiles.size() * 4};
    vkCmdCopyBuffer(cmd_, staging_.buffer, meshList_.buffer, 1, &c);
  }
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  if (!tiles.empty()) {
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, meshPipeLayout_, 0, 1, &meshSet_, 0, nullptr);
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, meshPasses_[2]);
    vkCmdDispatch(cmd_, u32(tiles.size()), 1, 1);
  }
  // Visible to the splash solver's next submission on this queue.
  barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_READ_BIT);
  check(vkEndCommandBuffer(cmd_), "surf map end");
  submit(cmd_);
  return true;
}

void GpuLayeredFlow::readDraw(const GpuFloodDraw& draw, std::vector<SurfaceVertex>& vertices,
                              std::vector<u32>& indices, std::vector<u8>& grid) {
  const VkDeviceSize gridBytes = VkDeviceSize(draw.grid.width) * draw.grid.height * 4;
  const VkDeviceSize size = VkDeviceSize(draw.gridOffset) + gridBytes;
  ensureReadback(size);
  check(vkResetCommandBuffer(cmd_, 0), "read draw reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "read draw begin");
  barrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_TRANSFER_READ_BIT);
  const VkBufferCopy all{0, 0, size};
  vkCmdCopyBuffer(cmd_, draw.buffer, readback_.buffer, 1, &all);
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
          VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd_), "read draw end");
  submit(cmd_);
  const auto* bytes = static_cast<const u8*>(readback_.mapped);
  const auto* header = reinterpret_cast<const u32*>(bytes);
  vertices.resize(header[5]);
  indices.resize(header[0]);
  std::memcpy(vertices.data(), bytes + 32, vertices.size() * sizeof(SurfaceVertex));
  std::memcpy(indices.data(), bytes + draw.indexOffset, indices.size() * 4);
  grid.assign(bytes + draw.gridOffset, bytes + draw.gridOffset + gridBytes);
}

} // namespace cms
