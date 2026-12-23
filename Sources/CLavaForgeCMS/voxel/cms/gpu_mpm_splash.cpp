#include "voxel/cms/gpu_mpm_splash.hpp"
#include "voxel/cms/parallel.hpp"
#include "spv/mpm_splash.h"
#include "spv/mpm_surface.h"

#include <algorithm>
#include <array>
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
  P_MPM_RESET = 0,
  P_MPM_ALLOC = 1,
  P_MPM_PREP_IND = 2,
  P_MPM_CLEAR_GRID = 3,
  P_MPM_P2G = 4,
  P_MPM_GRID = 5,
  P_MPM_G2P = 6,
  P_MPM_SUMMARY = 7,
  P_MPM_COMPACT = 8,
};

enum Binding : u32 {
  B_PARTICLES = 1,
  B_HASH_KEY = 2,
  B_HASH_VAL = 3,
  B_BRICK_COORD = 4,
  B_GRID_ACC = 5,
  B_GRID_VEL = 6,
  B_CTRL = 7,
  B_SDF_KEY = 8,
  B_SDF_VAL = 9,
  B_SDF_NODE = 10,
  B_SURF_MAP = 11,
  B_ABSORB = 12,
  B_PARTICLES_TMP = 13,
};

constexpr u32 kEmptyKey = 0xFFFFFFFFu;
constexpr i32 kCoordBias = 512;

struct GpuMpmParticle {
  float posJ[4];
  float velAge[4];
  float c0[4];
  float c1[4];
  float c2[4];
};
static_assert(sizeof(GpuMpmParticle) == 80);

struct GpuAbsorbEvent {
  float posQ[4];
  float velPad[4];
};
static_assert(sizeof(GpuAbsorbEvent) == 32);

struct GpuMpmParams {
  u32   particleCount, hashMask, maxBricks, sdfHashMask;
  float dx, invDx, dt, quantum;
  float gravity[4];
  float gridOrigin[4]; // xyz: origin, w: soundSpeed
  float eosParams[4];  // x: gamma, y: viscosity, z: airDrag, w: speedLimit
  float boundsMin[4];  // xyz: min, w: enabled (> 0.5)
  float boundsMax[4];  // xyz: max, w: wallFriction
  float surfOrigin[4]; // x: ox, y: oz, z: spacing, w: enabled (> 0.5)
  float surfParams[4]; // x: nx, y: nz, z: absorbTime, w: maxAbsorb
  float surfFrameC[4]; // planet map: unit centre, w: datum radius (0: flat)
  float surfT1[4], surfT2[4];
};
static_assert(sizeof(GpuMpmParams) == 192);

// Byte offset of the bricks' reach masks in B_CTRL (mpm_splash.comp's kReachAt).
constexpr VkDeviceSize kReachBytesAt = 16 * sizeof(u32);

u32 packBrick(i32 bx, i32 by, i32 bz) {
  const i32 ux = bx + kCoordBias, uy = by + kCoordBias, uz = bz + kCoordBias;
  if (ux < 0 || ux >= 1024 || uy < 0 || uy >= 1024 || uz < 0 || uz >= 1024) return kEmptyKey;
  return u32(ux) | (u32(uy) << 10u) | (u32(uz) << 20u);
}

u32 hashOf(u32 key) {
  key ^= key >> 16u;
  key *= 0x7feb352du;
  key ^= key >> 15u;
  key *= 0x846ca68bu;
  key ^= key >> 16u;
  return key;
}

void check(VkResult r, const char* what) {
  if (r != VK_SUCCESS)
    throw std::runtime_error(std::string("GpuMpmSplash: ") + what + " failed (" + std::to_string(r) + ")");
}

void barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags srcAccess,
             VkPipelineStageFlags dst, VkAccessFlags dstAccess) {
  VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = srcAccess;
  mb.dstAccessMask = dstAccess;
  vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

} // namespace

