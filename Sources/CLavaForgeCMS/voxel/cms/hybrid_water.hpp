#pragma once

// Forge Planetary Water v2 (Phase H3): Two-way coupled HybridWater combining
// Tier 2 (2.5D Multi-Layer SWE with Preissmann slot) and Tier 3 (Bounded GPU
// MLS-MPM splashes/jets), plus unified surface meshing and optical grid export.
// Built alongside VolumeFlow/GpuVolumeFlow without removing VOF+MAC.

#include "voxel/cms/gpu_layered_flow.hpp"
#include "voxel/cms/gpu_mpm_splash.hpp"
#include "voxel/cms/layered_flow.hpp"
#include "voxel/cms/volume_surface.hpp"
#include "voxel/cms/water_pages.hpp"

#include <array>
#include <memory>
#include <vector>

namespace cms {

class HybridWater {
public:
  static constexpr double kQuantum = LayeredFlow::kQuantum; // 2^-16 m^3

  struct Settings {
    double spacing = 1.0;          // 2.5D SWE base spacing (m)
    float  mpmDx = 0.5f;           // Tier 3 MLS-MPM splash grid spacing (m)
    u32    mpmMaxParticles = 131072;
    u32    mpmMaxBricks = 2048;  // a 70 m fall reaches ~1,550; past the cap particles lose their grid
    u32    mpmMaxSdfBricks = 4096; // terrain cache cap (8 KiB a brick): a fall and the ring around it
    float  absorbTime = 0.25f;     // seconds calm MPM particles wait before absorbing into 2.5D
    double tick = 0.05;            // simulation tick (s)
    double gravity = 9.81;         // m/s^2, down or towards the planet's middle
    // GPU meshing draws plain open water further than this from the eye with
    // coarser quads, one level per doubling of distance (0: full detail).
    float  meshLodNear = 48.0f;
    double scanMinY = -64.0;
    double scanMaxY = 128.0;
    bool   planet = false;
    double planetRadius = 0.0;
    u32    planetFaceTiles = 0;
    // Seconds a moving film on open ground lasts (LayeredFlow's
    // filmLifetime): 0 keeps every drop.
    double filmLifetime = 0.0;
    bool   localSteps = false; // LayeredFlow::Settings::localSteps
  };

  struct Stats {
    size_t sweTiles = 0;
    size_t activeSweTiles = 0;
    size_t sleepingSweTiles = 0;
    size_t wetColumns = 0;
    u32    mpmParticles = 0;
    u32    mpmBricks = 0;
    u32    substeps = 0;
    double maxSpeed = 0.0;
    float  sweMs = 0.0f;
    float  mpmMs = 0.0f;
    float  totalMs = 0.0f;
    size_t deviceBytes = 0;
  };

  // `ctx` may be null for CPU-only 2.5D fallback (MPM requires Vulkan compute).
  HybridWater(DensityFn density, Settings settings, const ComputeContext* ctx = nullptr);
  HybridWater(LayeredFlow::ColumnFn columns, DensityFn sdfForMpm, Settings settings,
              const ComputeContext* ctx = nullptr);

  // Fill bulk water directly into 2.5D SWE (e.g. tanks, lakes, initial basins).
  double fillBox(const std::array<double, 3>& lo, const std::array<double, 3>& hi);

  // Pour a 3D sphere of water (sculpt brush): spawns MLS-MPM splash particles
  // up to budget, spilling excess bulk into 2.5D SWE so huge pours never stall.
  double pourSphere(const vec3& center, float radius);

