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
  // One that is to have the id it had is not given another.
  if (as && !directory.put(as, e)) return {};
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
  const Structure::Block one{{}, Vec3(box.half), true};
  LFPhysicsMesh* mesh = meshOf({&one, 1});
  if (!mesh) return false;
  double at[3];
  float turn[4];
  put(at, box.pose.at), put(turn, box.pose.turn);
  registry.emplace<Solid>(e, lf_physics_add(physics, mesh, at, turn), mesh);
  registry.emplace<SolidBox>(e, box);
  boxesChanged = true;
  return true;
}

EntityId Simulation::World::structure(Structure built, EntityId as) {
  LFPhysicsMesh* mesh = meshOf(built.blocks);
  if (!mesh) return {};
  double at[3];
  float turn[4];
  put(at, built.pose.at), put(turn, built.pose.turn);
  const entt::entity e = registry.create();
  registry.emplace<Solid>(e, lf_physics_add(physics, mesh, at, turn), mesh);
  registry.emplace<Structure>(e, std::move(built));
  boxesChanged = true;
  return enrol(e, as);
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

template <class T>
EntityId Simulation::World::machine(const T& of, DVec3 at, bool on, EntityId as) {
  const entt::entity e = registry.create();
  registry.emplace<T>(e, of);
  registry.emplace<Machine>(e, at).state.on = on;
  const EntityId id = enrol(e, as);
  line(machines, e);
  return id;
}
EntityId Simulation::World::lamp(const LampSpec& spec, bool on, EntityId as) {
  return spec.volts > 0 && spec.watts > 0 ? machine(Lamp{spec}, spec.at, on, as) : EntityId{};
}
EntityId Simulation::World::pole(const PoleSpec& spec, EntityId as) { return machine(Pole{spec}, spec.at, true, as); }
EntityId Simulation::World::transformer(const TransformerSpec& spec, EntityId as) {
  const bool good = spec.low > 0 && spec.high > 0 && spec.ohms > 0 && spec.ironWatts > 0;
  return good ? machine(Transformer{spec}, spec.at, true, as) : EntityId{};
}

EntityId Simulation::World::cable(EntityId a, EntityId b, float metres, int aSide, int bSide,
                                    const std::pair<DVec3, DVec3>* ends, EntityId as) {
  const auto has = [this](EntityId m, int side) { return find<Machine>(m) && side >= 0 && side <= (find<Transformer>(m) ? 1 : 0); };
  if (a == b || !has(a, aSide) || !has(b, bSide) || !(metres > 0)) return {};
  const entt::entity e = registry.create();
  registry.emplace<Cable>(e, directory.find(a), directory.find(b), metres, aSide, bSide,
                          ends ? ends->first : find<Machine>(a)->at, ends ? ends->second : find<Machine>(b)->at);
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
  boxesChanged |= registry.any_of<SolidBox, Structure>(e);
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
  work.loose = uint32_t(registry.storage<Loose>().size()), work.awake = uint32_t(registry.storage<Awake>().size());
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
  error = world_->flood(std::move(compute), settings, nullptr, {}, {});
  return error.empty();
}

EntityId Simulation::addSolid(std::span<const Vec3> vertices, std::span<const uint32_t> indices, const Pose& pose) {
  return world_->solid({{vertices.begin(), vertices.end()}, {indices.begin(), indices.end()}, pose});
}
EntityId Simulation::addSolidBox(DVec3 half, const Pose& at) { return world_->box({half, at}); }
EntityId Simulation::addLoose(const LooseSpec& spec) { return world_->loose(spec); }
EntityId Simulation::addSpring(DVec3 at, float flow) { return world_->spring({at, flow}); }
EntityId Simulation::addTurbine(const TurbineSpec& spec) { return world_->turbine(spec, true); }
EntityId Simulation::addLamp(const LampSpec& spec) { return world_->lamp(spec, true); }
EntityId Simulation::addPole(const PoleSpec& spec) { return world_->pole(spec); }
EntityId Simulation::addTransformer(const TransformerSpec& spec) { return world_->transformer(spec); }
EntityId Simulation::addCable(EntityId a, EntityId b, float metres, int aSide, int bSide) {
  return world_->cable(a, b, metres, aSide, bSide);
}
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

std::unique_ptr<Simulation> Simulation::open(const SceneSpec& spec, std::shared_ptr<Compute> compute,
                                             std::vector<std::string>& skipped, std::string& error) {
  auto simulation = std::make_unique<Simulation>();
  error = simulation->world_->open(spec, std::move(compute), skipped);
  return error.empty() ? std::move(simulation) : nullptr;
}

EntityId Simulation::part(PartRef part) const {
  for (const entt::entity e : world_->machines)
    if (world_->registry.get<Machine>(e).part == part && part != PartRef{}) return world_->id(e);
  return {};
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
std::optional<Gait> Simulation::gait(EntityId id) const {
  const Player* p = world_->find<Player>(id);
  if (!p) return std::nullopt;
  const LFWalker& b = p->walk.body;
  Gait g{.at = p->walk.at(), .velocity = p->walk.velocity(), .spring = b.spring, .climb = b.climb, .onGround = b.on_ground != 0,
         .swimming = b.swimming != 0, .standing = {}, .carried = vec(b.carried), .wet = p->wet.has_value(), .over = 0, .flow = {}};
  if (const uint64_t tag = lf_loose_tag(world_->physics, b.standing)) g.standing = world_->id(untag(tag));
  if (p->wet) g.over = p->wet->over, g.flow = p->wet->flow;
  return g;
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

const WorldSettings& Simulation::settings() const { return world_->settings; }

std::vector<EntityId> Simulation::everything() const {
  std::vector<EntityId> out;
  for (const auto [e, id] : world_->registry.view<Id>().each()) out.push_back(id.id);
  std::ranges::sort(out);
  return out;
}

std::vector<EntityId> Simulation::machines() const {
  std::vector<EntityId> out;
  for (const entt::entity e : world_->machines) out.push_back(world_->id(e));
  return out;
}

std::optional<Thing> Simulation::thing(EntityId id) const {
  const entt::entity e = world_->directory.find(id);
  if (e == entt::null) return std::nullopt;
  const auto& r = world_->registry;
  if (r.all_of<Player>(e)) return PersonSpec{};
  if (const auto* t = r.try_get<Loose>(e)) return t->spec;
  if (const auto* t = r.try_get<Turbine>(e)) return t->spec;  // and it is a box as well
  if (const auto* t = r.try_get<Lamp>(e)) return t->spec;
  if (const auto* t = r.try_get<Pole>(e)) return t->spec;
  if (const auto* t = r.try_get<Transformer>(e)) return t->spec;
  if (const auto* t = r.try_get<Spring>(e)) return *t;
  if (const auto* t = r.try_get<SolidMesh>(e)) return *t;
  if (const auto* t = r.try_get<Structure>(e)) return *t;
  if (const auto* t = r.try_get<SolidBox>(e)) return BlocksSpec{t->pose, {{{}, Vec3(t->half), true}}, 0};
  if (const auto* t = r.try_get<Cable>(e))
    return CableSpec{world_->id(t->a), world_->id(t->b), t->metres, t->aSide, t->bSide, t->from, t->to};
  return std::nullopt;
}

std::optional<GroundSpec> Simulation::groundSpec() const {
  return world_->ground ? std::optional(world_->ground->spec()) : std::nullopt;
}
std::shared_ptr<const LFCmsPlanet> Simulation::planet() const { return world_->ground ? world_->ground->sharedPlanet() : nullptr; }

bool Simulation::writeCuts(const std::filesystem::path& file, std::string& error) const {
  error.clear();
  if (!world_->ground || !lf_cms_has_edits(world_->ground->volume())) return false;
  char why[256]{};
  if (lf_cms_save(world_->ground->volume(), file.c_str(), why, sizeof why) == 0) return true;
  error = why;
  return false;
}

std::optional<double> Simulation::sea() const { return world_->water ? world_->water->settings().sea : std::nullopt; }
WaterLook Simulation::waterLook() { return world_->water ? world_->water->look() : WaterLook{}; }
void Simulation::lookFrom(DVec3 eye) {
  if (world_->water) world_->water->lookFrom(eye);
}

Shown::Hit Simulation::cast(DVec3 origin, Vec3 ray) const {
  double from[3];
  float along[3];
  put(from, origin), put(along, ray);
  uint64_t body = 0;
  const float far = lf_physics_ray_loose(world_->physics, from, along, &body);
  if (body)
    for (const auto [e, loose] : world_->registry.view<Loose>().each())
      if (loose.body == body) return {far, world_->id(e)};
  return {far, {}};
}

std::optional<DVec3> Simulation::groundAlong(DVec3 origin, Vec3 direction) const {
  return world_->ground ? world_->ground->along(origin, direction) : std::nullopt;
}

void Simulation::awaitWater() {
  if (world_->water) world_->water->await();
}

std::optional<WaterSettings> Simulation::waterSettings() const {
  return world_->water ? std::optional(world_->water->settings()) : std::nullopt;
}
void Simulation::shareWater(std::vector<DVec3> points, float reach) { world_->sharedRound = std::move(points), world_->sharedReach = reach; }
std::vector<WaterTile> Simulation::sharedWater(uint64_t& since) const {
  std::vector<WaterTile> out;
  if (!world_->water || std::exchange(since, world_->water->sharedAt()) == world_->water->sharedAt()) return out;
  for (const LFCmsWaterTile& t : world_->water->shared())
    out.push_back({t.name, {t.centre[0], t.centre[1], t.centre[2]}, t.version, {t.bytes, t.size}, t.wet != 0});
  return out;
}

const std::optional<Sky>& Simulation::sky() const { return world_->sky; }
double Simulation::skyTime(double between) const { return world_->sky ? world_->sky->at(double(world_->tick) - 1 + between) : 0; }
bool Simulation::setSky(std::optional<Sky> sky, std::string& error) {
  if (sky && !(world_->settings.planetRadius > 0)) error = "only a planet has a sky";
  else if (sky) error = sky->problem();
  if (!error.empty()) return false;
  if (sky) sky->since = world_->tick;
  world_->sky = std::move(sky);
  world_->next.sky = true;
  return true;
}

std::vector<uint8_t> Simulation::sharedLevels() const {
  return world_->water ? world_->water->packedLevels() : std::vector<uint8_t>{};
}
std::optional<std::vector<uint8_t>> Simulation::sharedRivers(uint64_t& since) const {
  if (!world_->water || std::exchange(since, world_->water->riversChangedAt()) == world_->water->riversChangedAt()) return std::nullopt;
  return world_->water->packedRivers();
}

WaterReport Simulation::water() const { return world_->water ? world_->water->report() : WaterReport{}; }

}  // namespace forge