GpuMpmSplash::GpuMpmSplash(const ComputeContext& ctx, Settings settings) : ctx_(ctx), set_(settings) {
  if (!(set_.dx > 0.0f) || !(set_.tick > 0.0f) || !set_.maxParticles || !set_.maxBricks)
    throw std::invalid_argument("GpuMpmSplash: invalid settings");
  // Ensure hashSize is a power of two >= 2 * maxBricks.
  u32 hs = 1024;
  while (hs < std::max(set_.hashSize, set_.maxBricks * 4u)) hs <<= 1u;
  set_.hashSize = hs;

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

  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &setLayout_;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &pipeLayout_), "pipeline layout");

  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = sizeof(cms_mpm_splash_spv);
  mi.pCode = cms_mpm_splash_spv;
  VkShaderModule mod = VK_NULL_HANDLE;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &mod), "shader module");

  constexpr VkSpecializationMapEntry entries[4] = {
      {0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4},
  };
  for (u32 pass = 0; pass < kPasses; ++pass) {
    std::array<u32, 4> vals{pass, 64, 1, 1};
    if (pass == P_MPM_PREP_IND) vals = {pass, 1, 1, 1};
    if (pass == P_MPM_CLEAR_GRID || pass == P_MPM_GRID) vals = {pass, 8, 8, 8};
    VkSpecializationInfo spec{4, entries, sizeof(vals), vals.data()};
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
  check(vkAllocateDescriptorSets(ctx_.device, &da, &descSet_), "alloc desc set");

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

  constexpr VkBufferUsageFlags storage =
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

  make(params_, sizeof(GpuMpmParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
  make(device_[B_PARTICLES], VkDeviceSize(set_.maxParticles) * sizeof(GpuMpmParticle), storage, Memory::Resident);
  make(device_[B_HASH_KEY], VkDeviceSize(set_.hashSize) * sizeof(u32), storage, Memory::Resident);
  make(device_[B_HASH_VAL], VkDeviceSize(set_.hashSize) * sizeof(u32), storage, Memory::Resident);
  make(device_[B_BRICK_COORD], VkDeviceSize(set_.maxBricks) * 16, storage, Memory::Resident);
  make(device_[B_GRID_ACC], VkDeviceSize(set_.maxBricks) * kBrickCells * 16, storage, Memory::Resident);
  make(device_[B_GRID_VEL], VkDeviceSize(set_.maxBricks) * kBrickCells * 16, storage, Memory::Resident);
  make(device_[B_CTRL], kReachBytesAt + VkDeviceSize(set_.maxBricks) * 4, storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, Memory::Resident);

  // Placeholder minimal SDF buffers until setDensity() populates them.
  sdfHashKey_.assign(sdfHashSize_, kEmptyKey);
  sdfHashVal_.assign(sdfHashSize_, 0u);
  make(device_[B_SDF_KEY], VkDeviceSize(sdfHashSize_) * sizeof(u32), storage, Memory::Resident);
  make(device_[B_SDF_VAL], VkDeviceSize(sdfHashSize_) * sizeof(u32), storage, Memory::Resident);
  make(device_[B_SDF_NODE], kBrickCells * 16, storage, Memory::Resident);
  make(device_[B_SURF_MAP], 64, storage, Memory::Resident);
  make(device_[B_ABSORB], VkDeviceSize(kMaxAbsorb) * sizeof(GpuAbsorbEvent), storage, Memory::Resident);
  make(device_[B_PARTICLES_TMP], VkDeviceSize(set_.maxParticles) * sizeof(GpuMpmParticle), storage, Memory::Resident);
  sdfBrickCap_ = 1;

  ensureReadback(64);
  deviceBytes_ = 0;
  for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
  bindAll();
  initSurface();
}

namespace {
// mpm_surface.comp's SurfaceParams (std140).
struct GpuSurfaceParams {
  u32 hashMask, maxBricks, vertexBudget, indexBudget;
  u32 indexWord, particleCount, pad1, pad2;
  float origin[4]; // xyz: grid origin, w: dx
  float iso[4];    // x: nodal mass of the surface
  float eye[4];    // xyz: where streaks are seen from
  float streak[4]; // least speed, seconds drawn, longest, m^3 per quantum
};
static_assert(sizeof(GpuSurfaceParams) == 96);
// 0: params, 1..5: bricks, 6: vertex index, 7: publication, 8: particles
constexpr u32 kSurfBindings = 9;
constexpr u32 kSurfPasses = 3; // dual vertices, quads, streaks
} // namespace

void GpuMpmSplash::initSurface() {
  VkDescriptorSetLayoutBinding b[kSurfBindings]{};
  for (u32 i = 0; i < kSurfBindings; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  li.bindingCount = kSurfBindings;
  li.pBindings = b;
  check(vkCreateDescriptorSetLayout(ctx_.device, &li, nullptr, &surfSetLayout_), "surface set layout");
  VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pl.setLayoutCount = 1;
  pl.pSetLayouts = &surfSetLayout_;
  check(vkCreatePipelineLayout(ctx_.device, &pl, nullptr, &surfPipeLayout_), "surface pipeline layout");

  VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  mi.codeSize = sizeof(cms_mpm_surface_spv);
  mi.pCode = cms_mpm_surface_spv;
  VkShaderModule mod = VK_NULL_HANDLE;
  check(vkCreateShaderModule(ctx_.device, &mi, nullptr, &mod), "surface shader module");
  constexpr VkSpecializationMapEntry entry{0, 0, sizeof(u32)};
  for (u32 pass = 0; pass < kSurfPasses; ++pass) {
    VkSpecializationInfo spec{1, &entry, sizeof(pass), &pass};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = mod;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = &spec;
    ci.layout = surfPipeLayout_;
    const VkResult r = vkCreateComputePipelines(ctx_.device, VK_NULL_HANDLE, 1, &ci, nullptr, &surfPasses_[pass]);
    if (r != VK_SUCCESS) vkDestroyShaderModule(ctx_.device, mod, nullptr);
    check(r, "surface pipeline");
  }
  vkDestroyShaderModule(ctx_.device, mod, nullptr);

  const VkDescriptorPoolSize sizes[2] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSurfBindings - 1},
  };
  VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dp.maxSets = 1;
  dp.poolSizeCount = 2;
  dp.pPoolSizes = sizes;
  check(vkCreateDescriptorPool(ctx_.device, &dp, nullptr, &surfPool_), "surface desc pool");
  VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  da.descriptorPool = surfPool_;
  da.descriptorSetCount = 1;
  da.pSetLayouts = &surfSetLayout_;
  check(vkAllocateDescriptorSets(ctx_.device, &da, &surfSet_), "surface desc set");
  make(surfParams_, sizeof(GpuSurfaceParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, Memory::Upload);
  make(vertIdx_, VkDeviceSize(set_.maxBricks) * kBrickCells * sizeof(u32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
       Memory::Resident);
  deviceBytes_ += vertIdx_.size;
}

void GpuMpmSplash::recordSurface(VkCommandBuffer cmd, VkBuffer draw, VkDeviceSize drawBytes, u32 vertexBudget,
                                 u32 indexBudget, u32 indexWord, const vec3* eye) {
  if (!hasSurfaceBricks()) return;
  GpuSurfaceParams sp{};
  sp.hashMask = set_.hashSize - 1u;
  sp.maxBricks = set_.maxBricks;
  sp.vertexBudget = vertexBudget;
  sp.indexBudget = indexBudget;
  sp.indexWord = indexWord;
  sp.origin[0] = set_.gridOrigin.x;
  sp.origin[1] = set_.gridOrigin.y;
  sp.origin[2] = set_.gridOrigin.z;
  sp.origin[3] = set_.dx;
  sp.iso[0] = 0.25f * set_.dx * set_.dx * set_.dx; // HybridWater::appendMpmSurface's iso
  sp.particleCount = eye ? particleCount_ : 0u;
  if (eye) {
    sp.eye[0] = eye->x;
    sp.eye[1] = eye->y;
    sp.eye[2] = eye->z;
  }
  sp.streak[0] = kStreakMinSpeed;
  sp.streak[1] = kStreakTime;
  sp.streak[2] = kStreakMaxLength;
  sp.streak[3] = float(kQuantum);
  std::memcpy(surfParams_.mapped, &sp, sizeof(sp));

  // The solver's buffers can move (setDensity, surfaceMapTarget): bind each call.
  VkDescriptorBufferInfo info[kSurfBindings]{};
  info[0] = {surfParams_.buffer, 0, surfParams_.size};
  constexpr u32 bricks[5] = {B_HASH_KEY, B_HASH_VAL, B_BRICK_COORD, B_GRID_VEL, B_CTRL};
  for (u32 i = 0; i < 5; ++i) info[1 + i] = {device_[bricks[i]].buffer, 0, device_[bricks[i]].size};
  info[6] = {vertIdx_.buffer, 0, vertIdx_.size};
  info[7] = {draw, 0, drawBytes};
  info[8] = {device_[B_PARTICLES].buffer, 0, device_[B_PARTICLES].size};
  VkWriteDescriptorSet writes[kSurfBindings]{};
  for (u32 i = 0; i < kSurfBindings; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = surfSet_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kSurfBindings, writes, 0, nullptr);

  // The last advance's bricks, from an earlier submission; the publication's
  // counters, seeded by transfers in this one.
  barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surfPipeLayout_, 0, 1, &surfSet_, 0, nullptr);
  for (u32 pass = 0; pass < 2; ++pass) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surfPasses_[pass]);
    vkCmdDispatchIndirect(cmd, device_[B_CTRL].buffer, 0);
    barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  }
  if (sp.particleCount > 0) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, surfPasses_[2]);
    vkCmdDispatch(cmd, (sp.particleCount + 511u) / 512u, 1, 1);
    barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
  }
}

