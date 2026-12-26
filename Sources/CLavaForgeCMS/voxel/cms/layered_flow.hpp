#pragma once

// Forge Planetary Water v2 (Phase H1): 2.5D Multi-Layer Shallow Water solver
// with Preissmann-slot pressurized tunnels/caves and exact fixed-point volume
// conservation. Built alongside VolumeFlow without removing VOF+MAC.
// See docs/forge-water-v2.md.

#include "voxel/cms/solids.hpp"
#include "voxel/cms/types.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <limits>
#include <optional>
#include <vector>

namespace cms {

class GpuLayeredFlow;
struct TileWater;

class LayeredFlow {
public:
  static constexpr i32 kTileSide = 16;
  static constexpr u32 kTileCols = kTileSide * kTileSide; // 256 columns/tile
  static constexpr u32 kMaxLayers = 4;                    // vertical open intervals/column
  static constexpr u32 kMaxPortals = 4;                   // horizontal connections per +X/+Z edge
  static constexpr u32 kMaxSubsteps = 16;                 // CFL substep cap per tick
  static constexpr u32 kNone = ~u32(0);
  static constexpr double kQuantum = 1.0 / double(1u << 16); // 2^-16 m^3 (~15.26 cm^3)
  static constexpr float kSkyCeil = 1e20f;

  enum LayerFlags : u32 {
    kLayerValid    = 1u << 0,
    kLayerOpenSky  = 1u << 1,
    kLayerBoundary = 1u << 2,
    kLayerRoofed   = 1u << 3,
    // A lake's water simulated near an inflow (Settings::liveLakeRadius):
    // still the lake's (reservoirKey), lent to the solver until it is calm.
    kLayerLive     = 1u << 4,
  };

  enum PortalFlags : u32 {
    kPortalValid = 1u << 0,
    kPortalDropA = 1u << 1, // A's floor+depth drops below sillY (free overfall into A)
    kPortalDropB = 1u << 2, // B's floor+depth drops below sillY (free overfall into B)
    // Not a way through but what stands in one: a structure crosses this face
    // from sillY to lintelY, `aperture` of the way from A's middle to B's. In
    // the slot after the valid portals, for the surface to end at the wall
    // rather than at the column's edge.
    kPortalWall  = 1u << 3,
  };

