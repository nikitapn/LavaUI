#include "voxel/cms/water_map.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <queue>
#include <stdexcept>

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

// Lattice helpers over the flat slot index.
std::array<u32, 3> locate(const Lattice& lat, size_t s) {
  const size_t perFace = size_t(lat.side) * lat.side;
  const size_t rest = s % perFace;
  return {u32(s / perFace), u32(rest % lat.side), u32(rest / lat.side)};
}

// Every slot of the vertex at `s`, itself included.
template <class Visit> void forTwins(const Lattice& lat, size_t s, Visit&& visit) {
  const auto [face, i, j] = locate(lat, s);
  if (!lat.onSeam(i, j)) {
    visit(s);
    return;
  }
  size_t twin[3];
  const u32 n = lat.twins(face, i, j, twin);
  for (u32 k = 0; k < n; ++k) visit(twin[k]);
}

// Every slot sharing a face quad with `s` on its own face. A seam vertex's
// other slots, which callers always handle together, reach across the seam.
template <class Visit> void forNeighbours(const Lattice& lat, size_t s, Visit&& visit) {
  const auto [face, i, j] = locate(lat, s);
  for (i32 dj = -1; dj <= 1; ++dj)
    for (i32 di = -1; di <= 1; ++di) {
      const i32 ni = i32(i) + di, nj = i32(j) + dj;
      if ((!di && !dj) || ni < 0 || nj < 0 || ni > i32(lat.n) || nj > i32(lat.n)) continue;
      visit(lat.slot(face, u32(ni), u32(nj)));
    }
}

// Priority-Flood from the seeds, which hold water at `sea`: every vertex
// rises to the lowest level water can reach it at, so enclosed depressions
// fill to their spill level and dry ground, flats included, keeps exactly
// its own height. No epsilon: nothing here is routed. Without seeds the
// lowest vertex is the only outlet, as in erosion's drain().
std::vector<float> priorityFlood(const Lattice& lat, const std::vector<float>& h,
                                 const std::vector<u8>& seed, float sea) {
  const size_t count = lat.slots();
  std::vector<float> water(count, std::numeric_limits<float>::infinity());
  std::vector<u8> closed(count, 0);
  using Item = std::pair<float, u32>;
  std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
  const auto close = [&](size_t s, float level) {
    forTwins(lat, s, [&](size_t t) {
      closed[t] = 1;
      water[t] = level;
      open.emplace(level, u32(t));
    });
  };
  for (size_t s = 0; s < count; ++s)
    if (seed[s] && !closed[s]) close(s, sea);
  if (open.empty()) {
    const size_t low = size_t(std::min_element(h.begin(), h.end()) - h.begin());
    close(low, h[low]);
  }
  while (!open.empty()) {
    const auto [level, s] = open.top();
    open.pop();
    forNeighbours(lat, s, [&](size_t w) {
      if (!closed[w]) close(w, std::max(h[w], level));
    });
  }
  return water;
}

} // namespace

WaterGround::WaterGround(u32 cells, double radius, const LatticeHeight& height)
    : cells_(cells), radius_(radius) {
  if (cells == 0 || cells > 8192) throw std::invalid_argument("invalid water map lattice");
  const Lattice lat{cells, cells + 1};
  base_.resize(lat.slots());
  // Heights, asked once per vertex: a seam vertex on the first face that
  // holds it, then copied to its other slots.
  parallelFor(6 * lat.side, [&](size_t row) {
    const u32 face = u32(row / lat.side), j = u32(row % lat.side);
    for (u32 i = 0; i <= cells; ++i) {
      if (lat.onSeam(i, j)) {
        size_t twin[3];
        lat.twins(face, i, j, twin);
        if (twin[0] != lat.slot(face, i, j)) continue;
      }
      base_[lat.slot(face, i, j)] = float(height(face, i, j));
    }
  });
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= cells; ++j)
      for (u32 i = 0; i <= cells; ++i) {
        if (!lat.onSeam(i, j)) continue;
        size_t twin[3];
        lat.twins(face, i, j, twin);
        base_[lat.slot(face, i, j)] = base_[twin[0]];
      }
}

WaterGround WaterGround::ofPlanet(const PlanetAsset& asset, u32 level) {
  const u32 l = std::min(level, asset.levels() - 1);
  const u32 cells = PlanetAsset::cells << l;
  return WaterGround(cells, asset.radius(), [&](u32 face, u32 i, u32 j) {
    return asset.elevation(face, 2.0 * i / cells - 1, 2.0 * j / cells - 1, l);
  });
}