  // Points that give a steady flow of water, in m^3/s, for as long as they
  // are set: rivers start here. The host owns the list (it is part of its
  // scene, not of a checkpoint); every step replaces it. A spring that is
  // buried, or whose sealed cave is full, gives nothing until that changes.
  struct Spring {
    vec3   pos{};
    double flow = 0.0;
    bool operator==(const Spring& o) const {
      return pos.x == o.pos.x && pos.y == o.pos.y && pos.z == o.pos.z && flow == o.flow;
    }
  };
  static constexpr double kMaxSpringFlow = 500.0; // m^3/s
  void setSprings(std::vector<Spring> springs);
  // The highest water at each spring's middle as the last tick fed it, metres
  // above the datum (y on flat ground); NaN where there is none.
  const std::vector<double>& springLevels() const { return springLevels_; }
  // Where a river leaves the flood: every tick takes all the water in the
  // columns under a drain's points. Replaced like the springs.
  using Drain = std::vector<vec3>;
  void setDrains(std::vector<Drain> drains);
  // m^3 each drain took since the last call.
  std::vector<double> takeDrained();
  // LayeredFlow's, for starting and ending a river's live stretch.
  void fillTo(const std::vector<vec3>& points) { swe_->fillTo(points); }
  void drainAt(const std::vector<vec3>& points) { swe_->drainAt(points); }
  void setStreams(const std::vector<vec3>& points) { swe_->setStreams(points); }
  // The ground a spring wells up over (m): it adds at most 5 cm a tick.
  static double springRadius(double flow, double tick = 0.05);

  // Update terrain density across edit box(es) in 2.5D SWE and lazily invalidate MLS-MPM SDF cache.
  void setDensity(DensityFn density, const std::array<double, 3>& lo, const std::array<double, 3>& hi);
  void setDensity(DensityFn density, const std::vector<std::array<double, 6>>& regions);
  // Structures that hold water (LayeredFlow::setSolids): in effect for new
  // columns at once, for the rest with setDensity over what changed.
  void setSolids(std::shared_ptr<const Solids> solids);

  void setReservoir(LayeredFlow::ReservoirFn reservoir);
  void setReservoir3D(LayeredFlow::Reservoir3DFn reservoir, LayeredFlow::TileFilter filter = {});
  void activateBox(double loX, double loZ, double hiX, double hiZ);
  void activateBox3D(const std::array<double, 3>& lo, const std::array<double, 3>& hi);
  bool hasAnyWater() const;

  void advance(u32 ticks);

  // Unified exact accounting (0-quanta drift across SWE + MPM + emitters + pending):
  //   addedQuanta() + exchangedQuanta() == storedQuanta() + pendingQuanta() + dispersedQuanta()
  u64    addedQuanta() const { return swe_->addedQuanta() + mpmAddedQ_; }
  u64    storedQuanta() const;
  u64    sweStoredQuanta() const { return swe_->storedQuanta(); }
  u64    mpmStoredQuanta() const { return mpm_ ? mpm_->stats().storedQuanta : 0; }
  u64    emitterPendingQuanta() const { return emitterPendingQ_; }
  u64    pendingQuanta() const { return swe_->pendingQuanta(); }
  i64    exchangedQuanta() const { return swe_->exchangedQuanta(); }
  u64    dispersedQuanta() const { return swe_->dispersedQuanta(); }

  double added() const { return double(addedQuanta()) * kQuantum; }
  double stored() const { return double(storedQuanta()) * kQuantum; }
  double pending() const { return double(pendingQuanta()) * kQuantum; }
  double exchanged() const { return double(exchangedQuanta()) * kQuantum; }
  double dispersed() const { return double(dispersedQuanta()) * kQuantum; }
  void   setGravity(double g); // between ticks
  void   setFilmLifetime(double seconds) {
    set_.filmLifetime = std::max(0.0, seconds);
    swe_->setFilmLifetime(set_.filmLifetime);
  }

  HashMap<u32, double> takeExchange() { return swe_->takeExchange(); }

  // .water v2 checkpoint persistence (Phase H5): exact 0-quanta save/restore of SWE + MPM + emitters.
  void capture(WaterPages& archive) const;
  // After capture, for a flood with nothing splashing (mpm particles 0):
  // frees its tiles and the GPU's storage. restore builds it again.
  void evict();
  void restore(const WaterPages& archive);
  // Carries the water and its splashes over to another device (null: the
  // CPU). The one it leaves must still be alive: its buffers are freed here.
  void moveTo(const ComputeContext* ctx);
  // The device it runs on, null on the CPU.
  VkDevice device() const { return device_; }

