#include "water_view.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace forge {

namespace {
/// How far off rivers are drawn, m, and how much farther they are made, so
/// that not every step of the eye asks for others.
constexpr float kRiverReach = 6000, kRiverSlack = 1000;
}  // namespace

WaterView::~WaterView() {
  if (job_.valid()) job_.wait();
  for (uint32_t* mesh : {&flood_, &lakes_, &rivers_, &waves_}) replace(*mesh, 0);
  for (const int32_t texture : {grid_, map_})
    if (texture >= 0) lf_renderer_destroy_texture(renderer_, texture);
}

void WaterView::replace(uint32_t& mesh, uint32_t by) {
  if (const uint32_t old = std::exchange(mesh, by)) lf_renderer_destroy_mesh(renderer_, old);
}

uint32_t WaterView::upload(const LFCmsVertex* vertices, uint32_t count, const uint32_t* indices, uint32_t corners) {
  if (!count || !corners) return 0;
  char why[256]{};
  lf_renderer_begin_mesh_batch(renderer_);
  const uint32_t mesh = lf_renderer_create_raster_mesh(renderer_, reinterpret_cast<const LFVertex*>(vertices), count, indices, corners, why, sizeof why);
  const bool sent = lf_renderer_submit_mesh_batch(renderer_) != 0;
  if (!mesh || !sent) std::fprintf(stderr, "forge: a surface of water could not be sent to the GPU: %s\n", why);
  return sent ? mesh : 0;
}

void WaterView::advance(Shown& world, DVec3 eye, double now) {
  const WaterLook look = world.waterLook(on_);
  any_ = look.flood != nullptr;
  if (!any_) return;
  if (const auto flood = std::move(*look.flood)) showFlood(*flood);
  if (look.lakes && look.lakesAt != lakesAt_) showLakes(look.lakes, now), lakesAt_ = look.lakesAt;
  if (look.rivers) showRivers(look, eye);
}

void WaterView::showFlood(FloodLook& look) {
  char why[256]{};
  uint32_t mesh = 0;
  int32_t grid = -1;
  if (look.indirect) {
    // The renderer has the buffer from here on, whatever comes of it.
    mesh = lf_renderer_import_flood(renderer_, std::exchange(look.draw.owner, nullptr), lf_cms_flood_release_draw, look.draw.buffer,
                                    look.draw.ready, look.draw.index_offset, look.draw.grid_offset, look.grid.width, look.grid.height, &grid,
                                    why, sizeof why);
  } else {
    mesh = upload(look.vertices.data(), uint32_t(look.vertices.size()), look.indices.data(), uint32_t(look.indices.size()));
    if (!look.texels.empty())
      grid = lf_renderer_create_texture_rgba8(renderer_, look.texels.data(), look.grid.width, look.grid.height, 0, why, sizeof why);
  }
  if (why[0]) std::fprintf(stderr, "forge: the flood could not be sent to the GPU: %s\n", why);
  if (why[0] && look.indirect) return;
  replace(flood_, mesh);
  if (grid_ >= 0) lf_renderer_destroy_texture(renderer_, grid_);
  grid_ = grid, gridOf_ = look.grid;
}

void WaterView::showLakes(LFCmsWater* lakes, double now) {
  uint32_t cells = 0, layers = 0;
  const uint8_t* atlas = lf_cms_water_atlas(lakes, &cells, &layers);
  if (!atlas) return;
  char why[256]{};
  const int32_t map = lf_renderer_create_texture_rgba8(renderer_, atlas, 6 * cells, layers * cells, 0, why, sizeof why);
  if (map < 0) {
    std::fprintf(stderr, "forge: the lakes could not be sent to the GPU: %s\n", why);
    return;
  }
  const LFCmsVertex* vertices = nullptr;
  const uint32_t* indices = nullptr;
  uint32_t count = 0, corners = 0;
  lf_cms_water_lakes(lakes, &vertices, &count, &indices, &corners);
  replace(lakes_, upload(vertices, count, indices, corners));
  if (map_ >= 0) lf_renderer_destroy_texture(renderer_, map_);
  map_ = map, cells_ = cells, layers_ = layers;
  since_ = now, seconds_ = lf_cms_water_seconds(lakes);
  lf_cms_water_trim(lakes);
}

void WaterView::showRivers(const WaterLook& look, DVec3 eye) {
  if (job_.valid()) {
    if (job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const Rivers made = job_.get();
    const auto send = [this](const Triangles& t) {
      return upload(t.vertices.data(), uint32_t(t.vertices.size()), t.indices.data(), uint32_t(t.indices.size()));
    };
    if (made.still) replace(rivers_, send(*made.still));
    replace(waves_, send(made.waves));
  }
  const bool all = riversAt_ != look.riversAt || length(eye - riversFrom_) > kRiverSlack;
  if (!all && wavesAt_ == look.wavesAt) return;
  if (all) riversFrom_ = eye;
  riversAt_ = look.riversAt, wavesAt_ = look.wavesAt;
  job_ = std::async(std::launch::async, [rivers = look.rivers, from = Vec3(riversFrom_), all] {
    const auto make = [&](int32_t waves) {
      const float at[3] = {from.x, from.y, from.z};
      const LFCmsVertex* vertices = nullptr;
      const uint32_t* indices = nullptr;
      uint32_t count = 0, corners = 0;
      lf_cms_rivers_mesh(rivers, at, kRiverReach + kRiverSlack, waves, &vertices, &count, &indices, &corners);
      return Triangles{{vertices, vertices + count}, {indices, indices + corners}};
    };
    Rivers out;
    if (all) out.still = make(0);
    out.waves = make(1);
    return out;
  });
}

std::optional<LFOcean> WaterView::draw(const Shown& world, DVec3 eye, double now) const {
  if (!any_) return std::nullopt;
  LFOcean o{};
  const double radius = world.settings(on_).planetRadius;
  const auto sea = radius > 0 ? world.sea(on_) : std::nullopt;
  const Vec3 centre(eye * -1.0);
  o.center[0] = centre.x, o.center[1] = centre.y, o.center[2] = centre.z;
  o.radius = float(radius + sea.value_or(0));
  o.no_sea = !sea, o.flat = !(radius > 0);
  o.color[0] = 0.02f, o.color[1] = 0.085f, o.color[2] = 0.11f;
  o.clarity = 1, o.scale = 1, o.sea_level = float(sea.value_or(0));
  o.gravity = world.settings(on_).gravity;
  o.to_local[0] = o.to_local[4] = o.to_local[8] = 1;
  o.flood = flood_;
  if (grid_ >= 0) {
    std::ranges::copy(gridOf_.origin, o.flood_origin);
    std::ranges::copy(gridOf_.cells, o.flood_cells);
    o.flood_grid = grid_, o.flood_tiles = gridOf_.tiles, o.flood_spacing = gridOf_.spacing;
  }
  if (map_ >= 0) {
    o.water_map = map_, o.water_map_cells = cells_, o.water_layers = layers_, o.lakes = lakes_;
    // Fast at first, as it is when water runs out of a breach.
    const float t = seconds_ > 0 ? std::clamp(float((now - since_) / seconds_), 0.0f, 1.0f) : 1;
    o.water_progress = 1 - (1 - t) * (1 - t);
  }
  o.rivers = rivers_, o.river_waves = waves_, o.river_reach = kRiverReach;
  o.time = float(std::fmod(now, 3600.0));
  return o;
}

}  // namespace forge
