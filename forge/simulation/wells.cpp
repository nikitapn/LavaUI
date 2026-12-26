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
  return real(f.middle.x) && real(f.middle.y) && real(f.middle.z) && real(f.rest) && real(f.water) && real(f.first) && real(f.pressure) && real(f.pores) && f.pores >= 0 && f.oil >= 0 && f.oil <= f.pores &&
         real(f.flood) && f.flood >= 0 && real(f.pushed) && f.pushed >= 0 && f.swept > 0 && f.swept <= 1;
}
bool sound(const Well& w) {
  const auto between = [](double v, double lo, double hi) { return v >= lo && v <= hi; };
  return between(w.bore.depth, 0, kDeepest) && between(w.bore.reach, 0, 1000) && between(w.bore.mud, Bore::kLight, Bore::kHeavy) && between(w.bore.oil, 0, 1) && between(w.bore.harm, 0, 1) && between(w.given, 0, 1e9) && between(w.put, 0, 1e9) && w.soiled.size() <= Well::kMostSoiled && w.fire.size() <= w.soiled.size() && std::ranges::all_of(w.fire, [](Well::Fire f) { return f <= Well::Fire::Gone; }) &&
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

bool Simulation::World::cased(WorldId on, DVec3 place) const { return wellAt(on, place, kSame) != entt::null; }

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
  survey(in, at);
  geology(in).log(at, drill.oil > 0 ? std::min(drill.depth, drill.oil) : drill.depth, drill.beds, [&](DVec3 p) -> std::optional<Rock> {
    for (const Lode& l : in.veins)
      if (l.is.share(p) >= 0.5) return l.is.is;
    return std::nullopt;
  });
  if (drill.oil <= 0 || drill.depth <= drill.oil) return;
  if (drill.beds.empty() || drill.beds.back().is != Rock::Oil) drill.beds.push_back({Rock::Oil, 0});
  drill.beds.back().to = float(drill.depth);
}

void Simulation::World::drill(double seconds) {
  /// m/s, and how far down it can.
  constexpr double kSpeed = PartDef::kExplores, kFar = 150;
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

double Simulation::World::wetOf(entt::entity head) {
  Land& in = on(head);
  const DVec3 at = registry.get<Plumbing>(head).spec.at;
  const entt::entity w = wellAt(in.id, at, kSame);
  const OilField* field = w == entt::null || !registry.get<Well>(w).bore.open() ? nullptr : fieldAt(in, at);
  return field ? field->wet() : 0;
}

/// Water makes more of it.
void Simulation::World::mixMud() {
  for (const auto [e, wet, mud, plumbing, machine] : registry.view<Sump, OilIn, Plumbing, Machine>().each()) {
    if (plumbing.spec.is != Is::MudTank) continue;
    const double goes = std::min(wet.held, mud.holds - mud.held);
    mud.held += goes, wet.held -= goes;
    machine.state.level = float(std::round(mud.held / mud.holds * 1e3) / 1e3), machine.state.flow = 0, machine.state.on = false;
  }
}

/// The rock that the mud brought up, at the end of the belt: a heap that grows
/// as wide as it has to.
void Simulation::World::heap(Land& in, entt::entity tank, double from, double to) {
  constexpr double kEach = 0.9, kSteep = 0.62;
  const Machine& machine = registry.get<Machine>(tank);
  const Construct::Part* part = find(machine.part);
  if (!in.ground || !part) return;
  const Quat turn = constructs.at(machine.part.construct).grid.turnOf(part->piece);
  const DVec3 middle = registry.get<Plumbing>(tank).spec.at;
  const Vec3 up = in.up(middle), out = turn.turn({1, 0, 0}), side = turn.turn({0, 0, 1});
  for (int k = int(std::floor(from / kEach)) + 1; k * kEach <= to; ++k) {
    // Where it falls it slides on, until no place near is lower by more than
    // it is farther out: that is a cone.
    const double wide = 1 + 0.95 * std::cbrt(double(k));
    std::optional<DVec3> best;
    double least = 1e30;
    for (int i = 0; i < 14; ++i) {
      const double far = wide * std::sqrt((i + 0.5) / 14), a = (k * 5 + i) * 2.39996;
      const DVec3 over = middle + DVec3(out) * (5.2 + wide * 0.55 + far * std::cos(a)) + DVec3(side) * (far * std::sin(a));
      const auto lies = in.ground->along(over + DVec3(up) * 15.0, up * -1.0f);
      if (!lies) continue;
      if (const double high = dot(*lies - middle, DVec3(up)) + far * kSteep; high < least) least = high, best = *lies;
    }
    if (best) in.cuts.push_back({.at = *best - DVec3(up) * 0.55, .radius = 1.05f, .add = true, .on = in.id, .material = 2, .keep = true});
  }
}

/// Where one of the places round a well is that oil soaks into.
std::optional<DVec3> Simulation::World::soiledAt(const Land& in, DVec3 at, const std::array<int, 2>& c) const {
  constexpr double kApart = 1.5;
  if (!in.ground || (!c[0] && !c[1])) return at;
  const Vec3 up = in.up(at), side = normalized(cross(std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}, up)), front = cross(up, side);
  // Not in rows.
  const double x = c[0] + 0.3 * std::sin(c[0] * 12.9898 + c[1] * 78.233), y = c[1] + 0.3 * std::sin(c[0] * 39.346 + c[1] * 11.135);
  const DVec3 over = at + DVec3(side) * (x * kApart) + DVec3(front) * (y * kApart);
  const Vec3 rise = in.up(over);
  return in.ground->along(over + DVec3(rise) * 100.0, rise * -1.0f);
}

