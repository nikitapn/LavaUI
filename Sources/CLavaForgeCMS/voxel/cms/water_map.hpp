#pragma once

// Where a planet holds standing water: its seas and lakes, as a surface
// height per cell of the cube-sphere lattice, or dry. Only ground under a
// wet cell can be under water, so a hole drilled into a mountain below sea
// level stays dry, as a sealed pit would.
//
// Priority-Flood supplies the spill graph. Only the first flood fills the
// lakes to their rims. Subsequent edits redistribute finite volumes.

#include "voxel/cms/planet_asset.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

namespace cms {

struct WaterMap {
  static constexpr float kDry = -std::numeric_limits<float>::infinity();

  u32 cells = 0;          // per face edge
  float seaLevel = 0;     // above the datum radius
  // Water surface above the datum radius per lattice cell, kDry for none.
  // Faces in PlanetAsset order, each `cells` rows of `cells`, along U then V.
  // A cell is wet when any of its four corners is, at its highest corner's
  // level: the shoreline then falls inside wet cells, and the terrain's own
  // depth test draws it.
  std::vector<float> level;

  float at(u32 face, u32 i, u32 j) const { return level[(size_t(face) * cells + j) * cells + i]; }
  // The cell a planet-local direction falls in, as the shaders find it.
  float sample(const vec3& direction) const;
  size_t cell(const vec3& direction) const;
};

// The flood's ground: heights above the datum at every vertex of a lattice
// of `cells` intervals per face edge (faces in PlanetAsset order, a seam
// vertex in each face's slot), and how far voxel edits moved the top of
// each column since. Edits are kept as a change, measured on the volume
// against its unedited source, because the asset's heights are not the
// volume's surface: recipes carve detail the lattice never sees, and an
// absolute height would step by that much at an edit's rim.
using LatticeHeight = std::function<double(u32 face, u32 i, u32 j)>;
class WaterGround {
public:
  // `height(face, i, j)` for i, j in [0, cells], metres above the datum. A
  // seam vertex is asked once, on the first face that holds it.
  WaterGround(u32 cells, double radius, const LatticeHeight& height);
  // The asset's elevation at `level` (or its finest, if coarser), on a
  // lattice of 64 << level intervals.
  static WaterGround ofPlanet(const PlanetAsset& asset, u32 level);

  u32 cells() const { return cells_; }
  double radius() const { return radius_; }
  size_t slots() const { return base_.size(); }
  float base(size_t slot) const { return base_[slot]; }
  float height(size_t slot) const;
  bool edited() const { return !delta_.empty(); }
  const auto& deltas() const { return delta_; }

  // Every slot whose column, the ray from the planet's centre through it,
  // may cross the box, with that ray's unit direction (the same for each
  // slot of a seam vertex). Conservative: a few miss the box.
  using Column = std::function<void(size_t slot, const vec3& direction)>;
  void columnsThrough(const vec3& lo, const vec3& hi, const Column& visit) const;
  // Change all slots of a shared vertex together. Within a centimetre of
  // zero is none. Returns whether that changed anything.
  bool setDelta(size_t slot, float delta);
  void clearDeltas() { delta_.clear(); }
  // Basins with less surface than this at their rim start empty, m². On a
  // planet with rivers most are dips in a channel, where the river's own
  // surface backs up (rivers.hpp); as lakes on this coarse lattice they cut
  // it into blocks. ofPlanet sets it for those.
  double smallestLake = 0;

private:
  u32 cells_ = 0;
  double radius_ = 0;
  std::vector<float> base_;
  HashMap<u32, float> delta_;
};

// One sample per physical vertex, including at cube seams. Its footprint
// is the part of each touching cell nearest this corner in cube coordinates.
struct WaterColumn {
  u32 slot;
  float bed;
  double area; // m² at the datum
  double volume = 0; // m³ held here when the next edit splits the basin
  u32 pool = 0; // disconnected pools below an internal saddle have distinct IDs
};

struct WaterBasin {
  // A basin drains through outlet to an earlier basin, or off the graph.
  // Basin IDs are local to this flood. Lattice slots survive a reflood.
  static constexpr u32 outside = ~u32(0);
  u32 outlet = outside, downstream = outside;
  float spill = 0;
  double volume = 0, overflow = 0;
  std::vector<WaterColumn> columns; // ascending bed height

