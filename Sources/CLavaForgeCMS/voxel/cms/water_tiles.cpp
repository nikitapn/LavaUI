#include "voxel/cms/water_tiles.hpp"

#include "voxel/cms/gpu_layered_flow.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace cms {
namespace {

constexpr i32 kSide = LayeredFlow::kTileSide;
constexpr u32 kCols = LayeredFlow::kTileCols, kLayers = LayeredFlow::kMaxLayers;
static_assert(kSide == 16 && kLayers <= 8);
constexpr float kFinest = 0.005f; // m, doubled until the tile fits
constexpr u32 kUnits = 8;
constexpr float kFilm = 0.01f;       // m: less is dry
constexpr float kStill = 0.004f;     // m: less is no change
constexpr i32 kDeepest = 1 << 20;    // units

// What the columns before it make one expect: the plane through them.
i32 expected(const std::array<i32, kCols>& d, u32 c) {
  const u32 x = c % kSide, z = c / kSide;
  if (x && z) return d[c - 1] + d[c - kSide] - d[c - kSide - 1];
  return x ? d[c - 1] : z ? d[c - kSide] : 0;
}

void number(std::vector<u8>& out, u32 v) {
  for (; v >= 128; v >>= 7) out.push_back(u8(v | 128));
  out.push_back(u8(v));
}

struct In {
  std::span<const u8> bytes;
  size_t at = 0;
  bool good = true;
  u8 byte() {
    if (at < bytes.size()) return bytes[at++];
    good = false;
    return 0;
  }
  u32 number() {
    u32 v = 0;
    for (u32 shift = 0; shift < 32; shift += 7) {
      const u8 b = byte();
      v |= u32(b & 127) << shift;
      if (!(b & 128)) return v;
    }
    good = false;
    return 0;
  }
};

} // namespace

// A byte with the layers, one with the unit; then of each layer its depths,
// as the zigzag of what differs from the expected and runs of what does not,
// and its velocities.
std::vector<u8> TileWater::packed() const {
  std::vector<u8> out;
  u8 said = there;
  for (u32 u = 0; ; ++u) {
    const float unit = kFinest * float(1u << u);
    out.assign({said, u8(u)});
    for (u32 k = 0; k < kLayers; ++k) {
      if (!(said >> k & 1)) continue;
      std::array<i32, kCols> d;
      u32 run = 0;
      const auto flush = [&] {
        if (run) out.push_back(0), number(out, std::exchange(run, 0) - 1);
      };
      for (u32 c = 0; c < kCols; ++c) {
        // Rounded up from nothing, or a film would be gone in rough water.
        const float depth = std::max(sheets[k].depth[c], 0.0f);
        d[c] = depth > 0 ? std::clamp(i32(std::lround(depth / unit)), 1, kDeepest) : 0;
        const i32 off = d[c] - expected(d, c);
        if (!off) {
          ++run;
          continue;
        }
        flush();
        number(out, u32(off) << 1 ^ u32(off >> 31));
      }
      flush();
      for (const auto* v : {&sheets[k].vx, &sheets[k].vz})
        for (const i8 x : *v) out.push_back(u8(x));
    }
    if (out.size() <= kMostBytes) return out;
    // Nothing helps any more: the lowest sheet is the one least seen.
    if (u + 1 == kUnits) said &= u8(said - 1), u = u32(-1);
  }
}

std::optional<TileWater> TileWater::unpacked(std::span<const u8> bytes) {
  In in{bytes};
  TileWater w;
  w.there = in.byte();
  const u8 u = in.byte();
  if (!in.good || u >= kUnits || w.there >> kLayers) return std::nullopt;
  const float unit = kFinest * float(1u << u);
  for (u32 k = 0; k < kLayers; ++k) {
    if (!(w.there >> k & 1)) continue;
    std::array<i32, kCols> d;
    u32 run = 0;
    for (u32 c = 0; c < kCols; ++c) {
      i32 off = 0;
      if (run) {
        --run;
      } else {
        const u32 v = in.number();
        if (v) off = i32(v >> 1) ^ -i32(v & 1);
        else run = in.number();
        if (run >= kCols) return std::nullopt;
      }
      const i64 depth = i64(expected(d, c)) + off;
      if (!in.good || depth < 0 || depth > kDeepest) return std::nullopt;
      d[c] = i32(depth);
      w.sheets[k].depth[c] = float(d[c]) * unit;
    }
    if (run) return std::nullopt;
    for (auto* v : {&w.sheets[k].vx, &w.sheets[k].vz})
      for (i8& x : *v) x = i8(in.byte());
  }
  if (!in.good || in.at != bytes.size()) return std::nullopt;
  return w;
}