  // Rendering outputs matching LavaForge's existing flood mesh & optical grid pipeline.
  // With `eye`, falling splash particles are drawn as streaks facing it
  // (appendStreaks), as buildDraw always draws them, facing its focus.
  VolumeSurface buildSurface(const vec3* eye = nullptr) const;
  // The same mesh written into caller-owned vectors in the render vertex
  // format. Both are cleared but keep their capacity, so a caller that holds
  // them across ticks allocates nothing once the flood stops growing.
  void buildSurfaceInto(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices,
                        const vec3* eye = nullptr) const;
  // The same mesh and buildGrid's optical grid as one GPU publication, meshed
  // on the device (GpuLayeredFlow::draw, GpuMpmSplash::recordSurface): nothing
  // is downloaded. Call after advance. `focus` is the eye: it centres the
  // optical grid and the mesh's level of detail (Settings::meshLodNear).
  // Null without a GPU, with nothing to draw, or when a budget was outgrown:
  // use buildSurfaceInto and buildGrid for that step.
  std::unique_ptr<GpuFloodDraw> buildDraw(const vec3& focus, u32 graphicsFamily, u32 gridLimit = 256) const;
  VolumeGrid    buildGrid(const vec3& focus, u32 limit = 256) const;
  std::vector<std::array<float, 6>> wetBoxes() const;

  // Accessors for diagnostics and tests.
  const Settings& settings() const { return set_; }
  const Stats& stats() const { return stats_; }
  double spacing() const { return set_.spacing; }
  bool hasGpu() const { return gpuSwe_ != nullptr || mpm_ != nullptr; }
  LayeredFlow& swe() { return *swe_; }
  const LayeredFlow& swe() const { return *swe_; }
  GpuLayeredFlow* gpuSwe() { return gpuSwe_.get(); }
  void setMeshLodNear(float metres) { set_.meshLodNear = metres; }
  GpuMpmSplash* mpm() { return mpm_.get(); }
  const GpuMpmSplash* mpm() const { return mpm_.get(); }

private:
  struct Emitter {
    vec3 posSum{};
    vec3 velSum{};
    u64  waterQ = 0;
  };

  DensityFn density_;  // the terrain
  DensityFn splashed_; // and the structures, for the splash solver
  std::shared_ptr<const Solids> solids_;
  void joinSplashed();
  Settings set_;
  std::unique_ptr<LayeredFlow> swe_;
  std::unique_ptr<GpuLayeredFlow> gpuSwe_;
  std::unique_ptr<GpuMpmSplash> mpm_;

  std::vector<Spring> springs_;
  std::vector<double> springCarry_; // quanta short of a whole one, by spring
  std::vector<vec3> springPoints_;  // under every spring, for one download a tick
  std::vector<double> springLevels_;
  std::vector<Drain> drains_;
  std::vector<vec3> drainPoints_; // of every drain, for one download a tick
  std::vector<u64> drainedQ_;
  void feedSprings();
  void runDrains();

  HashMap<u32, Emitter> emitters_;
  u64 emitterPendingQ_ = 0;
  u64 mpmAddedQ_ = 0;
  u32 jitterSeq_ = 1;
  struct CachedTileMesh {
    u64 gen = 0;
    std::array<u64, 4> nearGen{};
    std::vector<SurfaceVertex> vertices;
    std::vector<u32> indices;
  };
  mutable std::vector<CachedTileMesh> meshCache_; // dense index by tile ID (zero hashing!)
  Stats stats_{};

  VkDevice device_ = VK_NULL_HANDLE;
  void initGpu(const ComputeContext* ctx);
  void respawn(std::vector<GpuMpmSplash::Particle> parts);
  void ensureMpmSdfAround(const vec3& lo, const vec3& hi);
  void emitDropsToMpm();
  void updateMpmSurfaceProxy();
  void appendMpmSurface(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices) const;
  void centreSplashOn(const vec3& p);
  void appendStreaks(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices, const vec3& eye) const;
  VolumeGrid gridLayout(const vec3& focus, u32 limit) const;
  // Where splash particles were spawned since the pool last emptied: the MPM
  // surface proxy is centred there, because particles land near their spawn.
  vec3 splashLo_{1e30f, 1e30f, 1e30f};
  vec3 splashHi_{-1e30f, -1e30f, -1e30f};
  void noteSplash(const vec3& lo, const vec3& hi);
  void absorbMpmToSwe();
};

} // namespace cms
