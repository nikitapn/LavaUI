#include <algorithm>
#include <cmath>
#include <utility>

#include "flying.hpp"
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
  lf_loose_set_velocity(on(player).physics, loose.body, to);
  registry.remove<Hold>(player);
  registry.remove<HeldBy>(thing);
  next.holds.push_back({id(thing), {}});
}

Outcome Simulation::World::act(entt::entity player, const Lift& lift) {
  if (registry.all_of<Hold>(player)) return Outcome::HandsFull;
  if (registry.all_of<Aboard>(player)) return Outcome::Aloft;
  const entt::entity thing = directory.find(lift.thing);
  const Loose* loose = thing == entt::null ? nullptr : registry.try_get<Loose>(thing);
  if (!loose) return Outcome::NoSuchThing;
  if (registry.get<On>(thing).on != registry.get<On>(player).on) return Outcome::TooFar;
  if (registry.all_of<HeldBy>(thing)) return Outcome::Taken;
  if (registry.all_of<Aboard>(thing)) return Outcome::Aloft;
  if (loose->isShip || loose->mass * on(player).settings.gravity > kStrength) return Outcome::TooHeavy;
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
  const Machine* machine = find<Machine>(how.machine);
  if (!machine) return Outcome::NoSuchThing;
  // It is a machine's middle that is known, and it is some metres large.
  if (registry.get<On>(directory.find(how.machine)).on != registry.get<On>(player).on || !within(player, machine->at, kArmsReach + 2 + wide(*machine))) return Outcome::TooFar;
  return flip(how);
}

Outcome Simulation::World::flip(const Switch& how) {
  Machine* machine = find<Machine>(how.machine);
  const entt::entity e = directory.find(how.machine);
  const Plumbing* plumbing = machine ? registry.try_get<Plumbing>(e) : nullptr;
  if (!machine || registry.any_of<Controller, Touchscreen>(e) || !(registry.any_of<Turbine, Lamp, Generator, Battery, Panel>(e) || (plumbing && (plumbing->spec.is == PlumbingSpec::Is::Pump || plumbing->spec.is == PlumbingSpec::Is::Drill || plumbing->spec.is == PlumbingSpec::Is::Rig || plumbing->spec.is == PlumbingSpec::Is::WaterWell || plumbing->spec.is == PlumbingSpec::Is::Thumper || plumbing->spec.is == PlumbingSpec::Is::Preventer)))) return Outcome::NoSuchThing;
  if (std::exchange(machine->state.on, how.on) != how.on) on(e).pipesChanged = true;
  return Outcome::Done;
}

/// How far a large one goes past the metre or so of most, m.
double Simulation::World::wide(const Machine& m) const {
  const Construct::Part* part = m.part.construct ? find(m.part) : nullptr;
  if (!part) return 0;
  const Vec3 half = metres(Grid{}, part->def->bounds).second;
  return std::max(0.0, double(std::max(half.x, half.z)) - 1);
}

bool Simulation::World::within(entt::entity player, DVec3 at, double far) const {
  return length(at - registry.get<Player>(player).walk.head()) <= far;
}

Outcome Simulation::World::act(entt::entity player, const Set& how) {
  const Machine* machine = find<Machine>(how.machine);
  if (!machine) return Outcome::NoSuchThing;
  if (registry.get<On>(directory.find(how.machine)).on != registry.get<On>(player).on || !within(player, machine->at, kArmsReach + 2 + wide(*machine))) return Outcome::TooFar;
  return set(how.machine, how.open);
}

Outcome Simulation::World::act(entt::entity player, const Program& how) {
  const Machine* machine = find<Machine>(how.machine);
  if (!machine) return Outcome::NoSuchThing;
  if (registry.get<On>(directory.find(how.machine)).on != registry.get<On>(player).on || !within(player, machine->at, kArmsReach + 2 + wide(*machine))) return Outcome::TooFar;
  return program(how);
}

Outcome Simulation::World::act(entt::entity player, const Press& how) {
  const Machine* machine = find<Machine>(how.machine);
  if (!machine) return Outcome::NoSuchThing;
  if (registry.get<On>(directory.find(how.machine)).on != registry.get<On>(player).on || !within(player, machine->at, kArmsReach + 2 + wide(*machine))) return Outcome::TooFar;
  return press(how);
}

Outcome Simulation::World::act(entt::entity player, const Design& how) {
  const Machine* machine = find<Machine>(how.machine);
  if (!machine) return Outcome::NoSuchThing;
  if (registry.get<On>(directory.find(how.machine)).on != registry.get<On>(player).on || !within(player, machine->at, kArmsReach + 2 + wide(*machine))) return Outcome::TooFar;
  return design(how);
}

Outcome Simulation::World::act(entt::entity player, const Draw& how) {
  // In their hands, wherever they are.
  if (!how.board) return draw(on(player), how.sheet, how.edit);
  const Machine* machine = find<Machine>(how.board);
  if (!machine) return Outcome::NoSuchThing;
  if (registry.get<On>(directory.find(how.board)).on != registry.get<On>(player).on || !within(player, machine->at, kArmsReach + 2 + wide(*machine))) return Outcome::TooFar;
  return draw(how);
}

