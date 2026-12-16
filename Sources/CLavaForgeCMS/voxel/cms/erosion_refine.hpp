#pragma once

// Level 2 of the planet baker (docs/forge-planet-assets.md#level-2-implementation):
// refine a level 1 checkpoint to a finer lattice with hydraulic and thermal
// erosion in overlapping tiles.
//
// Each face of the finer lattice is cut into square tiles. A tile is
// simulated with a halo around its core, and the halo continues across
// cube seams in the face's own projection, so a tile on the edge of a face
// sees the terrain beyond it. Only the change erosion makes is kept. Every
// output vertex blends the changes of the tiles that cover it, with weights
// that are 1 in a core and fall to 0 halfway through the halo. Seams,
// corners and tile edges come out continuous, and no tile's own boundary
// reaches the result.
//
// The base is a Catmull-Rom interpolation of level 1 plus seeded detail a
// few metres high, so water has something to organise. Level 1 holds the
// rivers in place: every level 1 vertex in a tile whose receiver chain
// enters from outside it gets that donor's upstream area as inflow, and
// lakes start full.

#include "voxel/cms/erosion.hpp"
#include "voxel/cms/erosion_tile.hpp"

#include <functional>
#include <vector>

namespace cms::erosion {

// Heights on the planet's finest lattice: (n + 1)² per face, vertex (i, j)
// at row j. Seam vertices appear on every face that has them.
class FaceGrid {
public:
  explicit FaceGrid(u32 n);
  u32 intervals() const { return n_; }
  float& at(u32 face, u32 i, u32 j) { return values_[(size_t(face) * (n_ + 1) + j) * (n_ + 1) + i]; }
  float at(u32 face, u32 i, u32 j) const { return values_[(size_t(face) * (n_ + 1) + j) * (n_ + 1) + i]; }
  // Bilinear on the face that sampling prefers (X, then Y, then Z), as the
  // planet asset samples, so a bake at this lattice reads vertices exactly.
  double sample(const Direction& d) const;

private:
  u32 n_;
  std::vector<float> values_;
};

// Flow channels for PlanetAsset::bake: the finest lattice, filled by the
// producer, then summarised into every coarser level. A coarse vertex
// keeps the largest drainage area in its footprint, so rivers survive
// coarsening, the area-weighted direction and the mean deposit.
class FlowGrid {
public:
  explicit FlowGrid(u32 level);
  u32 level() const { return u32(levels_.size() - 1); }
  PlanetAsset::FlowSample& at(u32 face, u32 i, u32 j) { return levels_.back()[index(level(), face, i, j)]; }
  // Builds levels below the finest from it. Call once the finest is filled.
  void summarise();
  // PlanetAsset::Channels.
  PlanetAsset::Flow operator()(u32 face, u32 level, u32 i, u32 j) const {
    return levels_[level][index(level, face, i, j)].decode();
  }

private:
  static size_t index(u32 level, u32 face, u32 i, u32 j) {
    const size_t side = (size_t(PlanetAsset::cells) << level) + 1;
    return (face * side + j) * side + i;
  }
  std::vector<std::vector<PlanetAsset::FlowSample>> levels_;
};

// Channels straight from level 1, when it is baked without refinement:
// the direction to each vertex's receiver and its drainage area. The grid
// must be the planet's finest lattice.
FlowGrid flowOf(const SphereGrid& grid, const Checkpoint& level1, u32 level);

struct RefineParams {
  u32 level = 5;       // planet tile level: 64 << level intervals per face edge
  u32 core = 512;      // intervals per tile edge that the tile owns; clamped to the face
  u32 halo = 48;       // vertices simulated beyond the core on each side
  u32 steps = 8000;
  u32 batch = 16;      // tiles per simulate() call
  double detail = 1.5; // metres of seeded roughness before erosion
  u32 smoothing = 2;   // passes over level 1 land that damp its lattice hatching
  u64 seed = 1;
  TileParams erosion;  // side, tiles and seaLevel are filled in per batch
  // Simulate only these tiles, for previews; the rest keep the base. Tiles
  // are numbered face by face, then row by row from -V, then from -U.
  std::vector<u32> only;
};

using Simulator = std::function<void(TileBatch&, const TileParams&, u32 steps)>;

struct RefineStats {
  u32 tiles = 0;
  double inflowSites = 0;  // level 1 vertices that receive water from outside a tile
  double maxLowered = 0, maxRaised = 0; // metres, over every tile vertex
};

struct Refined {
  FaceGrid elevation;
  // Direction and drainage area from the mean discharge of the tiles,
  // deposit from the change erosion made.
  FlowGrid flow;
};

// progress(done, total) after each batch; may be empty.
Refined refine(const Checkpoint& level1, const RefineParams& params, const Simulator& simulate,
               RefineStats* stats = nullptr, const std::function<void(u32, u32)>& progress = {});

} // namespace cms::erosion
