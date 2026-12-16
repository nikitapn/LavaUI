#include "voxel/cms/water_map.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <queue>
#include <stdexcept>
#include <unordered_map>

#include "voxel/cms/parallel.hpp"

namespace cms {
namespace {

// The lattice of `n` intervals per face edge, one slot per (face, i, j).
// A vertex on a seam has a slot on each face that holds it (two, or three
// at a cube corner); the flood keeps them in step.
struct Lattice {
  u32 n, side;

  size_t slot(u32 face, u32 i, u32 j) const { return (size_t(face) * side + j) * side + i; }
  size_t slots() const { return size_t(6) * side * side; }

  // Integer cube coordinates of a slot, each in [-n, n] by steps of 2, as
  // erosion.cpp's lattice(): equal coordinates are the same vertex.
  std::array<i32, 3> cube(u32 face, u32 i, u32 j) const {
    std::array<i32, 3> c;
    const u32 axis = face / 2;
    c[axis] = face % 2 ? -i32(n) : i32(n);
    c[(axis + 1) % 3] = i32(2 * i) - i32(n);
    c[(axis + 2) % 3] = i32(2 * j) - i32(n);
    return c;
  }

  // Every slot of the vertex at `slot`, itself included, lowest face first.
  u32 twins(u32 face, u32 i, u32 j, size_t out[3]) const {
    const auto c = cube(face, i, j);
    u32 count = 0;
    for (u32 f = 0; f < 6; ++f) {
      const u32 axis = f / 2;
      if (c[axis] != (f % 2 ? -i32(n) : i32(n))) continue;
      const u32 ti = u32((c[(axis + 1) % 3] + i32(n)) / 2);
      const u32 tj = u32((c[(axis + 2) % 3] + i32(n)) / 2);
      out[count++] = slot(f, ti, tj);
    }
    return count;
  }
  bool onSeam(u32 i, u32 j) const { return i == 0 || j == 0 || i == n || j == n; }
};

} // namespace

WaterMap floodLattice(u32 cells, double seaLevel, const LatticeHeight& height) {
  if (cells == 0 || cells > 8192) throw std::invalid_argument("invalid water map lattice");
  const Lattice lat{cells, cells + 1};
  const size_t count = lat.slots();
  const float sea = float(seaLevel);

  // Heights, asked once per vertex: a seam vertex on the first face that
  // holds it, then copied to its other slots.
  std::vector<float> h(count);
  parallelFor(6 * lat.side, [&](size_t row) {
    const u32 face = u32(row / lat.side), j = u32(row % lat.side);
    for (u32 i = 0; i <= cells; ++i) {
      if (lat.onSeam(i, j)) {
        size_t twin[3];
        lat.twins(face, i, j, twin);
        if (twin[0] != lat.slot(face, i, j)) continue;
      }
      h[lat.slot(face, i, j)] = float(height(face, i, j));
    }
  });
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= cells; ++j)
      for (u32 i = 0; i <= cells; ++i) {
        if (!lat.onSeam(i, j)) continue;
        size_t twin[3];
        lat.twins(face, i, j, twin);
        h[lat.slot(face, i, j)] = h[twin[0]];
      }

  const auto locate = [&](size_t s) {
    const size_t perFace = size_t(lat.side) * lat.side;
    const size_t rest = s % perFace;
    return std::array<u32, 3>{u32(s / perFace), u32(rest % lat.side), u32(rest / lat.side)};
  };
  // Every slot sharing a face quad with `s` on its own face; a seam
  // vertex's other slots reach across the seam.
  const auto forNeighbours = [&](u32 face, i32 i, i32 j, auto&& visit) {
    for (i32 dj = -1; dj <= 1; ++dj)
      for (i32 di = -1; di <= 1; ++di) {
        const i32 ni = i + di, nj = j + dj;
        if ((!di && !dj) || ni < 0 || nj < 0 || ni > i32(cells) || nj > i32(cells)) continue;
        visit(u32(ni), u32(nj));
      }
  };

  // The sea is all ground at or below sea level, as level 1 erosion counts
  // it (erosion.cpp, drain()): the bake carved no outlets for basins below
  // sea level, so filling them to their rims instead drowned whole valleys
  // (32% of Refined.planet became lake, against 0.9% this way).
  const auto inSea = [&](size_t s) { return h[s] <= sea; };

