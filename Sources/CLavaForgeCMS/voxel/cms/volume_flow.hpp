#pragma once

// W3 reference solver for water in enclosed and overhanging space: a sparse
// staggered (MAC) grid with volume-of-fluid transport. CPU only, written for
// clarity and exact accounting; the Vulkan port (W6) compares against it.
// See docs/forge-water.md#volumetric-flow.

#include "voxel/cms/types.hpp"

#include <array>
#include <cmath>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

namespace cms {

class GpuVolumeFlow;

class VolumeFlow {
public:
  using d3 = std::array<double, 3>;
  // Acceleration in m/s²: uniform, or of `toward` toward a centre. A struct
  // rather than any function, so the GPU (GpuVolumeFlow) can evaluate it.
  struct Gravity {
    d3 vector{0, -9.81, 0}; // the acceleration, or the centre
    double toward = 0;      // > 0: this much toward `vector`
    d3 operator()(const d3& p) const;
  };
  using Region = std::function<bool(const d3&)>; // optional cell-centre filter

  static constexpr i32 side = 8; // cells per brick edge
  static constexpr u32 cells = side * side * side;

  struct Settings {
    double spacing = 0.5;  // metres per cell edge
    double tick = 0.05;    // seconds per publication, subdivided by CFL
    double drag = 0.2;     // per second; stands in for wall friction
    double cfl = 0.5;      // fraction of a cell a face may carry per substep
    double tolerance = 1e-8; // pressure residual relative to the divergence
    u32 iterations = 400;  // pressure solve cap per substep
    double speedLimit = 60; // m/s, a safety net: free fall from 180 m
    // Air drag (0: none): water in air tends to this speed, as spray and
    // broken streams do, instead of falling ever faster. A quadratic drag
    // of g / terminalSpeed² per metre on every face: a hundredth of g at a
    // tenth of this speed, so standing and slow water barely feel it. It
    // also bounds the substeps a long fall costs (Settings::cfl).
    double terminalSpeed = 0;
    // Water is kept to whole multiples of this many m³ (0: any): the GPU's
    // fixed point, so the device and the CPU books agree exactly.
    double quantum = 0;
    double filmLifetime = 0; // seconds of shallow motion, zero conserves all water
    // Adaptive grid (docs/forge-water.md#adaptive-volumetric-grid): full,
    // deep water coarsens up to this level; 0 keeps every brick fine.
    u8 maxLevel = 0;
    double margin = 1;         // bricks of settled water kept around a coarse one
    bool marginBySpeed = true; // plus the bricks the fastest water crosses before the next regrid
    u32 coarsenAfter = 10;     // ticks a group must qualify for first
    // Past this many bricks (0: no budget), coarsen as far as grading
    // allows: a one-brick shell and no wait. Surface, wall and reservoir
    // bricks never qualify, so they stay fine whatever the budget.
    size_t brickBudget = 0;
    // Islands (docs/forge-water.md#islands), on the GPU: a connected body
    // of water that stays calm this many ticks leaves the active list until
    // a pour, an edit or awake water's halo reaches it (0: never). Calm is
    // peak and RMS speed under these, and its volume steady within
    // islandDrift of itself.
    u32 islandTicks = 0;
    double islandPeak = 0.1, islandRms = 0.02; // m/s
    double islandDrift = 1e-5;
  };

  struct Stats {
    size_t bricks = 0, liquid = 0;
    u32 substeps = 0, iterations = 0; // over the last advance
    double residual = 0;              // worst relative pressure residual
    size_t limited = 0;               // face updates cut to the speed limit
    size_t coarse = 0;                // bricks above level 0
    std::array<size_t, 4> levels{};   // bricks by level, 0 to kMaxLevel
    size_t islands = 0, sleeping = 0; // wet islands, and bricks of the asleep ones (GPU)
  };

  // Uniform gravity, or radial toward a planet centre. A planet is far
  // larger than an active region, so a fixed vector suits most tests.
  static Gravity uniform(d3 g);
  static Gravity towards(d3 centre, double g = 9.81);

  // `density` is negative in rock, as everywhere in CMS; positive is open.
  VolumeFlow(DensityFn density, Gravity gravity, Settings settings);