  struct Settings {
    double spacing = 1.0;        // base horizontal column size (m)
    double tick = 0.05;          // simulation tick duration (s)
    double gravity = 9.81;       // m/s^2 along column axis (-y flat, radial on planet)
    double cfl = 0.4;            // symplectic CFL fraction (<= 0.5)
    double drag = 0.15;          // linear friction (1/s)
    double manning = 0.025;      // Manning roughness coefficient
    double preissmannAlpha = 0.02; // virtual roof slot area ratio A_slot / A_col
    double preissmannDelta = 0.05; // smooth C^1 ceiling transition thickness (m)
    double dropThreshold = 1.5;  // vertical drop height (m) for free overfall / detachment
    double minOpening = 0.25;    // ignore cave/portal slivers thinner than this (m)
    double orificeCd = 0.85;     // Torricelli discharge coefficient cap
    double speedLimit = 40.0;    // safety cap on portal velocity (m/s)
    double scanMinY = -64.0;     // vertical SDF scan range (flat or radial above datum)
    double scanMaxY = 128.0;
    double scanStep = 0.5;       // vertical SDF sample stride (m)
    bool   planet = false;       // true: 6-face cube-sphere; false: flat (x, z)
    double planetRadius = 0.0;   // datum radius (m) when planet == true
    u32    planetFaceTiles = 0;  // tiles per cube-face edge when planet == true
    u32    sleepTicks = 20;      // consecutive calm ticks before a tile sleeps (0: never)
    // Sleeping-tile conservation invariant: both CPU and GPU skip all cross-tile
    // portals touching a sleeping neighbor in flux/scale/advect, and ensureHalos()
    // wakes neighbors of awake wet tiles before substeps run, so exact volume
    // conservation holds regardless of sleepFlux.
    double sleepFlux = 5e-3;     // max portal flux (m^3/s) for a calm tile (~2.5 mm/s at 2 m depth)
    double sleepHead = 5e-4;     // max head change (m) for a calm tile (0.5 mm)
                                 // or four quanta's depth, if more (calmHead)
    bool   emitDrops = false;    // when true, DROP portals export DropEvents instead of teleporting
    // Moving films soak in: open-sky water shallower than filmDepth that moves
    // faster than filmSpeed loses tick / filmLifetime of itself each tick, the
    // last millimetre at once (LayeredFlow::disperseFilms). A sheet left on a
    // hillside trickles forever otherwise, and keeps every tile under it
    // awake. Still water keeps its film: a pond's shallow rim is not eaten,
    // and its tiles sleep. 0 keeps every drop.
    double filmLifetime = 0.0;   // s
    double filmDepth = 0.05;     // m: 2 cm left a creeping 2-10 cm tail for minutes
    double filmSpeed = 0.1;      // m/s
    // GPU only. The fastest water sets the substeps of the whole flood; with
    // this, tiles whose own waves allow it (and their neighbours') take
    // fewer, longer ones, up to 8 times. Volume stays exact, but the result
    // differs a little from the CPU solver's.
    bool   localSteps = false;
    // Carry each face's velocity from the face upstream of it before gravity
    // and friction act (semi-Lagrangian, along the face's axis). Without it
    // momentum stays on the faces while the water moves on, so water arriving
    // at a face starts from rest there and piles into column-sized slugs on
    // steep ground: chevrons of 3 m ridges with dry columns between them.
    bool   advectMomentum = true;
    // Where flood water runs into a lake, the lake's columns within this
    // radius are simulated instead of held at its level, so the inflow
    // pushes a bulge and a current into the lake. They return to the lake
    // once their tiles are calm. A column must take liveLakeInflow m^3 in a
    // tick from flood water (not from live water: the zone does not creep)
    // to start one. 0: lakes stay fixed boundaries.
    double liveLakeRadius = 12.0; // m
    double liveLakeInflow = 0.005; // m^3 per tick
    // Only a lake's shallows go live. Gravity waves run at sqrt(g * depth):
    // live columns 8 m deep set two substeps for the whole flood (costly
    // tiles along every inlet), while 2 m of water stays within one at 1 m
    // spacing. Deeper water stays the lake's and takes what they pass on.
    double liveLakeDepth = 2.0; // m
  };

  // One vertical open interval inside a column.
  struct Layer {
    float floorY = 0.0f;
    float ceilY = kSkyCeil;
    u64   waterQ = 0;         // exact fixed-point volume in units of kQuantum m^3
    float head = 0.0f;        // piezometric head H (m)
    float prevHead = 0.0f;
    float outScale = 1.0f;    // donor clamping factor in [0, 1]
    u32   flags = 0;
    u32   reservoirKey = 0;
    u64   boundaryTargetQ = 0;
    i64   boundaryDeltaQ = 0; // signed net outflow from reservoir during substep (CPU)
    float boundaryHead = 0.0f;
  };

  // One horizontal connection across a shared +X or +Z column edge.
  struct Portal {
    u8    layerA = 0;
    u8    layerB = 0;
    u8    flags = 0;
    u8    pad = 0;
    float sillY = 0.0f;
    float lintelY = kSkyCeil;
    float aperture = 0.0f;    // [0, 1] open fraction across shared face
    float fluxQ = 0.0f;       // signed volumetric discharge (m^3/s), positive A -> B
  };

