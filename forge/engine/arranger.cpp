#include "arranger.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <set>

#include "engine.hpp"
#include "forge/ship.hpp"

namespace forge {

namespace {
constexpr size_t kMostSteps = 200;
constexpr Vec3 kAxis[3] = {{0.95f, 0.24f, 0.22f}, {0.24f, 0.84f, 0.34f}, {0.24f, 0.54f, 0.98f}}, kHot{1, 0.88f, 0.22f}, kChosen{1, 0.7f, 0.2f};
/// Parts of an arm's length: where the squares are, how wide the rings are,
/// and how near to one is on it.
constexpr float kInner = 0.22f, kOuter = 0.48f, kRing = 0.86f, kNear = 0.07f;
/// About what a ship takes up, from its middle.
constexpr Vec3 kShip{3.2f, 1.7f, 5};

float& of(Vec3& v, int axis) { return axis == 0 ? v.x : axis == 1 ? v.y : v.z; }
Vec3 halfOf(const Item& i) {
  switch (i.is) {
    case Item::Is::Ship: return kShip;
    case Item::Is::Light: return {0.15f, 0.15f, 0.15f};
    case Item::Is::Sheet: return {i.sides.x / 2, 0.01f, i.sides.z / 2};
    default: return i.sides * 0.5f;
  }
}
const char* called(Item::Is is) {
  static constexpr const char* names[] = {"Cube", "Ship", "Crate", "Sphere", "Plane", "Light"};
  return names[size_t(is)];
}

/// How far along the ray a box is met.
std::optional<double> meets(const Item& item, DVec3 from, Vec3 ray) {
  const Quat back = item.pose.turn.inverse();
  const Vec3 o = back.turn(Vec3(from - item.pose.at)), d = back.turn(ray), h = halfOf(item);
  float in = 0, out = 1e9f;
  for (int k = 0; k < 3; ++k) {
    Vec3 oo = o, dd = d, hh = h;
    const float a = of(oo, k), b = of(dd, k), c = of(hh, k);
    if (std::abs(b) < 1e-9f) {
      if (std::abs(a) > c) return std::nullopt;
      continue;
    }
    const float s = (-c - a) / b, t = (c - a) / b;
    in = std::max(in, std::min(s, t)), out = std::min(out, std::max(s, t));
  }
  return in <= out ? std::optional(double(in)) : std::nullopt;
}

/// How far a line passes a point, before the eye only.
double passes(DVec3 from, Vec3 ray, DVec3 at) {
  const DVec3 w = at - from;
  const double t = std::max(dot(w, DVec3(ray)), 0.0);
  return length(w - DVec3(ray) * t);
}
}  // namespace

void Arranger::reset() {
  things_.clear(), numbers_.clear(), undo_.clear(), redo_.clear();
  chosen_ = -1, drag_.reset(), ghost_ = {}, open_ = false;
}

// MARK: What there is

int Arranger::nodeOf(EntityId thing) {
  const auto [it, fresh] = numbers_.try_emplace(thing, 0);
  if (fresh) it->second = ++last_, things_[last_] = thing;
  return it->second;
}

std::vector<Arranger::Node> Arranger::nodes() {
  std::vector<Node> out;
  const Shown* shown = engine_.shown();
  if (!shown) return out;
  for (size_t i = 0; i < shown->worlds(); ++i) {
    if (!shown->groundSpec(WorldId(i))) continue;  // only the space things are in
    const std::string& name = shown->settings(WorldId(i)).name;
    out.push_back({int(i), name.empty() ? engine_.name() : name});
  }
  if (const Simulation* world = engine_.world())
    for (const EntityId id : world->everything())
      if (auto item = world->item(id)) {
        Node& n = out.emplace_back(nodeOf(id));
        n.name = !item->name.empty() ? item->name : called(item->is);
        n.item = std::move(item);
      }
  // As they came, and not as places became free.
  std::ranges::sort(out, {}, &Node::id);
  return out;
}

std::optional<Item> Arranger::item(int node) const {
  const auto it = things_.find(node);
  return it == things_.end() || !engine_.world() ? std::nullopt : engine_.world()->item(it->second);
}

WorldId Arranger::world() const {
  if (const auto is = item(chosen_)) return is->on;
  return engine_.shown() && chosen_ >= 0 && size_t(chosen_) < engine_.shown()->worlds() ? WorldId(chosen_) : WorldId(0);
}

void Arranger::choose(int node) {
  const bool world = engine_.shown() && node >= 0 && size_t(node) < engine_.shown()->worlds();
  chosen_ = world || item(node) ? node : -1;
  drag_.reset(), open_ = false;
  engine_.changed();
}

// MARK: Changes

/// As it is to be, or gone.
bool Arranger::make(int node, const std::optional<Item>& is) {
  Simulation* world = engine_.world();
  if (!world) return engine_.say("This world runs on a server, and is not arranged from here."), false;
  const auto it = things_.find(node);
  const EntityId old = it == things_.end() ? EntityId{} : it->second;
  if (!is) {
    if (old) world->remove(old), numbers_.erase(old), things_.erase(node);
    if (chosen_ == node) chosen_ = -1;
    return true;
  }
  const EntityId made = world->arrange(*is, old);
  if (!made) return false;
  if (made != old) {
    numbers_.erase(old);
    things_[node] = made, numbers_[made] = node;
  }
  return true;
}

void Arranger::record(Step step) {
  if (step.was == step.is && !step.pull) return;
  if (undo_.size() >= kMostSteps) undo_.erase(undo_.begin());
  undo_.push_back(std::move(step)), redo_.clear();
}

bool Arranger::change(int node, const Item& to, const char* what) {
  const auto was = item(node);
  if (!was) return false;
  if (*was == to) return true;
  if (!make(node, to)) return engine_.changed(), false;
  const std::string name = std::string(what) + " " + (to.name.empty() ? "Box" : to.name);
  if (open_ && !undo_.empty() && undo_.back().node == node && undo_.back().what.starts_with(what)) undo_.back().is = to, redo_.clear();
  else record({node, was, to, name});
  open_ = true;
  engine_.changed();
  return true;
}

void Arranger::pull(int world, float gravity) {
  Simulation* in = engine_.world();
  if (!in || world < 0 || size_t(world) >= in->worlds()) return;
  const float was = in->settings(WorldId(world)).gravity;
  if (was == gravity || !in->setGravity(gravity, WorldId(world))) return;
  if (open_ && !undo_.empty() && undo_.back().pull && undo_.back().node == world) undo_.back().pull->second = gravity, redo_.clear();
  else record({world, {}, {}, "Gravity of " + in->settings(WorldId(world)).name, {}, std::pair{was, gravity}});
  open_ = true;
  engine_.changed();
}

int Arranger::add(Item::Is what) {
  const Simulation* world = engine_.world();
  if (!world) return engine_.say(engine_.shown() ? "This world runs on a server, and is not arranged from here." : "There is no world open."), -1;
  const Camera& c = engine_.camera();
  Item is;
  is.is = what, is.density = 0, is.on = c.on;
  Surface& s = is.surface;
  switch (what) {
    case Item::Is::Box: s.color = {0.75f, 0.78f, 0.82f}; break;
    case Item::Is::Ball: s.color = {0.85f, 0.55f, 0.35f}; break;
    case Item::Is::Sheet: s.color = {0.65f, 0.68f, 0.72f}, is.sides = {4, 1, 4}; break;
    case Item::Is::Crate: s.color = {0.64f, 0.47f, 0.3f}, s.roughness = 0.8f, is.sides = {0.6f, 0.6f, 0.6f}, is.density = 250; break;
    case Item::Is::Ship: is.density = 250; break;
    case Item::Is::Light: break;
  }
  const char* base = called(what);
  is.name = base;
  std::set<std::string> taken;
  for (const Node& n : nodes()) taken.insert(n.name);
  for (int i = 2; taken.contains(is.name); ++i) is.name = std::string(base) + " " + std::to_string(i);
  // On what is looked at, and level there.
  double far = c.distance;
  if (const auto ground = world->groundAlong(c.eye(), c.forward(), c.on)) far = length(*ground - c.eye());
  if (const auto hit = world->cast(c.eye(), c.forward() * float(far), c.on); hit.far >= 0 && hit.far < 1) far *= hit.far;
  const DVec3 at = c.eye() + DVec3(c.forward()) * far;
  const Vec3 up = engine_.upAt(at, c.on);
  const double rise = what == Item::Is::Ship ? 0.05 - ship::kFeet : what == Item::Is::Light ? 2.2 : halfOf(is).y + (is.density > 0 ? 0.05 : 0);
  Vec3 back = c.forward() * -1.0f - up * dot(c.forward() * -1.0f, up);
  back = length(back) > 1e-3f ? normalized(back) : normalized(cross(up, std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}));
  is.pose = {at + DVec3(up) * rise, fromAxes(cross(up, back), up, back)};
  const int node = ++last_;
  if (!make(node, is)) return engine_.say("That cannot be put there."), -1;
  record({node, std::nullopt, is, "Add " + is.name});
  chosen_ = node, open_ = false;
  engine_.changed();
  return node;
}