  // Replace the terrain and re-sample allocated bricks touching the box.
  // Water stays where it is. A cell that closes completely hands its water
  // to an open neighbour, or to pending() when none is left.
  void setDensity(DensityFn density, const d3& lo, const d3& hi);

  // Fill every open cell whose centre lies in the box (and in `where`, if
  // given). This is the only way water enters; it counts towards added().
  // The neighbouring bricks are sampled too, as an advance would.
  double fill(const d3& lo, const d3& hi, const Region& where = {});

  void advance(u32 ticks);

  // Water standing outside the solver that its water can drain or feed,
  // such as a lake (W5). For a cell centre: which body (`key`) stands over
  // it, how deep the centre lies below that body's surface and how high
  // above its floor, in metres along gravity. An open cell above the floor
  // and in the water, with open space straight up to its surface, is a
  // boundary cell: it holds that water at hydrostatic pressure, as the
  // body's own representation, not the solver's. What flows into or out of
  // boundary cells is exchanged with the body. Below the floor (a shaft
  // through the bed) the solver owns the water, and pays for it.
  struct Standing {
    u32 key;
    double depth, above;
  };
  using Reservoir = std::function<std::optional<Standing>(const d3& centre)>;
  // A new reservoir, or new levels: boundary cells are found again, in
  // the bricks `affected` names by their bounds (all, without it).
  using Affected = std::function<bool(const d3& lo, const d3& hi)>;
  void setReservoir(Reservoir reservoir, const Affected& affected = {});
  // Where water resting on open ground, under the sky and no standing
  // water, leaves the solver for a surface solver (W2): the key of the
  // body that takes it there, as an exchange. None: it stays.
  using Runoff = std::function<std::optional<u32>(const d3& centre)>;
  void setRunoff(Runoff runoff) {
    if (gpu_) for (auto& b : bricks_) b.dirty = true;
    runoff_ = std::move(runoff);
  }
  // Allocate the bricks touching a box, so a reservoir's boundary exists
  // there before any of the solver's own water arrives: around an edit
  // that may have opened a lake bed.
  void activate(const d3& lo, const d3& hi);
  // m³ each body has given the solver (negative: received) since the last
  // call, by key.
  HashMap<u32, double> takeExchange();
  double exchanged() const { return exchanged_; } // net m³ given, cumulative

  // Held in cells, boundary cells excluded: added() + exchanged() equals
  // stored() + pending() + dispersed() to rounding.
  double stored() const;                        // m³ held in cells
  double volume(const d3& lo, const d3& hi, const Region& where = {}) const; // m³ by cell centre
  double dispersed() const { return dispersed_; }
  void reclaimDry();
  void evict();
  // How hard it pulls, m/s^2, the way it does already. Between steps.
  void setGravity(double g);
  void setFilmLifetime(double seconds) { set_.filmLifetime = seconds; setFilmAging(seconds > 0); }
  // Adaptive grid on (maxLevel > 0) or off, which refines every brick.
  void setLevels(u8 maxLevel, size_t brickBudget);
  // Host memory the bricks hold, whatever their water.
  size_t hostBytes() const { return bricks_.size() * sizeof(Brick); }
  // Keep the checkpoint configuration stable across live switches. Zero at
  // launch means off initially, with the normal grace period when enabled.
  void setFilmAging(bool enabled) {
    if (enabled && !aging_ && gpu_) for (auto& b : bricks_) b.dirty = true;
    aging_ = enabled;
  }
  // Settings::terminalSpeed as a drag coefficient, 1/m, and its implicit
  // step on a face velocity `v` over `dt` (the GPU's AIR).
  double airDrag() const;
  double airDragged(double v, double dt) const { return v / (1 + dt * airDrag() * std::abs(v)); }
  double filmLifetime() const { return aging_ ? (set_.filmLifetime > 0 ? set_.filmLifetime : 3) : 0; }
  double added() const { return added_; }
  double pending() const { return pending_; }   // displaced with nowhere to go
  double maxSpeed() const; // m/s over faces whose upwind cell is ≥ 1% full
  double rmsSpeed() const; // m/s, weighted by the water beside each face
  // Where maxSpeed() was found, in metres: the face on the CPU, the
  // centre of its brick on the GPU. For the log, to find runaway water.
  d3 fastestAt() const { maxSpeed(); return fastestAt_; }
  const Stats& stats() const { return stats_; }
  double spacing() const { return set_.spacing; }