  // Explicit cross-face cube-sphere (or 2:1 cross-level) portal. Grouped by
  // 3-edge-color (X-Y, Y-Z, Z-X) so no two same-color seams share a column.
  struct SeamPortal {
    u32   tileA = kNone;
    u32   tileB = kNone;
    u16   colA = 0;
    u16   colB = 0;
    u8    layerA = 0;
    u8    layerB = 0;
    u8    flags = 0;
    u8    color = 0;
    float sillY = 0.0f;
    float lintelY = kSkyCeil;
    float aperture = 0.0f;
    float fluxQ = 0.0f;
    float spacing = 1.0f;
    u32   portalId = 0;
  };

  // Water detaching from a DROP portal for Tier 3 (Bounded MLS-MPM) emission.
  struct DropEvent {
    vec3  pos{};              // exit point in world/planet space
    vec3  vel{};              // outward exit velocity (m/s)
    u32   waterQ = 0;         // exact quanta detached (units of kQuantum m^3)
    u32   sourcePortal = 0;   // stable portal ID
  };

  struct TileKey {
    i32 face = 0, tx = 0, tz = 0;
    u8  level = 0;
    bool operator==(const TileKey& o) const {
      return face == o.face && tx == o.tx && tz == o.tz && level == o.level;
    }
  };

  // Custom column provider (optional fast path for heightfield/analytic terrain
  // benchmarks without 3D SDF raymarching). Writes sorted open intervals into
  // `out` and returns count in [0, kMaxLayers].
  struct Interval {
    float floorY, ceilY;
  };
  using ColumnFn = std::function<u32(const TileKey& tile, i32 lx, i32 lz, Interval out[kMaxLayers])>;

  // Standing reservoir outside the solver (W1/W5 contract).
  struct Standing {
    u32    key;
    double level; // water surface elevation (m, flat Y or above planetRadius)
    double floor; // basin bed floor below which water belongs to the solver (m)
    // Where the reservoir's own depth begins (m). Solver water between it
    // and the level is water the reservoir counts as its own too, as a lake
    // map counts a pit's depth: heldByReservoirs reports it.
    double bed = -std::numeric_limits<double>::infinity();
  };
  using ReservoirFn   = std::function<std::optional<Standing>(double x, double z)>;
  using Reservoir3DFn = std::function<std::optional<Standing>(const vec3& datumPos, const vec3& upDir)>;
  using TileFilter    = std::function<bool(const TileKey&)>;

  struct Stats {
    size_t tiles = 0;
    size_t activeTiles = 0;
    size_t sleepingTiles = 0;
    size_t wetColumns = 0;
    u32    substeps = 0;
    double tileSteps = 0.0; // tile substeps run last tick over activeTiles * substeps
    double maxSpeed = 0.0;
    float  lastTickMs = 0.0f;
    size_t liveLakeColumns = 0; // lake columns simulated near inflows
  };

  LayeredFlow(DensityFn density, Settings settings);
  LayeredFlow(ColumnFn columns, Settings settings);

  // Coordinate helpers supporting both flat (+Y up) and cube-sphere planets (radial up).
  bool isPlanet() const { return set_.planet && set_.planetRadius > 0.0 && set_.planetFaceTiles > 0; }
  void columnRay(const TileKey& tk, double lxFrac, double lzFrac, vec3& datumPos, vec3& upDir) const;
  vec3 worldPos(const TileKey& tk, double lxFrac, double lzFrac, double elev) const;
  bool locateWorld(const vec3& pos, TileKey& tk, i32& lx, i32& lz, double& elev) const;
  // The same without a solver, for a copy of its water (WaterView).
  static void ray(const Settings& set, const TileKey& tk, double lxFrac, double lzFrac, vec3& datumPos, vec3& upDir);
  static bool locate(const Settings& set, const vec3& pos, TileKey& tk, i32& lx, i32& lz, double& elev);
  void portalDropPosVel(u32 ownerTileId, u32 axis, i32 lxA, i32 lzA, float elev, float vTan,
                        vec3& outPos, vec3& outVel) const;

