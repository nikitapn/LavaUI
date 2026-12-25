#include <algorithm>

#include "flying.hpp"
#include "world.hpp"

namespace forge {

LooseState looseState(const LFLoose& s, WorldId on) {
  return {{vec(s.position), {s.rotation[0], s.rotation[1], s.rotation[2], s.rotation[3]}}, vec(s.velocity), vec(s.spin), s.awake == 0, on, {}};
}

/// From here on the solver has it, until it lies still.
void Simulation::World::rouse(entt::entity thing) {
  if (registry.all_of<Awake>(thing)) return;
  registry.emplace<Awake>(thing);
  Land& in = on(thing);
  if (const Pinned* pinned = registry.try_get<Pinned>(thing)) {
    in.ground->unpin(pinned->at, pinned->reach);
    registry.remove<Pinned>(thing);
  }
  lf_loose_wake(in.physics, registry.get<Loose>(thing).body);
}

void Simulation::World::rest(entt::entity thing) {
  registry.remove<Awake>(thing);
  Land& in = on(thing);
  if (!in.ground || registry.all_of<Pinned>(thing)) return;
  const Loose& loose = registry.get<Loose>(thing);
  const Pinned pinned{loose.middle, loose.reach + 0.1};
  in.ground->pin(pinned.at, pinned.reach);
  registry.emplace<Pinned>(thing, pinned);
}

std::vector<entt::entity> Simulation::World::touching(const Land& in, const Ground::Box& box) {
  double lo[3], hi[3];
  put(lo, box.lo), put(hi, box.hi);
  std::vector<uint64_t> tags(64);
  const uint32_t n = lf_loose_touching(in.physics, lo, hi, tags.data(), uint32_t(tags.size()));
  tags.resize(n);
  if (n > 64) lf_loose_touching(in.physics, lo, hi, tags.data(), n);
  std::vector<entt::entity> out;
  for (const uint64_t tag : tags) out.push_back(untag(tag));
  return out;
}

void Simulation::World::rouseIn(const Land& in, const Ground::Box& box) {
  for (const entt::entity e : touching(in, box)) rouse(e);
}

/// Makes the ground solid round everybody and whatever moves.
void Simulation::World::surround() {
  for (auto& in : lands) in->anchors.clear();
  for (const entt::entity e : players) {
    if (registry.all_of<Aboard>(e)) continue;
    const Walking& w = registry.get<Player>(e).walk;
    on(e).anchors.push_back({w.at() + DVec3(w.up * 0.9f), 2 + length(w.velocity()) * 2 * kTickSeconds, 8});
  }
  for (const auto [e, loose, on] : registry.view<Loose, On, Awake>().each()) {
    if (const Ship* ship = registry.try_get<Ship>(e); ship && !needsGround(ship->flight)) continue;
    const double near = loose.reach + 0.6, speed = length(loose.state.velocity);
    lands[on.on]->anchors.push_back({loose.middle, near + speed * 2 * kTickSeconds, near + std::min(speed * 0.5, 8.0)});
  }
  for (auto& in : lands)
    if (in->ground) work.blocksMade += in->ground->surround(in->anchors, tick);
}

void Simulation::World::pull() {
  for (auto& in : lands) in->pulls.clear();
  for (auto [e, loose, on] : registry.view<Loose, On, Awake>().each()) {
    Land& in = *lands[on.on];
    LFPull& p = in.pulls.emplace_back();
    p = {};
    p.body = loose.body;
    const Vec3 up = in.up(loose.middle);
    put(p.gravity, up * -in.settings.gravity);
    std::tie(loose.sea, loose.flow) = sea(in, loose);
    if (loose.sea > -loose.reach) {
      p.wet = 1;
      put(p.surface, loose.middle + DVec3(up) * double(loose.sea));
      put(p.flow, loose.flow);
    }
    if (const HeldBy* held = registry.try_get<HeldBy>(e)) {
      const Walking& w = registry.get<Player>(held->player).walk;
      p.carried = 1;
      put(p.hands, hands(w, loose.reach));
      put(p.turn, normalized(w.bearing() * registry.get<Hold>(held->player).turn));
    }
    if (const Ship* ship = registry.try_get<Ship>(e); ship && ship->flight.engines) {
      p.driven = 1, p.eager = kEager;
      put(p.velocity, ship->flight.wish), put(p.turn, ship->flight.turn);
    }
    ++work.pulled;
  }
}

/// Takes in what the solver moved, and nothing else.
void Simulation::World::settle(Land& in) {
  moved.resize(std::max<size_t>(moved.capacity(), 64));
  uint32_t n = lf_physics_moved(in.physics, moved.data(), uint32_t(moved.size()));
  if (n > moved.size()) {
    moved.resize(n);
    n = lf_physics_moved(in.physics, moved.data(), n);
  }
  work.moved += n;
  for (uint32_t i = 0; i < n; ++i) {
    const entt::entity e = untag(moved[i].tag);
    Loose& loose = registry.get<Loose>(e);
    loose.state = looseState(moved[i].state, in.id);
    loose.middle = vec(moved[i].state.middle);
    // Held still it would fall asleep, and stay behind when they go on.
    // So would a ship that hangs in the air.
    const Ship* ship = registry.try_get<Ship>(e);
    if (loose.state.asleep && (registry.all_of<HeldBy>(e) || (ship && ship->flight.engines))) loose.state.asleep = false;
    if (loose.state.asleep) rest(e);
    else rouse(e);
    next.loose.push_back({id(e), loose.state});
  }
}

}  // namespace forge