  // Read access for drawing and position queries. Cell (x, y, z) spans
  // [x, x + 1] · spacing on each axis; brick k holds cells k·side to
  // k·side + side - 1. Bricks are listed in allocation order.
  size_t brickCount() const { return bricks_.size(); }
  const std::array<i32, 3>& brickKey(size_t brick) const { return bricks_[brick].key; }
  // The liquid fraction of a cell's open space, 0 to 1, or kRock where the
  // cell is closed. A cell of no allocated brick is dry air.
  static constexpr float kRock = -1;
  float liquid(size_t brick, u32 cell) const;
  // At level-0 cell (x, y, z): of the cell holding it, whatever its level.
  float liquidAt(i64 x, i64 y, i64 z) const;
  bool hasWater(size_t brick) const; // solver water only
  // 3³ brick IDs in x-fastest order, ~0u for missing neighbours.
  std::array<u32, 27> neighbourhood(const std::array<i32, 3>& key) const;
  // Run the substeps on a GPU (none: on the CPU). Its fixed point needs
  // Settings::quantum = GpuVolumeFlow::kQuantum from the start.
  // A resident flow needs exclusive use of its GPU solver until detached.
  void useGpu(GpuVolumeFlow* gpu, bool resident = false);
  // Materialize the CPU cache before parallel mesh/position reads.
  void syncCells() const;

  // Adaptive grid, phase A1 (docs/forge-water.md#adaptive-volumetric-grid).
  // A level-L brick holds side³ cells of spacing · 2^L. Its key is its
  // lowest corner in level-0 brick units, a multiple of 2^L, so keys mean
  // the same lattice at every level. Face neighbours differ by one level
  // at most. With Settings::maxLevel, each CPU tick regrids: coarse where
  // water has been settled for a while, fine near anything else. On the
  // GPU, regridding runs every kGpuRegridTicks ticks.
  static constexpr u8 kMaxLevel = 3; // Stats::levels has kMaxLevel + 1
  // Merge the eight level-`level - 1` bricks under the level-`level` brick
  // at `key`. Only bricks entirely full of the solver's water, open and
  // off every reservoir qualify; false leaves them as they were. Volume
  // is summed and face fluxes averaged, so both are kept exactly.
  bool coarsen(u8 level, const std::array<i32, 3>& key);
  // Split a coarse brick into its eight children: each cell's water in
  // equal shares (whole quanta), faces on the parent's planes take its
  // velocity, faces inside a parent cell interpolate across it.
  void refine(size_t brick);
  void refineAll();
  u8 brickLevel(size_t brick) const { return bricks_[brick].level; }