  // Fill open space inside [lo, hi] (flat world coords: x, y, z) up to hi[1].
  // Returns exact m^3 added.
  double fillBox(const std::array<double, 3>& lo, const std::array<double, 3>& hi);

  // Add volume directly to a specific tile/column/layer (flat or planet); counts toward added().
  double addVolume(const TileKey& key, i32 lx, i32 lz, u32 layerIdx, double cubicMetres);

  // Makes a tile hold what another flood of the same ground held there
  // (WaterShown, water_tiles.hpp), in a flood that is only looked at.
  void showWater(const TileKey& key, const TileWater& water);
  // After some of those: nothing runs, and the device has what is new.
  void showTiles();

  // Deposit water transferred from Tier 3 (MLS-MPM) into the matching 2.5D layer without
  // counting as a new source (keeps global hybrid ledger exact). Injects optional momentum.
  void depositFromMpm(double x, double z, double nearY, u64 quanta,
                      double impulseVx = 0.0, double impulseVz = 0.0);
  void depositFromMpm3D(const vec3& pos, const vec3& vel, u64 quanta);
  // A spring at `pos` gives `quanta` this tick, counted as added(), spread
  // over the columns within `radius` so a strong one is a pool, not a tower.
  // Returns what it gave: 0 where it is buried, or where the space around it
  // is sealed and already under kSpringHead of pressure.
  static constexpr double kSpringHead = 10.0; // m above the spring
  u64 addSpring(const vec3& pos, double radius, u64 quanta);
  // Fills the open column at each point up to the point itself, where the
  // water stands lower. Returns the quanta added.
  u64 fillTo(const std::vector<vec3>& points);
  // Takes all the water of the layer at each point out of the flood, as lakes
  // do (exchangedQuanta), but to no lake. Returns the quanta taken. Reservoir
  // columns keep theirs.
  u64 drainAt(const std::vector<vec3>& points);
  // The water in each tile, m^3, in the order they were made.
  std::vector<float> tileWater() const;
  // The tiles under these points, and only they, keep their moving films
  // (Settings::filmLifetime): a stream is one that is meant to stay.
  void setStreams(const std::vector<vec3>& points);
  // The points a spring's columns lie under, for syncTilesUnder.
  void springPoints(const vec3& pos, double radius, std::vector<vec3>& out) const;
  // Bring back to the CPU, in one download, the tiles these points are over:
  // before a run of deposits, each of which would fetch its own.
  void syncTilesUnder(const std::vector<vec3>& points) const;

  // Ensure the tile under a PipeNetwork intake exists when it sits in an untouched
  // Tier-1 lake reservoir, so pipes can draw from lakes without prior carving/pouring.
  bool ensurePipeIntakeTile3D(const vec3& pos);

  // Query water surface elevation and available quanta at a 3D world point (flat or planet)
  // for PipeNetwork intakes/outlets. Returns true if `pos` is submerged in water (depth > 0.01 m).
  bool queryWaterSurface3D(const vec3& pos, double& outSurfaceElev, u64& outAvailQuanta,
                           bool& outIsBoundary) const;

  // Withdraw up to `maxQuanta` from the 2.5D layer or reservoir at `pos` into a PipeNetwork
  // without altering addedQ_ (keeps global hybrid + pipe conservation exact to 0 quanta).
  u64 withdrawToPipe3D(const vec3& pos, u64 maxQuanta);