float WaterGround::height(size_t slot) const {
  const auto it = delta_.find(u32(slot));
  return base_[slot] + (it == delta_.end() ? 0.0f : it->second);
}

bool WaterGround::setDelta(size_t slot, float delta) {
  const auto it = delta_.find(u32(slot));
  if (!(std::abs(delta) > 0.01f)) {
    if (it == delta_.end()) return false;
    delta_.erase(it);
    return true;
  }
  if (it != delta_.end() && it->second == delta) return false;
  delta_[u32(slot)] = delta;
  return true;
}

void WaterGround::columnsThrough(const vec3& lo, const vec3& hi, const Column& visit) const {
  const Lattice lat{cells_, cells_ + 1};
  const double n = cells_;
  for (u32 face = 0; face < 6; ++face) {
    const u32 axis = face / 2, a1 = (axis + 1) % 3, a2 = (axis + 2) % 3;
    const double sign = face % 2 ? -1 : 1;
    // A convex box wholly in front of the face's plane projects onto it as
    // the hull of its corners' projections (lattice coordinate i is
    // (p[a1] / |p[axis]| + 1) n / 2); one straddling the plane through the
    // centre may reach anywhere on the face.
    constexpr double inf = std::numeric_limits<double>::infinity();
    double iLo = inf, iHi = -inf, jLo = inf, jHi = -inf;
    u32 front = 0;
    for (u32 k = 0; k < 8; ++k) {
      const double p[3] = {double(k & 1 ? hi.x : lo.x), double(k & 2 ? hi.y : lo.y),
                           double(k & 4 ? hi.z : lo.z)};
      const double w = sign * p[axis];
      if (!(w > 0)) continue;
      ++front;
      const double i = (p[a1] / w + 1) * n / 2, j = (p[a2] / w + 1) * n / 2;
      iLo = std::min(iLo, i), iHi = std::max(iHi, i);
      jLo = std::min(jLo, j), jHi = std::max(jHi, j);
    }
    if (!front) continue;
    if (front < 8) iLo = jLo = 0, iHi = jHi = n;
    // Beyond the face's square: its columns belong to a neighbour face.
    if (iLo > n || jLo > n || iHi < 0 || jHi < 0) continue;
    const u32 i0 = u32(std::clamp(std::floor(iLo), 0.0, n)), i1 = u32(std::clamp(std::ceil(iHi), 0.0, n));
    const u32 j0 = u32(std::clamp(std::floor(jLo), 0.0, n)), j1 = u32(std::clamp(std::ceil(jHi), 0.0, n));
    for (u32 j = j0; j <= j1; ++j)
      for (u32 i = i0; i <= i1; ++i) {
        const auto c = lat.cube(face, i, j);
        const double x = c[0], y = c[1], z = c[2];
        const double length = std::sqrt(x * x + y * y + z * z);
        visit(lat.slot(face, i, j), vec3(float(x / length), float(y / length), float(z / length)));
      }
  }
}

WaterMap flood(const WaterGround& ground, double seaLevel) {
  const u32 cells = ground.cells();
  const Lattice lat{cells, cells + 1};
  const size_t count = lat.slots();
  const float sea = float(seaLevel);

  // The unedited ground's water. The sea is all ground at or below sea
  // level, as level 1 erosion counts it: the bake carved no outlets for
  // basins below sea level, so filling them to their rims instead drowned
  // whole valleys (32% of Refined.planet became lake, against 0.9% this way).
  std::vector<float> h(count);
  std::vector<u8> seed(count);
  for (size_t s = 0; s < count; ++s) {
    h[s] = ground.base(s);
    seed[s] = h[s] <= sea;
  }
  std::vector<float> water = priorityFlood(lat, h, seed, sea);
  std::vector<u8> wet(count);
  for (size_t s = 0; s < count; ++s) wet[s] = seed[s] || water[s] > h[s];

  if (ground.edited()) {
    // The edited ground floods from what is still sea. Each stretch it
    // wets is kept only if it reaches that sea or water that stood before
    // the edits; the rest is a hollow nothing fills.
    const std::vector<u8> before = std::move(wet);
    for (size_t s = 0; s < count; ++s) {
      h[s] = ground.height(s);
      seed[s] = seed[s] && h[s] <= sea;
    }
    water = priorityFlood(lat, h, seed, sea);
    wet.assign(count, 0);
    std::vector<u8> seen(count, 0);
    std::vector<size_t> stretch, queue;
    const auto candidate = [&](size_t s) { return seed[s] || water[s] > h[s]; };
    for (size_t start = 0; start < count; ++start) {
      if (seen[start] || !candidate(start)) continue;
      stretch.clear();
      queue.assign(1, start);
      forTwins(lat, start, [&](size_t t) { seen[t] = 1; });
      bool keep = false;
      while (!queue.empty()) {
        const size_t s = queue.back();
        queue.pop_back();
        forTwins(lat, s, [&](size_t t) {
          stretch.push_back(t);
          keep = keep || seed[t] || before[t];
          forNeighbours(lat, t, [&](size_t w) {
            if (seen[w] || !candidate(w)) return;
            forTwins(lat, w, [&](size_t u) { seen[u] = 1; });
            queue.push_back(w);
          });
        });
      }
      if (keep)
        for (size_t s : stretch) wet[s] = 1;
    }
  }

  // Cells wet where any corner is, at the highest wet corner's level.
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
        if (wet[s]) level = std::max(level, water[s]);
      }
      map.level[(size_t(face) * cells + j) * cells + i] = level;
    }
  });
  return map;
}

