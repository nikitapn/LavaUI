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
  for (const Cut& cut : std::exchange(in.cuts, {})) {
    const auto box = in.ground->cut(cut);
    next.cuts.push_back(cut);
    if (!box) continue;
    rouseIn(in, *box);
    if (in.water) in.water->disturbed(), in.water->opened(*box);
    in.unfollowed = true;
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
    in.water->setSprings(springs);
  }
  for (const uint32_t tank : std::exchange(in.emptied, {})) in.water->empty(tank);
  if (std::exchange(in.pipesChanged, false)) in.water->setPipes(pipes(in));
  for (const auto& [at, radius] : in.pours) in.water->pour(at, radius);
  in.pours.clear();

  std::vector<DVec3>& eyes = in.eyes;
  for (const entt::entity e : in.lapped)
    if (registry.valid(e) && !registry.all_of<Awake>(e)) eyes.push_back(registry.get<Loose>(e).middle);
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

/// What the water gives the turbines, and where the electricity goes.
void Simulation::World::electrify() {
  PowerGrid grid;
  std::map<entt::entity, int> node, far;  // of a transformer its high side
  std::map<entt::entity, int> source;
  for (const entt::entity e : machines) {
    MachineState& s = registry.get<Machine>(e).state;
    if (registry.any_of<Gate, Plumbing>(e)) continue;
    const int n = node[e] = grid.addNode();
    if (const Turbine* turbine = registry.try_get<Turbine>(e)) {
      const TurbineSpec& t = turbine->spec;
      double flow = 0, falls = 0;
      for (int lane = 0; on(e).water && lane < 2; ++lane) {
        const Water::Through through = on(e).water->turbine(edgeOf(registry.get<Machine>(e).part, id(e), lane));
        flow += through.flow, falls += double(through.flow) * through.head;
      }
      s.flow = float(flow);
      s.head = float(flow > 0 ? falls / flow : 0);
      const double watts = std::min<double>(t.maxWatts, 1000 * on(e).settings.gravity * falls * t.efficiency);
      source[e] = grid.addSource(n, t.volts, PowerGrid::kSourceOhms, watts > 1 ? watts : 0);
    } else if (const Transformer* transformer = registry.try_get<Transformer>(e)) {
      const TransformerSpec& t = transformer->spec;
      grid.addTransformer(n, far[e] = grid.addNode(), t.high / t.low, t.ohms);
      grid.addLoad(n, double(t.low) * t.low / t.ironWatts);
    } else if (registry.all_of<Lamp>(e) && (s.on || registry.all_of<Controller>(e))) {
      const LampSpec& lamp = registry.get<Lamp>(e).spec;
      grid.addLoad(n, double(lamp.volts) * lamp.volts / lamp.watts);
    }
  }
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    grid.addLine((c.aSide ? far : node).at(c.a), (c.bSide ? far : node).at(c.b), c.metres * PowerGrid::kOhmsPerMetre);
  }
  const PowerGrid::Solution solved = grid.solve();
  for (auto& in : lands) in->made = in->used = 0;
  for (const entt::entity e : machines) {
    Machine& m = registry.get<Machine>(e);
    if (const Plumbing* p = registry.try_get<Plumbing>(e)) {
      const Water* water = on(e).water.get();
      if (p->spec.is == PlumbingSpec::Is::Tank) m.state.level = water ? water->tank(pipeOf(m.part)) : 0;
      else m.state.flow = water ? water->turbine(pipeOf(m.part)).flow : 0;
    }
    if (registry.any_of<Gate, Plumbing>(e)) {
      if (m.state != m.told) next.machines.push_back({id(e), m.told = m.state});
      continue;
    }
    const double volts = solved.volts[size_t(node.at(e))];
    if (const auto s = source.find(e); s != source.end()) {
      m.state.level = float(volts / registry.get<Turbine>(e).spec.volts);
      m.state.watts = float(solved.given[size_t(s->second)]);
      on(e).made += m.state.watts;
    } else if (const Transformer* t = registry.try_get<Transformer>(e)) {
      m.state.level = float(volts / t->spec.low);
      m.state.watts = t->spec.ironWatts * m.state.level * m.state.level;
    } else if (registry.all_of<Pole>(e)) {
      m.state.level = float(volts);
    } else {
      const LampSpec& lamp = registry.get<Lamp>(e).spec;
      m.state.level = m.state.on || registry.all_of<Controller>(e) ? float(volts / lamp.volts) : 0;
      m.state.watts = lamp.watts * m.state.level * m.state.level;
      on(e).used += m.state.watts;
    }
    if (m.state != m.told) next.machines.push_back({id(e), m.told = m.state});
  }
}

}  // namespace forge