  // Read-only column surface lookup for MPM two-way surface proxy and meshing.
  struct ColumnSample {
    float floorY = 0.0f;
    float ceilY = kSkyCeil;
    float depth = 0.0f;
    float vx = 0.0f, vz = 0.0f;
    bool  valid = false;
    bool  boundary = false;
    bool  roofed = false;
  };
  u32 sampleColumn(double x, double z, ColumnSample out[kMaxLayers]) const;
  // Lock/sync-free column lookup (caller must have called syncWetTiles() or syncToCpu()).
  u32 sampleColumnFast(double x, double z, ColumnSample out[kMaxLayers]) const;
  u32 sampleColumnWorldFast(const vec3& pos, ColumnSample out[kMaxLayers], double* outElev = nullptr) const;
  // By tile and column, with a lake's surface as the depth of its columns;
  // -1 without that tile. The tile must be on the CPU.
  i32 sampleTileColumn(const TileKey& key, i32 lx, i32 lz, ColumnSample out[kMaxLayers]) const;
  void wetTileKeys(std::vector<TileKey>& out) const;
  bool tileBounds(std::array<double, 2>& loXZ, std::array<double, 2>& hiXZ) const;
  bool hasAnyWater() const;
  std::vector<std::array<float, 6>> cachedWetBoxes() const;

  // Iterate tiles (for surface meshing and optical grid generation).
  struct MeshTileView {
    TileKey key;
    i32 tx, tz;
    double spacing;
    u64 gen;
    bool hasWater;
    bool hasBoundary;
    float minFloorY;
    float maxCeilY;
    const std::array<float, kTileCols>* area;
    const std::array<Layer, kTileCols * kMaxLayers>* layers;
    const std::array<Portal, 2 * kTileCols * kMaxPortals>* portals;
    std::array<u32, 4> near;
  };
  void forEachTile(const std::function<void(u32 id, const MeshTileView&)>& fn, bool syncAll = true) const;

  // Whether ground was dug or filled in a box: there the density is no safe
  // step for a scan.
  using EditedFn = std::function<bool(const vec3& lo, const vec3& hi)>;
  void setEdited(EditedFn edited) { edited_ = std::move(edited); }

  // Re-extract columns overlapping edit box(es) after terrain edits, preserving water.
  void setDensity(DensityFn density, const std::array<double, 3>& lo, const std::array<double, 3>& hi);
  void setDensity(DensityFn density, const std::vector<std::array<double, 6>>& regions);

  // Structures that hold water as terrain does (solids.hpp), null for none.
  // Columns made from now on have them; those that exist change with the
  // next setDensity over their regions.
  void setSolids(std::shared_ptr<const Solids> solids) { solids_ = solids && !solids->empty() ? std::move(solids) : nullptr; }
  bool hasSolids() const { return solids_ != nullptr; }
  // Where water at `pos` belongs. A column is all on the side of a wall its
  // middle is on, and a drop beside the wall may be over one of the far
  // side's: it goes to the middle of the nearest column it can get to.
  vec3 besideSolids(const vec3& pos) const;

  // Attach/update external standing reservoirs (O(1) boundary head clamping).
  // Optional `filter` skips tiles whose lake cells did not change.
  void setReservoir(ReservoirFn reservoir);
  void setReservoir3D(Reservoir3DFn reservoir, TileFilter filter = {});

  // Pre-allocate tiles covering a flat box, 3D world box, or explicit TileKey (level 0..4).
  void activateBox(double loX, double loZ, double hiX, double hiZ);
  void activateBox3D(const std::array<double, 3>& lo, const std::array<double, 3>& hi);
  void activateTile(const TileKey& key, double hintLo = -1e30, double hintHi = 1e30);

  // Advance `ticks` simulation ticks (runs on GPU if attached via useGpu).
  void advance(u32 ticks);

  // Solver water standing within each reservoir's own depth (between
  // Standing::bed and its level), in m³ by reservoir key, as the reservoirs
  // stood at their last refresh. A reservoir that sets its level by its
  // own volume would otherwise count that water twice: once as depth it
  // fills, once as water it handed the solver. Reads back from the GPU only
  // the tiles with solver water under a reservoir.
  std::vector<std::pair<u32, double>> heldByReservoirs() const;

