#pragma once

// Forge Planetary Water v2 (Phase H2): Bounded GPU MLS-MPM fluid splash & jet
// solver modeled on Hu et al. 2018 (taichi_mpm). Tracks scalar volume ratio J
// + Tait EOS + APIC affine velocity C on a dynamic GPU sparse 8^3 brick grid.
// Built alongside VolumeFlow/GpuVolumeFlow without removing VOF+MAC.

#include "voxel/cms/compute_context.hpp"
#include "voxel/cms/gpu_buffer.hpp"
#include "voxel/cms/layered_flow.hpp"

#include <array>
#include <vector>

namespace cms {

class GpuMpmSplash {
public:
  static constexpr u32 kBrickSide = 8;
  static constexpr u32 kBrickCells = kBrickSide * kBrickSide * kBrickSide;
  static constexpr double kQuantum = LayeredFlow::kQuantum; // 2^-16 m^3 (shared with LayeredFlow!)

  struct Settings {
    u32    maxParticles = 131072; // hard cap keeps GPU cost <= ~1-5 ms/tick (~10 MiB)
    u32    maxBricks = 1024;      // dynamic sparse 8^3 MPM grid brick cap (~16 MiB grid)
    u32    hashSize = 4096;       // power of 2 (>= 4 * maxBricks)
    float  dx = 0.5f;             // grid cell spacing (m)
    float  tick = 0.05f;          // simulation tick duration (s)
    float  soundSpeed = 18.0f;    // Tait EOS artificial sound speed c_s (m/s)
    float  gamma = 7.0f;          // Tait EOS exponent
    float  viscosity = 0.002f;    // kinematic viscosity nu (m^2/s)
    float  terminalSpeed = 20.0f; // air drag terminal speed (m/s, 0: none)
    float  speedLimit = 40.0f;    // safety velocity clamp (m/s)
    float  wallFriction = 0.1f;   // Coulomb wall friction against terrain SDF
    float  cfl = 0.35f;           // acoustic/advective CFL fraction
    vec3   gridOrigin = vec3(0.0f);
    vec3   gravity = vec3(0.0f, -9.81f, 0.0f);
    float  radialGravity = 0.0f;  // > 0: radial magnitude toward `gravity` planet center
  };

  struct Particle {
    vec3  pos{};
    float J = 1.0f;
    vec3  vel{};
    float submergeAge = 0.0f;
    u32   waterQ = 0; // exact fixed-point volume in units of kQuantum m^3
    u32   flags = 1;  // bit 0: active
  };

  struct Stats {
    u32    activeParticles = 0;
    u32    activeBricks = 0;
    u32    overflowBricks = 0;
    u32    substeps = 0;
    u64    storedQuanta = 0;
    double storedVolume = 0.0; // m^3
    float  maxSpeed = 0.0f;
    float  lastTickMs = 0.0f;
  };

  GpuMpmSplash(const ComputeContext& ctx, Settings settings);
  ~GpuMpmSplash();
  GpuMpmSplash(const GpuMpmSplash&) = delete;
  GpuMpmSplash& operator=(const GpuMpmSplash&) = delete;

  // Optional analytic bounding box collider (for tests / standalone containment).
  void setBounds(const vec3& lo, const vec3& hi);
  void clearBounds();

  // Sample `density` (negative rock, positive open) into the persistent GPU SDF
  // brick cache for all 8^3 MPM bricks overlapping [lo, hi].
  void setDensity(DensityFn density, const vec3& lo, const vec3& hi);

  // Spawn particles filling [lo, hi] at ~8 particles per dx^3 cell (respecting density if set).
  // Returns exact m^3 added.
  double spawnBox(const vec3& lo, const vec3& hi, const vec3& initialVel = vec3(0.0f));

  // Spawn explicit particles (e.g. from LayeredFlow::DropEvent in Phase H3).
  // Returns exact m^3 added.
  double spawnParticles(const std::vector<Particle>& list);

  // Clear all active particles.
  void clearParticles();

  // Advance `ticks` simulation ticks on the GPU.
  void advance(u32 ticks);

  // Download active particles to host (for tests / inspection).
  std::vector<Particle> downloadParticles();

  const Settings& settings() const { return set_; }
  const Stats& stats() const { return stats_; }
  u64 addedQuanta() const { return addedQ_; }
  double addedVolume() const { return double(addedQ_) * kQuantum; }
  size_t deviceBytes() const { return deviceBytes_; }

private:
  using Buffer = GpuBuffer;
  using Memory = GpuMemory;

  static constexpr u32 kPasses = 8;
  static constexpr u32 kBindings = 11; // 0: UBO, 1..10: SSBOs

  void make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory mem);
  void destroy(Buffer& b);
  void ensureStaging(VkDeviceSize bytes);
  void ensureReadback(VkDeviceSize bytes);
  void bindAll();
  void submit(VkCommandBuffer cmd);

  ComputeContext ctx_;
  Settings set_;
  DensityFn density_;
  bool hasBounds_ = false;
  vec3 boundsMin_{}, boundsMax_{};

  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
  VkPipeline passes_[kPasses] = {};
  VkDescriptorPool descPool_ = VK_NULL_HANDLE;
  VkDescriptorSet descSet_ = VK_NULL_HANDLE;
  VkCommandPool cmdPool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;

  Buffer params_;
  Buffer device_[kBindings]; // indices 1..10 used
  Buffer staging_;
  Buffer readback_;

  // Host-side index of cached SDF bricks.
  u32 sdfHashSize_ = 16384;
  u32 sdfBrickCap_ = 0;
  std::vector<u32> sdfHashKey_;
  std::vector<u32> sdfHashVal_;
  u32 sdfBrickCount_ = 0;

  u32 particleCount_ = 0;
  u64 addedQ_ = 0;
  VkDeviceSize deviceBytes_ = 0;
  Stats stats_{};
};

} // namespace cms