  // Whether a cell holds a reservoir's water (setReservoir), which the
  // reservoir draws and tints itself.
  bool boundary(size_t brick, u32 cell) const { return bricks_[brick].boundary[cell] != 0; }
  bool boundaryAt(i64 x, i64 y, i64 z) const;

private:
  friend struct WaterPages;
  friend struct VolumeFlowProbe; // tests: cell water and face velocities
  struct Brick {
    std::array<i32, 3> key;   // lowest corner, in level-0 brick units
    u8 level = 0;             // cells of spacing · 2^level
    std::array<u32, 27> near; // same-level neighbour indices, `none` if absent
    std::array<float, cells> open{};                   // open volume fraction
    std::array<std::array<float, cells>, 3> area{};    // low-face aperture
    std::array<float, cells> age{}; // transported with shallow water
    std::array<double, cells> water{};                 // m³
    std::array<std::array<double, cells>, 3> u{};      // low-face velocity
    std::array<std::array<double, cells>, 3> prev{};   // u before the substep
    // A cell's high face toward a coarser neighbour, which keeps no fine
    // faces: by the two tangential coordinates (graded faces).
    std::array<std::array<double, side * side>, 3> edge{}, edgePrev{};
    std::array<double, cells> pressure{};              // warm start
    std::array<i32, cells> row{};                      // pressure row or -1
    std::array<double, cells> out{};                   // transport scratch
    std::array<std::array<u32, cells>, 3> known{};     // extrapolation: known at this stamp
    std::array<u32, 3 * cells> faceMark{};             // in faces_ at this stamp
    std::array<u32, cells> cellMark{};                 // listed at this stamp
    // Reservoir boundary cells (setReservoir): the body and the centre's
    // depth below its surface, classified for `epoch`.
    std::array<u8, cells> boundary{};
    std::array<u32, cells> source{};
    std::array<float, cells> depth{};
    u64 epoch = 0;
    // Whether a cell is open to the sky (runoff), 0 unknown, 1 no, 2 yes;
    // geometry only, so cleared when the brick is sampled again.
    std::array<u8, cells> sky{};
    bool deviceOnly = false; // water, u and pressure are newer on the GPU
    // regrid()'s settled and core tests, from the GPU's last summary of
    // the brick; they stand for a deviceOnly brick's stale CPU cells.
    bool gpuSettled = false, gpuCore = false;
    bool moving = false, hasBound = false, hasOpenNonBound = false;
    u32 wetCount = 0;
    bool haloed = false;
    bool dirty = true; // changed on the CPU since the GPU last had it
    u16 deep = 0;      // ticks in a row this brick could coarsen
  };
  struct Ref {
    u32 brick, cell;
    bool valid() const { return brick != none; }
  };
  // The face stored at `hi`: between step(hi, axis, -1) and hi.
  struct Face {
    Ref hi;
    u8 axis;
  };
  // A fine cell's face on a coarser neighbour cell, a quarter of the coarse
  // face. `coarseHigh`: the coarse cell lies on the fine cell's +axis side,
  // and the velocity lives in the fine brick's edge array; otherwise in its
  // own low face. Velocity is along +axis, as on every face.
  struct Graded {
    Ref fine, coarse;
    u8 axis;
    bool coarseHigh;
  };
  static constexpr u32 none = ~u32(0);
  // Full within 2 %, for regrid. Submerged cells refill only below
  // kRefill: transport leaves deficits of a percent or so everywhere, and
  // closing those too kept a U-pipe rocking at 3 cm/s as they traded with
  // overfills. The refill ends between the two, which counts as settled.
  static constexpr double kSettled = 0.98; // volume_flow.comp too
  static constexpr double kRefill = 0.985; // volume_flow.comp too
  // Open fractions and apertures come in steps of 1/32768, as the GPU packs
  // them two to a word: exact in float both ways, so the CPU and the GPU see
  // the same capacities (a full cut cell stays full within 1e-6), and
  // halves, quarters and 1 are exact.
  static constexpr double kGeoSteps = 32768;
  static float geoStep(double v) { return float(double(std::lround(v * kGeoSteps)) / kGeoSteps); }
  static u32 geoBits(float v) { return u32(std::lround(double(v) * kGeoSteps)); }

  DensityFn density_;
  Gravity gravity_;
  Settings set_;
  bool aging_ = set_.filmLifetime > 0;
  // A brick is tens of KiB. Grow without relocating the entire domain,
  // and return trailing allocations on retirement without a second copy.
  mutable std::deque<Brick> bricks_;
  HashMap<u64, u32> index_;                        // level 0
  std::array<HashMap<u64, u32>, kMaxLevel> coarse_; // levels 1.., keyed in their own units
  double added_ = 0, pending_ = 0, dispersed_ = 0;
  u32 reclaimTicks_ = 0;
  static constexpr u32 kGpuRegridTicks = 20;
  u32 regridTicks_ = 0;
  Reservoir reservoir_;
  Runoff runoff_;
  u64 epoch_ = 1;
  HashMap<u32, double> exchange_;
  double exchanged_ = 0;
  // A substep's working set (gather()): cells holding the solver's own
  // water, the faces they touch with a reservoir's spill faces, the cells
  // given pressure rows, the cells transport changed, and every cell that
  // may hold the solver's water after it.
  std::vector<Ref> wet_, rowsHeld_, touched_, active_;
  std::vector<Face> faces_, spill_;
  std::vector<Graded> graded_; // faces across a level change, from gather()
  bool spillDirty_ = true;
  u32 stamp_ = 0, knownStamp_ = 0;
  GpuVolumeFlow* gpu_ = nullptr;
  bool resident_ = false;
  mutable bool summarized_ = false;
  double gpuStored_ = 0, gpuMax_ = 0, gpuRms_ = 0;
  mutable d3 fastestAt_{};
  bool exposedFilm(Ref r);
  std::optional<u32> runoffKey(Ref r);
  // Pressure history belongs to this flow, even when tests share a device.
  bool coldPressure_ = true;
  u32 convergedTicks_ = 0;
  double previousDt_ = 0, transportSpeed_ = 0;
  friend class GpuVolumeFlow;
  Stats stats_;