  // Exact snapshot for .water v2 checkpoint persistence (Phase H5).
  struct TileSnapshot {
    TileKey key{};
    std::vector<std::tuple<u16, u8, u64>> water;        // (col, layer, waterQ)
    std::vector<std::tuple<u8, u16, u8, float>> fluxes; // (axis, col, portal, fluxQ)
  };
  struct Snapshot {
    double spacing = 1.0;
    bool   planet = false;
    double planetRadius = 0.0;
    u32    planetFaceTiles = 0;
    u64    addedQ = 0;
    u64    pendingQ = 0;
    u64    droppedQ = 0;
    u64    dispersedQ = 0;
    i64    exchangedQ = 0;
    std::vector<std::pair<u32, i64>> exchangeQ;
    std::vector<TileSnapshot> tiles;
  };
  Snapshot exportSnapshot() const;
  // Drops every tile, seam and pending event, keeping the ledger and the
  // lakes' callback: a still flood paged out (HybridWater::evict) is built
  // again from its snapshot by importSnapshot.
  void evict();
  void     importSnapshot(const Snapshot& snap);

  // Attach a Vulkan compute backend (nullptr: CPU reference).
  void useGpu(GpuLayeredFlow* gpu, bool resident = true);
  void syncToCpu() const;
  // Download only deviceOnly tiles that hold water or transitioned dry (skips dry/sleeping).
  void syncWetTiles() const;
  // The same for flat-world tiles overlapping [loX, hiX] x [loZ, hiZ] only:
  // the splash proxy reads a 256 x 256 window, not the whole flood.
  void syncWetTilesInRect(double loX, double loZ, double hiX, double hiZ) const;

  // Accounting: added() + exchanged() == stored() + pending() + dropped() +
  // dispersed() (exact!).
  double added() const { return double(addedQ_) * kQuantum; }
  double stored() const;
  double pending() const { return double(pendingQ_) * kQuantum; }
  double dropped() const { return double(droppedQ_) * kQuantum; }
  double dispersed() const { return double(dispersedQ_) * kQuantum; }
  double exchanged() const { return double(exchangedQ_) * kQuantum; }
  u64    addedQuanta() const { return addedQ_; }
  // Came from outside, or went there where it is less than 0.
  void countIn(i64 quanta) { addedQ_ += u64(quanta); }
  u64    storedQuanta() const;
  u64    pendingQuanta() const { return pendingQ_; }
  u64    droppedQuanta() const { return droppedQ_; }
  u64    dispersedQuanta() const { return dispersedQ_; }
  // Moving films' lifetime (Settings::filmLifetime): 0 keeps every drop.
  void   setGravity(double g) { set_.gravity = g; } // between ticks
  void   setFilmLifetime(double seconds) { set_.filmLifetime = std::max(0.0, seconds); }
  i64    exchangedQuanta() const { return exchangedQ_; }

  HashMap<u32, double> takeExchange();

  // Diagnostics: bodies of water (islands: wet tiles joined through their
  // neighbours and cross-face seams), largest first, and optionally every
  // wet tile's state and box. A tile is costly when it is awake and its own
  // waves need as many substeps as the whole tick takes (at least two):
  // every awake tile pays for those substeps, so these are what make a tick
  // expensive. Volume, from the last tick's summaries, in m^3.
  enum TileActivity : u8 { kTileAsleep = 0, kTileAwake = 1, kTileCostly = 2 };
  struct Island {
    u32 tiles = 0, awake = 0, costly = 0;
    double volume = 0.0;
    vec3 centre{}, lo{}, hi{}; // volume space
  };
  struct TileDebug {
    u32 island = 0;
    TileActivity activity = kTileAsleep;
    std::array<vec3, 8> corners{}; // bit 0: +x side, bit 1: +z side, bit 2: top
  };
  std::vector<Island> islands(std::vector<TileDebug>* tiles = nullptr) const;
  // Substeps a tick needs for waves of this speed (m/s).
  u32 substepsFor(double waveSpeed) const;
  // The head change a calm tile may still show: settled water trades single
  // quanta back and forth, a 1.5 mm step on a 0.1 m column, which a fixed
  // 0.5 mm never let sleep.
  double calmHead(double colArea) const { return std::max(set_.sleepHead, 4.0 * kQuantum / colArea); }
  std::vector<DropEvent> takeDropEvents();