WaterMap floodLattice(u32 cells, double seaLevel, const LatticeHeight& height) {
  return flood(WaterGround(cells, 0, height), seaLevel);
}

WaterMap waterMap(const PlanetAsset& asset, double seaLevel, u32 level) {
  return flood(WaterGround::ofPlanet(asset, level), seaLevel);
}

std::vector<float> cellBeds(const WaterGround& ground) {
  const u32 cells = ground.cells();
  const Lattice lat{cells, cells + 1};
  std::vector<float> bed(size_t(6) * cells * cells);
  parallelFor(6 * size_t(cells), [&](size_t row) {
    const u32 face = u32(row / cells), j = u32(row % cells);
    for (u32 i = 0; i < cells; ++i) {
      float low = std::numeric_limits<float>::infinity();
      for (u32 c = 0; c < 4; ++c) low = std::min(low, ground.height(lat.slot(face, i + (c & 1), j + (c >> 1))));
      bed[(size_t(face) * cells + j) * cells + i] = low;
    }
  });
  return bed;
}

float WaterChange::shown(size_t cell, float progress) const {
  if (settled() || progress >= 1) return to[cell];
  const float f = from[cell], t = to[cell];
  const bool fromWet = !std::isinf(f), toWet = !std::isinf(t);
  if (!fromWet && !toWet) return WaterMap::kDry;
  const float a = fromWet ? f : bed[cell], b = toWet ? t : bed[cell];
  return a + (b - a) * std::max(progress, 0.0f);
}

WaterChange changeWater(const WaterChange* before, float progress, WaterMap now,
                        std::vector<float> bed) {
  WaterChange change;
  change.cells = now.cells;
  change.seaLevel = now.seaLevel;
  change.to = std::move(now.level);
  change.bed = std::move(bed);
  if (!before || before->cells != change.cells || change.bed.size() != change.to.size()) return change;
  const size_t count = change.to.size();
  change.from.resize(count);
  float most = 0;
  for (size_t c = 0; c < count; ++c) {
    const float f = before->shown(c, progress), t = change.to[c];
    change.from[c] = f;
    if (std::bit_cast<u32>(f) == std::bit_cast<u32>(t)) continue;
    const bool fromWet = !std::isinf(f), toWet = !std::isinf(t);
    if (!fromWet && !toWet) continue;
    // Water sinks into its bed or rises from it, never up into ground an
    // edit raised under it: that ground hides it anyway.
    if (fromWet != toWet) change.bed[c] = std::min(change.bed[c], fromWet ? f : t);
    most = std::max(most, std::abs((toWet ? t : change.bed[c]) - (fromWet ? f : change.bed[c])));
  }
  if (!(most > 0.01f)) {
    change.from.clear();
    return change;
  }
  change.seconds = std::clamp(1.5f * std::sqrt(most), 1.5f, 20.0f);
  return change;
}

