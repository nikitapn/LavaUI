#include "view.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace forge {

namespace {

constexpr Vec3 kWood{0.62f, 0.45f, 0.27f}, kConcrete{0.6f, 0.6f, 0.58f}, kSteel{0.42f, 0.46f, 0.5f};
/// Seen from outside, each side with its own corners.
uint32_t makeCube(LFRenderer* renderer, std::string& error) {
  std::vector<LFVertex> vertices;
  std::vector<uint32_t> indices;
  for (int side = 0; side < 6; ++side) {
    const float s = side % 2 ? -1.0f : 1.0f;
    const Vec3 n = side < 2 ? Vec3{s, 0, 0} : side < 4 ? Vec3{0, s, 0} : Vec3{0, 0, s};
    const Vec3 u = side < 2 ? Vec3{0, 1, 0} : side < 4 ? Vec3{0, 0, 1} : Vec3{1, 0, 0}, v = cross(n, u);
    const uint32_t first = uint32_t(vertices.size());
    for (int k = 0; k < 4; ++k) {
      const float a = k == 1 || k == 2 ? 0.5f : -0.5f, b = k > 1 ? 0.5f : -0.5f;
      const Vec3 p = n * 0.5f + u * a + v * b;
      vertices.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}, {a + 0.5f, b + 0.5f}});
    }
    for (const uint32_t k : {0, 1, 2, 0, 2, 3}) indices.push_back(first + k);
  }
  char why[256]{};
  const uint32_t mesh = lf_renderer_create_mesh(renderer, vertices.data(), uint32_t(vertices.size()), indices.data(), uint32_t(indices.size()), why, sizeof why);
  if (!mesh) error = why;
  return mesh;
}

DVec3 between(DVec3 a, DVec3 b, float t) { return a + (b - a) * double(t); }
Quat between(Quat a, Quat b, float t) {
  const float near = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -t : t, far = 1 - t;
  return normalized(Quat{a.x * far + b.x * near, a.y * far + b.y * near, a.z * far + b.z * near, a.w * far + b.w * near});
}

}  // namespace

std::unique_ptr<View> View::open(const std::string& node, const std::vector<uint64_t>& modifiers, bool rayTracing, std::string& error) {
  char why[512]{};
  LFRenderer* renderer = lf_renderer_create_with_ray_tracing(node.c_str(), modifiers.data(), modifiers.size(), rayTracing, why, sizeof why);
  if (!renderer) {
    error = why;
    return nullptr;
  }
  std::unique_ptr<View> view(new View(renderer));
  view->water_ = std::make_unique<WaterView>(renderer);
  view->cube_ = makeCube(renderer, error);
  if (!view->cube_) return nullptr;
  LFRenderVulkanContext gpu{};
  lf_renderer_get_vulkan_context(renderer, &gpu);
  view->compute_ = Compute::borrow({gpu.physical_device, gpu.device, gpu.queue, gpu.queue_mutex, gpu.allocator, gpu.queue_family,
                                    gpu.graphics_family, view->device()});
  return view;
}

View::~View() {
  clear();
  water_.reset();
  compute_.reset();
  lf_renderer_destroy(renderer_);
}

void View::clear() {
  for (const auto& [id, group] : standing_) lf_renderer_remove_group(renderer_, group);
  standing_.clear(), loose_.clear(), people_.clear(), lamps_.clear(), wires_.clear();
  ground_.reset();
  water_ = std::make_unique<WaterView>(renderer_);  // waits for what reads the old world
  world_ = nullptr;
}