GpuMpmSplash::~GpuMpmSplash() {
  if (!ctx_.device) return;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    vkQueueWaitIdle(ctx_.queue);
  }
  for (u32 i = 1; i < kBindings; ++i) destroy(device_[i]);
  destroy(surfParams_);
  destroy(vertIdx_);
  for (VkPipeline p : surfPasses_) vkDestroyPipeline(ctx_.device, p, nullptr);
  vkDestroyDescriptorPool(ctx_.device, surfPool_, nullptr);
  vkDestroyPipelineLayout(ctx_.device, surfPipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, surfSetLayout_, nullptr);
  destroy(params_);
  destroy(staging_);
  destroy(readback_);
  vkDestroyFence(ctx_.device, fence_, nullptr);
  vkDestroyCommandPool(ctx_.device, cmdPool_, nullptr);
  vkDestroyDescriptorPool(ctx_.device, descPool_, nullptr);
  for (VkPipeline p : passes_) vkDestroyPipeline(ctx_.device, p, nullptr);
  vkDestroyPipelineLayout(ctx_.device, pipeLayout_, nullptr);
  vkDestroyDescriptorSetLayout(ctx_.device, setLayout_, nullptr);
}

void GpuMpmSplash::make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory mem) {
  createBuffer(ctx_, b, std::max<VkDeviceSize>(bytes, 64), usage, mem, "GpuMpmSplash");
}

void GpuMpmSplash::destroy(Buffer& b) { destroyBuffer(ctx_, b); }

void GpuMpmSplash::ensureStaging(VkDeviceSize bytes) {
  if (staging_.size >= bytes) return;
  make(staging_, std::max(bytes, staging_.size + staging_.size / 2), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Memory::Upload);
}

void GpuMpmSplash::ensureReadback(VkDeviceSize bytes) {
  if (readback_.size >= bytes) return;
  make(readback_, std::max(bytes, readback_.size + readback_.size / 2), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
       Memory::Readback);
}

void GpuMpmSplash::bindAll() {
  VkDescriptorBufferInfo info[kBindings]{};
  VkWriteDescriptorSet writes[kBindings]{};
  for (u32 i = 0; i < kBindings; ++i) {
    const Buffer& buf = i == 0 ? params_ : device_[i];
    info[i] = {buf.buffer, 0, buf.size};
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = descSet_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[i].pBufferInfo = &info[i];
  }
  vkUpdateDescriptorSets(ctx_.device, kBindings, writes, 0, nullptr);
}

void GpuMpmSplash::submit(VkCommandBuffer cmd) {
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

void GpuMpmSplash::setBounds(const vec3& lo, const vec3& hi) {
  hasBounds_ = true;
  boundsMin_ = lo;
  boundsMax_ = hi;
}

void GpuMpmSplash::clearBounds() { hasBounds_ = false; }

void GpuMpmSplash::invalidateSdf(const vec3& lo, const vec3& hi) {
  if (sdfKeyToSlot_.empty()) return;
  const float span = float(kBrickSide) * set_.dx;
  const i32 bx0 = i32(std::floor((float(lo.x) - float(set_.gridOrigin.x)) / span)) - 1;
  const i32 by0 = i32(std::floor((float(lo.y) - float(set_.gridOrigin.y)) / span)) - 1;
  const i32 bz0 = i32(std::floor((float(lo.z) - float(set_.gridOrigin.z)) / span)) - 1;
  const i32 bx1 = i32(std::floor((float(hi.x) - float(set_.gridOrigin.x)) / span)) + 1;
  const i32 by1 = i32(std::floor((float(hi.y) - float(set_.gridOrigin.y)) / span)) + 1;
  const i32 bz1 = i32(std::floor((float(hi.z) - float(set_.gridOrigin.z)) / span)) + 1;

  // Guard against giant sentinel reset boxes (e.g. +/-1e30 on field reload).
  const i64 countX = i64(bx1) - i64(bx0) + 1;
  const i64 countY = i64(by1) - i64(by0) + 1;
  const i64 countZ = i64(bz1) - i64(bz0) + 1;
  if (countX <= 0 || countY <= 0 || countZ <= 0) return;
  if (countX > 256 || countY > 256 || countZ > 256 || countX * countY * countZ > i64(sdfKeyToSlot_.size()) * 4) {
    // Faster to iterate live bricks or clear everything if huge.
    if (countX > 100000 || countY > 100000 || countZ > 100000) {
      clearSdfCache();
      return;
    }
  }

  for (i32 bz = bz0; bz <= bz1; ++bz)
    for (i32 by = by0; by <= by1; ++by)
      for (i32 bx = bx0; bx <= bx1; ++bx) {
        const u32 key = packBrick(bx, by, bz);
        if (key == kEmptyKey) continue;
        const auto it = sdfKeyToSlot_.find(key);
        if (it == sdfKeyToSlot_.end()) continue;
        const u32 slotId = it->second;
        sdfKeyToSlot_.erase(it);
        sdfSlotKey_[slotId] = kEmptyKey;
        freeSdfSlots_.push_back(slotId);
        sdfTableDirty_ = true;
      }
}

void GpuMpmSplash::clearSdfCache() {
  if (sdfKeyToSlot_.empty() && freeSdfSlots_.size() == sdfSlotKey_.size()) return;
  sdfKeyToSlot_.clear();
  freeSdfSlots_.clear();
  for (u32 i = 0; i < sdfSlotKey_.size(); ++i) {
    sdfSlotKey_[i] = kEmptyKey;
    freeSdfSlots_.push_back(i);
  }
  sdfInUse_.clear();
  sdfEvictCursor_ = 0;
  sdfTableDirty_ = true;
}

bool GpuMpmSplash::gridNear(const vec3& p, float margin) const {
  const vec3 d = hlslpp::abs(p - set_.gridOrigin);
  return float(hlslpp::max(d.x, hlslpp::max(d.y, d.z))) <= margin;
}

void GpuMpmSplash::moveGridOrigin(const vec3& near) {
  const float span = float(kBrickSide) * set_.dx;
  const vec3 origin(std::floor(float(near.x) / span) * span, std::floor(float(near.y) / span) * span,
                    std::floor(float(near.z) / span) * span);
  if (float(hlslpp::length(origin - set_.gridOrigin)) == 0.0f) return;
  set_.gridOrigin = origin;
  clearSdfCache();
}

void GpuMpmSplash::flushSdfTable() {
  if (!sdfTableDirty_) return;
  std::fill(sdfHashKey_.begin(), sdfHashKey_.end(), kEmptyKey);
  std::fill(sdfHashVal_.begin(), sdfHashVal_.end(), 0u);
  const u32 mask = sdfHashSize_ - 1;
  for (const auto& [key, slotId] : sdfKeyToSlot_) {
    u32 slot = hashOf(key) & mask;
    for (u32 probe = 0; probe < 64; ++probe) {
      if (sdfHashKey_[slot] == kEmptyKey) {
        sdfHashKey_[slot] = key;
        sdfHashVal_[slot] = slotId;
        break;
      }
      slot = (slot + 1) & mask;
    }
  }
  const VkDeviceSize tableBytes = VkDeviceSize(sdfHashSize_) * sizeof(u32);
  ensureStaging(2 * tableBytes);
  auto* staged = static_cast<u8*>(staging_.mapped);
  std::memcpy(staged, sdfHashKey_.data(), tableBytes);
  std::memcpy(staged + tableBytes, sdfHashVal_.data(), tableBytes);

  check(vkResetCommandBuffer(cmd_, 0), "sdf tbl reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "sdf tbl begin");
  const VkBufferCopy cKey{0, 0, tableBytes};
  const VkBufferCopy cVal{tableBytes, 0, tableBytes};
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SDF_KEY].buffer, 1, &cKey);
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SDF_VAL].buffer, 1, &cVal);
  check(vkEndCommandBuffer(cmd_), "sdf tbl end");
  submit(cmd_);
  sdfTableDirty_ = false;
}

