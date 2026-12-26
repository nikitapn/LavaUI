#include "brush.hpp"

#include <algorithm>
#include <cmath>

#include "engine.hpp"
#include "forge/client/part_models.hpp"
#include "lava_forge_cms.h"

namespace forge {

namespace {
using Op = Brush::Tool::Op;
constexpr float kDegrees = std::numbers::pi_v<float> / 180;

Vec3 colorOf(Op op) {
  switch (op) {
    case Op::Add: return {0.25f, 0.95f, 0.45f};
    case Op::Paint: return {0.3f, 0.8f, 1};
    case Op::Water:
    case Op::Spring: return {0.2f, 0.35f, 1};
    default: return {1, 0.4f, 0.25f};
  }
}
/// Two ways across it.
std::pair<Vec3, Vec3> across(Vec3 up) {
  const Vec3 a = normalized(cross(up, std::abs(up.z) < 0.99f ? Vec3{0, 0, 1} : Vec3{0, 1, 0}));
  return {a, cross(a, up)};
}
}  // namespace

void Brush::set(Tool tool) {
  tool.radius = std::clamp(tool.radius, 0.25f, 4096.0f), tool.material = std::min<uint8_t>(tool.material, 4);
  tool.distance = std::clamp(tool.distance, 0.5f, 32768.0f), tool.offset = std::clamp(tool.offset, -4096.0f, 4096.0f);
  if (!tool.active) last_.reset();
  tool_ = tool;
}

void Brush::reset() {
  last_.reset(), chosen_ = {}, ghost_ = {};
}

std::optional<DVec3> Brush::spot() const {
  const Camera& c = engine_.camera();
  const Vec3 ray = normalized(c.ray(x_, y_, engine_.aspect()));
  if (tool_.free) return c.eye() + DVec3(ray * tool_.distance);
  const auto ground = engine_.shown()->groundAlong(c.eye(), ray, c.on);
  if (!ground) return std::nullopt;
  return *ground + DVec3(engine_.upAt(*ground, c.on) * tool_.offset);
}

Quat Brush::turn(DVec3 at) const {
  if (tool_.free) return normalized(Camera::about({0, 1, 0}, tool_.yaw * kDegrees) * Camera::about({1, 0, 0}, tool_.pitch * kDegrees) * Camera::about({0, 0, 1}, tool_.roll * kDegrees));
  const Vec3 up = engine_.upAt(at, engine_.camera().on);
  const auto [right, ahead] = across(up);
  const float c = std::cos(tool_.yaw * kDegrees), s = std::sin(tool_.yaw * kDegrees);
  const Vec3 x = right * c - ahead * s;
  return fromAxes(x, up, cross(x, up));
}

void Brush::stroke(DVec3 at) {
  last_ = at;
  Simulation* world = engine_.world();
  if (!world) return engine_.say("This world runs on a server, and is not shaped from here.");
  const WorldId on = engine_.camera().on;
  if (tool_.op == Op::Water) return world->pour(at, tool_.radius, on);
  if (tool_.op == Op::Spring) {
    const auto all = springs();
    int nearest = -1;
    double least = 0;
    for (size_t i = 0; i < all.size(); ++i)
      if (const double far = length(all[i].is.at - at); far <= shown(all[i].is) && (nearest < 0 || far < least)) nearest = int(i), least = far;
    if (nearest >= 0) return choose(nearest);
    if ((chosen_ = world->addSpring(at, flow_, on))) engine_.arranger().sprung(on, at, std::nullopt, flow_, false);
    return engine_.changed();
  }
  if (tool_.shape == Cut::Shape::Stamp && !stamp_) return engine_.say("There is no model to stamp with yet.");
  world->sculpt({.at = at, .radius = tool_.radius, .add = tool_.op == Op::Add, .on = on, .shape = tool_.shape, .material = tool_.material,
                 .paint = tool_.op == Op::Paint, .turn = turn(at), .stamp = tool_.shape == Cut::Shape::Stamp ? stamp_ : nullptr});
  engine_.changed();
}

void Brush::down(float x, float y) {
  hover(x, y), last_.reset();
  if (!tool_.active || !engine_.shown()) return;
  if (const auto at = spot()) stroke(*at);
}

void Brush::move(float x, float y) {
  hover(x, y);
  if (!last_ || !engine_.world() || tool_.op == Op::Spring || tool_.shape == Cut::Shape::Stamp) return;
  if (const auto at = spot(); at && length(*at - *last_) >= std::max(tool_.radius * 0.45f, 0.25f)) stroke(*at);
}

void Brush::undo() {
  if (Simulation* world = engine_.world()) world->sculpt({.at = {}, .on = engine_.camera().on, .undo = true}), engine_.changed();
}

void Brush::load(const std::filesystem::path& model, int resolution, Loaded then) {
  if (baking_.valid()) {
    // Whoever asked for the one in between hears nothing, as nobody waits.
    next_ = {model, resolution, std::move(then)};
    loaded_ = {};
    return;
  }
  loaded_ = std::move(then);
  baking_ = std::async(std::launch::async, [model, resolution] {
    Baked out;
    std::vector<ModelNode> nodes;
    if (!readModel(model, nodes, out.error)) return out;
    std::vector<PackedVec3> vertices;
    std::vector<uint32_t> triangles;
    for (const ModelNode& n : nodes) {
      for (const uint32_t i : n.mesh.indices) triangles.push_back(uint32_t(vertices.size()) + i);
      for (const LFVertex& v : n.mesh.vertices) vertices.push_back(packed(n.at + Vec3{v.position[0], v.position[1], v.position[2]}));
    }
    out.stamp = Stamp::make(vertices, triangles, resolution, out.error);
    if (!out.stamp) out.error = model.filename().string() + ": " + out.error;
    return out;
  });
}

void Brush::frame() {
  if (baking_.valid() && baking_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    const Baked done = baking_.get();
    if (loaded_) {
      if (done.stamp) stamp_ = done.stamp;
      std::exchange(loaded_, {})(done.error, done.stamp ? done.stamp->half() : 0);
    }
    if (auto next = std::exchange(next_, {})) load(std::get<0>(*next), std::get<1>(*next), std::move(std::get<2>(*next)));
  }
  if (tool_.active && engine_.shown()) lines();
}

// MARK: Springs

std::vector<Brush::Spring> Brush::springs() const {
  std::vector<Spring> out;
  if (const Shown* world = engine_.shown())
    for (const EntityId id : world->everything())
      if (world->on(id) == engine_.camera().on)
        if (const auto is = world->thing(id); is && std::holds_alternative<SpringSpec>(*is)) out.push_back({id, std::get<SpringSpec>(*is)});
  return out;
}

int Brush::chosen() const {
  const auto all = springs();
  const auto it = std::ranges::find(all, chosen_, &Spring::id);
  return it == all.end() ? -1 : int(it - all.begin());
}

void Brush::choose(int spring) {
  const auto all = springs();
  chosen_ = {};
  if (spring >= 0 && size_t(spring) < all.size()) chosen_ = all[size_t(spring)].id, flow_ = all[size_t(spring)].is.flow;
  engine_.changed();
}

void Brush::setFlow(float flow) {
  flow_ = std::isfinite(flow) ? std::clamp(flow, 0.1f, 200.0f) : 2;
  const auto all = springs();
  const auto it = std::ranges::find(all, chosen_, &Spring::id);
  if (!engine_.world() || it == all.end() || it->is.flow == flow_ || !engine_.world()->setSpring(chosen_, flow_)) return;
  engine_.arranger().sprung(engine_.camera().on, it->is.at, it->is.flow, flow_, true);
  engine_.changed();
}

void Brush::remove(int spring) {
  const auto all = springs();
  if (!engine_.world() || spring < 0 || size_t(spring) >= all.size()) return;
  const Spring& gone = all[size_t(spring)];
  if (engine_.world()->remove(gone.id)) engine_.arranger().sprung(engine_.camera().on, gone.is.at, gone.is.flow, std::nullopt, false), engine_.changed();
}

void Brush::focus(int spring) {
  const auto all = springs();
  if (spring >= 0 && size_t(spring) < all.size())
    engine_.lookAt(all[size_t(spring)].is.at, std::max(25.0f, 10 * lf_cms_spring_radius(all[size_t(spring)].is.flow)));
}

/// How large one is drawn: as wide as it wells up, but never too small to see
/// or to click on.
float Brush::shown(const SpringSpec& spring) const {
  return std::max({lf_cms_spring_radius(spring.flow), 0.5f, float(length(spring.at - engine_.camera().eye())) * 0.015f});
}

// MARK: What is seen of it

void Brush::lines() {
  ghost_ = {}, ghost_.on = engine_.camera().on;
  const auto line = [&](DVec3 a, DVec3 b, Vec3 color) { ghost_.lines.push_back({a, b, color}); };
  const auto ring = [&](DVec3 middle, Vec3 a, Vec3 b, Vec3 color, int steps) {
    const auto at = [&](int i) {
      const float t = float(i) * 2 * std::numbers::pi_v<float> / float(steps);
      return middle + DVec3(a * std::cos(t) + b * std::sin(t));
    };
    for (int i = 0; i < steps; ++i) line(at(i), at(i + 1), color);
  };
  const auto box = [&](DVec3 at, Quat turn, Vec3 lo, Vec3 hi, Vec3 color) {
    const auto corner = [&](int i) { return at + DVec3(turn.turn({i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z})); };
    for (int i = 0; i < 8; ++i)
      for (const int bit : {1, 2, 4})
        if (!(i & bit)) line(corner(i), corner(i | bit), color);
  };
  const Vec3 color = colorOf(tool_.op);
  const float r = tool_.radius;
  if (const auto at = spot()) {
    if (tool_.op == Op::Spring) {
      const Vec3 up = engine_.upAt(*at, ghost_.on);
      const auto [a, b] = across(up);
      const float wide = shown({*at, flow_});
      ring(*at + DVec3(up * (wide * 0.25f)), a * wide, b * wide, color, 24);
    } else if (tool_.op == Op::Water || tool_.shape == Cut::Shape::Ball) {
      ring(*at, {r, 0, 0}, {0, 0, r}, color, 28), ring(*at, {r, 0, 0}, {0, r, 0}, color, 28), ring(*at, {0, r, 0}, {0, 0, r}, color, 28);
    } else if (tool_.shape == Cut::Shape::Box) {
      box(*at, turn(*at), {-r, -r, -r}, {r, r, r}, color);
    } else if (stamp_) {
      const float scale = r / stamp_->half();
      box(*at, turn(*at), stamp_->lo * scale, stamp_->hi * scale, color);
      // Its own middle is where the pointer is.
      for (const Vec3 v : {Vec3{r * 0.16f, 0, 0}, Vec3{0, r * 0.16f, 0}, Vec3{0, 0, r * 0.16f}})
        line(*at - DVec3(turn(*at).turn(v)), *at + DVec3(turn(*at).turn(v)), color);
    }
  }
  if (tool_.op != Op::Spring) return;
  // Each a ring round its pool, with an arrow welling up.
  for (const Spring& s : springs()) {
    const Vec3 is = s.id == chosen_ ? Vec3{1, 0.85f, 0.25f} : Vec3{0.25f, 0.75f, 1}, up = engine_.upAt(s.is.at, ghost_.on);
    const auto [a, b] = across(up);
    const float wide = shown(s.is);
    ring(s.is.at + DVec3(up * (wide * 0.25f)), a * wide, b * wide, is, 24);
    const DVec3 tip = s.is.at + DVec3(up * (3 * wide));
    line(s.is.at, tip, is);
    for (const Vec3 side : {a, a * -1.0f, b, b * -1.0f}) line(tip, tip - DVec3(up * (0.7f * wide)) + DVec3(side * (0.45f * wide)), is);
  }
}

}  // namespace forge