/// Oil runs to where the ground is lowest of all that it reached, and stands
/// round the well as well. Every place soaks up its share.
void Simulation::World::spill(Land& in, entt::entity e) {
  constexpr double kSoaks = 0.05;
  Well& well = registry.get<Well>(e);
  const size_t wants = std::min(size_t(well.spilled / kSoaks) + 1, Well::kMostSoiled);
  if (well.soiled.size() >= wants || !in.ground) return;
  Slick& slick = registry.get_or_emplace<Slick>(e);
  const DVec3 at = registry.get<Plumbing>(e).spec.at;
  const std::set<std::array<int, 2>> have(well.soiled.begin(), well.soiled.end());
  const auto place = [&](const std::array<int, 2>& c) { return soiledAt(in, at, c); };
  const auto high = [&](DVec3 p) { return in.settings.planetRadius > 0 ? length(p) : p.y; };
  const auto look = [&](const std::array<int, 2>& c) {
    for (int k = 0; k < 9; ++k) {
      const std::array<int, 2> next{c[0] + k / 3 - 1, c[1] + k % 3 - 1};
      if (have.contains(next) || slick.edge.contains(next) || std::abs(next[0]) > 2000 || std::abs(next[1]) > 2000) continue;
      if (const auto p = place(next)) slick.edge[next] = high(*p) + 0.05 * length(*p - at);
    }
  };
  for (; slick.known < well.soiled.size(); ++slick.known) look(well.soiled[slick.known]);
  std::array<int, 2> to{};
  if (!well.soiled.empty()) {
    if (slick.edge.empty()) return;
    // Two run on for one that makes the pool wider.
    const bool pool = well.soiled.size() % 3 == 0;
    const auto best = std::ranges::min_element(slick.edge, {}, [&](const auto& s) { return pool ? std::hypot(s.first[0], s.first[1]) + std::max(0.0, s.second - high(at)) * 4 : s.second; });
    to = best->first;
    slick.edge.erase(best);
  }
  well.soiled.push_back(to);
  const auto p = place(to);
  if (!p) return;
  const float wide = well.soiled.size() == 1 ? 2.4f : 1.35f + 0.35f * float(std::sin(to[0] * 3.1 + to[1] * 5.7));
  in.cuts.push_back({.at = *p, .radius = wide, .on = in.id, .material = 5, .paint = true, .keep = true});
}