int Arranger::duplicate(int node) {
  auto is = item(node);
  if (!is) return -1;
  is->pose.at += DVec3(is->pose.turn.turn({halfOf(*is).x * 2 + 0.1f, 0, 0}));
  std::set<std::string> taken;
  for (const Node& n : nodes()) taken.insert(n.name);
  std::string base = is->name;
  if (const size_t cut = base.find_last_not_of("0123456789"); cut != std::string::npos && base[cut] == ' ') base.resize(cut);
  for (int i = 2; taken.contains(is->name); ++i) is->name = base + " " + std::to_string(i);
  const int made = ++last_;
  if (!make(made, is)) return -1;
  record({made, std::nullopt, is, "Duplicate " + base});
  chosen_ = made, open_ = false;
  engine_.changed();
  return made;
}

void Arranger::remove(int node) {
  const auto was = item(node);
  if (!was) return;
  if (!make(node, std::nullopt)) return;
  record({node, was, std::nullopt, "Delete " + was->name});
  open_ = false;
  engine_.changed();
}

void Arranger::goBack(std::vector<Step>& from, std::vector<Step>& to) {
  if (from.empty()) return;
  if (from.back().scene) {
    // Things have other ids in there, so what was done to them before is lost.
    try {
      const Step step = from.back();
      engine_.takeOut(step.scene, [&to, now = engine_.putAway(), what = step.what] { to.push_back({-1, {}, {}, what, now}); });
    } catch (const std::exception& e) {
      engine_.say(e.what());
    }
    return;
  }
  Step step = std::move(from.back());
  from.pop_back(), open_ = false, drag_.reset();
  if (step.pull) {
    if (engine_.world()) engine_.world()->setGravity(step.pull->first, WorldId(step.node));
    std::swap(step.pull->first, step.pull->second);
    to.push_back(std::move(step));
    return engine_.changed();
  }
  if (!make(step.node, step.was)) return engine_.changed();
  if (step.was) chosen_ = step.node;
  std::swap(step.was, step.is);
  to.push_back(std::move(step));
  engine_.changed();
}

