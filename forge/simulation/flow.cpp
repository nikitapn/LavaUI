// Water and electricity: what they do to things, and things to them.
#include <algorithm>
#include <cmath>
#include <map>

#include "power.hpp"
#include "world.hpp"

namespace forge {

namespace {
/// Water that rose or fell by this much, m, or runs so much faster, m/s,
/// wakes what sleeps in it.
constexpr float kLap = 0.04f, kShove = 0.2f;

uint32_t edgeOf(PartRef part, EntityId turbine, int lane) {
  if (part.construct) return pipeOf(part) | (lane ? 0x4000'0000 : 0);
  return 0x2000'0000 | (turbine.index * 2 + uint32_t(lane));
}
}  // namespace

std::pair<float, Vec3> Simulation::World::sea(const Land& in, const Loose& loose) const {
  if (!in.water) return {-loose.reach, {}};
  // Asked at its lowest: what floats has its middle over the water.
  const double down = std::min(double(loose.reach), 1.2);
  const auto wet = in.water->at(loose.middle - DVec3(in.up(loose.middle)) * down);
  if (!wet) return {-loose.reach, {}};
  return {std::max(float(wet->over - down), -loose.reach), wet->flow};
}

void Simulation::World::gatherSleepers(Land& in, std::span<const Ground::Box> boxes) {
  in.lapped.clear();
  for (const Ground::Box& box : boxes)
    for (const entt::entity e : touching(in, box))
      if (!registry.all_of<Awake>(e)) in.lapped.push_back(e);
  std::ranges::sort(in.lapped);
  in.lapped.erase(std::ranges::unique(in.lapped).begin(), in.lapped.end());
  work.sleepersAsked += uint32_t(in.lapped.size());
}

void Simulation::World::rouseLapped(Land& in, bool flooded) {
  std::erase_if(in.lapped, [&](entt::entity e) {
    const Loose& loose = registry.get<Loose>(e);
    if (in.water->knows(loose.middle) != flooded) return false;
    const auto [over, flow] = sea(in, loose);
    const float was = std::max(loose.sea, -loose.reach);
    if (std::abs(over - was) <= kLap && (over <= -loose.reach || length(flow - loose.flow) <= kShove)) return false;
    rouse(e);
    return true;
  });
}

/// Where a step of the water is due, takes in the one that is out.
void Simulation::World::takeWater(Land& in) {
  if (in.water && !in.waterStopped && tick % kWaterEvery == 0) receive(in);
}

void Simulation::World::receive(Land& in) {
  std::string failure;
  switch (in.water->collect(failure)) {
    case Water::Turn::Failed:
      in.waterStopped = true;
      if (lands.size() > 1) failure = in.settings.name + ": " + failure;
      next.waterFailure += (next.waterFailure.empty() ? "" : "; ") + failure;
      return;
    case Water::Turn::Nothing:
    case Water::Turn::Late: return;
    case Water::Turn::Taken: break;
  }
  // Whoever sleeps where it moves is asked whether that changed anything.
  std::vector<Ground::Box> boxes(in.water->awake().begin(), in.water->awake().end());
  const DVec3 slack{0.25, 0.25, 0.25};
  for (Ground::Box& box : boxes) box.lo = box.lo - slack, box.hi = box.hi + slack;
  gatherSleepers(in, boxes);
  rouseLapped(in, true);
}

/// Nothing may be reading the ground, and the lakes know of what was dug before.
void Simulation::World::dig(Land& in) {
  for (Cut cut : std::exchange(in.cuts, {})) {
    // No undo puts ore back that lies about already.
    const auto ore = mine(in, cut);
    // What a drill cuts is cased, and the water stays out.
    const bool open = !cut.keep;
    const bool mined = !cut.keep && ore[0] + ore[1] > 0;
    cut.keep |= mined;
    const auto box = in.ground->cut(cut);
    next.cuts.push_back(cut);
    if (!box) continue;
    if (open) pitAt(in, cut);
    if (!cut.paint && !cut.undo && (cut.add || open)) smother(in, cut);
    rouseIn(in, *box);
    if (in.water) in.water->disturbed(), in.water->opened(*box);
    in.unfollowed = true;
    if (mined) crumble(in, cut, ore);
  }
}

/// What machines took out of the pipes since the last step, and gave.
void Simulation::World::tradeWater(Land& in) {
  for (const auto [e, wet, machine, is] : registry.view<Sump, Machine, On>().each()) {
    if (is.on != in.id || !machine.part.construct) continue;
    const uint32_t node = pipeOf(machine.part);
    const auto [moved, full] = in.water->trade(node, wet.gives ? wet.held : wet.held - wet.holds);
    wet.held -= moved, wet.level = full;
    // Water at rest looks after its pipes only now and then.
    if (std::abs(moved) > 1e-6) in.water->disturbed();
  }
}

/// Changes the ground while nothing reads it, and sends out the next step.
void Simulation::World::giveWater(Land& in) {
  if (in.water && (tick % kWaterEvery || in.water->out())) return;
  if (in.water && !in.waterStopped && in.unfollowed) {
    // A step cannot start before, nor can anything be dug.
    if (!in.water->follow()) return;
    in.unfollowed = false;
  }
  dig(in);
  if (!in.water || in.waterStopped) return;
  if (std::exchange(in.boxesChanged, false)) in.water->setSolids(solids(in)), in.unfollowed = true;
  if (in.unfollowed) {
    if (!in.water->follow()) return;
    in.unfollowed = false;
  }
  if (std::exchange(in.springsChanged, false)) {
    std::vector<LFCmsSpring> springs;
    for (const auto [e, s, on] : registry.view<Spring, On>().each())
      if (on.on == in.id) springs.push_back({float(s.at.x), float(s.at.y), float(s.at.z), s.flow});
    for (const Seep& s : in.seeps)
      if (s.flow > 0) springs.push_back({float(s.at.x), float(s.at.y), float(s.at.z), float(s.flow)});
    in.water->setSprings(springs);
  }
  for (const uint32_t tank : std::exchange(in.emptied, {})) in.water->empty(tank);
  if (std::exchange(in.pipesChanged, false)) in.water->setPipes(pipes(in));
  tradeWater(in);
  for (const auto& [at, radius] : in.pours) in.water->pour(at, radius);
  in.pours.clear();

  std::vector<DVec3>& eyes = in.eyes;
  for (const entt::entity e : in.lapped)
    if (registry.valid(e) && !registry.all_of<Awake>(e)) eyes.push_back(registry.get<Loose>(e).middle);
  for (const auto [e, p, on] : registry.view<Plumbing, On>().each())
    if (on.on == in.id && p.spec.is == PlumbingSpec::Is::Float) eyes.push_back(p.spec.at);
  if (in.around)
    for (const auto& [top, far] : in.around->tops) eyes.push_back(top);
  for (const Seep& s : in.seeps)
    if (stands(in, s) > height(in, s.at)) eyes.push_back(s.at);
  // Water that comes there puts it out.
  for (size_t i = 0; i < in.fires.size(); i += 32) eyes.push_back(in.fires[i].at);
  in.water->watch(eyes);
  in.water->share(in.sharedRound, sharedReach);
  in.water->launch();
  if (auto levels = in.water->levelsChanged()) next.levels.push_back({in.id, std::move(*levels)});
  // Lakes and rivers are slow, and a wave down a dry river takes minutes.
  if (tick % (10 * kWaterEvery) == 0) {
    const auto boxes = in.water->moved();
    if (!boxes.empty()) gatherSleepers(in, boxes), rouseLapped(in, false), in.lapped.clear();
  }
}

std::vector<LFCmsSolid> Simulation::World::solids(const Land& in) const {
  std::vector<LFCmsSolid> out;
  for (const auto [e, box, on] : registry.view<SolidBox, On>().each()) {
    if (on.on != in.id) continue;
    LFCmsSolid& s = out.emplace_back();
    put(s.centre, box.pose.at);
    put(s.axes[0], box.pose.turn.turn({1, 0, 0}));
    put(s.axes[1], box.pose.turn.turn({0, 1, 0}));
    put(s.axes[2], box.pose.turn.turn({0, 0, 1}));
    put(s.half, Vec3(box.half));
  }
  for (const auto [e, built, on] : registry.view<Structure, On>().each())
    for (const Structure::Block& b : built.blocks) {
      if (on.on != in.id || !b.stopsWater) continue;
      LFCmsSolid& s = out.emplace_back();
      put(s.centre, built.pose.at + DVec3(built.pose.turn.turn(b.middle)));
      put(s.axes[0], built.pose.turn.turn({1, 0, 0}));
      put(s.axes[1], built.pose.turn.turn({0, 1, 0}));
      put(s.axes[2], built.pose.turn.turn({0, 0, 1}));
      put(s.half, b.half);
    }
  return out;
}

Pipes Simulation::World::pipes(const Land& in) const {
  Pipes out;
  for (const auto& [number, construct] : constructs)
    if (construct.on == in.id) plumb(construct, in, out);
  for (const entt::entity e : machines) {
    const Turbine* turbine = registry.try_get<Turbine>(e);
    if (!turbine || registry.get<On>(e).on != in.id) continue;
    const TurbineSpec& t = turbine->spec;
    const EntityId id = this->id(e);
    const PartRef part = registry.get<Machine>(e).part;
    // From two columns of in.water, half the bore each, and far enough out that
    // both are clear of the wall's.
    const float far = t.size.z / 2 + 0.75f;
    for (int lane = 0; lane < 2; ++lane) {
      const uint32_t first = uint32_t(out.nodes.size());
      for (const bool outlet : {false, true}) {
        LFCmsPipeNode& n = out.nodes.emplace_back();
        n = {};
        n.id = edgeOf(part, id, lane);
        n.kind = outlet ? 3 : 2;
        put(n.pos, Vec3(t.pose.at + DVec3(t.pose.turn.turn({lane ? 0.5f : -0.5f, t.height, outlet ? far : -far}))));
        put(n.nozzle_dir, t.pose.turn.turn({0, 0, 1}));
        n.tank_area = 1;
        n.nozzle_diameter = t.bore;
      }
      LFCmsPipeEdge& edge = out.edges.emplace_back();
      edge = {};
      edge.id = edgeOf(part, id, lane);
      edge.u = first, edge.v = first + 1;
      edge.kind = 3;
      edge.length = t.size.z;
      edge.diameter = t.bore;
      edge.open_fraction = 1;
      edge.check_valve = 1;
      edge.pump_enabled = registry.get<Machine>(e).state.on;
      edge.share = 0.5;
    }
  }
  return out;
}

/// What the water gives the turbines, and where the electricity goes. The grid
/// is made anew each time from what is there, and goes on from what its
/// machines and cables remember: so anything may be built meanwhile.
void Simulation::World::electrify(double seconds) {
  /// A turbine is let on the grid when it has run so long, s.
  constexpr double kRunUp = 1.5;
  /// More than this is for the overhead lines of the high side, V.
  constexpr float kHigh = 1000;
  AcGrid grid;
  std::map<entt::entity, int> node, far;  // of a transformer its high side
  std::map<entt::entity, int> source, motor;
  std::vector<float> madeFor;  // the volts of each node, 0 for any
  const auto place = [&](float volts) { return madeFor.push_back(volts), grid.addNode(); };
  for (const entt::entity e : machines) {
    MachineState& s = registry.get<Machine>(e).state;
    Motor* const turns = registry.try_get<Motor>(e);
    if (registry.any_of<Gate, Plumbing>(e) && !turns && !registry.any_of<Pole, Generator>(e)) continue;
    const int n = node[e] = place(volts(e, 0).value_or(0));
    if (Turbine* turbine = registry.try_get<Turbine>(e)) {
      const TurbineSpec& t = turbine->spec;
      double flow = 0, falls = 0;
      for (int lane = 0; on(e).water && lane < 2; ++lane) {
        const Water::Through through = on(e).water->turbine(edgeOf(registry.get<Machine>(e).part, id(e), lane));
        flow += through.flow, falls += double(through.flow) * through.head;
      }
      s.flow = float(flow);
      s.head = float(flow > 0 ? falls / flow : 0);
      const double watts = std::min<double>(t.maxWatts, 1000 * on(e).settings.gravity * falls * t.efficiency);
      turbine->ran = watts > 1 ? std::min(turbine->ran + seconds, kRunUp) : 0;
      // Switched off it runs on with the water that is left.
      const bool runs = turbine->ran >= kRunUp - 1e-6 && (s.on || turbine->hertz > 0);
      source[e] = grid.addGenerator({.node = n, .volts = t.volts, .maxWatts = t.maxWatts, .availableWatts = runs ? watts : 0, .inertiaSeconds = 4});
      grid.resumeGenerator(source[e], turbine->gate);
    } else if (Generator* g = registry.try_get<Generator>(e)) {
      // It starts by its own battery, whatever the grid does.
      const OilIn* fuel = registry.try_get<OilIn>(e);
      const bool runs = s.on && fuel && fuel->held > 0;
      g->ran = runs ? std::min(g->ran + seconds, Generator::kRunUp) : 0;
      source[e] = grid.addGenerator({.node = n, .volts = g->volts, .maxWatts = g->maxWatts, .availableWatts = g->ran >= Generator::kRunUp - 1e-6 ? double(g->maxWatts) : 0, .inertiaSeconds = 2});
      grid.resumeGenerator(source[e], g->gate);
    } else if (const Transformer* transformer = registry.try_get<Transformer>(e)) {
      const TransformerSpec& t = transformer->spec;
      grid.addTransformer(n, far[e] = place(t.high), t.high / t.low, t.ohms);
      grid.addResistiveLoad(n, double(t.low) * t.low / t.ironWatts);
    } else if (turns) {
      const PartDef::Motor& m = turns->spec;
      motor[e] = grid.addMotor({.node = n, .volts = m.volts, .ratedWatts = m.watts, .inrushFactor = m.inrush, .spinUpSeconds = m.spinUpSeconds});
      grid.resumeMotor(motor[e], s.on, turns->ready ? 1 : turns->speed);
    } else if (registry.all_of<Lamp>(e) && (s.on || registry.all_of<Controller>(e))) {
      const LampSpec& lamp = registry.get<Lamp>(e).spec;
      grid.addResistiveLoad(n, double(lamp.volts) * lamp.volts / lamp.watts);
    }
  }
  // Poles take any volts: what a line is for, the rest of it says.
  std::vector<int> line(madeFor.size());
  for (size_t i = 0; i < line.size(); ++i) line[i] = int(i);
  const auto whole = [&](int n) {
    while (line[size_t(n)] != n) n = line[size_t(n)] = line[size_t(line[size_t(n)])];
    return n;
  };
  const auto ends = [&](const Cable& c) { return std::pair{(c.aSide ? far : node).at(c.a), (c.bSide ? far : node).at(c.b)}; };
  for (const entt::entity e : cables) {
    const auto [a, b] = ends(registry.get<Cable>(e));
    const int one = whole(a), other = whole(b);
    if (one == other) continue;
    line[size_t(other)] = one, madeFor[size_t(one)] = std::max(madeFor[size_t(one)], madeFor[size_t(other)]);
  }
  std::map<entt::entity, int> wire;
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    const auto [a, b] = ends(c);
    using Grade = AcGrid::CableGrade;
    wire[e] = grid.addCable(a, b, c.metres, madeFor[size_t(whole(a))] > kHigh ? Grade::aluminumHv() : Grade::heavyCopper());
    grid.resumeCable(wire[e], c.heat);
  }
  for (const auto& [e, g] : source) {
    const Turbine* t = registry.try_get<Turbine>(e);
    const Generator* o = registry.try_get<Generator>(e);
    if (const double hertz = t ? t->hertz : o->hertz; hertz > 0) grid.resumeIsland(node.at(e), hertz, t ? t->fault : o->fault);
  }