  // Capacity in m³ and its inverse for a connected pool, capped at spill.
  double capacity(double elevation) const;
  double elevation(double cubicMetres) const;
};

struct WaterState {
  u32 cells = 0;
  float seaLevel = 0;
  double radius = 0;
  std::vector<WaterBasin> basins;
  // Ocean depths that differ from the original planet. Closing a channel
  // can strand this water in a new finite basin.
  HashMap<u32, float> oceanDepth;
  double initial = 0, oceanIn = 0, oceanOut = 0, runoff = 0; // cumulative m³
  // Net m³ handed to the volumetric solver (W5), which holds it now.
  double volumetric = 0;
  double stored() const;
  double error() const { return stored() + volumetric + runoff + oceanOut - oceanIn - initial; }
};

struct WaterSnapshot {
  WaterMap map;
  WaterState state;
};

// With no previous state seed from the unedited terrain, then account for
// any saved edits. A new sea level starts a fresh water state.
//
// `held`: m³ per map cell that a flood holds of its own in a lake's depth,
// above the cell's bed (LayeredFlow::heldByReservoirs). The flood drew it
// from the lake, yet it fills depth the lake counts as its own, such as a
// pit dug at the shore: the levels are found with it in the lakes, and the
// lakes keep only their own water. Ignored without `previous`.
using HeldWater = std::vector<std::pair<u32, double>>;
WaterSnapshot settleWater(const WaterGround& ground, double seaLevel, const WaterState* previous = nullptr,
                          const HeldWater* held = nullptr);
WaterMap flood(const WaterGround& ground, double seaLevel);

// The asset's elevation at `level` (or its finest, if coarser) flooded,
// without edits.
WaterMap waterMap(const PlanetAsset& asset, double seaLevel, u32 level);

// The same flood over any elevation on the lattice, without edits.
WaterMap floodLattice(u32 cells, double seaLevel, const LatticeHeight& height);

// Water changing over time, as the engine shows it after an edit: each
// cell's level eases from `from` to `to`, kDry for none. It is not a
// simulation of the flow, only of where it ends. Where a cell dries, its
// water sinks into `bed`, the lowest ground at its corners, so a breached
// lake drains into its basin instead of vanishing; where one wets, water
// rises from it.
struct WaterChange {
  // The atlas holds a dry end whose other end is wet as its bed less this,
  // so the shader knows where the water rises from or sinks to. Anything
  // below half of it is such a bed: elevations never come near.
  static constexpr float kBedBias = 1e6f;

  u32 cells = 0;
  float seaLevel = 0;
  // Per cell, as WaterMap::level. `from` is empty once settled.
  std::vector<float> from, to, bed;
  // How long the change takes, by its largest rise or fall.
  float seconds = 0;

  bool settled() const { return from.empty(); }
  // The level shown at `progress`, from 0 at the start to 1 settled, as
  // the shaders find it; kDry for none.
  float shown(size_t cell, float progress) const;
  // As an RGBA8 atlas of 6·cells × layers·cells texels, faces side by side:
  // `to`'s rows, then `from`'s unless settled, then `bed`'s if known. Each
  // texel holds its level's IEEE bits, little-endian, for a texelFetch to
  // reassemble. The bed lets a shader ask whether a point is in the water,
  // not only whether water stands over its direction: a cave under a lake
  // lies below its bed and stays dry.
  u32 layers() const { return (settled() ? 1 : 2) + (bed.empty() ? 0 : 1); }
  std::vector<u8> rgba() const;
};

// The water after `now` arrives: from what `before` shows at `progress`
// (none: `now` appears as it is), easing out over seconds that grow with
// the square root of the largest change, 1.5 s to 20 s. `bed` per cell, as
// cellBeds gives it. Without `rise`, a cell the change wets stands at its
// level from the start: a flood already filled it (LF_CMS_WATER_WET_AT_ONCE).
WaterChange changeWater(const WaterChange* before, float progress, WaterMap now,
                        std::vector<float> bed, bool rise = true);
// The lowest ground at each cell's corners.
std::vector<float> cellBeds(const WaterGround& ground);

// One quad for each wet cell at a level different from the sea, its
// corners on the sphere `radius + level` from the planet's centre, in
// planet space. The sea is the ocean pass's to draw. Corners are found from
// the lattice's integer cube coordinates, so cells either side of a seam
// meet exactly, and cells of one lake share their corners. Triangles wind
// counter-clockwise seen from above; normals point up.
//
// While water changes, every changing cell gets a quad too, sea included:
// it stands at its settled level (or bed) and starts `lift` above it.
struct LakeMesh {
  std::vector<vec3> positions, normals;
  std::vector<float> lift;
  std::vector<u32> indices;
};
LakeMesh lakeSurfaces(const WaterChange& water, double radius);

} // namespace cms