std::vector<u8> WaterChange::rgba() const {
  // Atlas row j of each layer holds every face's row j, face after face.
  const u32 rows = layers() * cells;
  std::vector<u8> out(size_t(rows) * 6 * cells * 4);
  for (u32 layer = 0; layer < layers(); ++layer) {
    const std::vector<float>& level = layer ? from : to;
    const std::vector<float>* other = settled() ? nullptr : layer ? &to : &from;
    for (u32 j = 0; j < cells; ++j)
      for (u32 face = 0; face < 6; ++face)
        for (u32 i = 0; i < cells; ++i) {
          const size_t c = (size_t(face) * cells + j) * cells + i;
          float v = level[c];
          if (std::isinf(v) && other && !std::isinf((*other)[c])) v = bed[c] - kBedBias;
          const u32 bits = std::bit_cast<u32>(v);
          u8* texel = &out[((size_t(layer * cells + j) * 6 * cells) + size_t(face) * cells + i) * 4];
          for (u32 b = 0; b < 4; ++b) texel[b] = u8(bits >> (8 * b));
        }
  }
  return out;
}

LakeMesh lakeSurfaces(const WaterChange& water, double radius) {
  LakeMesh mesh;
  const u32 n = water.cells;
  const Lattice lat{n, n + 1};
  // One vertex per corner, level and starting level: two lakes meeting at
  // a corner (or a lake beside the sea) stand at different heights there.
  struct Key {
    std::array<i32, 3> cube;
    u32 level, start;
    bool operator==(const Key&) const = default;
  };
  struct Hash {
    size_t operator()(const Key& k) const {
      u64 h = u64(u32(k.cube[0])) * 0x9e3779b97f4a7c15ull;
      h ^= (u64(u32(k.cube[1])) + 0x632be59bd9b4e019ull + (h << 6) + (h >> 2));
      h ^= (u64(u32(k.cube[2])) + 0x85ebca6b2c4c2ab7ull + (h << 6) + (h >> 2));
      h ^= (u64(k.level) + 0xc2b2ae3d27d4eb4full + (h << 6) + (h >> 2));
      h ^= (u64(k.start) + 0x165667b19e3779f9ull + (h << 6) + (h >> 2));
      return size_t(h);
    }
  };
  HashMap<Key, u32, Hash> corners;
  const auto corner = [&](u32 face, u32 i, u32 j, float level, float start) {
    const Key key{lat.cube(face, i, j), std::bit_cast<u32>(level), std::bit_cast<u32>(start)};
    const auto [it, added] = corners.try_emplace(key, u32(mesh.positions.size()));
    if (added) {
      const double x = key.cube[0], y = key.cube[1], z = key.cube[2];
      const double length = std::sqrt(x * x + y * y + z * z);
      const double r = (radius + double(level)) / length;
      mesh.positions.emplace_back(float(x * r), float(y * r), float(z * r));
      mesh.normals.emplace_back(float(x / length), float(y / length), float(z / length));
      mesh.lift.push_back(start - level);
    }
    return it->second;
  };
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j < n; ++j)
      for (u32 i = 0; i < n; ++i) {
        const size_t c = (size_t(face) * n + j) * n + i;
        const float t = water.to[c], f = water.settled() ? t : water.from[c];
        const bool toWet = !std::isinf(t), fromWet = !std::isinf(f);
        const bool lake = toWet && t > water.seaLevel;
        const bool moving = std::bit_cast<u32>(f) != std::bit_cast<u32>(t) && (toWet || fromWet);
        if (!lake && !moving) continue;
        const float level = toWet ? t : water.bed[c], start = fromWet ? f : water.bed[c];
        // U then V turn counter-clockwise about a positive face's axis.
        u32 q[4] = {corner(face, i, j, level, start), corner(face, i + 1, j, level, start),
                    corner(face, i + 1, j + 1, level, start), corner(face, i, j + 1, level, start)};
        if (face % 2) std::swap(q[1], q[3]);
        mesh.indices.insert(mesh.indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
      }
  return mesh;
}

size_t WaterMap::cell(const vec3& d) const {
  const float a[3] = {float(d.x), float(d.y), float(d.z)};
  u32 axis = std::abs(a[1]) > std::abs(a[0]) ? 1 : 0;
  if (std::abs(a[2]) > std::abs(a[axis])) axis = 2;
  const float m = std::abs(a[axis]);
  if (!(m > 0) || !cells) return ~size_t(0);
  const u32 face = 2 * axis + (a[axis] < 0);
  const auto index = [&](float x) {
    return std::min(cells - 1, u32(std::clamp((x / m + 1) * 0.5f, 0.0f, 1.0f) * float(cells)));
  };
  return (size_t(face) * cells + index(a[(axis + 2) % 3])) * cells + index(a[(axis + 1) % 3]);
}

float WaterMap::sample(const vec3& d) const {
  const size_t c = cell(d);
  return c == ~size_t(0) ? kDry : level[c];
}

} // namespace cms