Outcome Simulation::World::act(entt::entity player, const TakeOut& how) {
  Player& p = registry.get<Player>(player);
  const InHand was = std::exchange(p.carries, how.what);
  if (was == InHand::Receiver && how.what != was) p.hears.clear(), p.news = true;
  if (how.what == InHand::Map) sheetFor(on(player), p.walk.at(), "START");
  return Outcome::Done;
}

/// How far off something can be put up, taken down or tied, m.
constexpr double kBuildReach = 12;

/// And the other end of a pipe or a row that begins there.
constexpr double kBuildAlong = 40;

Outcome Simulation::World::act(entt::entity player, const Build& how, PartRef& made) {
  return act(player, Assemble{how.construct, how.pose, {}, {Piece{0, how.kind, how.cell, how.rot, how.material}}}, made);
}
Outcome Simulation::World::act(entt::entity player, const Assemble& how, PartRef& made) {
  const WorldId on = registry.get<On>(player).on;
  const auto known = constructs.find(how.construct);
  // One of which nothing is left can be begun again.
  if (how.construct && known == constructs.end() && !emptied.contains(how.construct)) return Outcome::NoSuchThing;
  if (known != constructs.end() && known->second.on != on) return Outcome::TooFar;
  const Grid grid = known != constructs.end() ? known->second.grid : Grid{how.pose};
  bool near = false;
  const auto reached = [&](const CellBox& bounds) {
    const auto [middle, half] = metres(grid, bounds);
    near |= within(player, grid.out(middle), kBuildReach + length(half));
    return within(player, grid.out(middle), kBuildAlong + length(half));
  };
  for (const Piece& p : how.put) {
    const PartDef* def = parts ? parts->find(p.kind) : nullptr;
    if (!def || p.rot >= Turned::kWays) return Outcome::NoSuchThing;
    if (!reached(p.on(def->bounds))) return Outcome::TooFar;
  }
  for (const uint32_t part : how.away) {
    const Construct::Part* is = find({how.construct, part});
    if (!is) return Outcome::NoSuchThing;
    if (!reached(is->bounds)) return Outcome::TooFar;
  }
  if (!near) return Outcome::TooFar;
  const Made is = build(how, on);
  made = is.part;
  return is.outcome;
}

Outcome Simulation::World::act(entt::entity player, const Unbuild& how) {
  const Construct::Part* part = find(how.part);
  if (!part) return Outcome::NoSuchThing;
  const Construct& in = constructs.at(how.part.construct);
  const auto [middle, half] = metres(in.grid, part->bounds);
  if (in.on != registry.get<On>(player).on || !within(player, in.grid.out(middle), kBuildReach + length(half))) return Outcome::TooFar;
  return unbuild(how.part);
}

Outcome Simulation::World::act(entt::entity player, const Tie& how) {
  const Machine *a = find<Machine>(how.a), *b = find<Machine>(how.b);
  if (!a || !b) return Outcome::NoSuchThing;
  // One end is in the hand, and the other is as far off as a cable is long.
  if (registry.get<On>(directory.find(how.b)).on != registry.get<On>(player).on) return Outcome::TooFar;
  if (!within(player, a->at, kBuildReach) && !within(player, b->at, kBuildReach)) return Outcome::TooFar;
  return tie(how);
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
    PartRef made;
    const Outcome outcome = std::visit([&](const auto& action) {
      if constexpr (requires { act(e, action, made); }) return act(e, action, made);
      else return act(e, action);
    }, request.action);
    known = {request.player, request.id, outcome, tick, made};
  }
  next.results.push_back(known);
}

void Simulation::World::walk(entt::entity e) {
  Player& p = registry.get<Player>(e);
  const Land& in = on(e);
  if (const Aboard* a = registry.try_get<Aboard>(e)) {
    // They only look about, and a pilot ahead.
    const Vec3 nose = registry.get<Loose>(a->ship).state.pose.turn.turn({0, 0, -1});
    p.walk.heading = across(a->helm ? nose : p.input.heading, p.walk.up);
    p.walk.pitch = a->helm ? 0 : std::clamp(p.input.pitch, -1.4f, 1.3f);
    p.jump = false;
    return;
  }
  p.yaw = p.nod = 0;
  const auto found = in.water ? in.water->at(p.walk.at()) : std::nullopt;
  p.wet = found ? std::optional(Wet{float(found->over), found->flow}) : std::nullopt;
  stepWalker(in.physics, p.walk, in.up(p.walk.at()), p.input, std::exchange(p.jump, false), in.settings.gravity, p.wet, false);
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
  if (const uint64_t tag = lf_loose_tag(on(e).physics, p.walk.body.standing)) s.standing = id(untag(tag));
  if (const Hold* hold = registry.try_get<Hold>(e)) s.holding = id(hold->thing);
  s.carries = p.carries;
  s.input = p.input.sequence;
  s.on = registry.get<On>(e).on;
  if (const Aboard* a = registry.try_get<Aboard>(e)) s.aboard = id(a->ship), s.helm = a->helm;
  return s;
}

}  // namespace forge
