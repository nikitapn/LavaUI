#include "voxel/cms/volume_surface.hpp"
#include "voxel/cms/parallel.hpp"
#include "tracy/Tracy.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace cms {
namespace {
using Cell = std::array<i64, 3>;

// Cells within 2^20 of the origin, 524 km at half a metre: a planet's.
u64 pack(const Cell& c) {
  constexpr i64 bias = i64(1) << 20;
  return (u64(c[0] + bias) << 42) | (u64(c[1] + bias) << 21) | u64(c[2] + bias);
}

Cell shifted(Cell c, int axis, i64 by) {
  c[axis] += by;
  return c;
}

// Holding the solver's own water: a reservoir's boundary cells are the
// reservoir's to draw.
bool wet(const VolumeFlow& flow, size_t brick) {
  for (u32 c = 0; c < VolumeFlow::cells; ++c)
    if (flow.liquid(brick, c) > 0 && !flow.boundary(brick, c)) return true;
  return false;
}

// The fraction meshing sees: rock takes its fullest open neighbour's, and
// rock with none is unknown, so nothing is drawn inside it.
class Values {
public:
  static constexpr float kUnknown = -2;
  explicit Values(const VolumeFlow& flow) : flow_(flow) {}

  float operator()(const Cell& c) {
    const auto [it, added] = cache_.try_emplace(pack(c), kUnknown);
    if (!added) return it->second;
    float v = flow_.liquidAt(c[0], c[1], c[2]);
    if (v == VolumeFlow::kRock) {
      // The nearest open neighbours: across a face, else an edge, else a
      // corner. Rock in a tank's corner touches its water only diagonally,
      // and without it the surface would have a notch there; but a wall
      // cell just above the waterline must not read the full cell
      // diagonally below it, or the surface would bulge up the wall.
      v = kUnknown;
      for (int ring = 1; ring <= 3 && v == kUnknown; ++ring)
        for (i64 dz = -1; dz <= 1; ++dz)
          for (i64 dy = -1; dy <= 1; ++dy)
            for (i64 dx = -1; dx <= 1; ++dx) {
              if (std::abs(dx) + std::abs(dy) + std::abs(dz) != ring) continue;
              const float w = flow_.liquidAt(c[0] + dx, c[1] + dy, c[2] + dz);
              if (w != VolumeFlow::kRock) v = std::max(v, w);
            }
    }
    // try_emplace's iterator may have moved if a neighbour was cached since.
    cache_[pack(c)] = v;
    return v;
  }

private:
  const VolumeFlow& flow_;
  HashMap<u64, float> cache_;
};
} // namespace

