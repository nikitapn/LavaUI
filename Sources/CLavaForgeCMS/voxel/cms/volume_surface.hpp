#pragma once

// What the renderer needs from the volumetric water (W4): its surface as a
// mesh, and its liquid fractions as a small grid the shaders can ask
// whether a point lies in water. See docs/forge-water.md#rendering.

#include "voxel/cms/volume_flow.hpp"

#include <array>
#include <optional>
#include <vector>

namespace cms {

// The half-full level set of the liquid fraction, by Surface Nets over the
// grid of cell centres: one vertex per dual cube the surface crosses, one
// quad per crossed edge between centres. Positions in the solver's frame,
// normals pointing from water into air, triangles counter-clockwise seen
// from the air.
//
// Rock is given the fullest liquid fraction of its nearest open neighbours
// (across a face, else an edge, else a corner), so water against a wall or
// a floor has no surface there: the surface would only z-fight the terrain
// or show through its cut cells. Where it meets a wall, the free surface
// runs on into the rock, which hides the rest. A reservoir's boundary
// cells (VolumeFlow::setReservoir) count as water but their own free
// surface is left out: the lake draws it.
struct VolumeSurface {
  std::vector<vec3> positions, normals;
  std::vector<u32> indices;
};
// Interleaved 32-byte vertex with the C API's LFCmsVertex layout, so a mesher
// can write what the renderer uploads without a second pass. vec3 is a
// 16-byte SIMD type, so a VolumeSurface carries 32 bytes of position and
// normal per vertex before any conversion.
struct SurfaceVertex {
  float position[3];
  float normal[3];
  float uv[2];
};
static_assert(sizeof(SurfaceVertex) == 32);
VolumeSurface volumeSurface(const VolumeFlow& flow);
// Debug cell visualization: one inset cube per visible wet cell, scaled by
// fill fraction so individual cells and partial fills are clearly visible.
// When `includeBoundary` is true, reservoir boundary cells are drawn too.
VolumeSurface volumeCubes(const VolumeFlow& flow, bool includeBoundary = false);

// The liquid fraction of every cell in the box of bricks holding water, a
// byte each (255 full; 0 dry, rock or a reservoir's), packed for an RGBA8
// texture: four cells along x per texel, and the box's z slices tiled
// `tiles` to a row of the texture, each `cells[0] / 4` texels wide and
// `cells[1]` high. Cell (x, y, z) of the solver is at origin + (x, y, z).
// Empty when nothing is wet. Along an axis where the box would exceed
// `limit` cells, it is cut to the `limit` cells (whole bricks) around
// `focus`, a point in the solver's frame such as the eye: ground far off
// is seen through less of the water. Without a focus such a box is empty.
struct VolumeGrid {
  std::array<i64, 3> origin{};
  std::array<u32, 3> cells{};
  u32 tiles = 0, width = 0, height = 0; // texels
  double cell = 0.0; // cell size in metres; 0: the solver's spacing
  // A 2.5D optical map (HybridWater::gridLayout) instead of a box of cells:
  // tiles 0 and cells[1] 0, so a renderer reading it as a box sees no
  // texture rows at all. Each cell is four floats as RGBA8 texels, the
  // floor and surface of the top two water layers; row 0 is `header`.
  bool map = false;
  u32 shift = 0;                    // cell = spacing << shift
  std::array<float, 10> header{};   // mode (1 flat, 2 planet), centre, T1, T2
  std::vector<u8> rgba;
  bool empty() const { return rgba.empty(); }
};
// Shared brick-aligned crop and tile layout, without pixel allocation.
VolumeGrid volumeGridLayout(const VolumeFlow& flow, u32 limit, const std::optional<vec3>& focus);
VolumeGrid volumeGrid(const VolumeFlow& flow, u32 limit = 256,
                      const std::optional<vec3>& focus = std::nullopt);

} // namespace cms