bool View::show(Shown* world, DVec3 eye, std::string& error) {
  clear();
  error.clear();
  if (!(world_ = world)) return true;
  tick_ = world->tick();
  for (const EntityId id : world->everything()) meet(id);
  // Without a sky it stands still: an afternoon where one looks first.
  const Vec3 top = up(eye), side = normalized(cross(top, std::abs(top.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
  sun_ = normalized(top * 0.75f + side * 0.55f + cross(side, top) * 0.35f);
  ground_ = GroundView::make(renderer_, *world, eye, 1000, error);
  return error.empty();
}

Vec3 View::up(DVec3 at) const {
  return world_ && world_->settings().planetRadius > 0 && length(at) > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0};
}

void View::box(const Pose& pose, Vec3 size, Vec3 color, float emissive, DVec3 eye, std::vector<LFInstance>& into) const {
  LFInstance& i = into.emplace_back();
  std::ranges::copy(placed(pose, size, eye), i.model);
  i.color[0] = color.x, i.color[1] = color.y, i.color[2] = color.z, i.color[3] = 1;
  i.mesh = cube_, i.emissive = emissive, i.roughness = 0.75f;
}

void View::meet(EntityId id) {
  const auto thing = world_->thing(id);
  if (!thing) return;
  const auto stand = [&](const Pose& pose, const std::vector<BlocksSpec::Block>& blocks, Vec3 color) {
    std::vector<LFInstance> all;
    for (const auto& b : blocks) box({pose.at + DVec3(pose.turn.turn(b.middle)), pose.turn}, b.half * 2.0f, color, 0, pose.at, all);
    const double origin[3] = {pose.at.x, pose.at.y, pose.at.z};
    if (!all.empty()) standing_[id] = lf_renderer_add_group(renderer_, origin, all.data(), uint32_t(all.size()));
  };
  if (std::get_if<PersonSpec>(&*thing)) {
    const PlayerState now = world_->player(id).value_or(PlayerState{});
    people_[id] = {now, now};
  } else if (const auto* loose = std::get_if<LooseSpec>(&*thing)) {
    // The box round it: other shapes come with their models.
    Vec3 lo = loose->hull.front(), hi = lo;
    for (const Vec3 p : loose->hull) {
      lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
      hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const LooseState now = world_->loose(id).value_or(LooseState{});
    loose_[id] = {(lo + hi) * 0.5f, hi - lo, now, now};
  } else if (const auto* built = std::get_if<BlocksSpec>(&*thing)) {
    stand(built->pose, built->blocks, kConcrete);
  } else if (const auto* t = std::get_if<TurbineSpec>(&*thing)) {
    // Its wall, open where the water goes through.
    const float half = t->bore / 2, wide = t->size.x / 2, deep = t->size.z / 2, low = -1, high = t->size.y - 1;
    const auto part = [&](float x0, float x1, float y0, float y1) {
      return BlocksSpec::Block{{(x0 + x1) / 2, (y0 + y1) / 2, 0}, {(x1 - x0) / 2, (y1 - y0) / 2, deep}};
    };
    stand(t->pose, {part(-wide, -half, low, high), part(half, wide, low, high), part(-half, half, low, t->height - half),
                    part(-half, half, t->height + half, high)}, kSteel);
  } else if (const auto* lamp = std::get_if<LampSpec>(&*thing)) {
    const MachineState now = world_->machine(id).value_or(MachineState{});
    lamps_[id] = {lamp->at, now.level, now.on, lamp->watts >= 100};
  } else if (const auto* cable = std::get_if<CableSpec>(&*thing)) {
    wires_[id] = {cable->from, cable->to};
  }
}

void View::forget(EntityId id) {
  if (const auto it = standing_.find(id); it != standing_.end()) {
    lf_renderer_remove_group(renderer_, it->second);
    standing_.erase(it);
  }
  loose_.erase(id), people_.erase(id), lamps_.erase(id), wires_.erase(id);
}

void View::apply(const Changes& changes) {
  tick_ = changes.tick;
  for (const EntityId id : changes.removed) forget(id);
  for (const EntityId id : changes.added)
    if (!loose_.contains(id) && !people_.contains(id) && !standing_.contains(id)) meet(id);
  const auto move = [this](auto& known, const auto& states) {
    for (const auto& [id, state] : states)
      if (const auto it = known.find(id); it != known.end()) it->second.before = it->second.now, it->second.now = state, it->second.moved = tick_;
  };
  move(loose_, changes.loose);
  move(people_, changes.players);
  for (const auto& [id, state] : changes.machines)
    if (const auto it = lamps_.find(id); it != lamps_.end()) it->second.level = state.level, it->second.on = state.on;
  if (ground_)
    for (const Cut& cut : changes.cuts) ground_->cut(cut);
}

Pose View::poseOf(EntityId id, float t) const {
  const auto it = loose_.find(id);
  if (it == loose_.end()) return {};
  const LooseLook& l = it->second;
  if (l.moved != tick_) return l.now.pose;
  return {between(l.before.pose.at, l.now.pose.at, t), between(l.before.pose.turn, l.now.pose.turn, t)};
}

DVec3 View::feetOf(EntityId id, float t) const {
  const auto it = people_.find(id);
  if (it == people_.end()) return {};
  return it->second.moved == tick_ ? between(it->second.before.at, it->second.now.at, t) : it->second.now.at;
}

/// Boxes, until there is a figure: legs that stride, a body, and arms that
/// reach out for what they hold.
void View::person(const PersonLook& who, float t, DVec3 eye, std::vector<LFInstance>& into) const {
  const PlayerState& s = who.now;
  const DVec3 feet = who.moved == tick_ ? between(who.before.at, s.at, t) : s.at;
  const Vec3 ahead = normalized(s.heading - s.up * dot(s.heading, s.up));
  Quat stand = fromAxes(normalized(cross(s.up, ahead)), s.up, ahead);
  const float speed = length(s.velocity - s.up * dot(s.velocity, s.up));
  const float swing = s.swimming ? 0 : std::min(speed / 5.5f, 1.0f) * 0.7f *
                      std::sin(float(std::fmod((double(tick_) + t) * double(kTickSeconds) * (speed > 3 ? 11 : 7), 2 * std::numbers::pi)));
  const auto part = [&](Vec3 joint, float turned, Vec3 middle, Vec3 size, Vec3 color) {
    const Quat turn = stand * Camera::about({1, 0, 0}, turned);
    box({feet + DVec3(stand.turn(joint) + turn.turn(middle)), turn}, size, color, 0, eye, into);
  };
  constexpr Vec3 kCoat{0.75f, 0.3f, 0.12f}, kTrousers{0.16f, 0.19f, 0.26f}, kSkin{0.82f, 0.62f, 0.48f};
  part({0.1f, 0.85f, 0}, swing, {0, -0.42f, 0}, {0.15f, 0.85f, 0.18f}, kTrousers);
  part({-0.1f, 0.85f, 0}, -swing, {0, -0.42f, 0}, {0.15f, 0.85f, 0.18f}, kTrousers);
  part({0, 1.15f, 0}, 0, {}, {0.42f, 0.6f, 0.24f}, kCoat);
  part({0, 1.62f, 0}, 0, {}, {0.2f, 0.25f, 0.22f}, kSkin);
  const float reach = s.holding ? -1.35f : 0;
  part({0.27f, 1.4f, 0}, s.holding ? reach : -swing, {0, -0.28f, 0}, {0.11f, 0.6f, 0.12f}, kCoat);
  part({-0.27f, 1.4f, 0}, s.holding ? reach : swing, {0, -0.28f, 0}, {0.11f, 0.6f, 0.12f}, kCoat);
}

namespace {
void put(float (&to)[3], DVec3 v) { to[0] = float(v.x), to[1] = float(v.y), to[2] = float(v.z); }
/// Lights take sRGB.
float srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f; }

LFLight shines(DVec3 from, std::array<float, 3> color, float intensity, float radius) {
  LFLight l{};
  l.kind = LF_LIGHT_DIRECTIONAL;
  l.position[0] = 1;  // of the sky, which colours it, and it sets
  put(l.direction, from * -1.0);
  for (size_t i = 0; i < 3; ++i) l.color[i] = srgb(color[i]);
  l.intensity = intensity, l.radius = radius;
  return l;
}
}  // namespace

/// The sky over the planet and what shines in it: the sun, then the moon that
/// shines most.
std::optional<LFSky> View::sky(DVec3 eye, float between, std::vector<LFLight>& lights) const {
  const double radius = world_ ? world_->settings().planetRadius : 0;
  if (!(radius > 0)) return std::nullopt;
  LFSky out{};
  put(out.center, eye * -1.0);
  out.radius = float(radius);
  const auto& sky = world_->sky();
  if (!sky) {
    put(out.sun_direction, DVec3(sun_));
    out.sun_angular_radius = 0.00465f, out.sun_shown = 1;
    std::ranges::fill(out.sun_color, 1.0f);
    out.to_system[0] = out.to_system[4] = out.to_system[8] = 1;
    lights.push_back(shines(DVec3(sun_), {1, 1, 1}, lf_sky_sun_strength(), 0.02f));
    return out;
  }
  const int host = sky->home;
  const double time = world_->skyTime(between), away = length(eye), low = 1.1 * radius;
  const Sky::State state = sky->state(time, eye, host);
  put(out.sun_direction, state.sun.direction);
  out.sun_angular_radius = float(state.sun.angularRadius);
  std::ranges::copy(sky->bodies[0].color, out.sun_color);
  out.sun_shown = float(state.sunShown);
  for (size_t r = 0; r < 3; ++r)
    out.to_system[3 * r] = float(state.toSystem[r].x), out.to_system[3 * r + 1] = float(state.toSystem[r].y),
                      out.to_system[3 * r + 2] = float(state.toSystem[r].z);
  // The nearest, when there are too many.
  const size_t most = std::min<size_t>(state.others.size(), LF_MAX_SKY_BODIES);
  for (const Sky::Seen& s : std::span(state.others).last(most)) {
    LFSkyBody& b = out.bodies[out.body_count++];
    put(b.direction, s.direction);
    b.angular_radius = float(s.angularRadius);
    std::ranges::copy(sky->bodies[size_t(s.body)].color, b.color);
    b.sunlight = float(s.sunlight);
    b.living = s.body == sky->home;
    put(b.towards_sun, s.towardsSun);
  }

  // What shines on the planet is what does at its ground, also when that is
  // seen from halfway to its moon.
  const Sky::State there = away > low ? sky->state(time, eye * (low / away), host) : state;
  lights.push_back(shines(there.sun.direction, sky->bodies[0].color, lf_sky_sun_strength() * float(there.sunShown), 0.02f));
  // Moonlight, far stronger than it is, as nights here are to be played in.
  const Sky::Seen* moon = nullptr;
  float strength = 0.001f;
  for (const Sky::Seen& s : there.others) {
    const auto& c = sky->bodies[size_t(s.body)].color;
    const double size = std::min(s.angularRadius / 0.019, 2.0);
    const float is = 0.5f * float(std::pow(s.phase(), 1.5) * s.sunlight * size * size) * (c[0] + c[1] + c[2]) / 1.2f;
    if (is > strength) strength = is, moon = &s;
  }
  if (moon) {
    const auto& c = sky->bodies[size_t(moon->body)].color;
    const float full = std::max(std::ranges::max(c), 0.01f);
    lights.push_back(shines(moon->direction, {0.8f * c[0] / full, 0.9f * c[1] / full, 1.1f * c[2] / full}, strength, 0.03f));
  }
  return out;
}

int View::draw(uint32_t target, uint32_t index, const Shot& shot) {
  const DVec3 eye = shot.camera.eye();
  const float aspect = float(shot.width) / float(std::max(shot.height, 1u));
  const bool planet = world_ && world_->settings().planetRadius > 0;
  const double now = (double(tick_) + shot.between - 1) * double(kTickSeconds);
  if (world_) world_->lookFrom(eye), water_->advance(*world_, eye, now);
  if (ground_) ground_->advance(eye, float(shot.height) / (2 * std::tan(shot.camera.fovY / 2)));

  std::vector<LFInstance> instances;
  std::vector<LFLight> lights;
  std::vector<LFOverlayVertex> lines;
  const auto ocean = world_ ? water_->draw(*world_, eye, now) : std::nullopt;
  // Told of the frame its water is in, sea or none.
  if (ground_) ground_->draw(eye, ocean ? std::optional(double(ocean->sea_level)) : std::nullopt, instances);
  for (const auto& [id, l] : loose_) {
    const Pose p = poseOf(id, shot.between);
    box({p.at + DVec3(p.turn.turn(l.middle)), p.turn}, l.size, kWood, 0, eye, instances);
  }
  for (const auto& [id, who] : people_)
    if (id != shot.self) person(who, shot.between, eye, instances);

  const auto sky = this->sky(eye, shot.between, lights);
  std::vector<std::pair<double, const LampLook*>> lit;
  for (const auto& [id, lamp] : lamps_) {
    if (!lamp.glows) continue;
    const float glow = lamp.on ? std::clamp(lamp.level, 0.0f, 1.0f) : 0;
    const DVec3 bulb = lamp.at + DVec3(up(lamp.at) * 3.4f);
    const Vec3 top = up(lamp.at), side = normalized(cross(top, std::abs(top.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
    box({bulb, fromAxes(side, top, cross(side, top))}, {0.3f, 0.3f, 0.3f}, {1, 0.85f, 0.6f}, glow, eye, instances);
    if (glow > 0.05f) lit.push_back({length(bulb - eye), &lamp});
  }
  std::ranges::sort(lit, {}, &std::pair<double, const LampLook*>::first);
  for (const auto& [far, lamp] : lit) {
    if (lights.size() == 64) break;
    LFLight& l = lights.emplace_back();
    const Vec3 at(lamp->at + DVec3(up(lamp->at) * 3.1f) - eye);
    l.kind = LF_LIGHT_POINT;
    l.position[0] = at.x, l.position[1] = at.y, l.position[2] = at.z;
    l.direction[1] = -1;
    l.range = 16, l.radius = 0.15f, l.intensity = 14 * std::clamp(lamp->level, 0.0f, 1.0f);
    l.color[0] = 1, l.color[1] = 0.82f, l.color[2] = 0.56f;
  }
  for (const auto& [id, wire] : wires_) {
    // It hangs through by a fiftieth of its length.
    const Vec3 a(wire.from - eye), b(wire.to - eye), down = up(wire.from) * -(length(b - a) * 0.02f);
    const auto at = [&](float t) { return a + (b - a) * t + down * (4 * t * (1 - t)); };
    constexpr int kPieces = 16;
    for (int i = 0; i < kPieces; ++i)
      for (const Vec3 p : {at(float(i) / kPieces), at(float(i + 1) / kPieces)}) lines.push_back({{p.x, p.y, p.z}, {0.05f, 0.05f, 0.06f, 1}});
  }

  LFCamera camera{};
  std::ranges::copy(shot.camera.viewProjection(aspect, planet ? 262144.0f : 5000.0f), camera.view_proj);
  camera.eye[3] = 1;  // how much of the light from all round
  camera.clear[0] = 0.11f, camera.clear[1] = 0.12f, camera.clear[2] = 0.14f, camera.clear[3] = 1;
  const double origin[3] = {eye.x, eye.y, eye.z};
  lf_renderer_set_frame_origin(renderer_, origin);
  lf_renderer_set_sky(renderer_, sky ? &*sky : nullptr);
  lf_renderer_set_ocean(renderer_, ocean ? &*ocean : nullptr);
  lf_renderer_set_lights(renderer_, lights.data(), uint32_t(lights.size()));
  return lf_renderer_draw_target(renderer_, target, index, &camera, instances.data(), uint32_t(instances.size()), nullptr, 0, 1,
                                 lines.data(), uint32_t(lines.size()), uint32_t(lines.size()), nullptr, 0);
}

}  // namespace forge