/// All of them always, however far anybody is.
void Simulation::World::runWells(double seconds) {
  /// How fast a rig drills, m/s, how far without mud, m, and the mud that a
  /// metre of hole takes, m3.
  constexpr double kSpeed = PartDef::kDrills, kDry = 3, kFills = 0.06;
  struct Over {
    entt::entity rig = entt::null, head = entt::null, preventer = entt::null, injector = entt::null, mud = entt::null;
  };
  mixMud();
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
    if (what != Is::Rig && what != Is::Wellhead && what != Is::Injector) continue;
    if (const entt::entity w = wellAt(is.on, plumbing.spec.at, kSame); w != entt::null) (what == Is::Rig ? over[w].rig : what == Is::Injector ? over[w].injector : over[w].head) = e;
  }
  for (const auto [e, plumbing, machine, is] : view.each()) {
    if (plumbing.spec.is == Is::MudTank)
      if (const entt::entity w = wellAt(is.on, plumbing.spec.at, kHose); w != entt::null && (over[w].mud == entt::null || registry.get<OilIn>(over[w].mud).held <= 0)) over[w].mud = e;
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
      const bool turns = rig.on && (!motor || motor->speed >= 0.9);
      OilIn* mud = has.mud == entt::null ? nullptr : &registry.get<OilIn>(has.mud);
      top.pumps = turns && mud && mud->held > 0;
      top.mud = Bore::kLight + (Bore::kHeavy - Bore::kLight) * double(rig.open);
      // Nothing turns in a hole that is shut. Without mud the rock stays in it,
      // and soon the bit is stuck.
      const double end = top.pumps ? (well.bore.reach > 0 ? well.bore.reach + kInto : kDeepest) : kDry;
      if (turns && !shut && well.bore.depth < end) {
        const double before = std::exchange(well.bore.depth, std::min(well.bore.depth + kSpeed * seconds, end));
        bite(in, at, well.turn, before, well.bore.depth);
        if (top.pumps) {
          mud->held = std::max(0.0, mud->held - (well.bore.depth - before) * kFills);
          heap(in, has.mud, before, well.bore.depth);
          MachineState& tank = registry.get<Machine>(has.mud).state;
          tank.on = true, tank.flow = float(kSpeed);
        }
      } else if (turns && !shut && !top.pumps && well.bore.depth < (well.bore.reach > 0 ? well.bore.reach + kInto : kDeepest)) {
        registry.get<Machine>(has.rig).state.on = false;
      }
    }
    double pressed = 0;
    if (has.injector != entt::null) {
      top.open = 0;
      Sump& wet = registry.get<Sump>(has.injector);
      const MachineState& s = registry.get<Machine>(has.injector).state;
      if (OilField* field = well.bore.open() ? fieldAt(in, at) : nullptr; field && !shut && wet.held > 0) {
        // By how far it is to the nearest well that takes: close by it finds
        // the short way.
        double far = 80;
        for (const auto [h, head, on2] : registry.view<Plumbing, On>().each())
          if (head.spec.is == Is::Wellhead && on2.on == in.id && fieldAt(in, head.spec.at) == field) far = std::min(far, length(head.spec.at - at));
        pressed = well.bore.inject(*field, double(wet.level) * Bore::kStandpipe * 9810, double(s.open), std::max(far / 80, 0.25), wet.held, seconds);
        wet.held -= pressed, well.put += pressed;
      }
    }
    const Bore::Out out = well.bore.run(well.bore.open() ? fieldAt(in, at) : nullptr, top, seconds);
    const bool kept = has.head != entt::null || has.injector != entt::null;
    // What burns as it comes up soils nothing.
    const bool burns = !kept && torch(e);
    if (!burns) (kept ? well.given : well.spilled) += out.oil * seconds;
    if (has.head != entt::null) flows[has.head] = (out.oil + out.water) * seconds, waters[has.head] = out.water * seconds;
    if (!kept && !burns && out.oil > 0) spill(in, e);
    const auto say = [&](MachineState& s) { s.flow = fine(out.flow, 1e4), s.pressure = fine(out.pressure / 1e5, 10); };
    say(machine.state);
    machine.state.head = fine(well.bore.depth, 10), machine.state.on = !kept && out.oil > 0, machine.state.level = fine(well.spilled, 10);
    if (has.rig != entt::null) {
      MachineState& s = registry.get<Machine>(has.rig).state;
      say(s), s.head = machine.state.head;
    }
    if (has.head != entt::null) {
      MachineState& s = registry.get<Machine>(has.head).state;
      say(s), s.head = fine(well.given, 100), s.level = fine(out.oil + out.water > 0 ? out.water / (out.oil + out.water) : 0, 1000);
    }
    if (has.injector != entt::null) {
      MachineState& s = registry.get<Machine>(has.injector).state;
      s.flow = fine(pressed / seconds, 1e4), s.head = fine(well.put, 100);
      s.pressure = fine(double(registry.get<Sump>(has.injector).level) * Bore::kStandpipe * 0.0981, 10);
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