void GpuMpmSplash::setDensity(DensityFn density, const vec3& lo, const vec3& hi, bool onlyMissing) {
  density_ = std::move(density);
  if (!density_) return;

  const float span = float(kBrickSide) * set_.dx;
  const i32 bx0 = i32(std::floor((float(lo.x) - float(set_.gridOrigin.x)) / span)) - 1;
  const i32 by0 = i32(std::floor((float(lo.y) - float(set_.gridOrigin.y)) / span)) - 1;
  const i32 bz0 = i32(std::floor((float(lo.z) - float(set_.gridOrigin.z)) / span)) - 1;
  const i32 bx1 = i32(std::floor((float(hi.x) - float(set_.gridOrigin.x)) / span)) + 1;
  const i32 by1 = i32(std::floor((float(hi.y) - float(set_.gridOrigin.y)) / span)) + 1;
  const i32 bz1 = i32(std::floor((float(hi.z) - float(set_.gridOrigin.z)) / span)) + 1;

  const vec3 mid = 0.5f * (lo + hi);
  std::vector<SdfCandidate> cands;
  for (i32 bz = bz0; bz <= bz1; ++bz)
    for (i32 by = by0; by <= by1; ++by)
      for (i32 bx = bx0; bx <= bx1; ++bx) {
        const u32 key = packBrick(bx, by, bz);
        if (key == kEmptyKey) continue;
        if (onlyMissing && sdfKeyToSlot_.contains(key)) continue;
        const vec3 c = set_.gridOrigin + vec3(float(bx) + 0.5f, float(by) + 0.5f, float(bz) + 0.5f) * span;
        const vec3 d = c - mid;
        cands.push_back({bx, by, bz, key, float(d.x * d.x + d.y * d.y + d.z * d.z)});
      }
  sampleSdf(std::move(cands), sdfInUse_);
}

void GpuMpmSplash::ensureSdfWhereParticles(DensityFn density) {
  density_ = std::move(density);
  sdfInUse_.clear();
  if (!density_ || activeBricks_.empty()) return;
  // The bricks particles stand in, and those around them that a particle can
  // touch before the next call (markReach, from its speed). Asking for more
  // than the cache holds re-samples terrain every tick: boxes around each
  // spout were the whole of a 1.5 s step in a cave on a 10 km planet, and
  // the full ring of 26 around every brick still filled it with air.
  HashMap<u32, u8> want;
  want.reserve(activeBricks_.size() * 4);
  for (const auto& b : activeBricks_) {
    for (i32 dz = -1; dz <= 1; ++dz)
      for (i32 dy = -1; dy <= 1; ++dy)
        for (i32 dx = -1; dx <= 1; ++dx) {
          const u8 ring = (dx | dy | dz) != 0 ? 1u : 0u;
          const u32 bit = u32((dx + 1) + 3 * ((dy + 1) + 3 * (dz + 1)));
          if (ring && !((b.reach >> bit) & 1u)) continue;
          const u32 key = packBrick(b.x + dx, b.y + dy, b.z + dz);
          if (key == kEmptyKey) continue;
          auto [it, fresh] = want.emplace(key, ring);
          if (!fresh) it->second = std::min(it->second, ring);
        }
  }
  std::vector<SdfCandidate> cands;
  for (const auto& [key, ring] : want) {
    if (const auto it = sdfKeyToSlot_.find(key); it != sdfKeyToSlot_.end()) {
      sdfInUse_.push_back(it->second);
      continue;
    }
    const i32 bx = i32(key & 1023u) - kCoordBias, by = i32((key >> 10) & 1023u) - kCoordBias,
              bz = i32((key >> 20) & 1023u) - kCoordBias;
    cands.push_back({bx, by, bz, key, float(ring)});
  }
  sampleSdf(std::move(cands), sdfInUse_);
  // The new ones too: the next spout's request must not evict them.
  sdfInUse_.clear();
  for (const auto& [key, ring] : want)
    if (const auto it = sdfKeyToSlot_.find(key); it != sdfKeyToSlot_.end()) sdfInUse_.push_back(it->second);
}

void GpuMpmSplash::ensureSdfAround(DensityFn density, const std::vector<Particle>& particles) {
  const float span = float(kBrickSide) * set_.dx;
  HashMap<u32, u8> seen;
  activeBricks_.clear(); // of the last advance, which the next makes anew
  for (const Particle& p : particles) {
    const vec3 at = (p.pos - set_.gridOrigin) / span;
    const i32 x = i32(std::floor(float(at.x))), y = i32(std::floor(float(at.y))), z = i32(std::floor(float(at.z)));
    const u32 key = packBrick(x, y, z);
    if (key != kEmptyKey && seen.emplace(key, u8(0)).second) activeBricks_.push_back({x, y, z, ~0u});
  }
  ensureSdfWhereParticles(std::move(density));
}