u64 tileName(const LayeredFlow::TileKey& k) {
  return (u64(u32(k.face)) << 60) | (u64(u32(k.tx) & 0x3fffffffu) << 30) | u64(u32(k.tz) & 0x3fffffffu);
}

std::optional<LayeredFlow::TileKey> tileOf(u64 name, const LayeredFlow::Settings& s) {
  const auto part = [&](u32 shift) { return i32(u32(name >> shift) << 2) >> 2; };
  const LayeredFlow::TileKey k{i32(name >> 60), part(30), part(0), 0};
  const bool planet = s.planet && s.planetFaceTiles > 0;
  const i32 most = planet ? i32(s.planetFaceTiles) : 1 << 20;
  const i32 least = planet ? 0 : -most;
  if (k.face < 0 || k.face > (planet ? 5 : 0) || k.tx < least || k.tz < least || k.tx >= most || k.tz >= most) return std::nullopt;
  return k;
}

void WaterShare::copy(const LayeredFlow& flow, std::span<const vec3> points, float reach) {
  struct Near {
    u64 name;
    vec3 centre;
  };
  std::vector<Near> all;
  std::vector<vec3> under;
  flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
    if (v.key.level) return;
    const u64 name = tileName(v.key);
    if (!v.hasWater && !tiles_.contains(name)) return;
    const vec3 centre = flow.worldPos(v.key, kSide * 0.5, kSide * 0.5, double(v.minFloorY));
    // As the crow flies over it: a floor deep below counts as well.
    const auto far = [&](const vec3& p) {
      if (flow.isPlanet()) {
        const float r = float(hlslpp::length(p));
        return float(hlslpp::length(hlslpp::normalize(centre) * r - p));
      }
      return std::hypot(float(centre.x - p.x), float(centre.z - p.z));
    };
    if (std::none_of(points.begin(), points.end(), [&](const vec3& p) { return far(p) <= reach; })) return;
    all.push_back({name, centre});
    under.push_back(flow.worldPos(v.key, kSide * 0.5, kSide * 0.5, double(v.minFloorY)));
  }, false);
  flow.syncTilesUnder(under);

  HashMap<u64, Tile> next;
  for (const Near& n : all) next.emplace(n.name, Tile{n.centre, {}, {}, 0});
  flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
    if (v.key.level) return;
    const auto it = next.find(tileName(v.key));
    if (it == next.end()) return;
    Tile& tile = it->second;
    const auto old = tiles_.find(it->first);
    const TileWater* before = old == tiles_.end() ? nullptr : &old->second.said;
    TileWater& now = tile.said;
    std::array<std::array<float, 16>, kLayers> sumX{}, sumZ{};
    for (u32 c = 0; c < kCols; ++c) {
      LayeredFlow::ColumnSample s[kLayers];
      const i32 count = flow.sampleTileColumn(v.key, i32(c) % kSide, i32(c) / kSide, s);
      for (i32 k = 0; k < count; ++k) {
        // The lakes' own columns are known to whoever has the lakes.
        if (s[k].boundary || s[k].depth < kFilm) continue;
        const float was = before ? before->sheets[k].depth[c] : 0.0f;
        now.sheets[k].depth[c] = was > 0 && std::abs(s[k].depth - was) < kStill ? was : s[k].depth;
        now.there |= u8(1u << k);
        const u32 block = c / kSide / 4 * 4 + c % kSide / 4;
        sumX[k][block] += s[k].vx / 16, sumZ[k][block] += s[k].vz / 16;
      }
    }
    for (u32 k = 0; k < kLayers; ++k) {
      const auto keep = [&](i8& to, float v, const i8* was) {
        const float said = v / TileWater::kVelocity;
        to = was && std::abs(said - float(*was)) < 0.8f ? *was : i8(std::clamp(std::lround(said), -127l, 127l));
      };
      for (u32 b = 0; b < 16; ++b) {
        keep(now.sheets[k].vx[b], sumX[k][b], before ? &before->sheets[k].vx[b] : nullptr);
        keep(now.sheets[k].vz[b], sumZ[k][b], before ? &before->sheets[k].vz[b] : nullptr);
      }
    }
    tile.bytes = now.packed();
    const bool same = before && old->second.bytes == tile.bytes;
    tile.version = same ? old->second.version : ++versions_;
  }, false);
  tiles_ = std::move(next);
}

