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

uint32_t edgeOf(EntityId turbine, int lane) { return turbine.index * 2 + 1 + uint32_t(lane); }
}  // namespace

std::pair<float, Vec3> Simulation::World::sea(const Loose& loose) const {
  if (!water) return {-loose.reach, {}};
  // Asked at its lowest: what floats has its middle over the water.
  const double down = std::min(double(loose.reach), 1.2);
  const auto wet = water->at(loose.middle - DVec3(up(loose.middle)) * down);
  if (!wet) return {-loose.reach, {}};
  return {std::max(float(wet->over - down), -loose.reach), wet->flow};
}

float Simulation::World::still(const Loose& loose) const {
  if (!water) return -loose.reach;
  const double down = std::min(double(loose.reach), 1.2);
  const auto wet = water->still(loose.middle - DVec3(up(loose.middle)) * down);
  return wet ? std::max(float(wet->over - down), -loose.reach) : -loose.reach;
}

/// Lakes rose or fell. Nobody says where, so all that sleep are asked: once in
/// a while, and only then.
void Simulation::World::askSleepers() {
  std::vector<entt::entity> rise;
  for (const auto [e, loose] : registry.view<Loose>(entt::exclude<Awake>).each()) {
    ++work.sleepersAsked;
    if (std::abs(still(loose) - loose.still) > kLap) rise.push_back(e);
  }
  for (const entt::entity e : rise) rouse(e);
}

/// Where a step of the water is due, takes in the one that is out.
void Simulation::World::takeWater() {
  if (!water || waterStopped || tick % kWaterEvery) return;
  switch (water->collect(next.waterFailure)) {
    case Water::Turn::Failed: waterStopped = true; return;
    case Water::Turn::Nothing:
    case Water::Turn::Late: return;
    case Water::Turn::Taken: break;
  }
  // Whoever sleeps where it moves is asked whether that changed anything.
  lapped.clear();
  for (Ground::Box box : water->awake()) {
    const DVec3 slack{0.25, 0.25, 0.25};
    for (const entt::entity e : touching({box.lo - slack, box.hi + slack}))
      if (!registry.all_of<Awake>(e)) lapped.push_back(e);
  }
  std::ranges::sort(lapped);
  lapped.erase(std::ranges::unique(lapped).begin(), lapped.end());
  work.sleepersAsked += uint32_t(lapped.size());
  std::erase_if(lapped, [this](entt::entity e) {
    const Loose& loose = registry.get<Loose>(e);
    if (!water->knows(loose.middle)) return false;
    const auto [over, flow] = sea(loose);
    const float was = std::max(loose.sea, -loose.reach);
    if (std::abs(over - was) <= kLap && (over <= -loose.reach || length(flow - loose.flow) <= kShove)) return false;
    rouse(e);
    return true;
  });
}

/// Changes the ground while nothing reads it, and sends out the next step.
void Simulation::World::giveWater() {
  if (water && (tick % kWaterEvery || water->out())) return;
  if (water && !waterStopped && unfollowed) {
    // A step cannot start before, nor can anything be dug.
    if (!water->follow()) return;
    unfollowed = false;
  }
  for (const Cut& cut : cuts) {
    const Ground::Box box = ground->cut(cut.at, cut.radius, cut.add);
    rouseIn(box);
    if (water) water->disturbed(), water->opened(box);
    unfollowed = true;
  }
  cuts.clear();
  if (!water || waterStopped) return;
  if (std::exchange(boxesChanged, false)) water->setSolids(solids()), unfollowed = true;
  if (unfollowed) {
    if (!water->follow()) return;
    unfollowed = false;
  }
  if (std::exchange(springsChanged, false)) {
    std::vector<LFCmsSpring> springs;
    for (const auto [e, s] : registry.view<Spring>().each())
      springs.push_back({float(s.at.x), float(s.at.y), float(s.at.z), s.flow});
    water->setSprings(springs);
  }
  if (std::exchange(pipesChanged, false)) water->setPipes(pipes());
  for (const auto& [at, radius] : pours) water->pour(at, radius);
  pours.clear();

  std::vector<DVec3> eyes;
  for (const entt::entity e : players) eyes.push_back(registry.get<Player>(e).walk.at());
  for (const auto [e, loose] : registry.view<Loose, Awake>().each()) eyes.push_back(loose.middle);
  for (const entt::entity e : lapped)
    if (registry.valid(e) && !registry.all_of<Awake>(e)) eyes.push_back(registry.get<Loose>(e).middle);
  water->watch(eyes);
  water->launch();
  // A wave down a dry river shifts it all the time.
  shifted |= water->shifted();
  if (shifted && tick % (10 * kWaterEvery) == 0) askSleepers(), shifted = false;
}

