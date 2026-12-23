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
  // Falling particles drawn as streaks (mpm_surface.comp's streakOf): only
  // those this fast, trailing what they travel in kStreakTime, at most
  // kStreakMaxLength. Slower water is a splash, which the surface shows.
  static constexpr float kStreakMinSpeed = 2.0f;
  static constexpr float kStreakTime = 0.25f;
  static constexpr float kStreakMaxLength = 4.0f;

  struct Settings {
    u32    maxParticles = 131072; // hard cap keeps GPU cost <= ~1-5 ms/tick (~10 MiB)
    u32    maxBricks = 1024;      // dynamic sparse 8^3 MPM grid brick cap (~16 MiB grid)
    u32    maxSdfBricks = 1024;   // persistent terrain SDF brick cache cap (8 MiB hard ceiling)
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

  struct AbsorbEvent {
    vec3 pos{};
    vec3 vel{};
    u32  waterQ = 0; // exact fixed-point volume returned to Tier 2 (2.5D SWE)
  };

  struct GridBrickMass {
    std::array<i32, 3> coord{};
    std::array<float, kBrickCells> mass{}; // nodal volume in m^3 (from P2G quadratic B-spline)
  };

  struct Stats {
    u32    activeParticles = 0;
    u32    activeBricks = 0;
    u32    overflowBricks = 0;
    u32    substeps = 0;
    u32    bricksWithoutTerrain = 0; // active bricks no terrain was cached for: walls they cannot feel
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

  // Update density callback without sampling any bricks (used for lazy SDF caching).
  void setDensityFn(DensityFn density) { density_ = std::move(density); }
  // Whether that density has walls thinner than the grid sees: particles are
  // then held out of them one by one.
  void setThinWalls(bool any) { thinWalls_ = any; }

  // Sample `density` (negative rock, positive open) into the persistent GPU SDF
  // brick cache for all 8^3 MPM bricks overlapping [lo, hi], evicting LRU/FIFO
  // slots if the cache reaches `maxSdfBricks`. When `onlyMissing` is true, bricks
  // already present in the cache are skipped (zero work if already cached).
  void setDensity(DensityFn density, const vec3& lo, const vec3& hi, bool onlyMissing = false);
  void ensureSdf(DensityFn density, const vec3& lo, const vec3& hi) {
    setDensity(std::move(density), lo, hi, true);
  }
  // Samples the terrain the last advance's particles can reach: the bricks
  // they stand in and one around them, skipping those cached. Call after
  // advance, so the next one collides with what is there.
  void ensureSdfWhereParticles(DensityFn density);
  // The same round particles that are about to be spawned, all at once: a
  // box round each asks for the same bricks over and over, and thousands of
  // them on a planet took minutes.
  void ensureSdfAround(DensityFn density, const std::vector<Particle>& particles);

  // Lazily invalidate cached SDF bricks overlapping [lo, hi] without resampling
  // or touching Vulkan until particles actually run.
  void invalidateSdf(const vec3& lo, const vec3& hi);
  void clearSdfCache();

  // The grid reaches kGridReachBricks bricks of 8 cells either side of
  // Settings::gridOrigin, about 2 km at dx 0.5: a particle further out is
  // handed back to the 2.5D water (mpm_splash.comp's G2P). True when `p`
  // lies within `margin` m of that reach's middle on every axis.
  static constexpr i32 kGridReachBricks = 510;
  bool gridNear(const vec3& p, float margin) const;
  // Moves the grid's origin to `near`, snapped to whole bricks, and drops
  // the terrain cache, whose bricks are keyed relative to it. Particles keep
  // their positions; the caller re-samples the terrain they need.
  void moveGridOrigin(const vec3& near);
  u32  sdfBrickCount() const { return u32(sdfKeyToSlot_.size()); }

  // Spawn particles filling [lo, hi] at ~8 particles per dx^3 cell (respecting density if set).
  // Returns exact m^3 added.
  double spawnBox(const vec3& lo, const vec3& hi, const vec3& initialVel = vec3(0.0f));

  // Spawn particles filling a sphere (for Forge's Water sculpt brush). Returns exact m^3 added.
  double spawnSphere(const vec3& center, float radius, const vec3& initialVel = vec3(0.0f));

  // Spawn explicit particles (e.g. from LayeredFlow::DropEvent in Phase H3).
  // Returns exact m^3 added.
  double spawnParticles(const std::vector<Particle>& list);

  // Upload a compact 2.5D surface proxy (nx * nz vec4s of {floorY, surfY, vx, vz})
  // for two-way splash reaction and calm absorption back into Tier 2 (LayeredFlow).
  void setSurfaceMap(float ox, float oz, float spacing, u32 nx, u32 nz,
                     const float* dataRgba4, float absorbTime = 0.25f);
  // setSurfaceMap for a map the caller writes on the device instead
  // (GpuLayeredFlow::fillSurfaceMap, same VkDevice and queue): sizes the map
  // for nx x nz texels and returns its buffer, filled before the next advance.
  VkBuffer surfaceMapTarget(float ox, float oz, float spacing, u32 nx, u32 nz, float absorbTime);

  // Records the splash surface (Surface Nets over the active bricks,
  // shaders/mpm_surface.comp) into `cmd`, a command buffer of the same
  // VkDevice and queue (GpuLayeredFlow::draw's), appending to the
  // publication `draw`: its counters, a vertex region at byte 32 and an index
  // region at word `indexWord`. Nothing is written past either budget. Call
  // after advance, before the next one rebuilds the bricks.
  // With `eye`, it also draws each falling particle as a streak facing it
  // (mpm_surface.comp's streakOf; HybridWater::appendStreaks on the CPU).
  void recordSurface(VkCommandBuffer cmd, VkBuffer draw, VkDeviceSize drawBytes, u32 vertexBudget,
                     u32 indexBudget, u32 indexWord, const vec3* eye = nullptr);
  bool hasSurfaceBricks() const { return particleCount_ > 0 && stats_.activeBricks > 0; }
  void clearSurfaceMap(float planetAbsorbTime = 0.0f);
  // A planet's map (GpuLayeredFlow::fillSurfaceMap's PlanetFrame): its
  // texels are cells of the gnomonic projection around the unit `centre`,
  // so surfaceMapTarget's ox/oz are map metres along t1/t2 and its heights
  // are over the datum `radius`. A radius of 0 makes the map flat (x/z, y).
  void setSurfaceFrame(const vec3& centre, const vec3& t1, const vec3& t2, float radius);

  // Take particles absorbed into 2.5D SWE since the last call (exact waterQ).
  std::vector<AbsorbEvent> takeAbsorbed();

  // Download active MPM bricks' nodal mass fields (for GPU/CPU Surface Nets splash meshing).
  std::vector<GridBrickMass> downloadGridMass();

  // Clear all active particles.
  void clearParticles();

  // Remaining free particle slots before hitting maxParticles.
  u32 freeSlots() const { return set_.maxParticles > particleCount_ ? set_.maxParticles - particleCount_ : 0u; }
  u32 particleCount() const { return particleCount_; }

  // Advance `ticks` simulation ticks on the GPU.
  void advance(u32 ticks);

  // Download active particles to host (for tests / inspection).
  std::vector<Particle> downloadParticles();

  const Settings& settings() const { return set_; }
  void setGravity(vec3 uniform, float radial) { set_.gravity = uniform, set_.radialGravity = radial; }
  const Stats& stats() const { return stats_; }
  u64 addedQuanta() const { return addedQ_; }
  double addedVolume() const { return double(addedQ_) * kQuantum; }
  size_t deviceBytes() const { return deviceBytes_; }

private:
  using Buffer = GpuBuffer;
  using Memory = GpuMemory;

  static constexpr u32 kPasses = 9;
  static constexpr u32 kBindings = 14; // 0: UBO, 1..13: SSBOs
  static constexpr u32 kMaxAbsorb = 32768;

  void make(Buffer& b, VkDeviceSize bytes, VkBufferUsageFlags usage, Memory mem);
  void destroy(Buffer& b);
  void ensureStaging(VkDeviceSize bytes);
  void ensureReadback(VkDeviceSize bytes);
  void flushSdfTable();
  void bindAll();
  void submit(VkCommandBuffer cmd);

  ComputeContext ctx_;
  Settings set_;
  DensityFn density_;
  bool thinWalls_ = false;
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

  // Host-side bounded index of cached SDF bricks (max `set_.maxSdfBricks` slots).
  u32 sdfHashSize_ = 16384;
  u32 sdfBrickCap_ = 0;
  std::vector<u32> sdfHashKey_;
  std::vector<u32> sdfHashVal_;
  HashMap<u32, u32> sdfKeyToSlot_;
  std::vector<u32> sdfSlotKey_;
  std::vector<u32> freeSdfSlots_;
  u32 sdfEvictCursor_ = 0;
  bool sdfTableDirty_ = false;

  // mpm_surface.comp: its own descriptor set over the bricks, and the
  // per-cube vertex index the quad pass looks its neighbours up in.
  VkDescriptorSetLayout surfSetLayout_ = VK_NULL_HANDLE;
  VkPipelineLayout surfPipeLayout_ = VK_NULL_HANDLE;
  VkPipeline surfPasses_[3] = {};
  VkDescriptorPool surfPool_ = VK_NULL_HANDLE;
  VkDescriptorSet surfSet_ = VK_NULL_HANDLE;
  Buffer surfParams_;
  Buffer vertIdx_;
  void initSurface();

  struct SdfCandidate {
    i32 bx, by, bz;
    u32 key;
    float dist2; // priority: the lowest are kept when over the cap
  };
  // Samples `cands` into the cache, never evicting the slots in `keep`.
  void sampleSdf(std::vector<SdfCandidate> cands, const std::vector<u32>& keep);
  // The last advance's active bricks (brick coordinates), read back with
  // its counters at byte kCoordsAt of the readback buffer.
  static constexpr VkDeviceSize kCoordsAt = 64;
  struct ActiveBrick {
    i32 x, y, z;
    u32 reach; // mpm_splash.comp's markReach: a bit per brick of the 27 around it
  };
  std::vector<ActiveBrick> activeBricks_;
  // Terrain slots the particles in flight need, never evicted for others.
  std::vector<u32> sdfInUse_;

  u32 particleCount_ = 0;
  u64 addedQ_ = 0;
  VkDeviceSize deviceBytes_ = 0;
  // Phase H3 2.5D surface coupling state.
  bool hasSurf_ = false;
  float surfOx_ = 0.0f, surfOz_ = 0.0f, surfSpacing_ = 1.0f, absorbTime_ = 0.25f;
  vec3 surfC_{}, surfT1_{}, surfT2_{};
  float surfRadius_ = 0.0f; // > 0: the map is a planet's (setSurfaceFrame)
  u32 surfNx_ = 0, surfNz_ = 0;
  std::vector<AbsorbEvent> absorbed_;
  Stats stats_{};
};

} // namespace cms