void GpuMpmSplash::sampleSdf(std::vector<SdfCandidate> cands, const std::vector<u32>& keep) {
  if (cands.empty()) return;
  const u32 maxSlots = std::max(1u, set_.maxSdfBricks);
  if (cands.size() > maxSlots) {
    // Keep the bricks closest to the requested center (or the particles' own
    // bricks before their ring) when the request exceeds the cache cap.
    std::nth_element(cands.begin(), cands.begin() + maxSlots, cands.end(),
                     [](const SdfCandidate& a, const SdfCandidate& b) { return a.dist2 < b.dist2; });
    cands.resize(maxSlots);
  }

  struct Job {
    i32 bx, by, bz;
    u32 slotId;
  };
  std::vector<Job> jobs;
  jobs.reserve(cands.size());
  std::vector<u8> usedInBatch(maxSlots, 0u);
  for (u32 slot : keep)
    if (slot < maxSlots) usedInBatch[slot] = 1u;

  // First pass: bind candidates that already own a slot so eviction never overwrites them.
  std::vector<size_t> needAlloc;
  for (size_t i = 0; i < cands.size(); ++i) {
    if (const auto it = sdfKeyToSlot_.find(cands[i].key); it != sdfKeyToSlot_.end()) {
      const u32 slotId = it->second;
      usedInBatch[slotId] = 1u;
      jobs.push_back({cands[i].bx, cands[i].by, cands[i].bz, slotId});
    } else {
      needAlloc.push_back(i);
    }
  }
  for (size_t idx : needAlloc) {
    const auto& cd = cands[idx];
    u32 slotId = kEmptyKey;
    if (!freeSdfSlots_.empty()) {
      slotId = freeSdfSlots_.back();
      freeSdfSlots_.pop_back();
      sdfSlotKey_[slotId] = cd.key;
      sdfKeyToSlot_.emplace(cd.key, slotId);
    } else if (sdfSlotKey_.size() < maxSlots) {
      slotId = u32(sdfSlotKey_.size());
      sdfSlotKey_.push_back(cd.key);
      sdfKeyToSlot_.emplace(cd.key, slotId);
    } else {
      // Bounded cache full: FIFO-evict an existing slot not already used in this batch.
      for (u32 step = 0; step < maxSlots; ++step) {
        const u32 cand = sdfEvictCursor_ % maxSlots;
        sdfEvictCursor_ = (sdfEvictCursor_ + 1) % maxSlots;
        if (!usedInBatch[cand]) {
          slotId = cand;
          break;
        }
      }
      if (slotId == kEmptyKey) continue;
      const u32 oldKey = sdfSlotKey_[slotId];
      if (oldKey != kEmptyKey) sdfKeyToSlot_.erase(oldKey);
      sdfSlotKey_[slotId] = cd.key;
      sdfKeyToSlot_.emplace(cd.key, slotId);
    }
    usedInBatch[slotId] = 1u;
    jobs.push_back({cd.bx, cd.by, cd.bz, slotId});
  }
  if (jobs.empty()) return;

  const u32 neededCap = u32(sdfSlotKey_.size());
  if (neededCap > sdfBrickCap_) {
    const u32 newCap = std::min(maxSlots, std::max(neededCap, sdfBrickCap_ * 2u));
    constexpr VkBufferUsageFlags storage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buffer old;
    std::swap(old, device_[B_SDF_NODE]);
    make(device_[B_SDF_NODE], VkDeviceSize(newCap) * kBrickCells * 16, storage, Memory::Resident);
    if (old.buffer && sdfBrickCap_ > 0) {
      check(vkResetCommandBuffer(cmd_, 0), "sdf resize reset");
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      check(vkBeginCommandBuffer(cmd_, &bi), "sdf resize begin");
      const VkBufferCopy cp{0, 0, old.size};
      vkCmdCopyBuffer(cmd_, old.buffer, device_[B_SDF_NODE].buffer, 1, &cp);
      check(vkEndCommandBuffer(cmd_), "sdf resize end");
      submit(cmd_);
    }
    destroy(old);
    sdfBrickCap_ = newCap;
    deviceBytes_ = 0;
    for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
    bindAll();
  }

  // Rebuild clean open-addressing hash table (<= maxSdfBricks live entries, zero tombstones).
  std::fill(sdfHashKey_.begin(), sdfHashKey_.end(), kEmptyKey);
  std::fill(sdfHashVal_.begin(), sdfHashVal_.end(), 0u);
  const u32 mask = sdfHashSize_ - 1;
  for (const auto& [key, slotId] : sdfKeyToSlot_) {
    u32 slot = hashOf(key) & mask;
    for (u32 probe = 0; probe < 64; ++probe) {
      if (sdfHashKey_[slot] == kEmptyKey) {
        sdfHashKey_[slot] = key;
        sdfHashVal_[slot] = slotId;
        break;
      }
      slot = (slot + 1) & mask;
    }
  }
  sdfTableDirty_ = false;

  const VkDeviceSize tableBytes = VkDeviceSize(sdfHashSize_) * sizeof(u32);
  const VkDeviceSize nodeBytes = VkDeviceSize(jobs.size()) * kBrickCells * 16;
  ensureStaging(2 * tableBytes + nodeBytes);
  auto* staged = static_cast<u8*>(staging_.mapped);
  std::memcpy(staged, sdfHashKey_.data(), tableBytes);
  std::memcpy(staged + tableBytes, sdfHashVal_.data(), tableBytes);
  auto* nodes = reinterpret_cast<float*>(staged + 2 * tableBytes);

  const float eps = 0.25f * set_.dx;
  parallelFor(jobs.size(), [&](size_t j) {
    const auto& jb = jobs[j];
    float* dst = nodes + j * kBrickCells * 4;
    for (u32 lz = 0; lz < kBrickSide; ++lz)
      for (u32 ly = 0; ly < kBrickSide; ++ly)
        for (u32 lx = 0; lx < kBrickSide; ++lx) {
          const vec3 p = set_.gridOrigin + vec3(float(jb.bx * 8 + i32(lx)), float(jb.by * 8 + i32(ly)),
                                                float(jb.bz * 8 + i32(lz))) *
                                               set_.dx;
          const float d = density_(p);
          float nx = 0.0f, ny = 1.0f, nz = 0.0f;
          if (std::abs(d) < 3.0f * set_.dx) {
            nx = density_(p + vec3(eps, 0, 0)) - density_(p - vec3(eps, 0, 0));
            ny = density_(p + vec3(0, eps, 0)) - density_(p - vec3(0, eps, 0));
            nz = density_(p + vec3(0, 0, eps)) - density_(p - vec3(0, 0, eps));
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (len > 1e-6f) {
              nx /= len;
              ny /= len;
              nz /= len;
            }
          }
          const u32 c = lx + 8 * (ly + 8 * lz);
          dst[4 * c + 0] = nx;
          dst[4 * c + 1] = ny;
          dst[4 * c + 2] = nz;
          dst[4 * c + 3] = d;
        }
  });

  check(vkResetCommandBuffer(cmd_, 0), "sdf up reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "sdf up begin");
  const VkBufferCopy cKey{0, 0, tableBytes};
  const VkBufferCopy cVal{tableBytes, 0, tableBytes};
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SDF_KEY].buffer, 1, &cKey);
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SDF_VAL].buffer, 1, &cVal);

  const VkDeviceSize stride = VkDeviceSize(kBrickCells) * 16;
  std::vector<VkBufferCopy> regs;
  regs.reserve(jobs.size());
  for (size_t j = 0; j < jobs.size(); ++j)
    regs.push_back({2 * tableBytes + stride * j, stride * jobs[j].slotId, stride});
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SDF_NODE].buffer, u32(regs.size()), regs.data());
  check(vkEndCommandBuffer(cmd_), "sdf up end");
  submit(cmd_);
}

