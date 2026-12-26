// What somebody who builds a scene puts down and takes in hand: boxes, crates
// and balls, loose or fixed, sheets, ships and lights. By name, as the editor
// has them.
#include <algorithm>
#include <cmath>
#include <numbers>

#include "world.hpp"

namespace forge {

std::optional<Vec3> sidesOf(const std::vector<PackedVec3>& hull) {
  if (hull.size() != 8) return std::nullopt;
  const Vec3 half{std::abs(hull[0].x), std::abs(hull[0].y), std::abs(hull[0].z)};
  for (const PackedVec3& p : hull)
    if (length(Vec3{std::abs(p.x), std::abs(p.y), std::abs(p.z)} - half) > 1e-5f) return std::nullopt;
  return half * 2;
}

namespace {
constexpr Surface kWood{.color = {0.64f, 0.47f, 0.3f}, .roughness = 0.8f}, kConcrete{.color = {0.6f, 0.6f, 0.58f}, .roughness = 0.75f};

/// Round enough to roll.
std::vector<PackedVec3> ballHull(Vec3 sides) {
  std::vector<PackedVec3> out;
  constexpr int kPoints = 60;
  for (int i = 0; i < kPoints; ++i) {
    const float y = 1 - 2 * (float(i) + 0.5f) / kPoints, r = std::sqrt(1 - y * y), t = float(i) * 2.3999632f;
    out.push_back({r * std::cos(t) * sides.x / 2, y * sides.y / 2, r * std::sin(t) * sides.z / 2});
  }
  return out;
}
/// Solid from outside.
SolidMesh ballMesh(const Pose& pose, Vec3 sides) {
  constexpr uint32_t kRound = 24, kUp = 12;
  SolidMesh out{{}, {}, pose};
  for (uint32_t j = 0; j <= kUp; ++j)
    for (uint32_t i = 0; i <= kRound; ++i) {
      const float down = float(j) * std::numbers::pi_v<float> / kUp, t = float(i) * 2 * std::numbers::pi_v<float> / kRound, r = std::sin(down);
      out.vertices.push_back({r * std::cos(t) * sides.x / 2, std::cos(down) * sides.y / 2, r * std::sin(t) * sides.z / 2});
    }
  for (uint32_t j = 0; j < kUp; ++j)
    for (uint32_t i = 0; i < kRound; ++i) {
      const uint32_t a = j * (kRound + 1) + i, b = a + kRound + 1;
      if (j > 0) out.indices.insert(out.indices.end(), {a, a + 1, b});
      if (j + 1 < kUp) out.indices.insert(out.indices.end(), {a + 1, b + 1, b});
    }
  return out;
}
/// From both sides.
SolidMesh sheetMesh(const Pose& pose, Vec3 sides) {
  const float x = sides.x / 2, z = sides.z / 2;
  return {{{-x, 0, z}, {x, 0, z}, {x, 0, -z}, {-x, 0, -z}}, {0, 1, 2, 0, 2, 3, 2, 1, 0, 3, 2, 0}, pose};
}
SolidMesh modelMesh(const Pose& pose, Vec3 sides, const Glb::Mesh& from) {
  SolidMesh out{{}, from.indices, pose};
  out.vertices.reserve(from.at.size());
  for (const Vec3 v : from.at) out.vertices.push_back({v.x * sides.x, v.y * sides.y, v.z * sides.z});
  return out;
}
/// Of something loose: what sticks out farthest each way, and nothing hollow.
std::vector<PackedVec3> modelHull(Vec3 sides, const Glb::Mesh& from) {
  std::vector<PackedVec3> out;
  for (const Vec3 way : ballHull({2, 2, 2})) {
    Vec3 best{};
    float far = -std::numeric_limits<float>::max();
    for (const Vec3 v : from.at)
      if (const Vec3 p{v.x * sides.x, v.y * sides.y, v.z * sides.z}; dot(p, way) > far) far = dot(p, way), best = p;
    if (std::ranges::none_of(out, [&](Vec3 p) { return length(p - best) < 1e-4f; })) out.push_back(packed(best));
  }
  return out;
}
constexpr Item::Is isOf(Guise::Form form) {
  switch (form) {
    case Guise::Form::Box: return Item::Is::Box;
    case Guise::Form::Crate: return Item::Is::Crate;
    case Guise::Form::Ball: return Item::Is::Ball;
    case Guise::Form::Sheet: return Item::Is::Sheet;
    case Guise::Form::Model: return Item::Is::Model;
  }
  return Item::Is::Box;
}
constexpr std::optional<Guise::Form> formOf(Item::Is is) {
  switch (is) {
    case Item::Is::Box: return Guise::Form::Box;
    case Item::Is::Crate: return Guise::Form::Crate;
    case Item::Is::Ball: return Guise::Form::Ball;
    case Item::Is::Sheet: return Guise::Form::Sheet;
    case Item::Is::Model: return Guise::Form::Model;
    /// For its paint: its shape is always the same.
    case Item::Is::Ship: return Guise::Form::Box;
    case Item::Is::Light:
    case Item::Is::Camera:
    case Item::Is::Wax:
    case Item::Is::Group: break;
  }
  return std::nullopt;
}
}  // namespace

std::optional<Item> Simulation::World::item(EntityId id) const {
  const entt::entity e = directory.find(id);
  if (e == entt::null) return std::nullopt;
  Item out;
  out.on = registry.get<On>(e).on, out.density = 0;
  if (const auto it = names.find(id); it != names.end()) out.name = it->second;
  if (const auto it = hung.find(id); it != hung.end()) out.under = it->second;
  if (const auto it = scripts.find(id); it != scripts.end()) out.script = it->second;
  if (const LightSpec* light = registry.try_get<LightSpec>(e)) return out.is = Item::Is::Light, out.pose = light->pose, out.light = light->light, out;
  if (const CameraSpec* camera = registry.try_get<CameraSpec>(e)) return out.is = Item::Is::Camera, out.pose = camera->pose, out.lens = camera->lens, out;
  if (const GroupSpec* group = registry.try_get<GroupSpec>(e)) return out.is = Item::Is::Group, out.pose = group->pose, out.sides = group->sides, out;
  if (const WaxSpec* wax = registry.try_get<WaxSpec>(e))
    return out.is = Item::Is::Wax, out.pose = wax->pose, out.sides = wax->sides, out.surface = wax->surface, out.wax = wax->wax, out;
  const Loose* loose = registry.try_get<Loose>(e);
  if (loose) out.pose = loose->state.pose, out.density = loose->spec.density;
  if (loose && loose->isShip) {
    const auto paint = guises.find(id);
    return out.is = Item::Is::Ship, out.surface = paint == guises.end() ? shipPaint() : paint->second.surface, out;
  }
  if (const auto guise = guises.find(id); guise != guises.end()) {
    out.is = isOf(guise->second.form), out.sides = guise->second.sides, out.surface = guise->second.surface;
    out.model = guise->second.model, out.mesh = guise->second.mesh;
    if (const auto* mesh = registry.try_get<SolidMesh>(e)) out.pose = mesh->pose;
    else if (const auto* built = registry.try_get<Structure>(e)) out.pose = built->pose;
    return out;
  }
  // Put there by something else than an editor.
  if (loose) {
    const auto sides = sidesOf(loose->spec.hull);
    if (!sides) return std::nullopt;
    return out.is = Item::Is::Crate, out.sides = *sides, out.surface = kWood, out;
  }
  const Structure* built = registry.try_get<Structure>(e);
  if (!built || built->blocks.size() != 1 || registry.all_of<Pieces>(e) || length(built->blocks[0].middle) > 0) return std::nullopt;
  out.pose = built->pose, out.sides = built->blocks[0].half * 2.0f, out.surface = kConcrete;
  return out;
}

EntityId Simulation::World::arrange(const Item& item, EntityId instead) {
  Item as = item;
  if (as.surface.bends <= 0) as.surface.thickness = 0;  // of no glass
  Land* in = land(as.on);
  const Vec3 s = as.sides;
  const auto good = [](double v) { return std::isfinite(v) && std::abs(v) < 1e7; };
  const auto within = [](float v, float lo, float hi) { return v >= lo && v <= hi; };
  if (!in || !good(as.pose.at.x) || !good(as.pose.at.y) || !good(as.pose.at.z) || !within(as.density, 0, 30000)) return {};
  const auto form = formOf(as.is);
  if ((form || as.is == Item::Is::Wax || as.is == Item::Is::Group) && !(std::min({s.x, s.y, s.z}) >= 0.01f && std::max({s.x, s.y, s.z}) <= 10000)) return {};
  const Surface& f = as.surface;
  if (!within(f.opacity, 0, 1) || !within(f.emissive, 0, 100) || !within(f.metallic, 0, 1) || !within(f.roughness, 0, 1) || !within(f.checker, 0, 10000) ||
      !within(f.bends, 0, 10) || !within(f.thickness, 0, 10000) || !within(std::min({f.color.x, f.color.y, f.color.z}), 0, 100) || !within(std::max({f.color.x, f.color.y, f.color.z}), 0, 100))
    return {};
  if (as.is == Item::Is::Group && as.density > 0) return {};
  // On something that is there, and not on what hangs on it.
  int deep = 0;
  for (EntityId up = as.under; up;) {
    const entt::entity e = directory.find(up);
    if (e == entt::null || registry.get<On>(e).on != as.on || up == instead || ++deep > 256) return {};
    const auto over = hung.find(up);
    up = over == hung.end() ? EntityId{} : over->second;
  }
  const auto hang = [&](EntityId id) {
    if (as.under) hung[id] = as.under;
    else hung.erase(id);
    if (as.script.name.empty()) scripts.erase(id);
    else scripts[id] = as.script;
  };
  std::shared_ptr<const Glb> glb;
  if (as.is == Item::Is::Model) {
    std::string ignored;
    glb = model(as.model, ignored);
    if (!glb || as.mesh >= glb->meshes.size()) return {};
  } else {
    as.model.clear(), as.mesh = 0;
  }
  const Light& l = as.light;
  if (as.is == Item::Is::Light && (as.density > 0 || !within(l.intensity, 0, 1e6f) || !within(l.range, 0, 1e6f) || !within(l.radius, 0, 1e4f) || !within(l.inner, 0, 90) ||
                                   !within(l.outer, 0, 90) || !within(std::min({l.color.x, l.color.y, l.color.z}), 0, 100) || !within(std::max({l.color.x, l.color.y, l.color.z}), 0, 100)))
    return {};
  const Lens& c = as.lens;
  if (as.is == Item::Is::Camera && (as.density > 0 || !within(c.fov, 1, 170) || !within(c.near, 1e-3f, 1e4f) || !(c.far > c.near) || !(c.far <= 1e7f) ||
                                    std::min(c.width, c.height) < 16 || std::max(c.width, c.height) > 8192))
    return {};
  if (as.is == Item::Is::Wax) {
    const Wax& w = as.wax;
    const Wax::Drive& d = w.drive;
    const Vec3 size = w.hi - w.lo;
    std::string ignored;
    if (as.density > 0 || !(std::min({size.x, size.y, size.z}) >= 0.01f && std::max({size.x, size.y, size.z}) <= 1000) || !(length(w.lo) <= 10000) ||
        std::ranges::any_of(w.cells, [](uint32_t n) { return n < 2 || n > 256; }) || !within(w.threshold, 0.001f, 0.999f) || !within(w.bulb, 0, 1e4f) || d.steps > 16 ||
        std::ranges::any_of(std::array{d.heater, d.cooling, d.room, d.buoyancy, d.crossover, d.tension, d.hotDrag, d.viscosity, d.liquidDrag, d.diffusion, d.cohesion},
                            [&](float v) { return !within(v, 0, 1000); }) ||
        w.clips.size() > (1u << 20) || !LampClip::read(w.clips, ignored))
      return {};
  }
  // What is flat has no weight.
  if ((as.is == Item::Is::Ship) != (as.density > 0) && (as.is == Item::Is::Ship || as.is == Item::Is::Sheet)) return {};
  if (const auto old = instead ? this->item(instead) : std::nullopt) {
    const entt::entity e = directory.find(instead);
    Item same = *old;
    same.pose = as.pose, same.name = as.name, same.under = as.under, same.script = as.script;
    if (as.is == Item::Is::Ship) same.sides = as.sides;
    if (as.is != Item::Is::Light) same.light = as.light;
    if (as.is != Item::Is::Camera) same.lens = as.lens;
    if (as.is != Item::Is::Wax) same.wax = as.wax;
    if (same == as) {
      names[instead] = as.name, hang(instead);
      if (old->pose == as.pose) return instead;
      if (registry.all_of<Loose>(e)) {
        // It is who it was, and only somewhere else.
        if (const HeldBy* held = registry.try_get<HeldBy>(e)) letGo(held->player, false);
        if (registry.all_of<Aboard>(e)) alight(e);
        disembody(e);
        LooseState& state = registry.get<Loose>(e).state;
        state.pose = as.pose, state.velocity = state.spin = {}, state.asleep = false;
        if (Ship* ship = registry.try_get<Ship>(e)) ship->flight.turn = as.pose.turn;
        registry.emplace_or_replace<Awake>(e);
        embody(e, true);
        std::erase_if(next.loose, [&](const auto& of) { return of.id == instead; });
        next.loose.push_back({instead, state});
        return instead;
      }
    }
  }
  EntityId made;
  const bool ball = as.is == Item::Is::Ball;
  if (as.is == Item::Is::Ship) {
    made = ship(*in, {.pose = as.pose, .density = as.density});
  } else if (as.is == Item::Is::Light) {
    made = light(*in, {as.pose, as.light});
  } else if (as.is == Item::Is::Camera) {
    made = camera(*in, {as.pose, as.lens});
  } else if (as.is == Item::Is::Wax) {
    made = lava(*in, {as.pose, as.sides, as.surface, as.wax});
  } else if (as.is == Item::Is::Group) {
    made = group(*in, {as.pose, as.sides});
  } else if (as.density > 0) {
    LooseSpec spec = LooseSpec::box(as.sides, as.density, as.pose.at);
    if (ball) spec.hull = ballHull(as.sides);
    if (glb) spec.hull = modelHull(as.sides, glb->meshes[as.mesh]);
    spec.pose.turn = as.pose.turn;
    made = loose(*in, spec);
  } else if (glb) {
    made = solid(*in, modelMesh(as.pose, as.sides, glb->meshes[as.mesh]));
  } else if (ball || as.is == Item::Is::Sheet) {
    made = solid(*in, ball ? ballMesh(as.pose, as.sides) : sheetMesh(as.pose, as.sides));
  } else {
    made = structure(*in, {as.pose, {{{}, as.sides * 0.5f, false}}});
  }
  if (!made) return {};
  names[made] = as.name, hang(made);
  if (form) guises[made] = {*form, as.sides, as.surface, as.model, as.mesh};
  if (instead) {
    for (auto& [node, thing] : authored.things)
      if (thing == instead) thing = made;
    for (auto& [thing, on] : hung)
      if (on == instead) on = made;
    remove(instead);
  }
  return made;
}

std::shared_ptr<const Glb> Simulation::World::model(const std::string& file, std::string& error) const {
  if (const auto it = models.find(file); it != models.end()) return it->second;
  auto is = readGlb(file, error);
  if (is) models[file] = is;
  return is;
}

std::shared_ptr<const Glb> Simulation::model(const std::string& file, std::string& error) const { return world_->model(file, error); }
void Simulation::cameFrom(Simulation& before) { world_->authored = std::move(before.world_->authored), world_->serial = before.world_->serial, world_->laptop = std::move(before.world_->laptop); }
bool Simulation::scripted() const { return !world_->scripts.empty(); }
std::optional<Item> Simulation::item(EntityId id) const { return world_->item(id); }
EntityId Simulation::arrange(const Item& item, EntityId instead) { return world_->arrange(item, instead); }

}  // namespace forge