  // Queries for testing, diagnostics, and surface/MPM coupling.
  size_t tileCount() const { return tiles_.size(); }
  size_t seamCount() const { return seams_.size(); }
  const Settings& settings() const { return set_; }
  const Stats& stats() const { return stats_; }
  double volumeInBox(double loX, double loZ, double hiX, double hiZ) const;
  double surfaceAt(double x, double z, double nearY = 0.0) const;
  double depthAt(double x, double z, u32 layerIdx = 0) const;
  double headAt(double x, double z, u32 layerIdx = 0) const;
  u32    layerCountAt(double x, double z) const;

  // Pure helpers: per-layer effective Preissmann alpha clamped to keep wave speed
  // within kMaxSubsteps CFL for tall flooded caves, and C^1 piezometric head H(d).
  static double effectiveAlpha(double openH, double alpha, double gravity, double maxWaveSpeed);
  static double computeHead(float floorY, float ceilY, double depth, double alpha, double delta,
                            double gravity = 9.81, double maxWaveSpeed = 0.0);

private:
  friend class GpuLayeredFlow;

  u32 sampleTile(u32 tid, i32 lx, i32 lz, ColumnSample out[kMaxLayers]) const;
  struct Tile {
    TileKey key{};
    std::array<u32, 4> near{kNone, kNone, kNone, kNone}; // +X, -X, +Z, -Z
    double spacing = 1.0;
    double colArea = 1.0; // uniform area (flat) or nominal area (planet)
    std::array<float, kTileCols> area{}; // exact per-column area (m^2)
    std::array<Layer, kTileCols * kMaxLayers> layers{};
    // +X portals (axis 0) then +Z portals (axis 1): [axis][col * kMaxPortals + p]
    std::array<Portal, 2 * kTileCols * kMaxPortals> portals{};
    // The portals' fluxes at the start of the substep, which advection reads
    // while neighbouring faces are being updated (the GPU's portalPrev).
    std::array<float, 2 * kTileCols * kMaxPortals> prevFlux{};
    // Lake columns lent to the solver (kLayerLive): 1 in the live zone.
    std::array<u8, kTileCols> liveLake{};
    bool hasLiveLake = false;
    bool stream = false; // setStreams
    // Columns with solver layers under a reservoir's level at its last
    // refresh, for heldByReservoirs, which asks the reservoir again: a bit
    // each, so tiles nowhere near a lake pay 32 bytes.
    std::bitset<kTileCols> underLake;
    float wave = 0.0f; // fastest wave the last tick found here (m/s): its substep demand
    bool dirtyGeo = true;
    bool dirtyState = true;
    bool dirtyFlux = true;
    bool deviceOnly = false;
    bool awake = true;
    bool hasWater = false;
    bool cpuHadWater = false;
    bool hasRoofed = false;
    bool hasBoundary = false;
    u32  calmTicks = 0;
    u64  gen = 1;
    u64  cachedMassQ = 0;
    u32  cachedWetCols = 0;
    float minFloorY = 0.0f;
    float maxCeilY = 0.0f;
  };

  DensityFn density_;
  EditedFn edited_;
  std::shared_ptr<const Solids> solids_;
  ColumnFn  columnFn_;
  Reservoir3DFn reservoir3D_;
  Settings set_;

  mutable std::deque<Tile> tiles_;
  HashMap<u64, u32> tileIndex_;
  std::vector<u32> planetTileDir_; // dense 6*F*F tile lookup on planets (0 hashing!)
  std::vector<SeamPortal> seams_;
  std::vector<u32> seamColorOffsets_; // greedy (tile,col,layer)-conflict-free color ranges
  bool hasMultiLevel_ = false;
  bool dirtySeams_ = false;