// MARK: Handles

/// What is moved goes along level ground and up from it; what is turned or
/// scaled, by its own sides.
Arranger::Frame Arranger::frameOf(const Item& item) const {
  Frame f{item.pose.at, {}, std::max(float(length(engine_.camera().eye() - item.pose.at)) * 0.16f, 0.25f)};
  const Quat q = item.pose.turn;
  if (handles_ != Handles::Move) {
    f.axes[0] = q.turn({1, 0, 0}), f.axes[1] = q.turn({0, 1, 0}), f.axes[2] = q.turn({0, 0, 1});
    return f;
  }
  const Vec3 up = engine_.upAt(item.pose.at, item.on);
  if (engine_.shown()->settings(item.on).planetRadius <= 0) return f.axes[0] = {1, 0, 0}, f.axes[1] = {0, 1, 0}, f.axes[2] = {0, 0, 1}, f;
  Vec3 side = q.turn({1, 0, 0});
  side = side - up * dot(side, up);
  if (length(side) < 0.1f) side = q.turn({0, 0, 1}) - up * dot(q.turn({0, 0, 1}), up);
  f.axes[0] = normalized(side), f.axes[1] = up, f.axes[2] = cross(f.axes[0], up);
  return f;
}

std::optional<DVec3> Arranger::across(const Frame& f, int axis, float x, float y) const {
  const Camera& c = engine_.camera();
  const Vec3 ray = c.ray(x, y, engine_.aspect());
  const float down = dot(ray, f.axes[axis]);
  if (std::abs(down) < 1e-4f) return std::nullopt;
  const double t = dot(f.at - c.eye(), DVec3(f.axes[axis])) / down;
  return t > 0 ? std::optional(c.eye() + DVec3(ray) * t) : std::nullopt;
}

/// How far along an axis the pointer comes nearest to it.
std::optional<double> Arranger::along(const Frame& f, int axis, float x, float y) const {
  const Camera& c = engine_.camera();
  const DVec3 u(c.ray(x, y, engine_.aspect())), v(f.axes[axis]), w = c.eye() - f.at;
  const double b = dot(u, v), rest = 1 - b * b;
  if (rest < 1e-4) return std::nullopt;
  return (dot(v, w) - b * dot(u, w)) / rest;
}

