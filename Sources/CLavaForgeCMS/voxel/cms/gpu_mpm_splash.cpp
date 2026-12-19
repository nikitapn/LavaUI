#include "voxel/cms/gpu_mpm_splash.hpp"
#include "voxel/cms/parallel.hpp"
#include "spv/mpm_splash.h"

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

struct GpuMpmParams {
  u32   particleCount, hashMask, maxBricks, sdfHashMask;
  float dx, invDx, dt, quantum;
  float gravity[4];
  float gridOrigin[4]; // xyz: origin, w: soundSpeed
  float eosParams[4];  // x: gamma, y: viscosity, z: airDrag, w: speedLimit
  float boundsMin[4];  // xyz: min, w: enabled (> 0.5)
  float boundsMax[4];  // xyz: max, w: wallFriction
};
static_assert(sizeof(GpuMpmParams) == 112);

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
  make(device_[B_CTRL], 64, storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, Memory::Resident);

  // Placeholder minimal SDF buffers until setDensity() populates them.
  sdfHashKey_.assign(sdfHashSize_, kEmptyKey);
  sdfHashVal_.assign(sdfHashSize_, 0u);
  make(device_[B_SDF_KEY], VkDeviceSize(sdfHashSize_) * sizeof(u32), storage, Memory::Resident);
  make(device_[B_SDF_VAL], VkDeviceSize(sdfHashSize_) * sizeof(u32), storage, Memory::Resident);
  make(device_[B_SDF_NODE], kBrickCells * 16, storage, Memory::Resident);
  sdfBrickCap_ = 1;

  ensureReadback(64);
  deviceBytes_ = 0;
  for (u32 i = 1; i < kBindings; ++i) deviceBytes_ += device_[i].size;
  bindAll();
}

GpuMpmSplash::~GpuMpmSplash() {
  if (!ctx_.device) return;
  {
    std::unique_lock<std::mutex> lock;
    if (ctx_.queueMutex) lock = std::unique_lock(*ctx_.queueMutex);
    vkQueueWaitIdle(ctx_.queue);
  }
  for (u32 i = 1; i < kBindings; ++i) destroy(device_[i]);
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

void GpuMpmSplash::setDensity(DensityFn density, const vec3& lo, const vec3& hi) {
  density_ = std::move(density);
  if (!density_) return;

  const float span = float(kBrickSide) * set_.dx;
  const i32 bx0 = i32(std::floor((lo.x - set_.gridOrigin.x) / span)) - 1;
  const i32 by0 = i32(std::floor((lo.y - set_.gridOrigin.y) / span)) - 1;
  const i32 bz0 = i32(std::floor((lo.z - set_.gridOrigin.z) / span)) - 1;
  const i32 bx1 = i32(std::floor((hi.x - set_.gridOrigin.x) / span)) + 1;
  const i32 by1 = i32(std::floor((hi.y - set_.gridOrigin.y) / span)) + 1;
  const i32 bz1 = i32(std::floor((hi.z - set_.gridOrigin.z) / span)) + 1;

  struct Job {
    i32 bx, by, bz;
    u32 slotId;
  };
  std::vector<Job> jobs;
  const u32 mask = sdfHashSize_ - 1;
  for (i32 bz = bz0; bz <= bz1; ++bz)
    for (i32 by = by0; by <= by1; ++by)
      for (i32 bx = bx0; bx <= bx1; ++bx) {
        const u32 key = packBrick(bx, by, bz);
        if (key == kEmptyKey) continue;
        u32 slot = hashOf(key) & mask;
        u32 id = kEmptyKey;
        for (u32 probe = 0; probe < 64; ++probe) {
          if (sdfHashKey_[slot] == key) {
            id = sdfHashVal_[slot];
            break;
          }
          if (sdfHashKey_[slot] == kEmptyKey) {
            id = sdfBrickCount_++;
            sdfHashKey_[slot] = key;
            sdfHashVal_[slot] = id;
            break;
          }
          slot = (slot + 1) & mask;
        }
        if (id != kEmptyKey) jobs.push_back({bx, by, bz, id});
      }
  if (jobs.empty()) return;

  if (sdfBrickCount_ > sdfBrickCap_) {
    const u32 newCap = std::max(sdfBrickCount_, sdfBrickCap_ * 2u);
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
  return double(addQ) * kQuantum;
}

void GpuMpmSplash::clearParticles() {
  particleCount_ = 0;
  addedQ_ = 0;
  stats_ = {};
}

void GpuMpmSplash::advance(u32 ticks) {
  if (!ticks || !particleCount_) return;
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
  gp.sdfHashMask = sdfBrickCount_ > 0 ? (sdfHashSize_ - 1u) : 0u;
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
  std::memcpy(params_.mapped, &gp, sizeof(gp));

  const u32 hashGroups = (set_.hashSize + 63u) / 64u;
  const u32 pGroups = (particleCount_ + 63u) / 64u;

  for (u32 t = 0; t < ticks; ++t) {
    check(vkResetCommandBuffer(cmd_, 0), "mpm reset");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd_, &bi), "mpm begin");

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
      const VkBufferCopy cp{0, 0, 9 * sizeof(u32)};
      vkCmdCopyBuffer(cmd_, device_[B_CTRL].buffer, readback_.buffer, 1, &cp);
      barrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    }
    check(vkEndCommandBuffer(cmd_), "mpm end");
    submit(cmd_);
  }

  const auto* c = static_cast<const u32*>(readback_.mapped);
  stats_.activeBricks = c[3];
  stats_.overflowBricks = c[4];
  stats_.storedQuanta = (u64(c[6]) << 32) | u64(c[5]);
  stats_.storedVolume = double(stats_.storedQuanta) * kQuantum;
  stats_.maxSpeed = std::bit_cast<float>(c[7]);
  stats_.activeParticles = c[8];
  stats_.substeps = substeps * ticks;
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
