#include <algorithm>
#include <cmath>
#include <utility>

#include "world.hpp"

namespace forge {

void Simulation::World::take(entt::entity player, entt::entity thing) {
  const Walking& walk = registry.get<Player>(player).walk;
  const Quat turn = normalized(walk.bearing().inverse() * registry.get<Loose>(thing).state.pose.turn);
  registry.emplace<Hold>(player, thing, turn);
  registry.emplace<HeldBy>(thing, player);
  rouse(thing);
  next.holds.push_back({id(thing), id(player)});
}

/// It goes on as fast as the hands went, or is thrown.
void Simulation::World::letGo(entt::entity player, bool throwing) {
  const entt::entity thing = registry.get<Hold>(player).thing;
  const Loose& loose = registry.get<Loose>(thing);
  const Walking& walk = registry.get<Player>(player).walk;
  float to[3];
  put(to, throwing ? thrown(walk, loose.mass) : walk.velocity());
  lf_loose_set_velocity(physics, loose.body, to);
  registry.remove<Hold>(player);
  registry.remove<HeldBy>(thing);
  next.holds.push_back({id(thing), {}});
}

Outcome Simulation::World::act(entt::entity player, const Lift& lift) {
  if (registry.all_of<Hold>(player)) return Outcome::HandsFull;
  const entt::entity thing = directory.find(lift.thing);
  const Loose* loose = thing == entt::null ? nullptr : registry.try_get<Loose>(thing);
  if (!loose) return Outcome::NoSuchThing;
  if (registry.all_of<HeldBy>(thing)) return Outcome::Taken;
  if (loose->mass * settings.gravity > kStrength) return Outcome::TooHeavy;
  const Walking& walk = registry.get<Player>(player).walk;
  if (length(loose->middle - walk.head()) > kArmsReach + loose->reach) return Outcome::TooFar;
  take(player, thing);
  return Outcome::Done;
}

Outcome Simulation::World::act(entt::entity player, const LetGo& how) {
  if (!registry.all_of<Hold>(player)) return Outcome::HandsEmpty;
  letGo(player, how.throwing);
  return Outcome::Done;
}

Outcome Simulation::World::act(entt::entity player, const Switch& how) {
  Machine* machine = find<Machine>(how.machine);
  if (!machine || !registry.any_of<Turbine, Lamp>(directory.find(how.machine))) return Outcome::NoSuchThing;
  // It is a machine's middle that is known, and it is some metres large.
  if (length(machine->at - registry.get<Player>(player).walk.head()) > kArmsReach + 2) return Outcome::TooFar;
  if (machine->state.on != how.on) {
    machine->state.on = how.on;
    pipesChanged = true;
  }
  return Outcome::Done;
}

void Simulation::World::answer(const Request& request) {
  const entt::entity e = directory.find(request.player);
  Player* player = e == entt::null ? nullptr : registry.try_get<Player>(e);
  if (!player || request.id == 0) {
    next.results.push_back({request.player, request.id, Outcome::NoSuchPlayer, tick});
    return;
  }
  Result& known = player->answers[request.id % player->answers.size()];
  if (known.request > request.id) {
    next.results.push_back({request.player, request.id, Outcome::Forgotten, tick});
    return;
  }
  if (known.request != request.id) {
    const Outcome outcome = std::visit([&](const auto& action) { return act(e, action); }, request.action);
    known = {request.player, request.id, outcome, tick};
  }
  next.results.push_back(known);
}

void Simulation::World::walk(entt::entity e) {
  Player& p = registry.get<Player>(e);
  Walking& w = p.walk;
  w.up = up(w.at());
  w.heading = across(p.input.heading, w.up);
  w.pitch = std::clamp(p.input.pitch, -1.4f, 1.3f);
  LFWalkerInput in{};
  put(in.up, w.up);
  put(in.wish, wish(w, p.input.keys));
  in.jump = std::exchange(p.jump, false);
  in.rise = (p.input.keys & kUp) != 0;
  in.sink = (p.input.keys & kDown) != 0;
  in.gravity = settings.gravity;
  if (const auto wet = water ? water->at(w.at()) : std::nullopt) {
    in.depth = float(wet->over);
    put(in.flow, wet->flow);
    // Swimming, they go where they look.
    if (w.body.swimming) {
      const float ahead = float((p.input.keys & kForward) != 0) - float((p.input.keys & kBackward) != 0);
      put(in.wish, wish(w, p.input.keys) + w.up * (ahead * std::sin(w.pitch) * kWalkSpeed));
    }
  }
  lf_walker_step(physics, &w.body, &in, kTickSeconds);
}

/// What is caught on something slips out of the hands.
void Simulation::World::strain(entt::entity e) {
  Hold* hold = registry.try_get<Hold>(e);
  if (!hold) return;
  const Loose& loose = registry.get<Loose>(hold->thing);
  const DVec3 to = hands(registry.get<Player>(e).walk, loose.reach);
  hold->strained = length(to - loose.middle) > kStrainMetres ? hold->strained + kTickSeconds : 0;
  if (hold->strained > kStrainSeconds) letGo(e, false);
}

PlayerState Simulation::World::playerState(entt::entity e) const {
  const Player& p = registry.get<Player>(e);
  PlayerState s;
  s.at = p.walk.at(), s.velocity = p.walk.velocity();
  s.up = p.walk.up, s.heading = p.walk.heading, s.pitch = p.walk.pitch;
  s.onGround = p.walk.body.on_ground != 0;
  s.swimming = p.walk.body.swimming != 0;
  if (const uint64_t tag = lf_loose_tag(physics, p.walk.body.standing)) s.standing = id(untag(tag));
  if (const Hold* hold = registry.try_get<Hold>(e)) s.holding = id(hold->thing);
  s.input = p.input.sequence;
  return s;
}

}  // namespace forge