double GpuMpmSplash::spawnBox(const vec3& lo, const vec3& hi, const vec3& initialVel) {
  // Spawn 2x2x2 = 8 particles per dx^3 cell (standard quadratic B-spline MPM density).
  const float sub = 0.5f * set_.dx;
  const double pVol = double(sub) * double(sub) * double(sub);
  const u32 pQuanta = std::max(1u, u32(std::llround(pVol / kQuantum)));

  std::vector<Particle> list;
  for (float z = lo.z + 0.5f * sub; z < hi.z; z += sub)
    for (float y = lo.y + 0.5f * sub; y < hi.y; y += sub)
      for (float x = lo.x + 0.5f * sub; x < hi.x; x += sub) {
        if (particleCount_ + list.size() >= set_.maxParticles) break;
        const vec3 p(x, y, z);
        if (density_ && density_(p) <= 0.0f) continue;
        list.push_back({p, 1.0f, initialVel, 0.0f, pQuanta, 1u});
      }
  return spawnParticles(list);
}

double GpuMpmSplash::spawnParticles(const std::vector<Particle>& list) {
  if (list.empty() || particleCount_ >= set_.maxParticles) return 0.0;
  const u32 n = std::min(u32(list.size()), set_.maxParticles - particleCount_);
  const VkDeviceSize bytes = VkDeviceSize(n) * sizeof(GpuMpmParticle);
  ensureStaging(bytes);

  auto* dst = static_cast<GpuMpmParticle*>(staging_.mapped);
  u64 addQ = 0;
  for (u32 i = 0; i < n; ++i) {
    const auto& p = list[i];
    dst[i] = {};
    dst[i].posJ[0] = p.pos.x;
    dst[i].posJ[1] = p.pos.y;
    dst[i].posJ[2] = p.pos.z;
    dst[i].posJ[3] = p.J;
    dst[i].velAge[0] = p.vel.x;
    dst[i].velAge[1] = p.vel.y;
    dst[i].velAge[2] = p.vel.z;
    dst[i].velAge[3] = p.submergeAge;
    dst[i].c0[3] = std::bit_cast<float>(p.waterQ);
    dst[i].c1[3] = std::bit_cast<float>(p.flags);
    addQ += p.waterQ;
  }

  check(vkResetCommandBuffer(cmd_, 0), "spawn reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "spawn begin");
  const VkBufferCopy cp{0, VkDeviceSize(particleCount_) * sizeof(GpuMpmParticle), bytes};
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_PARTICLES].buffer, 1, &cp);
  check(vkEndCommandBuffer(cmd_), "spawn end");
  submit(cmd_);

  particleCount_ += n;
  addedQ_ += addQ;
  stats_.storedQuanta += addQ;
  stats_.storedVolume = double(stats_.storedQuanta) * kQuantum;
  stats_.activeParticles = particleCount_;
  return double(addQ) * kQuantum;
}

double GpuMpmSplash::spawnSphere(const vec3& center, float radius, const vec3& initialVel) {
  if (!(radius > 0.0f) || particleCount_ >= set_.maxParticles) return 0.0;
  const float sub = 0.5f * set_.dx;
  const double pVol = double(sub) * double(sub) * double(sub);
  const u32 pQuanta = std::max(1u, u32(std::llround(pVol / kQuantum)));
  const float r2 = radius * radius;

  std::vector<Particle> list;
  for (float z = float(center.z) - radius + 0.5f * sub; z <= float(center.z) + radius; z += sub)
    for (float y = float(center.y) - radius + 0.5f * sub; y <= float(center.y) + radius; y += sub)
      for (float x = float(center.x) - radius + 0.5f * sub; x <= float(center.x) + radius; x += sub) {
        if (particleCount_ + list.size() >= set_.maxParticles) break;
        const float dx = x - float(center.x), dy = y - float(center.y), dz = z - float(center.z);
        if (dx * dx + dy * dy + dz * dz > r2) continue;
        const vec3 p(x, y, z);
        if (density_ && density_(p) <= 0.0f) continue;
        list.push_back({p, 1.0f, initialVel, 0.0f, pQuanta, 1u});
      }
  return spawnParticles(list);
}

void GpuMpmSplash::setSurfaceMap(float ox, float oz, float spacing, u32 nx, u32 nz,
                                 const float* dataRgba4, float absorbTime) {
  if (!nx || !nz || !dataRgba4 || !(spacing > 0.0f)) {
    clearSurfaceMap();
    return;
  }
  const VkDeviceSize bytes = VkDeviceSize(nx) * VkDeviceSize(nz) * 16;
  if (device_[B_SURF_MAP].size < bytes) {
    constexpr VkBufferUsageFlags storage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    destroy(device_[B_SURF_MAP]);
    make(device_[B_SURF_MAP], std::max(bytes, device_[B_SURF_MAP].size * 2), storage, Memory::Resident);
    deviceBytes_ = 0;
    for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
    bindAll();
  }
  ensureStaging(bytes);
  std::memcpy(staging_.mapped, dataRgba4, bytes);
  check(vkResetCommandBuffer(cmd_, 0), "surf reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "surf begin");
  const VkBufferCopy cp{0, 0, bytes};
  vkCmdCopyBuffer(cmd_, staging_.buffer, device_[B_SURF_MAP].buffer, 1, &cp);
  check(vkEndCommandBuffer(cmd_), "surf end");
  submit(cmd_);

  hasSurf_ = true;
  surfOx_ = ox;
  surfOz_ = oz;
  surfSpacing_ = spacing;
  surfNx_ = nx;
  surfNz_ = nz;
  absorbTime_ = absorbTime;
}

VkBuffer GpuMpmSplash::surfaceMapTarget(float ox, float oz, float spacing, u32 nx, u32 nz, float absorbTime) {
  if (!nx || !nz || !(spacing > 0.0f)) {
    clearSurfaceMap();
    return VK_NULL_HANDLE;
  }
  const VkDeviceSize bytes = VkDeviceSize(nx) * VkDeviceSize(nz) * 16;
  if (device_[B_SURF_MAP].size < bytes) {
    constexpr VkBufferUsageFlags storage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    destroy(device_[B_SURF_MAP]);
    make(device_[B_SURF_MAP], std::max(bytes, device_[B_SURF_MAP].size * 2), storage, Memory::Resident);
    deviceBytes_ = 0;
    for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
    bindAll();
  }
  hasSurf_ = true;
  surfOx_ = ox;
  surfOz_ = oz;
  surfSpacing_ = spacing;
  surfNx_ = nx;
  surfNz_ = nz;
  absorbTime_ = absorbTime;
  return device_[B_SURF_MAP].buffer;
}

void GpuMpmSplash::setSurfaceFrame(const vec3& centre, const vec3& t1, const vec3& t2, float radius) {
  surfC_ = centre;
  surfT1_ = t1;
  surfT2_ = t2;
  surfRadius_ = radius;
}

void GpuMpmSplash::clearSurfaceMap(float planetAbsorbTime) {
  hasSurf_ = false;
  surfNx_ = surfNz_ = 0;
  absorbTime_ = planetAbsorbTime;
}

std::vector<GpuMpmSplash::AbsorbEvent> GpuMpmSplash::takeAbsorbed() {
  return std::exchange(absorbed_, {});
}

std::vector<GpuMpmSplash::GridBrickMass> GpuMpmSplash::downloadGridMass() {
  const u32 nb = std::min(stats_.activeBricks, set_.maxBricks);
  if (!nb || !particleCount_) return {};
  const VkDeviceSize coordBytes = VkDeviceSize(nb) * 16;
  const VkDeviceSize velBytes = VkDeviceSize(nb) * kBrickCells * 16;
  ensureReadback(coordBytes + velBytes);

  check(vkResetCommandBuffer(cmd_, 0), "grid dl reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "grid dl begin");
  barrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  const VkBufferCopy cCoord{0, 0, coordBytes};
  const VkBufferCopy cVel{0, coordBytes, velBytes};
  vkCmdCopyBuffer(cmd_, device_[B_BRICK_COORD].buffer, readback_.buffer, 1, &cCoord);
  vkCmdCopyBuffer(cmd_, device_[B_GRID_VEL].buffer, readback_.buffer, 1, &cVel);
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd_), "grid dl end");
  submit(cmd_);

  const auto* base = static_cast<const u8*>(readback_.mapped);
  const auto* coords = reinterpret_cast<const i32*>(base);
  const auto* vels = reinterpret_cast<const float*>(base + coordBytes);
  std::vector<GridBrickMass> out(nb);
  parallelFor(nb, [&](size_t b) {
    out[b].coord = {coords[4 * b + 0], coords[4 * b + 1], coords[4 * b + 2]};
    const float* src = vels + b * kBrickCells * 4;
    for (u32 c = 0; c < kBrickCells; ++c) out[b].mass[c] = src[4 * c + 3];
  });
  return out;
}