VolumeSurface volumeSurface(const VolumeFlow& flow) {
  ZoneScopedN("VolumeSurface mesh");
  VolumeSurface out;
  const double h = flow.spacing();
  Values value(flow);
  constexpr u32 none = ~u32(0);
  HashMap<u64, u32> vertices;

  // The vertex of the dual cube whose lowest corner is cell centre `m`.
  const auto vertex = [&](const Cell& m) -> u32 {
    const auto found = vertices.find(pack(m));
    if (found != vertices.end()) return found->second;
    float v[8];
    bool known = true;
    for (u32 k = 0; k < 8; ++k) {
      v[k] = value({m[0] + (k & 1), m[1] + (k >> 1 & 1), m[2] + (k >> 2 & 1)});
      known = known && v[k] != Values::kUnknown;
    }
    u32 id = none;
    if (known) {
      double sum[3] = {0, 0, 0};
      u32 crossings = 0;
      for (u32 a = 0; a < 8; ++a)
        for (int axis = 0; axis < 3; ++axis) {
          const u32 b = a | (1u << axis);
          if (b == a || (v[a] >= 0.5f) == (v[b] >= 0.5f)) continue;
          const double t = (0.5 - v[a]) / (double(v[b]) - v[a]);
          for (int i = 0; i < 3; ++i) sum[i] += double(a >> i & 1) + (i == axis ? t : 0.0);
          ++crossings;
        }
      if (crossings) {
        double g[3] = {0, 0, 0};
        for (u32 k = 0; k < 8; ++k)
          for (int i = 0; i < 3; ++i) g[i] += (k >> i & 1 ? 0.25 : -0.25) * v[k];
        const double gl = std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
        id = u32(out.positions.size());
        out.positions.emplace_back(float((double(m[0]) + 0.5 + sum[0] / crossings) * h),
                                   float((double(m[1]) + 0.5 + sum[1] / crossings) * h),
                                   float((double(m[2]) + 0.5 + sum[2] / crossings) * h));
        // Down the gradient: from water out into air.
        out.normals.push_back(gl > 0 ? vec3(float(-g[0] / gl), float(-g[1] / gl), float(-g[2] / gl))
                                     : vec3(0.0f));
      }
    }
    vertices.emplace(pack(m), id);
    return id;
  };

  // Every edge between cell centres that could cross: from each cell of a
  // wet brick, or one cell short of it on the low side, toward +axis.
  HashMap<u64, bool> seen;
  for (size_t brick = 0; brick < flow.brickCount(); ++brick) {
    if (!wet(flow, brick)) continue;
    const auto& key = flow.brickKey(brick);
    const Cell base{i64(key[0]) * VolumeFlow::side, i64(key[1]) * VolumeFlow::side,
                    i64(key[2]) * VolumeFlow::side};
    for (i64 z = -1; z < VolumeFlow::side; ++z)
      for (i64 y = -1; y < VolumeFlow::side; ++y)
        for (i64 x = -1; x < VolumeFlow::side; ++x) {
          const Cell a{base[0] + x, base[1] + y, base[2] + z};
          if (!seen.try_emplace(pack(a), true).second) continue;
          const float va = value(a);
          if (va == Values::kUnknown) continue;
          for (int axis = 0; axis < 3; ++axis) {
            const float vb = value(shifted(a, axis, 1));
            if (vb == Values::kUnknown || (va >= 0.5f) == (vb >= 0.5f)) continue;
            // The four dual cubes around the edge, counter-clockwise seen
            // from +axis: their corners s, t run (axis + 1, axis + 2) % 3.
            const int s = (axis + 1) % 3, t = (axis + 2) % 3;
            u32 q[4];
            const i64 offsets[4][2] = {{1, 1}, {0, 1}, {0, 0}, {1, 0}};
            bool whole = true;
            for (int k = 0; k < 4 && whole; ++k) {
              q[k] = vertex(shifted(shifted(a, s, -offsets[k][0]), t, -offsets[k][1]));
              whole = q[k] != none;
            }
            if (!whole) continue;
            // A reservoir's own surface is the reservoir's to draw (the
            // lakes); its water still meets the solver's without a seam.
            const Cell wetSide = va >= 0.5f ? a : shifted(a, axis, 1);
            if (flow.boundaryAt(wetSide[0], wetSide[1], wetSide[2])) continue;
            // Water on the low side faces +axis; else the other way round.
            if (!(va >= 0.5f)) std::swap(q[1], q[3]);
            out.indices.insert(out.indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
          }
        }
  }
  return out;
}

VolumeSurface volumeCubes(const VolumeFlow& flow, bool includeBoundary) {
  ZoneScopedN("VolumeSurface cubes");
  VolumeSurface out;
  const double h = flow.spacing();
  const auto visible = [&](i64 x, i64 y, i64 z) -> float {
    if (!includeBoundary && flow.boundaryAt(x, y, z)) return 0.0f;
    const float f = flow.liquidAt(x, y, z);
    return f > 1e-3f ? f : 0.0f;
  };
  // Six faces of a unit cube [-1, 1]^3, counter-clockwise seen from outside.
  static constexpr float kNormals[6][3] = {
    { 1, 0, 0}, {-1, 0, 0}, {0,  1, 0}, {0, -1, 0}, {0, 0,  1}, {0, 0, -1},
  };
  static constexpr float kCorners[6][4][3] = {
    {{ 1, -1, -1}, { 1,  1, -1}, { 1,  1,  1}, { 1, -1,  1}}, // +X
    {{-1, -1,  1}, {-1,  1,  1}, {-1,  1, -1}, {-1, -1, -1}}, // -X
    {{-1,  1,  1}, { 1,  1,  1}, { 1,  1, -1}, {-1,  1, -1}}, // +Y
    {{-1, -1, -1}, { 1, -1, -1}, { 1, -1,  1}, {-1, -1,  1}}, // -Y
    {{-1, -1,  1}, { 1, -1,  1}, { 1,  1,  1}, {-1,  1,  1}}, // +Z
    {{ 1, -1, -1}, {-1, -1, -1}, {-1,  1, -1}, { 1,  1, -1}}, // -Z
  };
  static constexpr i64 kDir[6][3] = {
    {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
  };
  const size_t brickCount = flow.brickCount();
  std::vector<VolumeSurface> parts(brickCount);
  parallelFor(brickCount, [&](size_t brick) {
    VolumeSurface& part = parts[brick];
    const auto& key = flow.brickKey(brick);
    const i64 bx = i64(key[0]) * VolumeFlow::side;
    const i64 by = i64(key[1]) * VolumeFlow::side;
    const i64 bz = i64(key[2]) * VolumeFlow::side;
    for (u32 c = 0; c < VolumeFlow::cells; ++c) {
      if (!includeBoundary && flow.boundary(brick, c)) continue;
      const float f = flow.liquid(brick, c);
      if (!(f > 1e-3f)) continue;
      const i64 x = bx + (c % VolumeFlow::side);
      const i64 y = by + (c / VolumeFlow::side % VolumeFlow::side);
      const i64 z = bz + (c / (VolumeFlow::side * VolumeFlow::side));
      // Skip completely buried full cells whose 6 face neighbours are also full.
      if (f >= 0.95f) {
        bool buried = true;
        for (int d = 0; d < 6; ++d) {
          if (visible(x + kDir[d][0], y + kDir[d][1], z + kDir[d][2]) < 0.95f) {
            buried = false;
            break;
          }
        }
        if (buried) continue;
      }
      const float cx = float((double(x) + 0.5) * h);
      const float cy = float((double(y) + 0.5) * h);
      const float cz = float((double(z) + 0.5) * h);
      const float r = float((0.15 + 0.30 * std::cbrt(double(std::clamp(f, 0.0f, 1.0f)))) * h);
      for (int face = 0; face < 6; ++face) {
        const u32 base = u32(part.positions.size());
        const vec3 n(kNormals[face][0], kNormals[face][1], kNormals[face][2]);
        for (int v = 0; v < 4; ++v) {
          part.positions.emplace_back(cx + kCorners[face][v][0] * r,
                                      cy + kCorners[face][v][1] * r,
                                      cz + kCorners[face][v][2] * r);
          part.normals.push_back(n);
        }
        part.indices.insert(part.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
      }
    }
  });
  size_t totalVerts = 0, totalIndices = 0;
  for (const auto& p : parts) {
    totalVerts += p.positions.size();
    totalIndices += p.indices.size();
  }
  out.positions.reserve(totalVerts);
  out.normals.reserve(totalVerts);
  out.indices.reserve(totalIndices);
  for (const auto& p : parts) {
    const u32 base = u32(out.positions.size());
    out.positions.insert(out.positions.end(), p.positions.begin(), p.positions.end());
    out.normals.insert(out.normals.end(), p.normals.begin(), p.normals.end());
    for (u32 idx : p.indices) out.indices.push_back(base + idx);
  }
  return out;
}

VolumeGrid volumeGrid(const VolumeFlow& flow, u32 limit, const std::optional<vec3>& focus) {
  ZoneScopedN("VolumeSurface grid");
  VolumeGrid grid;
  std::optional<std::array<i32, 3>> lo, hi;
  for (size_t brick = 0; brick < flow.brickCount(); ++brick) {
    if (!wet(flow, brick)) continue;
    const auto& key = flow.brickKey(brick);
    if (!lo) lo = hi = key;
    for (int i = 0; i < 3; ++i) {
      (*lo)[i] = std::min((*lo)[i], key[i]);
      (*hi)[i] = std::max((*hi)[i], key[i]);
    }
  }
  if (!lo) return grid;
  constexpr i64 side = VolumeFlow::side;
  const i32 most = i32(limit / side); // bricks
  if (most < 1) return grid;
  for (int i = 0; i < 3; ++i) {
    if ((*hi)[i] - (*lo)[i] + 1 > most) {
      if (!focus) return grid;
      const double f = i == 0 ? focus->x : i == 1 ? focus->y : focus->z;
      const i32 centre = i32(std::floor(f / (flow.spacing() * side)));
      const i32 start = std::clamp(centre - most / 2, (*lo)[i], (*hi)[i] - most + 1);
      (*lo)[i] = start;
      (*hi)[i] = start + most - 1;
    }
    grid.origin[i] = i64((*lo)[i]) * side;
    grid.cells[i] = u32((i64((*hi)[i]) - (*lo)[i] + 1) * side);
  }
  // Near square: z slices side by side, then rows of them.
  const u32 nz = grid.cells[2];
  grid.tiles = std::max(1u, u32(std::ceil(std::sqrt(double(nz) * grid.cells[1] / grid.cells[0] * 4))));
  grid.tiles = std::min(grid.tiles, nz);
  const u32 tileWidth = grid.cells[0] / 4;
  grid.width = grid.tiles * tileWidth;
  grid.height = (nz + grid.tiles - 1) / grid.tiles * grid.cells[1];
  grid.rgba.assign(size_t(grid.width) * grid.height * 4, 0);
  // Each brick is 8 cells along x (a multiple of 4 cells per RGBA texel),
  // so distinct bricks write disjoint texels and can run in parallel.
  parallelFor(flow.brickCount(), [&](size_t brick) {
    const auto& key = flow.brickKey(brick);
    bool inside = true;
    for (int i = 0; i < 3; ++i) inside = inside && key[i] >= (*lo)[i] && key[i] <= (*hi)[i];
    if (!inside) return;
    for (u32 c = 0; c < VolumeFlow::cells; ++c) {
      const float l = flow.liquid(brick, c);
      if (!(l > 0) || flow.boundary(brick, c)) continue; // the reservoir tints its own
      const u32 x = u32(i64(key[0]) * side + c % side - grid.origin[0]);
      const u32 y = u32(i64(key[1]) * side + c / side % side - grid.origin[1]);
      const u32 z = u32(i64(key[2]) * side + c / (side * side) - grid.origin[2]);
      const size_t texel = size_t(z / grid.tiles * grid.cells[1] + y) * grid.width +
                           (z % grid.tiles) * tileWidth + x / 4;
      grid.rgba[texel * 4 + x % 4] = u8(std::lround(std::min(l, 1.0f) * 255));
    }
  });
  return grid;
}

} // namespace cms