  u64 addedQ_ = 0;
  u64 pendingQ_ = 0;
  u64 droppedQ_ = 0;
  u64 dispersedQ_ = 0;
  std::vector<u32> streams_; // tiles with `stream` set
  i64 exchangedQ_ = 0;
  HashMap<u32, i64> exchangeQ_;
  std::vector<DropEvent> drops_;

  GpuLayeredFlow* gpu_ = nullptr;
  bool resident_ = true;
  mutable bool summarized_ = false;
  u64 gpuStoredQ_ = 0;
  double lastWaveSpeed_ = 0.0;
  Stats stats_{};

  static u64 packKey(const TileKey& k);
  static u32 colIdx(i32 lx, i32 lz) { return u32(lz * kTileSide + lx); }
  void initPlanetGrid();
  u32 findTile(const TileKey& k) const;
  u32 ensureTile(const TileKey& k, bool extractNow = true,
                 double hintLo = -1e30, double hintHi = 1e30);
  void linkNeighbors(u32 id);
  void extractColumn(Tile& t, i32 lx, i32 lz, double yLo, double yHi, bool edited);
  bool editedNear(const Tile& t, double yLo, double yHi) const;
  void extractColumns(Tile& t, double yLo = -1e30, double yHi = 1e30);
  void updateTileBounds(Tile& t);
  // The ways left open between two columns through [sill, lintel] by the
  // structures between them, lowest first; `a` and `b` are the columns'
  // middles at the sill. `wall` is the largest thing in the way, if any.
  struct Opening { float sill, lintel; };
  struct Wall { float lo = 0, hi = 0, at = 0; };
  u32 openings(const vec3& a, const vec3& b, float sill, float lintel, Opening out[kMaxPortals], Wall& wall) const;
  // `keepFlux`: only a neighbour is new, and what runs in the tile runs on.
  void rebuildPortalsRange(u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1, bool keepFlux = false);
  void rebuildPortals(u32 id);
  void rebuildBoundaryRange(u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1,
                            std::vector<std::pair<u32, i64>>* deferredTrades = nullptr);
  void rebuildBoundary(u32 id);
  void projectBoxToTiles(const std::array<double, 3>& lo, const std::array<double, 3>& hi, double pad,
                         const std::function<void(const TileKey&, i32 lx0, i32 lz0, i32 lx1, i32 lz1,
                                                  double elevLo, double elevHi)>& fn) const;
  // The layer of a column that water arriving at `nearY` lands in, or
  // kMaxLayers in solid rock.
  u32 nearestLayer(const Tile& t, u32 c, double nearY) const;
  void depositToColumn(u32 tid, i32 lx, i32 lz, double nearY, u64 quanta,
                       double impulseVx, double impulseVz);
  void ensureHalos();
  bool isOnFaceBoundary(const TileKey& k) const;
  TileKey crossFaceTileKey(const TileKey& k, u32 side) const;
  void rebuildSeams(const std::vector<u32>* onlyTiles = nullptr);
  void stepCpu(double dt);
  void updateHeads(Tile& t);
  void updateFluxes(u32 id, double dt);
  void updateSeamFluxes(double dt);
  void updateOutScales(u32 id, double dt);
  void advectVolumes(u32 id, double dt);
  void advectSeamVolumes(double dt);
  void exchangeBoundaries(u32 id);
  void updateSleepAndStats(u32 substeps);
  void disperseFilms();
  // Live lake zones (Settings::liveLakeRadius): seed them from this tick's
  // inflows, and give calm tiles' columns back to their lakes.
  void updateLiveLakes();
  HashMap<u64, u64> lakeInflow_;   // (tile << 10 | col << 2 | layer) -> quanta in this tick
  std::vector<u32> liveLakeCalm_;  // tiles whose zone ends
};

} // namespace cms