std::vector<LFCmsSolid> Simulation::World::solids() const {
  std::vector<LFCmsSolid> out;
  for (const auto [e, box] : registry.view<SolidBox>().each()) {
    LFCmsSolid& s = out.emplace_back();
    put(s.centre, box.pose.at);
    put(s.axes[0], box.pose.turn.turn({1, 0, 0}));
    put(s.axes[1], box.pose.turn.turn({0, 1, 0}));
    put(s.axes[2], box.pose.turn.turn({0, 0, 1}));
    put(s.half, Vec3(box.half));
  }
  for (const auto [e, built] : registry.view<Structure>().each())
    for (const Structure::Block& b : built.blocks) {
      if (!b.stopsWater) continue;
      LFCmsSolid& s = out.emplace_back();
      put(s.centre, built.pose.at + DVec3(built.pose.turn.turn(b.middle)));
      put(s.axes[0], built.pose.turn.turn({1, 0, 0}));
      put(s.axes[1], built.pose.turn.turn({0, 1, 0}));
      put(s.axes[2], built.pose.turn.turn({0, 0, 1}));
      put(s.half, b.half);
    }
  return out;
}

Pipes Simulation::World::pipes() const {
  Pipes out;
  for (const entt::entity e : machines) {
    const Turbine* turbine = registry.try_get<Turbine>(e);
    if (!turbine) continue;
    const TurbineSpec& t = turbine->spec;
    const EntityId id = this->id(e);
    // From two columns of water, half the bore each, and far enough out that
    // both are clear of the wall's.
    const float far = t.size.z / 2 + 0.75f;
    for (int lane = 0; lane < 2; ++lane) {
      const uint32_t first = uint32_t(out.nodes.size());
      for (const bool outlet : {false, true}) {
        LFCmsPipeNode& n = out.nodes.emplace_back();
        n = {};
        n.id = edgeOf(id, lane);
        n.kind = outlet ? 3 : 2;
        put(n.pos, Vec3(t.pose.at + DVec3(t.pose.turn.turn({lane ? 0.5f : -0.5f, t.height, outlet ? far : -far}))));
        put(n.nozzle_dir, t.pose.turn.turn({0, 0, 1}));
        n.tank_area = 1;
        n.nozzle_diameter = t.bore;
      }
      LFCmsPipeEdge& edge = out.edges.emplace_back();
      edge = {};
      edge.id = edgeOf(id, lane);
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
    const int n = node[e] = grid.addNode();
    if (const Turbine* turbine = registry.try_get<Turbine>(e)) {
      const TurbineSpec& t = turbine->spec;
      double flow = 0, falls = 0;
      for (int lane = 0; water && lane < 2; ++lane) {
        const Water::Through through = water->turbine(edgeOf(id(e), lane));
        flow += through.flow, falls += double(through.flow) * through.head;
      }
      s.flow = float(flow);
      s.head = float(flow > 0 ? falls / flow : 0);
      const double watts = std::min<double>(t.maxWatts, 1000 * settings.gravity * falls * t.efficiency);
      source[e] = grid.addSource(n, t.volts, PowerGrid::kSourceOhms, watts > 1 ? watts : 0);
    } else if (const Transformer* transformer = registry.try_get<Transformer>(e)) {
      const TransformerSpec& t = transformer->spec;
      grid.addTransformer(n, far[e] = grid.addNode(), t.high / t.low, t.ohms);
      grid.addLoad(n, double(t.low) * t.low / t.ironWatts);
    } else if (registry.all_of<Lamp>(e) && s.on) {
      const LampSpec& lamp = registry.get<Lamp>(e).spec;
      grid.addLoad(n, double(lamp.volts) * lamp.volts / lamp.watts);
    }
  }
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    grid.addLine((c.aSide ? far : node).at(c.a), (c.bSide ? far : node).at(c.b), c.metres * PowerGrid::kOhmsPerMetre);
  }
  const PowerGrid::Solution solved = grid.solve();
  for (const entt::entity e : machines) {
    Machine& m = registry.get<Machine>(e);
    const double volts = solved.volts[size_t(node.at(e))];
    if (const auto s = source.find(e); s != source.end()) {
      m.state.level = float(volts / registry.get<Turbine>(e).spec.volts);
      m.state.watts = float(solved.given[size_t(s->second)]);
    } else if (const Transformer* t = registry.try_get<Transformer>(e)) {
      m.state.level = float(volts / t->spec.low);
      m.state.watts = t->spec.ironWatts * m.state.level * m.state.level;
    } else if (registry.all_of<Pole>(e)) {
      m.state.level = float(volts);
    } else {
      const LampSpec& lamp = registry.get<Lamp>(e).spec;
      m.state.level = m.state.on ? float(volts / lamp.volts) : 0;
      m.state.watts = lamp.watts * m.state.level * m.state.level;
    }
    if (m.state != m.told) next.machines.push_back({id(e), m.told = m.state});
  }
}

}  // namespace forge