int Arranger::handleAt(const Frame& f, float x, float y) const {
  const Camera& c = engine_.camera();
  const Vec3 ray = c.ray(x, y, engine_.aspect());
  int best = kNone;
  double least = kNear * f.size;
  const auto near = [&](DVec3 at, int handle) {
    if (const double far = passes(c.eye(), ray, at); far < least) least = far, best = handle;
  };
  for (int k = 0; k < 3; ++k) {
    if (handles_ == Handles::Turn) {
      const Vec3 a = f.axes[(k + 1) % 3], b = f.axes[(k + 2) % 3];
      for (int i = 0; i < 64; ++i) {
        const float t = float(i) * 2 * std::numbers::pi_v<float> / 64;
        near(f.at + DVec3((a * std::cos(t) + b * std::sin(t)) * (kRing * f.size)), k);
      }
      continue;
    }
    if (const auto t = along(f, k, x, y)) near(f.at + DVec3(f.axes[k]) * std::clamp(*t, 0.12 * f.size, 1.0 * f.size), k);
  }
  if (handles_ != Handles::Move || best != kNone) return best;
  double nearest = 1e18;
  for (int k = 0; k < 3; ++k)
    if (const auto at = across(f, k, x, y)) {
      const double u = dot(*at - f.at, DVec3(f.axes[(k + 1) % 3])) / f.size, v = dot(*at - f.at, DVec3(f.axes[(k + 2) % 3])) / f.size;
      if (u >= kInner && u <= kOuter && v >= kInner && v <= kOuter && length(*at - c.eye()) < nearest) nearest = length(*at - c.eye()), best = 3 + k;
    }
  return best;
}

Item Arranger::dragged(const Drag& d, float x, float y) const {
  Item to = d.was;
  const int axis = d.handle % 3;
  if (handles_ == Handles::Turn) {
    const auto at = across(d.frame, axis, x, y);
    if (!at) return d.is;
    const Vec3 a = normalized(Vec3(d.hit - d.frame.at)), b = normalized(Vec3(*at - d.frame.at));
    const float angle = std::atan2(dot(d.frame.axes[axis], cross(a, b)), dot(a, b));
    to.pose.turn = normalized(Camera::about(d.frame.axes[axis], angle) * d.was.pose.turn);
  } else if (d.handle >= 3) {
    const auto at = across(d.frame, axis, x, y);
    if (!at) return d.is;
    to.pose.at += *at - d.hit;
  } else {
    const auto t = along(d.frame, axis, x, y);
    if (!t) return d.is;
    if (handles_ == Handles::Move) to.pose.at += DVec3(d.frame.axes[axis]) * (*t - d.along);
    else if (to.is != Item::Is::Ship && to.is != Item::Is::Light) of(to.sides, axis) = std::clamp(of(to.sides, axis) * std::max(float(1 + (*t - d.along) / d.frame.size), 0.05f), 0.05f, 10000.0f);
  }
  return to;
}

void Arranger::down(float x, float y) {
  hover(x, y), drag_.reset();
  const auto is = item(chosen_);
  if (!is || is->on != engine_.camera().on) return;
  Drag d{chosen_, kNone, *is, *is, frameOf(*is), 0, {}};
  d.handle = handleAt(d.frame, x, y);
  if (d.handle == kNone) return;
  if (handles_ == Handles::Turn || d.handle >= 3) {
    const auto at = across(d.frame, d.handle % 3, x, y);
    if (!at) return;
    d.hit = *at;
  } else {
    const auto t = along(d.frame, d.handle, x, y);
    if (!t) return;
    d.along = *t;
  }
  drag_ = d;
}

void Arranger::move(float x, float y) {
  hover(x, y);
  if (!drag_) return;
  if (const Item to = dragged(*drag_, x, y); make(drag_->node, to)) drag_->is = to;
  engine_.changed(false);
}

void Arranger::up(float x, float y, float moved) {
  hover(x, y);
  if (const auto d = std::exchange(drag_, {})) {
    static constexpr const char* what[] = {"Move ", "Turn ", "Scale "};
    record({d->node, d->was, d->is, what[size_t(handles_)] + d->was.name});
    open_ = false;
    return engine_.changed();
  }
  if (moved < 4) pick(x, y);
}

void Arranger::pick(float x, float y) {
  const Camera& c = engine_.camera();
  if (!engine_.shown()) return;
  const Vec3 ray = c.ray(x, y, engine_.aspect());
  double least = 1e18;
  int node = -1;
  if (const auto ground = engine_.shown()->groundAlong(c.eye(), ray, c.on)) least = length(*ground - c.eye()), node = c.on;
  for (const Node& n : nodes())
    if (n.item && n.item->on == c.on)
      if (const auto far = meets(*n.item, c.eye(), ray); far && *far < least) least = *far, node = n.id;
  choose(node);
}

