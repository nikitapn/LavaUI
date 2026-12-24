#include "forge/simulation.hpp"

#include <algorithm>
#include <utility>

#include "world.hpp"

namespace forge {

/// How often the electricity is worked out: ten times a second.
constexpr Tick kPowerEvery = 6;

// MARK: What there is

Simulation::World::~World() {
  water.reset();   // it reads the ground
  ground.reset();  // and that has bodies
  lf_physics_destroy(physics);  // before the meshes its bodies are made of
  for (auto [e, solid] : registry.view<Solid>().each()) lf_physics_mesh_destroy(solid.mesh);
}

EntityId Simulation::World::id(entt::entity e) const {
  const Id* known = registry.valid(e) ? registry.try_get<Id>(e) : nullptr;
  return known ? known->id : EntityId{};
}

EntityId Simulation::World::enrol(entt::entity e, EntityId as) {
  if (as && !directory.put(as, e)) as = {};
  const EntityId id = as ? as : directory.add(e);
  registry.emplace<Id>(e, id);
  next.added.push_back(id);
  return id;
}

void Simulation::World::line(std::vector<entt::entity>& in, entt::entity e) {
  in.insert(std::ranges::upper_bound(in, id(e), {}, [this](entt::entity other) { return id(other); }), e);
}

EntityId Simulation::World::solid(SolidMesh mesh, EntityId as) {
  static_assert(sizeof(Vec3) == 3 * sizeof(float));
  if (mesh.vertices.empty() || mesh.indices.empty()) return {};
  LFPhysicsMesh* made = lf_physics_mesh_create(&mesh.vertices.data()->x, sizeof(Vec3), uint32_t(mesh.vertices.size()),
                                               mesh.indices.data(), uint32_t(mesh.indices.size()));
  if (!made) return {};
  double at[3];
  float turn[4];
  put(at, mesh.pose.at), put(turn, mesh.pose.turn);
  const entt::entity e = registry.create();
  registry.emplace<Solid>(e, lf_physics_add(physics, made, at, turn), made);
  registry.emplace<SolidMesh>(e, std::move(mesh));
  return enrol(e, as);
}

bool Simulation::World::wall(entt::entity e, const SolidBox& box) {
  const Vec3 half(box.half);
  std::array<Vec3, 8> v;
  for (int i = 0; i < 8; ++i) v[size_t(i)] = {i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z};
  static constexpr uint32_t sides[] = {0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5, 0, 1, 5, 0, 5, 4,
                                       2, 6, 7, 2, 7, 3, 0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6};
  LFPhysicsMesh* mesh = lf_physics_mesh_create(&v[0].x, sizeof(Vec3), 8, sides, 36);
  if (!mesh) return false;
  double at[3];
  float turn[4];
  put(at, box.pose.at), put(turn, box.pose.turn);
  registry.emplace<Solid>(e, lf_physics_add(physics, mesh, at, turn), mesh);
  registry.emplace<SolidBox>(e, box);
  boxesChanged = true;
  return true;
}

EntityId Simulation::World::box(const SolidBox& box, EntityId as) {
  const entt::entity e = registry.create();
  if (!wall(e, box)) {
    registry.destroy(e);
    return {};
  }
  return enrol(e, as);
}

EntityId Simulation::World::loose(const LooseSpec& spec, EntityId as, const LooseState* state) {
  const Pose& pose = state ? state->pose : spec.pose;
  const bool awake = state ? !state->asleep : spec.awake;
  double at[3];
  float turn[4], v[3];
  put(at, pose.at), put(turn, pose.turn);
  const uint32_t count = uint32_t(spec.hull.size());
  if (!count) return {};
  if (ground && !awake) {
    // What it sleeps on comes first, or it would find itself in the air.
    float reach = 0;
    for (const Vec3& p : spec.hull) reach = std::max(reach, length(p));
    const Ground::Anchor under{pose.at, reach + 0.1, 0};
    ground->surround({&under, 1}, tick);
  }
  const uint64_t body = lf_loose_add(physics, &spec.hull.data()->x, &count, 1, spec.density, spec.friction, at, turn, awake);
  if (body && state && awake) {
    put(v, state->velocity), lf_loose_set_velocity(physics, body, v);
    put(v, state->spin), lf_loose_set_spin(physics, body, v);
  }
  LFLoose s;
  if (!body || !lf_loose_get(physics, body, &s)) return {};
  const entt::entity e = registry.create();
  lf_loose_set_tag(physics, body, tagOf(e));
  registry.emplace<Loose>(e, spec, body, s.mass, s.reach, vec(s.middle), looseState(s));
  if (awake) registry.emplace<Awake>(e);
  else rest(e);
  const EntityId id = enrol(e, as);
  next.loose.push_back({id, looseState(s)});
  return id;
}

EntityId Simulation::World::player(DVec3 at, Vec3 heading, EntityId as) {
  const entt::entity e = registry.create();
  Player& p = registry.emplace<Player>(e);
  put(p.walk.body.position, at);
  p.walk.up = up(at);
  p.walk.heading = p.input.heading = across(heading, p.walk.up);
  const EntityId id = enrol(e, as);
  line(players, e);
  return id;
}

EntityId Simulation::World::spring(const Spring& spring, EntityId as) {
  const entt::entity e = registry.create();
  registry.emplace<Spring>(e, spring);
  springsChanged = true;
  return enrol(e, as);
}

EntityId Simulation::World::turbine(const TurbineSpec& spec, bool on, EntityId as) {
  const entt::entity e = registry.create();
  const Vec3 middle = spec.pose.turn.turn({0, spec.size.y / 2 - 1, 0});
  if (!wall(e, {DVec3(spec.size * 0.5f), {spec.pose.at + DVec3(middle), spec.pose.turn}})) {
    registry.destroy(e);
    return {};
  }
  registry.emplace<Turbine>(e, spec);
  registry.emplace<Machine>(e, spec.pose.at + DVec3(middle)).state.on = on;
  pipesChanged = true;
  const EntityId id = enrol(e, as);
  line(machines, e);
  return id;
}

EntityId Simulation::World::lamp(const LampSpec& spec, bool on, EntityId as) {
  if (!(spec.volts > 0) || !(spec.watts > 0)) return {};
  const entt::entity e = registry.create();
  registry.emplace<Lamp>(e, spec);
  registry.emplace<Machine>(e, spec.at).state.on = on;
  const EntityId id = enrol(e, as);
  line(machines, e);
  return id;
}

EntityId Simulation::World::cable(EntityId a, EntityId b, float metres, EntityId as) {
  if (a == b || !find<Machine>(a) || !find<Machine>(b) || !(metres > 0)) return {};
  const entt::entity e = registry.create();
  registry.emplace<Cable>(e, directory.find(a), directory.find(b), metres);
  const EntityId id = enrol(e, as);
  line(cables, e);
  return id;
}

bool Simulation::World::remove(EntityId id) {
  const entt::entity e = directory.find(id);
  if (e == entt::null) return false;
  if (registry.all_of<Hold>(e)) letGo(e, false);
  if (const HeldBy* held = registry.try_get<HeldBy>(e)) letGo(held->player, false);
  if (registry.all_of<Machine>(e)) {
    std::vector<EntityId> tied;
    for (const entt::entity c : cables)
      if (const Cable& cable = registry.get<Cable>(c); cable.a == e || cable.b == e) tied.push_back(this->id(c));
    for (const EntityId c : tied) remove(c);
  }
  if (const Pinned* pinned = registry.try_get<Pinned>(e)) ground->unpin(pinned->at, pinned->reach);
  if (const Loose* loose = registry.try_get<Loose>(e)) lf_physics_remove(physics, loose->body);
  if (const Solid* solid = registry.try_get<Solid>(e)) {
    lf_physics_remove(physics, solid->body);
    lf_physics_mesh_destroy(solid->mesh);
  }
  boxesChanged |= registry.all_of<SolidBox>(e);
  springsChanged |= registry.all_of<Spring>(e);
  pipesChanged |= registry.all_of<Turbine>(e);
  for (auto* list : {&players, &machines, &cables, &lapped}) std::erase(*list, e);
  registry.destroy(e);
  directory.remove(id);
  // One that came and went between two ticks was never there.
  if (std::erase(next.added, id) == 0) next.removed.push_back(id);
  std::erase_if(next.loose, [id](const auto& of) { return of.id == id; });
  return true;
}

// MARK: A tick

const Changes& Simulation::World::step(std::span<const Request> requests) {
  ++tick;
  work = {};
  takeWater();
  // Here nothing is on its way: the last tick is over, and so is the water's
  // step.
  if (!saves.empty() && tick % kWaterEvery == 0 && !(water && water->out())) {
    for (const auto& folder : saves) next.saves.push_back(write(folder));
    saves.clear();
  }
  for (const Request& r : requests) answer(r);
  if (tick % kPowerEvery == 0 && !machines.empty()) electrify();
  giveWater();

  surround();
  for (const entt::entity e : players) walk(e);
  for (const entt::entity e : players) strain(e);
  pull();
  lf_physics_step(physics, pulls.data(), uint32_t(pulls.size()), kTickSeconds);
  ++work.physicsSteps;
  settle();
  for (const entt::entity e : players) {
    const PlayerState now = playerState(e);
    if (PlayerState& told = registry.get<Player>(e).told; now != told) next.players.push_back({id(e), told = now});
  }
  next.tick = tick;
  std::swap(changes, next);
  next.clear();
  return changes;
}

// MARK: From outside

LooseSpec LooseSpec::box(Vec3 size, float density, DVec3 at) {
  LooseSpec spec;
  spec.pose.at = at;
  spec.density = density;
  for (int i = 0; i < 8; ++i)
    spec.hull.push_back({size.x * (i & 1 ? 0.5f : -0.5f), size.y * (i & 2 ? 0.5f : -0.5f), size.z * (i & 4 ? 0.5f : -0.5f)});
  return spec;
}

Simulation::Simulation(const WorldSettings& settings) : world_(std::make_unique<World>()) { world_->settings = settings; }
Simulation::~Simulation() = default;

bool Simulation::setGround(const GroundSpec& spec, std::string& error) {
  if (world_->ground || world_->tick) {
    error = "the ground is laid once, before the first tick";
    return false;
  }
  world_->ground = Ground::make(spec, {}, world_->physics, error);
  if (!world_->ground) return false;
  if (world_->ground->radius() > 0) world_->settings.planetRadius = world_->ground->radius();
  return true;
}

bool Simulation::startWater(std::shared_ptr<Compute> compute, const WaterSettings& settings, std::string& error) {
  if (!world_->ground || world_->water || world_->tick) {
    error = "water comes once, on a ground, before the first tick";
    return false;
  }
  world_->water = Water::make(*world_->ground, std::move(compute), settings, world_->settings.gravity, error);
  return world_->water != nullptr;
}

EntityId Simulation::addSolid(std::span<const Vec3> vertices, std::span<const uint32_t> indices, const Pose& pose) {
  return world_->solid({{vertices.begin(), vertices.end()}, {indices.begin(), indices.end()}, pose});
}
EntityId Simulation::addSolidBox(DVec3 half, const Pose& at) { return world_->box({half, at}); }
EntityId Simulation::addLoose(const LooseSpec& spec) { return world_->loose(spec); }
EntityId Simulation::addSpring(DVec3 at, float flow) { return world_->spring({at, flow}); }
EntityId Simulation::addTurbine(const TurbineSpec& spec) { return world_->turbine(spec, true); }
EntityId Simulation::addLamp(const LampSpec& spec) { return world_->lamp(spec, true); }
EntityId Simulation::addCable(EntityId a, EntityId b, float metres) { return world_->cable(a, b, metres); }
EntityId Simulation::join(DVec3 at, Vec3 heading) { return world_->player(at, heading); }
bool Simulation::remove(EntityId id) { return world_->remove(id); }

void Simulation::dig(DVec3 at, float radius) {
  if (world_->ground && radius > 0) world_->cuts.push_back({at, radius, false});
}
void Simulation::fill(DVec3 at, float radius) {
  if (world_->ground && radius > 0) world_->cuts.push_back({at, radius, true});
}
void Simulation::pour(DVec3 at, float radius) {
  if (world_->water && radius > 0) world_->pours.push_back({at, radius});
}

void Simulation::input(EntityId player, const Input& input) {
  Player* p = world_->find<Player>(player);
  // They count round, so that a long game does not end them.
  if (!p || int32_t(input.sequence - p->input.sequence) <= 0) return;
  const Vec3 h = input.heading;
  if (!std::isfinite(h.x + h.y + h.z) || !std::isfinite(input.pitch)) return;
  if ((input.keys & kUp) && !(p->input.keys & kUp)) p->jump = true;
  p->input = input;
}

const Changes& Simulation::step(std::span<const Request> requests) { return world_->step(requests); }
void Simulation::save(const std::filesystem::path& folder) { world_->saves.push_back(folder); }

std::unique_ptr<Simulation> Simulation::load(const std::filesystem::path& folder, std::shared_ptr<Compute> compute, std::string& error) {
  auto simulation = std::make_unique<Simulation>();
  error = simulation->world_->read(folder, std::move(compute));
  return error.empty() ? std::move(simulation) : nullptr;
}

Tick Simulation::tick() const { return world_->tick; }
const Work& Simulation::work() const { return world_->work; }

std::optional<LooseState> Simulation::loose(EntityId id) const {
  const Loose* loose = world_->find<Loose>(id);
  return loose ? std::optional(loose->state) : std::nullopt;
}
std::optional<PlayerState> Simulation::player(EntityId id) const {
  return world_->find<Player>(id) ? std::optional(world_->playerState(world_->directory.find(id))) : std::nullopt;
}
std::optional<MachineState> Simulation::machine(EntityId id) const {
  const Machine* machine = world_->find<Machine>(id);
  return machine ? std::optional(machine->state) : std::nullopt;
}

std::optional<double> Simulation::ground(DVec3 at) const {
  if (!world_->ground) return std::nullopt;
  const Ray vertical{at, DVec3(world_->up(at))};
  const auto solid = [&](double h) { return world_->ground->solid(vertical.at(h)); };
  const bool in = solid(0);
  constexpr double kStep = 0.5, kFar = 1000;
  for (double h = kStep; h < kFar; h += kStep) {
    if (solid(in ? h : -h) == in) continue;
    double under = in ? h - kStep : -h, over = under + kStep;
    for (int i = 0; i < 16; ++i) (solid((under + over) / 2) ? under : over) = (under + over) / 2;
    return (under + over) / 2;
  }
  return std::nullopt;
}

std::optional<double> Simulation::waterOver(DVec3 at) const {
  const auto wet = world_->water ? world_->water->at(at) : std::nullopt;
  return wet ? std::optional(wet->over) : std::nullopt;
}

WaterReport Simulation::water() const { return world_->water ? world_->water->report() : WaterReport{}; }

}  // namespace forge
