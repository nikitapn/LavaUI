#include "voxel/cms/water_map.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>

#include "voxel/cms/parallel.hpp"
#include "voxel/cms/water_lattice.hpp"

namespace cms {
using water::Lattice;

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
  WaterGround ground(cells, asset.radius(), [&](u32 face, u32 i, u32 j) {
    return asset.elevation(face, 2.0 * i / cells - 1, 2.0 * j / cells - 1, l);
  });
  if (asset.hasChannels()) ground.smallestLake = 5000;
  return ground;
}

float WaterGround::height(size_t slot) const {
  const auto it = delta_.find(u32(slot));
  return base_[slot] + (it == delta_.end() ? 0.0f : it->second);
}

bool WaterGround::setDelta(size_t slot, float delta) {
  bool changed = false;
  water::forTwins(Lattice{cells_, cells_ + 1}, slot, [&](size_t t) {
    if (!(std::abs(delta) > 0.01f)) {
      changed |= delta_.erase(u32(t)) != 0;
    } else {
      const auto [it, added] = delta_.try_emplace(u32(t), delta);
      changed |= added || it->second != delta;
      it->second = delta;
    }
  });
  return changed;
}

void WaterGround::columnsThrough(const vec3& lo, const vec3& hi, const Column& visit) const {
  const Lattice lat{cells_, cells_ + 1};
  const double n = cells_;
  const double lower[3] = {lo.x, lo.y, lo.z}, upper[3] = {hi.x, hi.y, hi.z};
  for (u32 face = 0; face < 6; ++face) {
    const u32 axis = face / 2, a1 = (axis + 1) % 3, a2 = (axis + 2) % 3;
    const double sign = face % 2 ? -1 : 1;
    // A ray on this face has both tangent coordinates bounded by its
    // forward distance: reject faces the box cannot reach at all.
    const double far = sign > 0 ? upper[axis] : -lower[axis];
    if (far <= 0 || lower[a1] > far || upper[a1] < -far ||
        lower[a2] > far || upper[a2] < -far) continue;
    // A convex box wholly in front of the face's plane projects onto it as
    // the hull of its corners' projections (lattice coordinate i is
    // (p[a1] / |p[axis]| + 1) n / 2). Only the part in front can reach
    // the face, so a box straddling the plane through the centre is clipped
    // to it first: an axis-aligned box stays a box. Taking the whole face
    // instead made one big edit near a face's middle cost the four
    // neighbouring faces, millions of columns.
    double l[3] = {lower[0], lower[1], lower[2]}, u[3] = {upper[0], upper[1], upper[2]};
    constexpr double ahead = 1e-3; // m: projections of nearer points only grow
    if (sign > 0) l[axis] = std::max(l[axis], ahead);
    else u[axis] = std::min(u[axis], -ahead);
    if (!(l[axis] <= u[axis])) continue;
    constexpr double inf = std::numeric_limits<double>::infinity();
    double iLo = inf, iHi = -inf, jLo = inf, jHi = -inf;
    for (u32 k = 0; k < 8; ++k) {
      const double p[3] = {k & 1 ? u[0] : l[0], k & 2 ? u[1] : l[1], k & 4 ? u[2] : l[2]};
      const double w = sign * p[axis];
      const double i = (p[a1] / w + 1) * n / 2, j = (p[a2] / w + 1) * n / 2;
      iLo = std::min(iLo, i), iHi = std::max(iHi, i);
      jLo = std::min(jLo, j), jHi = std::max(jHi, j);
    }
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

WaterMap floodLattice(u32 cells, double seaLevel, const LatticeHeight& height) {
  return flood(WaterGround(cells, 1, height), seaLevel);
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
                        std::vector<float> bed, bool rise) {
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
    const float shown = before->shown(c, progress), t = change.to[c];
    const float f = !rise && std::isinf(shown) && !std::isinf(t) ? t : shown;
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
  const u32 levels = settled() ? 1 : 2;
  for (u32 layer = 0; layer < layers(); ++layer) {
    const std::vector<float>& level = layer == levels ? bed : layer ? from : to;
    const std::vector<float>* other = settled() || layer == levels ? nullptr : layer ? &to : &from;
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
        const bool lake = toWet && t != water.seaLevel;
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