void GpuMpmSplash::clearParticles() {
  particleCount_ = 0;
  sdfInUse_.clear();
  addedQ_ = 0;
  absorbed_.clear();
  stats_ = {};
}

void GpuMpmSplash::advance(u32 ticks) {
  if (!ticks || !particleCount_) {
    activeBricks_.clear();
    sdfInUse_.clear();
    return;
  }
  const VkDeviceSize reachAt = kCoordsAt + VkDeviceSize(set_.maxBricks) * 16; // in the readback
  ensureReadback(reachAt + VkDeviceSize(set_.maxBricks) * 4);
  if (sdfTableDirty_) flushSdfTable();
  const auto start = std::chrono::steady_clock::now();

  const float maxWave = std::max(set_.soundSpeed, stats_.maxSpeed + set_.soundSpeed * 0.5f);
  const float dtMax = set_.cfl * set_.dx / std::max(maxWave, 1.0f);
  const u32 substeps = std::clamp(u32(std::ceil(set_.tick / dtMax - 1e-6f)), 1u, 16u);
  const float dt = set_.tick / float(substeps);

  const float gMag = set_.radialGravity > 0.0f
                         ? set_.radialGravity
                         : std::sqrt(set_.gravity.x * set_.gravity.x + set_.gravity.y * set_.gravity.y +
                                     set_.gravity.z * set_.gravity.z);
  const float airDrag = set_.terminalSpeed > 0.0f ? gMag / (set_.terminalSpeed * set_.terminalSpeed) : 0.0f;

  GpuMpmParams gp{};
  gp.particleCount = particleCount_;
  gp.hashMask = set_.hashSize - 1u;
  gp.maxBricks = set_.maxBricks;
  gp.sdfHashMask = !sdfKeyToSlot_.empty() ? (sdfHashSize_ - 1u) : 0u;
  gp.dx = set_.dx;
  gp.invDx = 1.0f / set_.dx;
  gp.dt = dt;
  gp.quantum = float(kQuantum);
  gp.gravity[0] = set_.gravity.x;
  gp.gravity[1] = set_.gravity.y;
  gp.gravity[2] = set_.gravity.z;
  gp.gravity[3] = set_.radialGravity;
  gp.gridOrigin[0] = set_.gridOrigin.x;
  gp.gridOrigin[1] = set_.gridOrigin.y;
  gp.gridOrigin[2] = set_.gridOrigin.z;
  gp.gridOrigin[3] = set_.soundSpeed;
  gp.eosParams[0] = set_.gamma;
  gp.eosParams[1] = set_.viscosity;
  gp.eosParams[2] = airDrag;
  gp.eosParams[3] = set_.speedLimit;
  gp.boundsMin[0] = boundsMin_.x;
  gp.boundsMin[1] = boundsMin_.y;
  gp.boundsMin[2] = boundsMin_.z;
  gp.boundsMin[3] = hasBounds_ ? 1.0f : 0.0f;
  gp.boundsMax[0] = boundsMax_.x;
  gp.boundsMax[1] = boundsMax_.y;
  gp.boundsMax[2] = boundsMax_.z;
  gp.boundsMax[3] = set_.wallFriction;
  gp.surfOrigin[0] = surfOx_;
  gp.surfOrigin[1] = surfOz_;
  gp.surfOrigin[2] = surfSpacing_;
  gp.surfOrigin[3] = hasSurf_ ? 1.0f : 0.0f;
  gp.surfParams[0] = float(surfNx_);
  gp.surfParams[1] = float(surfNz_);
  gp.surfParams[2] = absorbTime_;
  gp.surfParams[3] = float(kMaxAbsorb);
  if (hasSurf_ && surfRadius_ > 0.0f) {
    for (u32 i = 0; i < 3; ++i) {
      gp.surfFrameC[i] = surfC_[i];
      gp.surfT1[i] = surfT1_[i];
      gp.surfT2[i] = surfT2_[i];
    }
    gp.surfFrameC[3] = surfRadius_;
  }
  gp.surfT1[3] = set_.tick;
  gp.surfT2[3] = thinWalls_ ? 1.0f : 0.0f;
  std::memcpy(params_.mapped, &gp, sizeof(gp));

  const u32 hashGroups = (set_.hashSize + 63u) / 64u;
  const u32 pGroups = (particleCount_ + 63u) / 64u;

  for (u32 t = 0; t < ticks; ++t) {
    check(vkResetCommandBuffer(cmd_, 0), "mpm reset");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd_, &bi), "mpm begin");

    if (t == 0) {
      // Zero absorb counter [9] and compact counter [10] at start of advance().
      vkCmdFillBuffer(cmd_, device_[B_CTRL].buffer, 9 * sizeof(u32), 2 * sizeof(u32), 0);
      barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }

    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &descSet_, 0, nullptr);
    const auto computeBarrier = [&] {
      barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };

    for (u32 s = 0; s < substeps; ++s) {
      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_RESET]);
      vkCmdDispatch(cmd_, hashGroups, 1, 1);
      computeBarrier();

      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_ALLOC]);
      vkCmdDispatch(cmd_, pGroups, 1, 1);
      computeBarrier();

      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_PREP_IND]);
      vkCmdDispatch(cmd_, 1, 1, 1);
      barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_CLEAR_GRID]);
      vkCmdDispatchIndirect(cmd_, device_[B_CTRL].buffer, 0);
      computeBarrier();

      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_P2G]);
      vkCmdDispatch(cmd_, pGroups, 1, 1);
      computeBarrier();

      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_GRID]);
      vkCmdDispatchIndirect(cmd_, device_[B_CTRL].buffer, 0);
      computeBarrier();

      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_G2P]);
      vkCmdDispatch(cmd_, pGroups, 1, 1);
      computeBarrier();
    }

    if (t + 1 == ticks) {
      vkCmdFillBuffer(cmd_, device_[B_CTRL].buffer, 5 * sizeof(u32), 4 * sizeof(u32), 0);
      barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_SUMMARY]);
      vkCmdDispatch(cmd_, pGroups, 1, 1);
      barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      const VkBufferCopy cp[2] = {{0, 0, 11 * sizeof(u32)},
                                  {kReachBytesAt, reachAt, VkDeviceSize(set_.maxBricks) * 4}};
      vkCmdCopyBuffer(cmd_, device_[B_CTRL].buffer, readback_.buffer, 2, cp);
      // The bricks particles stand in, for ensureSdfWhereParticles.
      const VkBufferCopy cc{0, kCoordsAt, VkDeviceSize(set_.maxBricks) * 16};
      vkCmdCopyBuffer(cmd_, device_[B_BRICK_COORD].buffer, readback_.buffer, 1, &cc);
      barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    }
    check(vkEndCommandBuffer(cmd_), "mpm end");
    submit(cmd_);
  }

  const auto* c = static_cast<const u32*>(readback_.mapped);
  {
    const u32 n = std::min(c[3], set_.maxBricks);
    const auto* coords = reinterpret_cast<const i32*>(static_cast<const u8*>(readback_.mapped) + kCoordsAt);
    activeBricks_.resize(n);
    const auto* reach = reinterpret_cast<const u32*>(static_cast<const u8*>(readback_.mapped) + reachAt);
    stats_.bricksWithoutTerrain = 0;
    for (u32 i = 0; i < n; ++i) {
      activeBricks_[i] = {coords[4 * i], coords[4 * i + 1], coords[4 * i + 2], reach[i]};
      stats_.bricksWithoutTerrain += coords[4 * i + 3] < 0;
    }
  }
  stats_.activeBricks = c[3];
  stats_.overflowBricks = c[4];
  stats_.storedQuanta = (u64(c[6]) << 32) | u64(c[5]);
  stats_.storedVolume = double(stats_.storedQuanta) * kQuantum;
  stats_.maxSpeed = std::bit_cast<float>(c[7]);
  stats_.activeParticles = c[8];
  const u32 absorbedCount = std::min(c[9], kMaxAbsorb);
  stats_.substeps = substeps * ticks;

  // Read back absorbed particles and compact live particles so continuous waterfalls
  // recycle slots indefinitely without hitting maxParticles.
  if (absorbedCount > 0) {
    const VkDeviceSize aBytes = VkDeviceSize(absorbedCount) * sizeof(GpuAbsorbEvent);
    ensureReadback(aBytes);
    check(vkResetCommandBuffer(cmd_, 0), "abs reset");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd_, &bi), "abs begin");
    const VkBufferCopy ac{0, 0, aBytes};
    vkCmdCopyBuffer(cmd_, device_[B_ABSORB].buffer, readback_.buffer, 1, &ac);
    barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);

    if (stats_.activeParticles > 0) {
      vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &descSet_, 0, nullptr);
      vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[P_MPM_COMPACT]);
      vkCmdDispatch(cmd_, pGroups, 1, 1);
      barrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      const VkBufferCopy cc{0, 0, VkDeviceSize(stats_.activeParticles) * sizeof(GpuMpmParticle)};
      vkCmdCopyBuffer(cmd_, device_[B_PARTICLES_TMP].buffer, device_[B_PARTICLES].buffer, 1, &cc);
    }
    check(vkEndCommandBuffer(cmd_), "abs end");
    submit(cmd_);

    const auto* ev = static_cast<const GpuAbsorbEvent*>(readback_.mapped);
    absorbed_.reserve(absorbed_.size() + absorbedCount);
    for (u32 i = 0; i < absorbedCount; ++i) {
      absorbed_.push_back({
          vec3(ev[i].posQ[0], ev[i].posQ[1], ev[i].posQ[2]),
          vec3(ev[i].velPad[0], ev[i].velPad[1], ev[i].velPad[2]),
          std::bit_cast<u32>(ev[i].posQ[3]),
      });
    }
    particleCount_ = stats_.activeParticles;
  }

  stats_.lastTickMs =
      std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count() / float(ticks);
}