  grid.step(seconds);

  for (auto& in : lands) in->made = in->used = 0;
  for (const entt::entity e : machines) {
    Machine& m = registry.get<Machine>(e);
    Motor* const turns = registry.try_get<Motor>(e);
    if (const Plumbing* p = registry.try_get<Plumbing>(e)) {
      const Water* water = on(e).water.get();
      if (p->spec.is == PlumbingSpec::Is::Tank) {
        const OilIn* oil = registry.try_get<OilIn>(e);
        m.state.level = oil && oil->held > 0 ? float(std::round(oil->held / oil->holds * 1e4) / 1e4) : water ? water->tank(pipeOf(m.part)) : 0;
      }
      else if (p->spec.is == PlumbingSpec::Is::Pump || p->spec.is == PlumbingSpec::Is::Valve) m.state.flow = water ? water->turbine(pipeOf(m.part)).flow : 0;
      else if (p->spec.is == PlumbingSpec::Is::Float) {
        const auto wet = water ? water->at(p->spec.at) : std::nullopt;
        // By the centimetre: waves would tell everybody of nothing.
        m.state.level = float(wet ? std::round(std::max(wet->over, 0.0) * 100) / 100 : 0);
      }
    }
    if (registry.any_of<Gate, Plumbing>(e) && !turns && !registry.any_of<Pole, Generator>(e)) {
      if (m.state != m.told) next.machines.push_back({id(e), m.told = m.state});
      continue;
    }
    const int n = node.at(e);
    const double volts = grid.nodeVolts(n);
    // As fine as it is shown: a grid is never quite still.
    const float hertz = float(std::round(grid.nodeFrequency(n) * 100) / 100);
    if (Turbine* t = registry.try_get<Turbine>(e)) {
      const auto& made = grid.generator(source.at(e));
      t->gate = made.gate, t->hertz = grid.nodeFrequency(n), t->fault = grid.nodeFaultSeconds(n);
      if (made.tripped) {
        // Its breaker is out, and the water shut off. Somebody has to go there.
        t->ran = t->gate = t->hertz = t->fault = 0;
        if (std::exchange(m.state.on, false)) on(e).pipesChanged = true;
      }
      m.state.level = float(volts / t->spec.volts);
      m.state.watts = float(made.elecWatts);
      m.state.hertz = hertz;
      on(e).made += m.state.watts;
    } else if (Generator* g = registry.try_get<Generator>(e)) {
      /// J in a m3 of oil that become electricity, and W that it needs to turn.
      constexpr double kGives = 36e9 * 0.35, kIdles = 3000;
      const auto& made = grid.generator(source.at(e));
      g->gate = made.gate, g->hertz = grid.nodeFrequency(n), g->fault = grid.nodeFaultSeconds(n);
      if (made.tripped) g->ran = g->gate = g->hertz = g->fault = 0, m.state.on = false;
      m.state.flow = 0;
      if (g->ran > 0) {
        OilIn& fuel = registry.get<OilIn>(e);
        const double burns = std::min(fuel.held, (std::max(made.mechWatts, 0.0) + kIdles) / kGives * seconds);
        fuel.held -= burns, m.state.flow = float(std::round(burns / seconds * 1e8) / 1e8);
      }
      m.state.level = float(volts / g->volts);
      m.state.watts = float(std::round(made.mechWatts));
      m.state.hertz = hertz;
      on(e).made += m.state.watts;
    } else if (const Transformer* t = registry.try_get<Transformer>(e)) {
      m.state.level = float(volts / t->spec.low);
      m.state.watts = t->spec.ironWatts * m.state.level * m.state.level;
    } else if (registry.all_of<Pole, Plumbing>(e)) {
      // Its own business: a cable ends there for a screen alone.
    } else if (registry.all_of<Pole>(e)) {
      m.state.level = float(volts);
    } else if (turns) {
      const auto& now = grid.motor(motor.at(e));
      const double was = turns->speed;
      m.state.level = float(volts / turns->spec.volts);
      m.state.watts = float(now.watts);
      on(e).used += m.state.watts;
      // One from a file waits for the first power there is.
      turns->ready &= m.state.on && m.state.level < kEnough;
      turns->speed = turns->ready ? 0 : now.speed;
      // The water is told of a pump in steps, and of one that is there.
      if (std::floor(was * 8) != std::floor(turns->speed * 8)) on(e).pipesChanged = true;
    } else {
      const LampSpec& lamp = registry.get<Lamp>(e).spec;
      m.state.level = m.state.on || registry.all_of<Controller>(e) ? float(volts / lamp.volts) : 0;
      m.state.watts = lamp.watts * m.state.level * m.state.level;
      if (registry.all_of<Touchscreen>(e)) m.state.hertz = hertz;
      on(e).used += m.state.watts;
    }
    if (m.state != m.told) next.machines.push_back({id(e), m.told = m.state});
  }
  // What burnt through is gone, and has to be tied again.
  std::vector<EntityId> burnt;
  for (const auto& [e, w] : wire) {
    registry.get<Cable>(e).heat = grid.cable(w).heat;
    if (grid.cable(w).blown) burnt.push_back(id(e));
  }
  std::ranges::sort(burnt);
  for (const EntityId e : burnt) remove(e);
}

}  // namespace forge