  // Priority-Flood (Barnes et al. 2014) from the sea inwards: every vertex
  // rises to the lowest level water can reach it at, so enclosed
  // depressions fill to their spill level and dry ground, flats included,
  // keeps exactly its own height. No epsilon: nothing here is routed.
  std::vector<float> water(count, std::numeric_limits<float>::infinity());
  std::vector<u8> closed(count, 0);
  using Item = std::pair<float, u32>;
  std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
  const auto close = [&](u32 face, u32 i, u32 j, float level) {
    if (lat.onSeam(i, j)) {
      size_t twin[3];
      const u32 n = lat.twins(face, i, j, twin);
      for (u32 k = 0; k < n; ++k) {
        closed[twin[k]] = 1;
        water[twin[k]] = level;
        open.emplace(level, u32(twin[k]));
      }
    } else {
      const size_t s = lat.slot(face, i, j);
      closed[s] = 1;
      water[s] = level;
      open.emplace(level, u32(s));
    }
  };
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= cells; ++j)
      for (u32 i = 0; i <= cells; ++i) {
        const size_t s = lat.slot(face, i, j);
        if (!closed[s] && inSea(s)) close(face, i, j, sea);
      }
  if (open.empty()) {
    // No sea: the lowest vertex is the only outlet, as in drain().
    const size_t low = size_t(std::min_element(h.begin(), h.end()) - h.begin());
    const auto [face, i, j] = locate(low);
    close(face, i, j, h[low]);
  }
  while (!open.empty()) {
    const auto [level, s] = open.top();
    open.pop();
    const auto [face, i, j] = locate(s);
    forNeighbours(face, i32(i), i32(j), [&](u32 ni, u32 nj) {
      const size_t w = lat.slot(face, ni, nj);
      if (!closed[w]) close(face, ni, nj, std::max(h[w], level));
    });
  }

  // Cells wet where any corner is: in the sea, or under a lake (the flood
  // raised it above its ground).
  WaterMap map;
  map.cells = cells;
  map.seaLevel = sea;
  map.level.assign(size_t(6) * cells * cells, WaterMap::kDry);
  parallelFor(6 * size_t(cells), [&](size_t row) {
    const u32 face = u32(row / cells), j = u32(row % cells);
    for (u32 i = 0; i < cells; ++i) {
      float level = WaterMap::kDry;
      for (u32 c = 0; c < 4; ++c) {
        const size_t s = lat.slot(face, i + (c & 1), j + (c >> 1));
        if (inSea(s) || water[s] > h[s]) level = std::max(level, water[s]);
      }
      map.level[(size_t(face) * cells + j) * cells + i] = level;
    }
  });
  return map;
}

WaterMap waterMap(const PlanetAsset& asset, double seaLevel, u32 level) {
  const u32 l = std::min(level, asset.levels() - 1);
  const u32 cells = PlanetAsset::cells << l;
  return floodLattice(cells, seaLevel, [&](u32 face, u32 i, u32 j) {
    return asset.elevation(face, 2.0 * i / cells - 1, 2.0 * j / cells - 1, l);
  });
}

LakeMesh lakeSurfaces(const WaterMap& map, double radius) {
  LakeMesh mesh;
  const u32 n = map.cells;
  const Lattice lat{n, n + 1};
  // One vertex per corner and level: two lakes meeting at a corner (or a
  // lake beside the sea) stand at different heights there.
  struct Key {
    std::array<i32, 3> cube;
    u32 level;
    bool operator==(const Key&) const = default;
  };
  struct Hash {
    size_t operator()(const Key& k) const {
      u64 h = u64(u32(k.cube[0])) * 0x9e3779b97f4a7c15ull;
      h ^= (u64(u32(k.cube[1])) + 0x632be59bd9b4e019ull + (h << 6) + (h >> 2));
      h ^= (u64(u32(k.cube[2])) + 0x85ebca6b2c4c2ab7ull + (h << 6) + (h >> 2));
      h ^= (u64(k.level) + 0xc2b2ae3d27d4eb4full + (h << 6) + (h >> 2));
      return size_t(h);
    }
  };
  std::unordered_map<Key, u32, Hash> corners;
  const auto corner = [&](u32 face, u32 i, u32 j, float level) {
    const Key key{lat.cube(face, i, j), std::bit_cast<u32>(level)};
    const auto [it, added] = corners.try_emplace(key, u32(mesh.positions.size()));
    if (added) {
      const double x = key.cube[0], y = key.cube[1], z = key.cube[2];
      const double length = std::sqrt(x * x + y * y + z * z);
      const double r = (radius + double(level)) / length;
      mesh.positions.emplace_back(float(x * r), float(y * r), float(z * r));
      mesh.normals.emplace_back(float(x / length), float(y / length), float(z / length));
    }
    return it->second;
  };
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j < n; ++j)
      for (u32 i = 0; i < n; ++i) {
        const float level = map.at(face, i, j);
        if (!(level > map.seaLevel) || std::isinf(level)) continue;
        // U then V turn counter-clockwise about a positive face's axis.
        u32 q[4] = {corner(face, i, j, level), corner(face, i + 1, j, level),
                    corner(face, i + 1, j + 1, level), corner(face, i, j + 1, level)};
        if (face % 2) std::swap(q[1], q[3]);
        mesh.indices.insert(mesh.indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
      }
  return mesh;
}

float WaterMap::sample(const vec3& d) const {
  const float a[3] = {float(d.x), float(d.y), float(d.z)};
  u32 axis = std::abs(a[1]) > std::abs(a[0]) ? 1 : 0;
  if (std::abs(a[2]) > std::abs(a[axis])) axis = 2;
  const float m = std::abs(a[axis]);
  if (!(m > 0) || !cells) return kDry;
  const u32 face = 2 * axis + (a[axis] < 0);
  const auto cell = [&](float x) {
    return std::min(cells - 1, u32(std::clamp((x / m + 1) * 0.5f, 0.0f, 1.0f) * float(cells)));
  };
  return at(face, cell(a[(axis + 1) % 3]), cell(a[(axis + 2) % 3]));
}

std::vector<u8> WaterMap::rgba() const {
  // Atlas row j holds every face's row j, face after face.
  std::vector<u8> out(level.size() * 4);
  for (u32 j = 0; j < cells; ++j)
    for (u32 face = 0; face < 6; ++face)
      for (u32 i = 0; i < cells; ++i) {
        const u32 bits = std::bit_cast<u32>(at(face, i, j));
        u8* texel = &out[((size_t(j) * 6 * cells) + size_t(face) * cells + i) * 4];
        for (u32 b = 0; b < 4; ++b) texel[b] = u8(bits >> (8 * b));
      }
  return out;
}

} // namespace cms
