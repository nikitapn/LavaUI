#include "voxel/cms/water_view.hpp"

#include <algorithm>
#include <cmath>

namespace cms {
namespace {
u64 packed(const LayeredFlow::TileKey& k) {
  return (u64(u32(k.face)) << 60) | (u64(u32(k.tx) & 0x3fffffffu) << 30) | u64(u32(k.tz) & 0x3fffffffu);
}
} // namespace

std::shared_ptr<const WaterView> WaterView::near(const LayeredFlow& flow, std::span<const vec3> centres) {
  const double side = double(LayeredFlow::kTileSide) * flow.settings().spacing;
  std::vector<vec3> points;
  points.reserve(centres.size() * 25);
  for (const vec3& centre : centres) {
    vec3 a(1, 0, 0), b(0, 0, 1);
    if (flow.isPlanet()) {
      const vec3 up = hlslpp::normalize(centre);
      a = hlslpp::normalize(hlslpp::cross(up, std::abs(float(up.x)) < 0.9f ? vec3(1, 0, 0) : vec3(0, 1, 0)));
      b = hlslpp::cross(up, a);
    }
    // Every half a side: tiles do not lie along `a` and `b`, and shrink
    // towards the corners of a cube's face.
    for (int i = -2; i <= 2; ++i)
      for (int j = -2; j <= 2; ++j) points.push_back(centre + a * float(i * side * 0.5) + b * float(j * side * 0.5));
  }
  flow.syncTilesUnder(points);
  std::vector<LayeredFlow::TileKey> keys;
  for (const vec3& p : points) {
    LayeredFlow::TileKey k{};
    i32 lx = 0, lz = 0;
    double elev = 0;
    if (flow.locateWorld(p, k, lx, lz, elev)) keys.push_back(k);
  }
  auto view = of(flow, keys);
  view->centres_.assign(centres.begin(), centres.end());
  return view;
}

std::shared_ptr<const WaterView> WaterView::all(const LayeredFlow& flow) {
  std::vector<LayeredFlow::TileKey> keys;
  flow.syncWetTiles();
  flow.wetTileKeys(keys);
  return of(flow, keys);
}

bool WaterView::madeFor(const vec3& pos, float far) const {
  return std::any_of(centres_.begin(), centres_.end(), [&](const vec3& c) { return float(hlslpp::length(pos - c)) <= far; });
}

std::shared_ptr<WaterView> WaterView::of(const LayeredFlow& flow, const std::vector<LayeredFlow::TileKey>& keys) {
  auto view = std::make_shared<WaterView>();
  view->settings_ = flow.settings();
  for (const auto& k : keys) {
    if (k.level != 0 || view->tiles_.contains(packed(k))) continue;
    Tile tile{k, {}};
    LayeredFlow::ColumnSample layers[LayeredFlow::kMaxLayers];
    bool there = true;
    for (i32 lz = 0; lz < i32(LayeredFlow::kTileSide) && there; ++lz)
      for (i32 lx = 0; lx < i32(LayeredFlow::kTileSide) && there; ++lx) {
        const i32 n = flow.sampleTileColumn(k, lx, lz, layers);
        there = n >= 0;
        for (i32 q = 0; q < n; ++q) {
          const auto& s = layers[q];
          if (!(s.depth > 0.01f)) continue;
          tile.water.push_back({s.floorY, s.floorY + s.depth, s.vx, s.vz, u8(lz * i32(LayeredFlow::kTileSide) + lx)});
        }
      }
    if (there) view->tiles_.emplace(packed(k), std::move(tile));
  }
  return view;
}

const WaterView::Tile* WaterView::find(const vec3& pos, i32& lx, i32& lz, double& elev) const {
  LayeredFlow::TileKey k{};
  if (!LayeredFlow::locate(settings_, pos, k, lx, lz, elev)) return nullptr;
  const auto it = tiles_.find(packed(k));
  return it == tiles_.end() ? nullptr : &it->second;
}

bool WaterView::covers(const vec3& pos) const {
  i32 lx = 0, lz = 0;
  double elev = 0;
  return find(pos, lx, lz, elev) != nullptr;
}

std::optional<WaterAt> WaterView::at(const vec3& pos) const {
  i32 lx = 0, lz = 0;
  double elev = 0;
  const Tile* t = find(pos, lx, lz, elev);
  if (!t) return std::nullopt;
  const u8 column = u8(lz * i32(LayeredFlow::kTileSide) + lx);
  auto it = std::lower_bound(t->water.begin(), t->water.end(), column, [](const Water& w, u8 c) { return w.column < c; });
  for (; it != t->water.end() && it->column == column; ++it) {
    if (elev < double(it->floor) - 1.0 || elev > double(it->surface)) continue;
    WaterAt out{it->surface, it->floor, {}};
    vec3 x(1, 0, 0), z(0, 0, 1);
    if (settings_.planet && settings_.planetRadius > 0) {
      vec3 datum, from, to;
      LayeredFlow::ray(settings_, t->key, lx, lz + 0.5, datum, from);
      LayeredFlow::ray(settings_, t->key, lx + 1, lz + 0.5, datum, to);
      x = hlslpp::normalize(to - from);
      LayeredFlow::ray(settings_, t->key, lx + 0.5, lz, datum, from);
      LayeredFlow::ray(settings_, t->key, lx + 0.5, lz + 1, datum, to);
      z = hlslpp::normalize(to - from);
    }
    out.velocity = x * it->vx + z * it->vz;
    return out;
  }
  return std::nullopt;
}

} // namespace cms