  static u64 pack(const std::array<i32, 3>& key);
  u32 find(const std::array<i32, 3>& key) const;
  u32 ensure(const std::array<i32, 3>& key, bool sampleNow = true);
  u32 findAt(u8 level, const std::array<i32, 3>& key) const; // key in level-0 brick units
  u32 makeAt(u8 level, const std::array<i32, 3>& key);
  void split(u32 brick); // children appended, parent left for compact()
  double cellSize(const Brick& b) const { return set_.spacing * double(1 << b.level); }
  d3 centre(Ref r) const; // of the cell, in metres
  u32 covering(const std::array<i32, 3>& key) const; // a coarser brick over a level-0 key
  double& gradedU(const Graded& g, bool previous);
  double gradedArea(const Graded& g) const;
  bool gradedOpen(const Graded& g) const; // both cells open, the face too
  void gatherGraded();
  void regrid();                             // per tick, with Settings::maxLevel
  void countLevels();                        // Stats::bricks, coarse and levels
  void refineIn(const d3& lo, const d3& hi); // coarse bricks touching the box
  bool leveled() const; // any brick above level 0
  // Keep the bricks marked, in order; IDs change, as reclaimDry's do.
  void compact(const std::vector<u8>& keep);
  void sample(Brick& b);
  Ref at(i64 x, i64 y, i64 z) const;      // level 0 only
  Ref atAnyLevel(i64 x, i64 y, i64 z) const; // or the coarser cell over it
  Ref step(Ref r, int axis, int dir) const;
  std::array<i64, 3> coords(Ref r) const;
  double fraction(Ref r) const;
  double capacity(Ref r) const;
  bool usable(Ref lo, Ref hi, int axis) const; // the face between them is open
  double faceVelocity(bool previous, int axis, i64 x, i64 y, i64 z) const;
  double sampleFace(bool previous, int axis, const d3& p) const;
  void halo();
  void gather();            // the substep's working set
  void allocate();          // wet brick halo and classification
  double quantize(double v) const { return set_.quantum > 0 ? std::floor(v / set_.quantum) * set_.quantum : v; }
  void classify();          // boundary cells of bricks behind epoch_
  bool openUp(Ref r, double depth) const; // open space up to the surface
  double boundaryFill(Ref r) const;       // water a boundary cell holds
  double boundaryPressure(Ref r, double dt) const; // its π
  // The neighbour along an axis, whatever its level: the cell just past
  // this one's face, a coarser cell over it or one finer cell beside it.
  Ref beside(Ref r, int axis, int dir) const;
  // A cold start's π for the listed bricks: hydrostatic under the surface
  // for water standing on rock, zero for water with air under it.
  void seedPressure(const std::vector<u32>& ids, double dt);
  void exchangeBoundary();  // refill boundary cells, counting the change
  void runoff();            // hand resting water under the sky to the surface
  void spill(Ref lo, Ref hi, int axis, double dt); // a reservoir face outside the solve
  double surface(Ref r, const d3& down) const;
  d3 downAt(Ref r, double* magnitude = nullptr) const;
  bool roofed(Ref r, const d3& down) const; // liquid up to rock above
  bool submerged(Ref r, const d3& down) const; // liquid at least as full above
  double fastest() const; // m/s over every face, for the CFL limit
  double substep(double dt);
  void velocities(double dt);
  void project(double dt);
  void extrapolate();
  void transport(double dt);
  void settle();
};

} // namespace cms
