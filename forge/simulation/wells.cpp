// Holes into oil fields, and what stands over them.
#include <algorithm>
#include <cmath>

#include "world.hpp"

namespace forge {

namespace {
using Is = PlumbingSpec::Is;
/// Two that are this near each other are in one place, m, and a preventer
/// works on what is this near.
constexpr double kSame = 1.5, kHose = 15;
/// How far down a rig gets, and into the rock that has the oil, m.
constexpr double kDeepest = 200, kInto = 5;
}  // namespace

bool sound(const OilField& f) {
  const auto real = [](double v) { return std::isfinite(v); };
  return real(f.middle.x) && real(f.middle.y) && real(f.middle.z) && real(f.rest) && real(f.water) && real(f.first) && real(f.pressure) && real(f.pores) && f.pores >= 0 && f.oil >= 0 && f.oil <= f.pores;
}
bool sound(const Well& w) {
  const auto between = [](double v, double lo, double hi) { return v >= lo && v <= hi; };
  return between(w.bore.depth, 0, kDeepest) && between(w.bore.reach, 0, 1000) && between(w.bore.mud, Bore::kLight, Bore::kHeavy) && between(w.bore.oil, 0, 1) && between(w.bore.harm, 0, 1) && between(w.given, 0, 1e9) &&
         between(w.spilled, 0, 1e9) && std::abs(length(w.turn.turn({1, 0, 0})) - 1) < 1e-3;
}

const Geology& Simulation::World::geology(Land& in) {
  if (!in.geology) in.geology.emplace(geologySeed + in.id * 0x9e3779b9u, in.settings.planetRadius, in.settings.airless);
  return *in.geology;
}

/// Of the trap that is there: made when somebody first drills near it, and by
/// how high the ground is, or it would be too deep for anybody under a hill.
OilField* Simulation::World::fieldAt(Land& in, DVec3 place) {
  if (!in.ground) return nullptr;
  const Geology& rock = geology(in);
  const Vec3 up = in.up(place);
  const DVec3 level = place - DVec3(up) * rock.height(place);
  for (const Geology::Trap& trap : rock.near(place)) {
    if (length(level - trap.middle) > 1.5 * trap.wide) continue;
    for (OilField& f : in.fields)
      if (length(f.middle - trap.middle) < 1) return f.any() ? &f : nullptr;
    OilField& made = in.fields.emplace_back(OilField{.middle = trap.middle});
    const Vec3 there = in.up(trap.middle);
    const auto top = in.ground->along(trap.middle + DVec3(there) * 3000.0, there * -1.0f);
    const auto rest = top ? rock.reservoir(trap, rock.height(*top)) : std::nullopt;
    if (!rest) return nullptr;
    const double high = *rest + rock.bend(trap.middle), deep = rock.height(*top) - high;
    made.rest = *rest, made.water = high - trap.high / 2;
    made.pores = 600 + 2400 * trap.rich, made.oil = 0.7 * made.pores;
    made.first = made.pressure = (1.15 + 0.3 * trap.push) * 1000 * 9.81 * deep;
    return &made;
  }
  return nullptr;
}

/// How far under a place the oil begins, m, or 0.
double Simulation::World::oilUnder(Land& in, DVec3 place) {
  const OilField* field = fieldAt(in, place);
  if (!field) return 0;
  const Geology& rock = geology(in);
  const double high = field->rest + rock.bend(place), deep = rock.height(place) - high;
  return high > field->water && deep > 5 ? deep : 0;
}

entt::entity Simulation::World::wellAt(WorldId on, DVec3 place, double within) const {
  for (const auto [e, well, plumbing, is] : registry.view<Well, Plumbing, On>().each())
    if (is.on == on && length(plumbing.spec.at - place) < within) return e;
  return entt::null;
}

EntityId Simulation::World::well(Land& in, DVec3 at, const Well& is, EntityId as) {
  const EntityId made = machine(in, Plumbing{{Is::Well, at}}, at, false, as);
  if (const entt::entity e = directory.find(made); e != entt::null) registry.emplace<Well>(e, is);
  return made;
}

/// The hole, from so deep to so deep: cubes of a metre, each a little into the
/// one before.
void Simulation::World::bite(Land& in, DVec3 top, const Quat& turn, double from, double to) {
  constexpr double kWide = 1, kNext = 0.8;
  if (!in.ground) return;
  for (int k = int(std::floor((from - kWide) / kNext)) + 1; k * kNext + kWide <= to; ++k)
    in.cuts.push_back({.at = top - DVec3(in.up(top)) * (k * kNext + kWide / 2), .radius = float(kWide / 2), .on = in.id, .shape = Cut::Shape::Box, .keep = true, .turn = turn});
}

/// What it brought up so far. Oil is where the fields are, which the layers
/// know nothing of.
void Simulation::World::logCore(Land& in, DVec3 at, Drill& drill) {
  geology(in).log(at, drill.oil > 0 ? std::min(drill.depth, drill.oil) : drill.depth, drill.beds);
  if (drill.oil <= 0 || drill.depth <= drill.oil) return;
  if (drill.beds.empty() || drill.beds.back().is != Rock::Oil) drill.beds.push_back({Rock::Oil, 0});
  drill.beds.back().to = float(drill.depth);
}

void Simulation::World::drill(double seconds) {
  /// m/s, and how far down it can.
  constexpr double kSpeed = 0.5, kFar = 150;
  for (const auto [e, drill, plumbing, machine] : registry.view<Drill, Plumbing, Machine>().each()) {
    const Motor* motor = registry.try_get<Motor>(e);
    // It has no mud to hold oil back with, and stops when it smells it.
    const double end = drill.oil > 0 ? std::min(kFar, drill.oil + 1) : kFar;
    if (!machine.state.on || drill.depth >= end || (motor && motor->speed < 0.9)) continue;
    const double before = std::exchange(drill.depth, std::min(drill.depth + kSpeed * seconds, end));
    Land& in = on(e);
    bite(in, plumbing.spec.at, drill.turn, before, drill.depth);
    logCore(in, plumbing.spec.at, drill);
    machine.state.head = float(std::round(drill.depth * 10) / 10);
    if (drill.depth >= end) machine.state.on = false;
  }
}

/// All of them always, however far anybody is.
void Simulation::World::runWells(double seconds) {
  constexpr double kSpeed = 0.5;
  struct Over {
    entt::entity rig = entt::null, head = entt::null, preventer = entt::null;
  };
  std::map<entt::entity, Over> over;
  const auto view = registry.view<Plumbing, Machine, On>();
  std::vector<std::pair<entt::entity, double>> starts;
  for (const auto [e, plumbing, machine, is] : view.each()) {
    if (plumbing.spec.is != Is::Rig) continue;
    const Motor* motor = registry.try_get<Motor>(e);
    if (machine.state.on && (!motor || motor->speed >= 0.9) && wellAt(is.on, plumbing.spec.at, kSame) == entt::null) starts.push_back({e, 0});
  }
  for (const auto& [e, none] : starts) {
    const DVec3 at = registry.get<Plumbing>(e).spec.at;
    Land& in = on(e);
    const Construct::Part* part = find(registry.get<Machine>(e).part);
    Well made;
    made.bore.reach = oilUnder(in, at);
    if (part) made.turn = constructs.at(registry.get<Machine>(e).part.construct).grid.turnOf(part->piece);
    well(in, at, made);
  }
  if (registry.storage<Well>().empty()) return;
  for (const auto [e, plumbing, machine, is] : view.each()) {
    const Is what = plumbing.spec.is;
    if (what != Is::Rig && what != Is::Wellhead) continue;
    if (const entt::entity w = wellAt(is.on, plumbing.spec.at, kSame); w != entt::null) (what == Is::Rig ? over[w].rig : over[w].head) = e;
  }
  for (const auto [e, plumbing, machine, is] : view.each()) {
    if (plumbing.spec.is != Is::Preventer) continue;
    // One that is shut goes before one that is not.
    if (const entt::entity w = wellAt(is.on, plumbing.spec.at, kHose); w != entt::null && (over[w].preventer == entt::null || !machine.state.on)) over[w].preventer = e;
  }

  const auto fine = [](double v, double by) { return float(std::round(v * by) / by); };
  for (const auto [e, well, plumbing, machine] : registry.view<Well, Plumbing, Machine>().each()) {
    Land& in = on(e);
    const Over& has = over[e];
    const DVec3 at = plumbing.spec.at;
    const bool shut = has.preventer != entt::null && !registry.get<Machine>(has.preventer).state.on;
    Bore::Top top;
    if (has.head != entt::null) top.open = registry.get<Machine>(has.head).state.open, top.lets = true, top.most = takes.contains(has.head) ? takes.at(has.head) : 0;
    if (shut) top.open = 0;
    if (has.rig != entt::null) {
      const Motor* motor = registry.try_get<Motor>(has.rig);
      const MachineState& rig = registry.get<Machine>(has.rig).state;
      top.pumps = rig.on && (!motor || motor->speed >= 0.9);
      top.mud = Bore::kLight + (Bore::kHeavy - Bore::kLight) * double(rig.open);
      // Nothing turns in a hole that is shut.
      const double end = well.bore.reach > 0 ? well.bore.reach + kInto : kDeepest;
      if (top.pumps && !shut && well.bore.depth < end) {
        const double before = std::exchange(well.bore.depth, std::min(well.bore.depth + kSpeed * seconds, end));
        bite(in, at, well.turn, before, well.bore.depth);
      }
    }
    const Bore::Out out = well.bore.run(well.bore.open() ? fieldAt(in, at) : nullptr, top, seconds);
    const bool kept = has.head != entt::null;
    (kept ? well.given : well.spilled) += out.oil * seconds;
    if (kept) flows[has.head] = out.oil * seconds;
    const auto say = [&](MachineState& s) { s.flow = fine(out.flow, 1e4), s.pressure = fine(out.pressure / 1e5, 10); };
    say(machine.state);
    machine.state.head = fine(well.bore.depth, 10), machine.state.on = !kept && out.oil > 0, machine.state.level = fine(well.spilled, 10);
    if (has.rig != entt::null) {
      MachineState& s = registry.get<Machine>(has.rig).state;
      say(s), s.head = machine.state.head;
    }
    if (kept) {
      MachineState& s = registry.get<Machine>(has.head).state;
      say(s), s.head = fine(well.given, 100);
    }
  }
}

std::vector<OilSpot> Simulation::World::prospect(WorldId where, DVec3 round) {
  std::vector<OilSpot> out;
  if (where >= lands.size()) return out;
  Land& in = *lands[where];
  for (const Geology::Trap& trap : geology(in).near(round)) {
    const Vec3 up = in.up(trap.middle);
    const auto top = in.ground ? in.ground->along(trap.middle + DVec3(up) * 3000.0, up * -1.0f) : std::nullopt;
    if (!top) continue;
    const OilField* f = fieldAt(in, *top);
    out.push_back({*top, trap.wide, oilUnder(in, *top), f ? f->pressure : 0, f ? f->oil : 0});
  }
  std::ranges::sort(out, {}, [&](const OilSpot& s) { return length(s.at - round); });
  return out;
}

}  // namespace forge
