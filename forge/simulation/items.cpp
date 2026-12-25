// What somebody who builds a scene puts down and takes in hand: boxes, loose
// or fixed, and ships. By name, as the editor has them.
#include <algorithm>
#include <cmath>

#include "world.hpp"

namespace forge {

std::optional<Vec3> sidesOf(const std::vector<Vec3>& hull) {
  if (hull.size() != 8) return std::nullopt;
  const Vec3 half{std::abs(hull[0].x), std::abs(hull[0].y), std::abs(hull[0].z)};
  for (const Vec3& p : hull)
    if (length(Vec3{std::abs(p.x), std::abs(p.y), std::abs(p.z)} - half) > 1e-5f) return std::nullopt;
  return half * 2;
}

std::optional<Item> Simulation::World::item(EntityId id) const {
  const entt::entity e = directory.find(id);
  if (e == entt::null) return std::nullopt;
  Item out;
  out.on = registry.get<On>(e).on;
  if (const auto it = names.find(id); it != names.end()) out.name = it->second;
  if (const Loose* loose = registry.try_get<Loose>(e)) {
    out.pose = loose->state.pose, out.density = loose->spec.density;
    if (loose->isShip) return out.is = Item::Is::Ship, out;
    const auto sides = sidesOf(loose->spec.hull);
    if (!sides) return std::nullopt;
    return out.sides = *sides, out;
  }
  const Structure* built = registry.try_get<Structure>(e);
  if (!built || built->blocks.size() != 1 || registry.all_of<Pieces>(e) || length(built->blocks[0].middle) > 0) return std::nullopt;
  out.pose = built->pose, out.sides = built->blocks[0].half * 2.0f, out.density = 0;
  return out;
}

EntityId Simulation::World::arrange(const Item& as, EntityId instead) {
  Land* in = land(as.on);
  const Vec3 s = as.sides;
  const auto good = [](double v) { return std::isfinite(v) && std::abs(v) < 1e7; };
  if (!in || !good(as.pose.at.x) || !good(as.pose.at.y) || !good(as.pose.at.z) || !(as.density >= 0 && as.density <= 30000)) return {};
  if (as.is == Item::Is::Box && !(std::min({s.x, s.y, s.z}) >= 0.01f && std::max({s.x, s.y, s.z}) <= 10000)) return {};
  if (as.is == Item::Is::Ship && as.density == 0) return {};
  if (const auto old = instead ? item(instead) : std::nullopt) {
    const entt::entity e = directory.find(instead);
    if (old->is == as.is && old->density == as.density && old->on == as.on && (as.is == Item::Is::Ship || length(old->sides - as.sides) < 1e-5f)) {
      names[instead] = as.name;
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
  if (as.is == Item::Is::Ship) {
    made = ship(*in, {.pose = as.pose, .density = as.density});
  } else if (as.density > 0) {
    LooseSpec spec = LooseSpec::box(as.sides, as.density, as.pose.at);
    spec.pose.turn = as.pose.turn;
    made = loose(*in, spec);
  } else {
    made = structure(*in, {as.pose, {{{}, as.sides * 0.5f, false}}});
  }
  if (!made) return {};
  names[made] = as.name;
  if (instead) {
    for (auto& [node, thing] : authored.things)
      if (thing == instead) thing = made;
    remove(instead);
  }
  return made;
}

std::optional<Item> Simulation::item(EntityId id) const { return world_->item(id); }
EntityId Simulation::arrange(const Item& item, EntityId instead) { return world_->arrange(item, instead); }

}  // namespace forge
