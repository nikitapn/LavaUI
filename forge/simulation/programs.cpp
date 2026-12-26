// The controllers of the world, which run ten times a second just after the
// electricity was worked out. All of them see what the others published up to
// the time before, whichever is first.
#include "world.hpp"

namespace forge {

namespace {
/// A program has only a whole number to name a machine with.
constexpr uint32_t kNumbers = 100'000;
}  // namespace

entt::entity Simulation::World::device(int32_t number, uint32_t own, Device is) const {
  const auto known = [&](PartRef ref) -> entt::entity {
    const Construct::Part* part = find(ref);
    if (!part || part->machine == entt::null) return entt::null;
    const Plumbing* p = registry.try_get<Plumbing>(part->machine);
    const auto plumbing = [&](PlumbingSpec::Is of) { return p && p->spec.is == of; };
    const bool right = is == Device::Gate      ? registry.all_of<Gate>(part->machine)
                       : is == Device::Turbine ? registry.any_of<Turbine, Generator, Battery, Panel>(part->machine)
                       : is == Device::Pump    ? plumbing(PlumbingSpec::Is::Pump) || plumbing(PlumbingSpec::Is::WaterWell)
                       : is == Device::Tank    ? plumbing(PlumbingSpec::Is::Tank) || plumbing(PlumbingSpec::Is::Battery)
                                               : plumbing(PlumbingSpec::Is::Float);
    return right ? part->machine : entt::entity(entt::null);
  };
  if (number <= 0) return entt::null;
  const uint32_t n = uint32_t(number);
  if (n > kNumbers) return known({n / kNumbers, n % kNumbers});
  if (const entt::entity e = known({own, n}); e != entt::null) return e;
  for (const auto& [id, construct] : constructs)
    if (const entt::entity e = known({id, n}); e != entt::null) return e;
  return entt::null;
}

Outcome Simulation::World::program(const Program& how) {
  Controller* c = find<Controller>(how.machine);
  if (!c || how.source.size() > kLongestProgram) return Outcome::NoSuchThing;
  if (how.wipe) return c->wipe(), Outcome::Done;
  if (how.name) c->name = how.name->substr(0, 64);
  Machine& m = *find<Machine>(how.machine);
  if (!how.run) c->stop();
  else if (!how.source.empty()) c->run(how.source);
  else if (!c->resume()) return Outcome::NoSuchThing;
  m.state.on = how.run;
  return Outcome::Done;
}

std::optional<ProgramState> Simulation::World::program(EntityId id) const {
  const Controller* c = find<Controller>(id);
  if (!c) return std::nullopt;
  ProgramState s = c->state();
  s.name = c->name;
  return s;
}

void Simulation::World::scan() {
  if (registry.storage<Controller>().empty() && registry.storage<Touchscreen>().empty() && !laptop) return;
  Signals signals;
  struct One {
    PartRef part;
    Controller* controller;
    bool runs;
  };
  std::vector<One> all;
  for (const entt::entity e : machines) {
    Controller* c = registry.try_get<Controller>(e);
    if (!c) continue;
    Machine& m = registry.get<Machine>(e);
    const bool ready = c->ready(), runs = ready && m.state.level >= kEnough;
    // What it is told to be is one thing, and whether it can another.
    const ProgramState::Is is = c->state().is;
    m.state.on = is == ProgramState::Is::Running || is == ProgramState::Is::Compiling;
    if (!c->published().empty()) signals.add({std::to_string(m.part.construct) + ":" + std::to_string(m.part.part), c->name}, runs, c->published());
    all.push_back({m.part, c, runs});
  }

  // It has no place, power of its own, and comes last.
  if (laptop) {
    const bool runs = laptop->ready();
    if (!laptop->published().empty()) signals.add({"laptop", laptop->name}, runs, laptop->published());
    all.push_back({{}, laptop.get(), runs});
  }

  hear(signals);

  struct Wired : Hardware {
    World& world;
    const Signals& heard;
    uint32_t own;
    WorldId on;
    Wired(World& world, const Signals& heard, const One& one, WorldId on) : world(world), heard(heard), own(one.part.construct), on(on) {}
    MachineState state(entt::entity e) const { return e == entt::null ? MachineState{} : world.registry.get<Machine>(e).state; }
    uint32_t milliseconds() const override { return uint32_t(world.tick * 1000 / kTickRate); }
    float made() const override { return world.lands[on]->made; }
    float used() const override { return world.lands[on]->used; }
    MachineState turbine(int32_t n) const override { return state(world.device(n, own, Device::Turbine)); }
    MachineState gate(int32_t n) const override { return state(world.device(n, own, Device::Gate)); }
    float tank(int32_t n) const override { return state(world.device(n, own, Device::Tank)).level; }
    float depth(int32_t n) const override { return state(world.device(n, own, Device::Float)).level; }
    void setGate(int32_t n, float open) override {
      if (const entt::entity e = world.device(n, own, Device::Gate); e != entt::null) world.set(world.id(e), open);
    }
    void setTurbine(int32_t n, bool turns) override { set(world.device(n, own, Device::Turbine), turns); }
    void setPump(int32_t n, bool turns) override { set(world.device(n, own, Device::Pump), turns); }
    void set(entt::entity e, bool turns) {
      if (e == entt::null) return;
      Machine& m = world.registry.get<Machine>(e);
      if (std::exchange(m.state.on, turns) != turns) world.on(e).pipesChanged = true;
    }
    const Signals& signals() const override { return heard; }
  };
  for (const One& one : all) {
    if (!one.runs) continue;
    Wired hardware(*this, signals, one, one.part.construct ? constructs.at(one.part.construct).on : WorldId(0));
    one.controller->scan(hardware);
    ++work.scans;
  }
  readScreens(signals);
}

}  // namespace forge
