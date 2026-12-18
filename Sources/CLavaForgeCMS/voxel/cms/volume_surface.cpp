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

// Sentinel for rock cells with no open neighbour (nothing is drawn inside).
constexpr float kUnknown = -2;
} // namespace

VolumeSurface volumeSurface(const VolumeFlow& flow) {
  flow.syncCells();
  ZoneScopedN("VolumeSurface mesh");
  VolumeSurface out;
  const double h = flow.spacing();
  constexpr u32 none = ~u32(0);

  // Every cell (x, y, z) uniquely belongs to brick (x >> 3, y >> 3, z >> 3).
  // A crossing edge from cell `a` toward +axis can touch a wet cell in `a`'s
  // brick or in the brick +1 along any axis, so collect every brick that is
  // wet or immediately below a wet brick along -x, -y, -z (at most 8 keys per
  // wet brick). Processing each brick's own [0, 8)³ cells guarantees no two
  // bricks ever emit the same edge.
  //
  // A coarser brick (A1) is full water by construction, with a margin of
  // full fine bricks around it, so it holds no surface: it is only read,
  // as the water beside the fine bricks next to it.
  HashMap<u64, std::array<i32, 3>> candidates;
  for (size_t brick = 0; brick < flow.brickCount(); ++brick) {
    if (flow.brickLevel(brick) > 0 || !flow.hasWater(brick)) continue;
    const auto& k = flow.brickKey(brick);
    for (i32 dz = -1; dz <= 0; ++dz)
      for (i32 dy = -1; dy <= 0; ++dy)
        for (i32 dx = -1; dx <= 0; ++dx) {
          const std::array<i32, 3> nk{k[0] + dx, k[1] + dy, k[2] + dz};
          candidates.try_emplace(pack({nk[0], nk[1], nk[2]}), nk);
        }
  }
  if (candidates.empty()) return out;
  std::vector<std::array<i32, 3>> brickKeys;
  brickKeys.reserve(candidates.size());
  for (const auto& [_, k] : candidates) brickKeys.push_back(k);

  struct LocalVertex {
    u64 key;
    vec3 pos, norm;
  };
  struct LocalPart {
    std::vector<LocalVertex> verts;
    std::vector<u32> quads; // 4 local vertex indices per quad
  };
  std::vector<LocalPart> parts(brickKeys.size());

  parallelFor(brickKeys.size(), [&](size_t bi) {
    const auto& key = brickKeys[bi];
    const Cell base{i64(key[0]) * VolumeFlow::side, i64(key[1]) * VolumeFlow::side,
                    i64(key[2]) * VolumeFlow::side};
    // A dual cube needs [-1,8]³. Rock extrapolation reaches one more
    // cell in every direction. Keep raw samples separate so extrapolated
    // water never propagates through a second layer of rock.
    constexpr float kUnset = -3.0f;
    const auto ids = flow.neighbourhood(key);
    std::array<float, 12 * 12 * 12> raw;
    raw.fill(kUnset);
    const auto sample = [&](int x, int y, int z) {
      float& v = raw[(x + 2) + 12 * ((y + 2) + 12 * (z + 2))];
      if (v == kUnset) {
        const u32 id = ids[(1 + (x >> 3)) + 3 * ((1 + (y >> 3)) + 3 * (1 + (z >> 3)))];
        const u32 cell = (x & 7) + 8 * ((y & 7) + 8 * (z & 7));
        // No level-0 brick: a coarser one may hold the cell, else air.
        v = id != none ? flow.liquid(id, cell) : flow.liquidAt(base[0] + x, base[1] + y, base[2] + z);
      }
      return v;
    };
    std::array<float, 1000> valCache;
    valCache.fill(kUnset);
    const auto valueAt = [&](i64 lx, i64 ly, i64 lz) -> float {
      const size_t idx = size_t(lx + 1) + 10 * (size_t(ly + 1) + 10 * size_t(lz + 1));
      float& slot = valCache[idx];
      if (slot != kUnset) return slot;
      float v = sample(lx, ly, lz);
      if (v == VolumeFlow::kRock) {
        v = kUnknown;
        for (int ring = 1; ring <= 3 && v == kUnknown; ++ring)
          for (i64 dz = -1; dz <= 1; ++dz)
            for (i64 dy = -1; dy <= 1; ++dy)
              for (i64 dx = -1; dx <= 1; ++dx) {
                if (std::abs(dx) + std::abs(dy) + std::abs(dz) != ring) continue;
                const float w = sample(lx + dx, ly + dy, lz + dz);
                if (w != VolumeFlow::kRock) v = std::max(v, w);
              }
      }
      slot = v;
      return v;
    };

    // Dual cube vertices for m ∈ [-1, 7]³ (9³ entries): none = not computed,
    // none - 1 = computed & empty.
    constexpr u32 kEmpty = none - 1;
    std::array<u32, 729> vertCache;
    vertCache.fill(none);
    LocalPart& part = parts[bi];
    const auto vertexAt = [&](i64 mx, i64 my, i64 mz) -> u32 {
      const size_t idx = size_t(mx + 1) + 9 * (size_t(my + 1) + 9 * size_t(mz + 1));
      u32& slot = vertCache[idx];
      if (slot != none) return slot == kEmpty ? none : slot;
      float v[8];
      bool known = true;
      for (u32 k = 0; k < 8; ++k) {
        v[k] = valueAt(mx + (k & 1), my + (k >> 1 & 1), mz + (k >> 2 & 1));
        known = known && v[k] != kUnknown;
      }
      u32 id = kEmpty;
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
          const Cell m{base[0] + mx, base[1] + my, base[2] + mz};
          id = u32(part.verts.size());
          part.verts.push_back({
            pack(m),
            vec3(float((double(m[0]) + 0.5 + sum[0] / crossings) * h),
                 float((double(m[1]) + 0.5 + sum[1] / crossings) * h),
                 float((double(m[2]) + 0.5 + sum[2] / crossings) * h)),
            gl > 0 ? vec3(float(-g[0] / gl), float(-g[1] / gl), float(-g[2] / gl)) : vec3(0.0f),
          });
        }
      }
      slot = id;
      return id == kEmpty ? none : id;
    };

    for (i64 z = 0; z < VolumeFlow::side; ++z)
      for (i64 y = 0; y < VolumeFlow::side; ++y)
        for (i64 x = 0; x < VolumeFlow::side; ++x) {
          const float va = valueAt(x, y, z);
          if (va == kUnknown) continue;
          const i64 l[3] = {x, y, z};
          for (int axis = 0; axis < 3; ++axis) {
            i64 lb[3] = {x, y, z};
            lb[axis] += 1;
            const float vb = valueAt(lb[0], lb[1], lb[2]);
            if (vb == kUnknown || (va >= 0.5f) == (vb >= 0.5f)) continue;
            // A reservoir's own surface is the reservoir's to draw (the lakes);
            // its water still meets the solver's without a seam.
            const Cell a{base[0] + x, base[1] + y, base[2] + z};
            const Cell wetSide = va >= 0.5f ? a : shifted(a, axis, 1);
            if (flow.boundaryAt(wetSide[0], wetSide[1], wetSide[2])) continue;
            const int s = (axis + 1) % 3, t = (axis + 2) % 3;
            const i64 offsets[4][2] = {{1, 1}, {0, 1}, {0, 0}, {1, 0}};
            u32 q[4];
            bool whole = true;
            for (int k = 0; k < 4 && whole; ++k) {
              i64 m[3] = {l[0], l[1], l[2]};
              m[s] -= offsets[k][0];
              m[t] -= offsets[k][1];
              q[k] = vertexAt(m[0], m[1], m[2]);
              whole = q[k] != none;
            }
            if (!whole) continue;
            if (!(va >= 0.5f)) std::swap(q[1], q[3]);
            part.quads.insert(part.quads.end(), {q[0], q[1], q[2], q[3]});
          }
        }
  });

  // Merge per-brick parts and deduplicate shared boundary vertices so the
  // resulting mesh stays watertight across brick seams.
  HashMap<u64, u32> globalVerts;
  size_t totalQuads = 0;
  for (const auto& p : parts) totalQuads += p.quads.size() / 4;
  out.indices.reserve(totalQuads * 6);
  std::vector<u32> remap;
  for (const auto& p : parts) {
    if (p.quads.empty()) continue;
    remap.resize(p.verts.size());
    for (size_t i = 0; i < p.verts.size(); ++i) {
      const auto [it, added] = globalVerts.try_emplace(p.verts[i].key, u32(out.positions.size()));
      if (added) {
        out.positions.push_back(p.verts[i].pos);
        out.normals.push_back(p.verts[i].norm);
      }
      remap[i] = it->second;
    }
    for (size_t k = 0; k < p.quads.size(); k += 4) {
      const u32 q0 = remap[p.quads[k]], q1 = remap[p.quads[k + 1]],
                q2 = remap[p.quads[k + 2]], q3 = remap[p.quads[k + 3]];
      out.indices.insert(out.indices.end(), {q0, q1, q2, q0, q2, q3});
    }
  }
  return out;
}