std::vector<GpuMpmSplash::Particle> GpuMpmSplash::downloadParticles() {
  if (!particleCount_) return {};
  const VkDeviceSize bytes = VkDeviceSize(particleCount_) * sizeof(GpuMpmParticle);
  ensureReadback(bytes);

  check(vkResetCommandBuffer(cmd_, 0), "dl reset");
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  check(vkBeginCommandBuffer(cmd_, &bi), "dl begin");
  barrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  const VkBufferCopy cp{0, 0, bytes};
  vkCmdCopyBuffer(cmd_, device_[B_PARTICLES].buffer, readback_.buffer, 1, &cp);
  barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
  check(vkEndCommandBuffer(cmd_), "dl end");
  submit(cmd_);

  const auto* src = static_cast<const GpuMpmParticle*>(readback_.mapped);
  std::vector<Particle> out(particleCount_);
  for (u32 i = 0; i < particleCount_; ++i) {
    out[i].pos = vec3(src[i].posJ[0], src[i].posJ[1], src[i].posJ[2]);
    out[i].J = src[i].posJ[3];
    out[i].vel = vec3(src[i].velAge[0], src[i].velAge[1], src[i].velAge[2]);
    out[i].submergeAge = src[i].velAge[3];
    out[i].waterQ = std::bit_cast<u32>(src[i].c0[3]);
    out[i].flags = std::bit_cast<u32>(src[i].c1[3]);
  }
  return out;
}

} // namespace cms