/// A light by what it shines at, the rest by the box round it.
void Arranger::mark(const Item& item, Vec3 color) {
  const auto line = [&](Vec3 a, Vec3 b) { ghost_.lines.push_back({item.pose.at + DVec3(item.pose.turn.turn(a)), item.pose.at + DVec3(item.pose.turn.turn(b)), color}); };
  const Vec3 h = halfOf(item) * 1.01f;
  if (item.is != Item::Is::Light) {
    const auto corner = [&](int i) { return Vec3{i & 1 ? h.x : -h.x, i & 2 ? h.y : -h.y, i & 4 ? h.z : -h.z}; };
    for (int i = 0; i < 8; ++i)
      for (const int bit : {1, 2, 4})
        if (!(i & bit)) line(corner(i), corner(i | bit));
    return;
  }
  const Vec3 ends[] = {{h.x, 0, 0}, {0, h.y, 0}, {-h.x, 0, 0}, {0, -h.y, 0}};
  for (int i = 0; i < 4; ++i) line(ends[i], ends[(i + 1) % 4]), line(ends[i], {0, 0, h.z}), line(ends[i], {0, 0, -h.z});
  if (item.light.kind == Light::Kind::Bulb) return;
  const float wide = item.light.kind == Light::Kind::Spot ? std::tan(std::min(item.light.outer, 80.0f) * std::numbers::pi_v<float> / 180) : 0.15f;
  for (const Vec3 e : {Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{-1, 0, 0}, Vec3{0, -1, 0}}) line(e * 0.15f, e * wide + Vec3{0, 0, -1});
}

void Arranger::frame() {
  ghost_ = {};
  const bool idle = !engine_.walking() && !engine_.brush().tool().active && !engine_.builder().tool().active;
  // Lights are nothing to see, so they are shown.
  if (const Simulation* world = idle ? engine_.world() : nullptr)
    for (const auto& [node, id] : things_)
      if (const auto thing = node != chosen_ ? world->item(id) : std::nullopt; thing && thing->is == Item::Is::Light && thing->on == engine_.camera().on) {
        ghost_.on = thing->on;
        mark(*thing, thing->light.color);
      }
  const auto is = item(chosen_);
  if (!is || is->on != engine_.camera().on || !idle) {
    drag_.reset();
    return;
  }
  // It does not fall while it is held.
  if (drag_ && !(is->pose == drag_->is.pose)) make(drag_->node, drag_->is), engine_.changed(false);
  const Item now = drag_ ? drag_->is : *is;
  ghost_.on = now.on;
  mark(now, kChosen);

  if ((now.is == Item::Is::Ship || now.is == Item::Is::Light) && handles_ == Handles::Scale) return;
  const Frame f = frameOf(now);
  const int hot = drag_ ? drag_->handle : handleAt(f, x_, y_);
  const auto line = [&](Vec3 a, Vec3 b, Vec3 color) { ghost_.over.push_back({f.at + DVec3(a * f.size), f.at + DVec3(b * f.size), color}); };
  for (int k = 0; k < 3; ++k) {
    const Vec3 axis = f.axes[k], a = f.axes[(k + 1) % 3], b = f.axes[(k + 2) % 3], color = hot == k ? kHot : kAxis[k];
    if (handles_ == Handles::Turn) {
      for (int i = 0; i < 64; ++i) {
        const auto at = [&](int j) {
          const float t = float(j) * 2 * std::numbers::pi_v<float> / 64;
          return (a * std::cos(t) + b * std::sin(t)) * kRing;
        };
        line(at(i), at(i + 1), color);
      }
      continue;
    }
    line(axis * 0.05f, axis, color);
    const float wide = 0.05f;
    for (const auto& [u, v] : {std::pair{1.0f, 0.0f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f}}) {
      const Vec3 side = (a * u + b * v) * wide, next = (a * -v + b * u) * wide;
      if (handles_ == Handles::Move) {
        line(axis, axis * 0.86f + side, color), line(axis * 0.86f + side, axis * 0.86f + next, color);
      } else {
        // A little cube.
        const Vec3 lo = axis * 0.95f + side + next, to = axis * 0.95f - side + next;
        line(lo, to, color), line(lo + axis * 0.1f, to + axis * 0.1f, color), line(lo, lo + axis * 0.1f, color);
      }
    }
    if (handles_ == Handles::Move) {
      const Vec3 square = hot == 3 + k ? kHot : kAxis[k], p = a * kInner + b * kInner, q = a * kOuter + b * kInner, r = a * kOuter + b * kOuter, s = a * kInner + b * kOuter;
      line(p, q, square), line(q, r, square), line(r, s, square), line(s, p, square);
    }
  }
}

}  // namespace forge