VolumeSurface volumeCubes(const VolumeFlow& flow, bool includeBoundary) {
  flow.syncCells();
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
    // A coarser brick's cells span `span` level-0 cells: drawn at their size.
    const i64 span = i64(1) << flow.brickLevel(brick);
    const i64 bx = i64(key[0]) * VolumeFlow::side;
    const i64 by = i64(key[1]) * VolumeFlow::side;
    const i64 bz = i64(key[2]) * VolumeFlow::side;
    for (u32 c = 0; c < VolumeFlow::cells; ++c) {
      if (!includeBoundary && flow.boundary(brick, c)) continue;
      const float f = flow.liquid(brick, c);
      if (!(f > 1e-3f)) continue;
      const i64 x = bx + (c % VolumeFlow::side) * span;
      const i64 y = by + (c / VolumeFlow::side % VolumeFlow::side) * span;
      const i64 z = bz + (c / (VolumeFlow::side * VolumeFlow::side)) * span;
      // Skip completely buried full cells whose 6 face neighbours are also full.
      if (f >= 0.95f) {
        bool buried = true;
        for (int d = 0; d < 6; ++d) {
          const i64 step[3] = {kDir[d][0] > 0 ? span : kDir[d][0], kDir[d][1] > 0 ? span : kDir[d][1],
                               kDir[d][2] > 0 ? span : kDir[d][2]};
          if (visible(x + step[0], y + step[1], z + step[2]) < 0.95f) {
            buried = false;
            break;
          }
        }
        if (buried) continue;
      }
      const double half = 0.5 * double(span);
      const float cx = float((double(x) + half) * h);
      const float cy = float((double(y) + half) * h);
      const float cz = float((double(z) + half) * h);
      const float r = float((0.15 + 0.30 * std::cbrt(double(std::clamp(f, 0.0f, 1.0f)))) * h * double(span));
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

VolumeGrid volumeGridLayout(const VolumeFlow& flow, u32 limit, const std::optional<vec3>& focus) {
  ZoneScopedN("VolumeSurface grid");
  VolumeGrid grid;
  std::optional<std::array<i32, 3>> lo, hi;
  for (size_t brick = 0; brick < flow.brickCount(); ++brick) {
    if (!flow.hasWater(brick)) continue;
    const auto& key = flow.brickKey(brick);
    const i32 last = (1 << flow.brickLevel(brick)) - 1; // a coarser brick spans more
    if (!lo) lo = hi = key;
    for (int i = 0; i < 3; ++i) {
      (*lo)[i] = std::min((*lo)[i], key[i]);
      (*hi)[i] = std::max((*hi)[i], key[i] + last);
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
  return grid;
}

VolumeGrid volumeGrid(const VolumeFlow& flow, u32 limit, const std::optional<vec3>& focus) {
  flow.syncCells();
  VolumeGrid grid = volumeGridLayout(flow, limit, focus);
  if (!grid.width) return grid;
  constexpr i64 side = VolumeFlow::side;
  const u32 tileWidth = grid.cells[0] / 4;
  grid.rgba.assign(size_t(grid.width) * grid.height * 4, 0);
  // Each brick is 8 cells along x (a multiple of 4 cells per RGBA texel),
  // so distinct bricks write disjoint texels and can run in parallel.
  // A coarser brick spans a multiple of 8 cells too, so the same holds;
  // each of its cells fills the span³ level-0 cells it covers. The crop is
  // in whole level-0 bricks and may cut through a coarser one.
  parallelFor(flow.brickCount(), [&](size_t brick) {
    const auto& key = flow.brickKey(brick);
    const i64 span = i64(1) << flow.brickLevel(brick);
    for (int i = 0; i < 3; ++i) {
      const i64 start = i64(key[i]) * side - grid.origin[i];
      if (start + side * span <= 0 || start >= grid.cells[i]) return;
    }
    for (u32 c = 0; c < VolumeFlow::cells; ++c) {
      const float l = flow.liquid(brick, c);
      // Include reservoir boundary cells inside the active wet box so
      // floodPath() marches continuously across the lake-to-tunnel seam;
      // voxel_body.glsl combines lake and flood with max() to avoid double tint.
      if (!(l > 0)) continue;
      const u8 value = u8(std::lround(std::min(l, 1.0f) * 255));
      const i64 x0 = i64(key[0]) * side + (c % side) * span - grid.origin[0];
      const i64 y0 = i64(key[1]) * side + (c / side % side) * span - grid.origin[1];
      const i64 z0 = i64(key[2]) * side + (c / (side * side)) * span - grid.origin[2];
      for (i64 z = std::max<i64>(z0, 0); z < std::min<i64>(z0 + span, grid.cells[2]); ++z)
        for (i64 y = std::max<i64>(y0, 0); y < std::min<i64>(y0 + span, grid.cells[1]); ++y)
          for (i64 x = std::max<i64>(x0, 0); x < std::min<i64>(x0 + span, grid.cells[0]); ++x) {
            const size_t texel = size_t(z / grid.tiles * grid.cells[1] + y) * grid.width +
                                 (z % grid.tiles) * tileWidth + x / 4;
            grid.rgba[texel * 4 + x % 4] = value;
          }
    }
  });
  return grid;
}

} // namespace cms
