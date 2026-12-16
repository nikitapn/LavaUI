#pragma once

// Where a planet holds standing water: its seas and lakes, as a surface
// height per cell of the cube-sphere lattice, or dry. Only ground under a
// wet cell can be under water, so a hole drilled into a mountain below sea
// level stays dry, as a sealed pit would.
//
// The sea is all ground at or below sea level, as level 1 erosion counts
// it (erosion.cpp, drain()), so the water agrees with how the bake carved
// the planet. Every enclosed depression above it fills to the level it
// spills at (Priority-Flood, Barnes et al. 2014). The flood runs on the
// planet asset's own lattice, with seam vertices shared like SphereGrid's,
// but keeps only a few bytes per vertex so a load can afford it.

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

  // As a 6·cells × cells RGBA8 atlas, faces side by side: each texel holds
  // its level's IEEE bits, little-endian, for a texelFetch to reassemble.
  std::vector<u8> rgba() const;
};

// The asset's elevation at `level` (or its finest, if coarser) on a lattice
// of 64 << level intervals per face edge.
WaterMap waterMap(const PlanetAsset& asset, double seaLevel, u32 level);

// The same flood over any elevation on the lattice: `height(face, i, j)`
// for i, j in [0, cells], metres above the datum. A seam vertex is asked
// once, on the first face that holds it.
using LatticeHeight = std::function<double(u32 face, u32 i, u32 j)>;
WaterMap floodLattice(u32 cells, double seaLevel, const LatticeHeight& height);

// The lakes' surfaces: a quad over every cell wet above the sea, its
// corners on the sphere `radius + level` from the planet's centre, in
// planet space. The sea is the ocean pass's to draw. Corners are found from
// the lattice's integer cube coordinates, so cells either side of a seam
// meet exactly, and cells of one lake share their corners. Triangles wind
// counter-clockwise seen from above; normals point up.
struct LakeMesh {
  std::vector<vec3> positions, normals;
  std::vector<u32> indices;
};
LakeMesh lakeSurfaces(const WaterMap& map, double radius);

} // namespace cms