void WaterShown::put(const LayeredFlow::TileKey& key, TileWater water) {
  Tile& tile = tiles_[tileName(key)];
  tile.key = key, tile.target = std::move(water), tile.moving = true;
}

bool WaterShown::advance(LayeredFlow& flow) {
  bool moves = false;
  std::vector<u64> gone;
  for (auto& [name, tile] : tiles_) {
    if (!tile.moving) continue;
    tile.moving = false;
    for (u32 k = 0; k < kLayers; ++k) {
      auto& now = tile.now.sheets[k];
      const auto& to = tile.target.sheets[k];
      now.vx = to.vx, now.vz = to.vz;
      for (u32 c = 0; c < kCols; ++c) {
        const float off = to.depth[c] - now.depth[c];
        // What was dry is wet at once: a front has no way up to go.
        if (std::abs(off) < 0.01f || now.depth[c] <= 0) now.depth[c] = to.depth[c];
        else now.depth[c] += 0.5f * off, tile.moving = true;
      }
    }
    flow.showWater(tile.key, tile.now);
    moves |= tile.moving;
    if (!tile.moving && !tile.target.there) gone.push_back(name);
  }
  for (const u64 name : gone) tiles_.erase(name);
  flow.showTiles();
  return moves;
}

// Here, as only this uses it: the tile is not simulated.
void LayeredFlow::showWater(const TileKey& key, const TileWater& water) {
  // `spacing` has to be the settings': tiles that are sent are of level 0.
  const u32 tid = ensureTile(key, true);
  auto& t = tiles_[tid];
  const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
  t.hasWater = false;
  t.cachedMassQ = 0, t.cachedWetCols = 0;
  for (u32 c = 0; c < kTileCols; ++c) {
    const u32 block = c / kTileSide / 4 * 4 + c % kTileSide / 4;
    float speed[2][kMaxLayers] = {};
    for (u32 k = 0, q = 0; k < kMaxLayers; ++k) {
      Layer& L = t.layers[c * kMaxLayers + k];
      if (!(L.flags & kLayerValid)) continue;
      const auto& sheet = water.sheets[q++];
      if (L.flags & kLayerBoundary) continue;
      const double depth = sheet.depth[c], area = double(t.area[c]);
      const u64 quanta = u64(std::llround(depth * area / kQuantum));
      addedQ_ += quanta - L.waterQ;
      L.waterQ = quanta;
      L.head = L.prevHead = float(computeHead(L.floorY, L.ceilY, depth, set_.preissmannAlpha, set_.preissmannDelta, set_.gravity, maxWave));
      t.hasWater |= quanta > 0;
      t.cachedMassQ += quanta, t.cachedWetCols += quanta > 0;
      const float across = float(t.spacing * std::max(depth, 0.1));
      speed[0][k] = quanta ? float(sheet.vx[block]) * TileWater::kVelocity * across : 0;
      speed[1][k] = quanta ? float(sheet.vz[block]) * TileWater::kVelocity * across : 0;
    }
    for (u32 axis = 0; axis < 2; ++axis) {
      Portal* ps = &t.portals[(axis * kTileCols + c) * kMaxPortals];
      for (u32 p = 0; p < kMaxPortals && (ps[p].flags & kPortalValid); ++p) ps[p].fluxQ = std::exchange(speed[axis][ps[p].layerA], 0.0f);
    }
  }
  t.cpuHadWater = t.hasWater, t.deviceOnly = false;
  t.dirtyState = t.dirtyFlux = true;
  ++t.gen;
  summarized_ = false;
}

void LayeredFlow::showTiles() {
  for (Tile& t : tiles_) t.awake = false;
  // With all asleep a tick of the device is its uploads.
  if (gpu_ && !tiles_.empty()) gpu_->advance(*this, 1);
}

} // namespace cms
