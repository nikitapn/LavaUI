#include "forge/simulation.hpp"

#include <algorithm>
#include <utility>

#include "world.hpp"

namespace forge {

/// How often the electricity is worked out: ten times a second.
constexpr Tick kPowerEvery = 6;

// MARK: What there is

Simulation::World::~World() {
  lands.clear();  // before the meshes their bodies are made of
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

void seat(const std::optional<Sky>& sky, std::span<WorldSettings* const> worlds) {
  for (size_t i = 0; i < worlds.size(); ++i) {
    WorldSettings& w = *worlds[i];
    w.body.reset();
    if (!sky || !(w.planetRadius > 0)) continue;
    if (i == 0) {
      w.body = sky->home;
      continue;
    }
    for (size_t k = 1; w.node && k < sky->bodies.size(); ++k)
      if (int(k) != sky->home && sky->bodies[k].node == w.node) w.body = int(k);
  }
}
std::optional<Nearer> nearer(const Sky& sky, double time, std::span<const WorldSettings* const> worlds, Spot from) {
  constexpr double kNearer = 0.8;
  if (from.on >= worlds.size() || !worlds[from.on]->body) return std::nullopt;
  const int body = *worlds[from.on]->body;
  double nearest = kNearer * (length(from.at) - worlds[from.on]->planetRadius);
  std::optional<Nearer> next;
  for (size_t i = 0; i < worlds.size(); ++i) {
    if (i == from.on || !worlds[i]->body) continue;
    const DVec3 at = sky.carried(from.at, body, *worlds[i]->body, time);
    if (const double height = length(at) - worlds[i]->planetRadius; height < nearest) nearest = height, next = Nearer{WorldId(i), at, body, *worlds[i]->body};
  }
  return next;
}
void Simulation::World::seat() {
  std::vector<WorldSettings*> all;
  for (auto& in : lands) all.push_back(&in->settings);
  forge::seat(sky, all);
}

void Simulation::World::settle(Sky& sky) const {
  std::vector<int32_t> nodes;
  for (const auto& in : lands)
    if (in->settings.node) nodes.push_back(*in->settings.node);
  for (const auto& in : lands) {
    const WorldSettings& w = in->settings;
    if (!in->id || !w.node || !(w.planetRadius > 0) || std::ranges::find(sky.bodies, w.node, &CelestialBody::node) != sky.bodies.end()) continue;
    sky.settle(*w.node, w.planetRadius, double(w.gravity), nodes);
  }
}

entt::entity Simulation::World::create(const Land& in) {
  const entt::entity e = registry.create();
  registry.emplace<On>(e, in.id);
  return e;
}

EntityId Simulation::World::solid(Land& in, SolidMesh mesh, EntityId as) {
  if (mesh.vertices.empty() || mesh.indices.empty()) return {};
  LFPhysicsMesh* made = lf_physics_mesh_create(&mesh.vertices.data()->x, sizeof(PackedVec3), uint32_t(mesh.vertices.size()),
                                               mesh.indices.data(), uint32_t(mesh.indices.size()));
  if (!made) return {};
  double at[3];
  float turn[4];
  put(at, mesh.pose.at), put(turn, mesh.pose.turn);
  const entt::entity e = create(in);
  registry.emplace<Solid>(e, lf_physics_add(in.physics, made, at, turn), made);
  registry.emplace<SolidMesh>(e, std::move(mesh));
  return enrol(e, as);
}

bool Simulation::World::wall(entt::entity e, const SolidBox& box) {
  const Structure::Block one{{}, Vec3(box.half), true};
  LFPhysicsMesh* mesh = meshOf({&one, 1});
  if (!mesh) return false;
  Land& in = on(e);
  double at[3];
  float turn[4];
  put(at, box.pose.at), put(turn, box.pose.turn);
  registry.emplace<Solid>(e, lf_physics_add(in.physics, mesh, at, turn), mesh);
  registry.emplace<SolidBox>(e, box);
  in.boxesChanged = true;
  return true;
}

EntityId Simulation::World::structure(Land& in, Structure built, EntityId as) {
  LFPhysicsMesh* mesh = meshOf(built.blocks);
  if (!mesh) return {};
  double at[3];
  float turn[4];
  put(at, built.pose.at), put(turn, built.pose.turn);
  const entt::entity e = create(in);
  registry.emplace<Solid>(e, lf_physics_add(in.physics, mesh, at, turn), mesh);
  in.boxesChanged |= std::ranges::any_of(built.blocks, &Structure::Block::stopsWater);
  registry.emplace<Structure>(e, std::move(built));
  return enrol(e, as);
}

EntityId Simulation::World::light(Land& in, const LightSpec& spec, EntityId as) {
  const entt::entity e = create(in);
  registry.emplace<LightSpec>(e, spec);
  return enrol(e, as);
}

EntityId Simulation::World::camera(Land& in, const CameraSpec& spec, EntityId as) {
  const entt::entity e = create(in);
  registry.emplace<CameraSpec>(e, spec);
  return enrol(e, as);
}

EntityId Simulation::World::lava(Land& in, const WaxSpec& spec, EntityId as) {
  const entt::entity e = create(in);
  registry.emplace<WaxSpec>(e, spec);
  return enrol(e, as);
}

EntityId Simulation::World::group(Land& in, const GroupSpec& spec, EntityId as) {
  const entt::entity e = create(in);
  registry.emplace<GroupSpec>(e, spec);
  return enrol(e, as);
}

EntityId Simulation::World::box(Land& in, const SolidBox& box, EntityId as) {
  const entt::entity e = create(in);
  if (!wall(e, box)) {
    registry.destroy(e);
    return {};
  }
  return enrol(e, as);
}

EntityId Simulation::World::loose(Land& in, const LooseSpec& spec, EntityId as, const LooseState* state, bool isShip) {
  const Pose& pose = state ? state->pose : spec.pose;
  const bool awake = state ? !state->asleep : spec.awake;
  if (spec.hull.empty()) return {};
  if (in.ground && !awake) {
    // What it sleeps on comes first, or it would find itself in the air.
    float reach = 0;
    for (const Vec3 p : spec.hull) reach = std::max(reach, length(p));
    const Ground::Anchor under{pose.at, reach + 0.1, 0};
    in.ground->surround({&under, 1}, tick);
  }
  const entt::entity e = create(in);
  LooseState is;
  if (state) is = *state;
  is.pose = pose, is.asleep = !awake, is.on = in.id, is.aboard = {};
  Loose& made = registry.emplace<Loose>(e, spec, uint64_t(0), 0.0f, 0.0f, pose.at, is);
  made.isShip = isShip;
  if (!embody(e, awake)) {
    registry.destroy(e);
    return {};
  }
  if (awake) registry.emplace<Awake>(e);
  else rest(e);
  const EntityId id = enrol(e, as);
  next.loose.push_back({id, registry.get<Loose>(e).state});
  return id;
}

EntityId Simulation::World::player(Land& in, DVec3 at, Vec3 heading, EntityId as) {
  const entt::entity e = create(in);
  Player& p = registry.emplace<Player>(e);
  put(p.walk.body.position, at);
  p.walk.up = in.up(at);
  p.walk.heading = p.input.heading = across(heading, p.walk.up);
  const EntityId id = enrol(e, as);
  line(players, e);
  // They come back into a ship that is on its way.
  for (const auto [other, ship] : registry.view<Ship>().each())
    if (ship.flight.engines) embark(e, other);
  return id;
}

EntityId Simulation::World::spring(Land& in, const Spring& spring, EntityId as) {
  const entt::entity e = create(in);
  registry.emplace<Spring>(e, spring);
  in.springsChanged = true;
  return enrol(e, as);
}

EntityId Simulation::World::turbine(Land& in, const TurbineSpec& spec, bool on, EntityId as) {
  const entt::entity e = create(in);
  const Vec3 middle = spec.pose.turn.turn({0, spec.size.y / 2 - 1, 0});
  if (!wall(e, {DVec3(spec.size * 0.5f), {spec.pose.at + DVec3(middle), spec.pose.turn}})) {
    registry.destroy(e);
    return {};
  }
  registry.emplace<Turbine>(e, spec);
  registry.emplace<Machine>(e, spec.pose.at + DVec3(middle)).state.on = on;
  in.pipesChanged = true;
  const EntityId id = enrol(e, as);
  line(machines, e);
  return id;
}

EntityId Simulation::World::lamp(Land& in, const LampSpec& spec, bool on, EntityId as) {
  return spec.volts > 0 && spec.watts > 0 ? machine(in, Lamp{spec}, spec.at, on, as) : EntityId{};
}
EntityId Simulation::World::pole(Land& in, const PoleSpec& spec, EntityId as) { return machine(in, Pole{spec}, spec.at, true, as); }
EntityId Simulation::World::transformer(Land& in, const TransformerSpec& spec, EntityId as) {
  const bool good = spec.low > 0 && spec.high > 0 && spec.ohms > 0 && spec.ironWatts > 0;
  return good ? machine(in, Transformer{spec}, spec.at, true, as) : EntityId{};
}

EntityId Simulation::World::cable(EntityId a, EntityId b, float metres, int aSide, int bSide,
                                    const std::pair<DVec3, DVec3>* ends, EntityId as) {
  const auto has = [this](EntityId m, int side) { return find<Machine>(m) && side >= 0 && side <= (find<Transformer>(m) || find<Battery>(m) ? 1 : 0); };
  if (a == b || !has(a, aSide) || !has(b, bSide) || !(metres > 0)) return {};
  Land& in = on(directory.find(a));
  if (in.id != registry.get<On>(directory.find(b)).on) return {};
  const entt::entity e = create(in);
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
  if (registry.all_of<Aboard>(e)) alight(e);
  if (const Ship* ship = registry.try_get<Ship>(e))
    for (const entt::entity other : std::vector(ship->aboard)) alight(other);
  Land& in = on(e);
  if (const Pinned* pinned = registry.try_get<Pinned>(e)) in.ground->unpin(pinned->at, pinned->reach);
  if (const Loose* loose = registry.try_get<Loose>(e)) lf_physics_remove(in.physics, loose->body);
  if (const Solid* solid = registry.try_get<Solid>(e)) {
    lf_physics_remove(in.physics, solid->body);
    lf_physics_mesh_destroy(solid->mesh);
  }
  in.boxesChanged |= registry.all_of<SolidBox>(e);
  if (const Structure* built = registry.try_get<Structure>(e)) in.boxesChanged |= std::ranges::any_of(built->blocks, &Structure::Block::stopsWater);
  in.springsChanged |= registry.all_of<Spring>(e);
  in.pipesChanged |= registry.any_of<Turbine, Plumbing>(e);
  for (auto* list : {&players, &machines, &cables, &moving, &in.lapped}) std::erase(*list, e);
  registry.destroy(e);
  directory.remove(id);
  names.erase(id), guises.erase(id), hung.erase(id), scripts.erase(id);
  std::erase_if(hung, [id](const auto& of) { return of.second == id; });
  // One that came and went between two ticks was never there.
  if (std::erase(next.added, id) == 0) next.removed.push_back(id);
  std::erase_if(next.loose, [id](const auto& of) { return of.id == id; });
  return true;
}

// MARK: A tick

const Changes& Simulation::World::step(std::span<const Request> requests) {
  ++tick;
  work = {};
  for (auto& in : lands) takeWater(*in);
  // Here nothing is on its way: the last tick is over, and so is the water's
  // step.
  if (!saves.empty() && tick % kWaterEvery == 0 && std::ranges::none_of(lands, [](const auto& in) { return (in->water && in->water->out()) || (!in->waterStopped && !(in->emptied.empty() && in->cuts.empty() && in->pours.empty())); })) {
    for (const auto& to : saves) next.saves.push_back(std::holds_alternative<SceneFile>(to) ? writeScene(std::get<SceneFile>(to)) : write(std::get<std::filesystem::path>(to)));
    saves.clear();
  }
  for (const Request& r : requests) answer(r);
  if (!stale.empty()) putUp();
  moveGates();
  if (tick % kTickRate == 0) {
    lookForOre();
    for (auto& in : lands) seep(*in);
  }
  for (auto& in : lands) lookOn(*in);
  listenOn();
  if (!registry.storage<Mast>().empty()) listenRound();
  receivers();
  if (tick % kPowerEvery == 0 && !registry.storage<Panel>().empty()) lookAtSun();
  if (tick % kPowerEvery == 0 && !machines.empty()) electrify(kPowerEvery * double(kTickSeconds)), drill(kPowerEvery * double(kTickSeconds)), openLines(kPowerEvery * double(kTickSeconds)), runWells(kPowerEvery * double(kTickSeconds)), fillTanks(kPowerEvery * double(kTickSeconds)), pumpWells(kPowerEvery * double(kTickSeconds)), thump(kPowerEvery * double(kTickSeconds)), burn(kPowerEvery * double(kTickSeconds)), scan();
  if (tick % kWaterEvery == 0) {
    for (auto& in : lands) in->eyes.clear();
    for (const entt::entity e : players) on(e).eyes.push_back(registry.get<Player>(e).walk.at());
    for (const auto [e, loose, on] : registry.view<Loose, On, Awake>().each()) lands[on.on]->eyes.push_back(loose.middle);
  }
  for (auto& in : lands) giveWater(*in);

  surround();
  for (const entt::entity e : players) walk(e);
  for (const entt::entity e : players) strain(e);
  fly();
  pull();
  for (auto& in : lands) {
    // Where nobody is and nothing moves there is nothing to be done.
    if (in->id && in->pulls.empty() && std::ranges::none_of(players, [&](entt::entity e) { return registry.get<On>(e).on == in->id; })) continue;
    lf_physics_step(in->physics, in->pulls.data(), uint32_t(in->pulls.size()), kTickSeconds);
    ++work.physicsSteps;
    settle(*in);
  }
  voyage();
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

const Changes& Simulation::World::catchUp() {
  if (!stale.empty()) putUp();
  for (auto& in : lands) {
    if (in->cuts.empty()) continue;
    // What reads the ground has to be done with it first.
    if (in->water && !in->waterStopped) {
      in->water->await(), receive(*in);
      if (std::exchange(in->unfollowed, false)) in->water->follow(true);
    }
    dig(*in);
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

Simulation::Simulation(const WorldSettings& settings) : world_(std::make_unique<World>(settings)) {}
Simulation::~Simulation() = default;

std::optional<WorldId> Simulation::addWorld(const WorldSettings& settings) {
  auto& lands = world_->lands;
  if (world_->tick || lands.size() >= kMostWorlds) return std::nullopt;
  lands.push_back(std::make_unique<Land>(WorldId(lands.size()), settings));
  world_->seat();
  return lands.back()->id;
}

bool Simulation::setGround(const GroundSpec& spec, std::string& error, WorldId on) {
  Land* in = world_->land(on);
  if (!in || in->ground || world_->tick) {
    error = "the ground is laid once, before the first tick";
    return false;
  }
  in->ground = Ground::make(spec, {}, in->physics, error);
  if (!in->ground) return false;
  if (in->ground->radius() > 0) in->settings.planetRadius = in->ground->radius();
  world_->seat();
  return true;
}

bool Simulation::startWater(std::shared_ptr<Compute> compute, const WaterSettings& settings, std::string& error, WorldId on) {
  Land* in = world_->land(on);
  if (!in || !in->ground || in->water || world_->tick) {
    error = "water comes once, on a ground, before the first tick";
    return false;
  }
  error = world_->flood(*in, std::move(compute), settings, nullptr, {}, {});
  return error.empty();
}

/// Nothing is made in a world that is not there.
#define IN_LAND(...)                                                 \
  Land* const in = world_->land(on);                                 \
  return in ? world_->__VA_ARGS__ : EntityId{}
EntityId Simulation::addSolid(std::span<const PackedVec3> vertices, std::span<const uint32_t> indices, const Pose& pose, WorldId on) {
  IN_LAND(solid(*in, {{vertices.begin(), vertices.end()}, {indices.begin(), indices.end()}, pose}));
}
EntityId Simulation::addSolidBox(DVec3 half, const Pose& at, WorldId on) { IN_LAND(box(*in, {half, at})); }
EntityId Simulation::addLoose(const LooseSpec& spec, WorldId on) { IN_LAND(loose(*in, spec)); }
EntityId Simulation::addShip(const ShipSpec& spec, WorldId on) { IN_LAND(ship(*in, spec)); }
bool Simulation::setSpring(EntityId spring, float flow) {
  Spring* s = world_->find<Spring>(spring);
  if (!s || !(flow >= 0) || !std::isfinite(flow)) return false;
  s->flow = flow, world_->on(world_->directory.find(spring)).springsChanged = true;
  return true;
}
EntityId Simulation::addSpring(DVec3 at, float flow, WorldId on) { IN_LAND(spring(*in, {at, flow})); }
EntityId Simulation::addTurbine(const TurbineSpec& spec, WorldId on) { IN_LAND(turbine(*in, spec, true)); }
EntityId Simulation::addLamp(const LampSpec& spec, WorldId on) { IN_LAND(lamp(*in, spec, true)); }
EntityId Simulation::addPole(const PoleSpec& spec, WorldId on) { IN_LAND(pole(*in, spec)); }
EntityId Simulation::addTransformer(const TransformerSpec& spec, WorldId on) { IN_LAND(transformer(*in, spec)); }
EntityId Simulation::join(DVec3 at, Vec3 heading, WorldId on) { IN_LAND(player(*in, at, heading)); }
#undef IN_LAND
EntityId Simulation::addCable(EntityId a, EntityId b, float metres, int aSide, int bSide) {
  return world_->cable(a, b, metres, aSide, bSide);
}
bool Simulation::remove(EntityId id) {
  const entt::entity e = world_->directory.find(id);
  // Of what is built a part is taken away, not a piece of the grid.
  if (e != entt::null && world_->registry.all_of<Pieces>(e)) return false;
  if (const PartRef part = partOf(id); part.construct) return world_->unbuild(part) == Outcome::Done;
  return world_->remove(id);
}

bool Simulation::setParts(const std::filesystem::path& file, std::string& error) {
  if (world_->parts) error = "what can be built is known already";
  else world_->parts = readParts(file, error);
  return error.empty();
}
Simulation::Made Simulation::build(const Build& how, WorldId on) { return world_->build(how, on); }
Outcome Simulation::unbuild(PartRef part) { return world_->unbuild(part); }
Outcome Simulation::tie(const Tie& how) { return world_->tie(how); }
Simulation::Made Simulation::build(const Assemble& how, WorldId on) { return world_->build(how, on); }
Outcome Simulation::program(const Program& how) { return world_->program(how); }
void Simulation::laptop(const Program& how) {
  auto& mine = world_->laptop;
  if (!mine) mine = std::make_unique<Controller>(), mine->name = "Laptop PLC";
  if (how.wipe) mine->wipe();
  else if (!how.run) mine->stop();
  else if (!how.source.empty() && how.source.size() <= kLongestProgram) mine->run(how.source);
  else mine->resume();
}
std::optional<ProgramState> Simulation::laptop() const {
  if (!world_->laptop) return std::nullopt;
  ProgramState s = world_->laptop->state();
  s.name = world_->laptop->name;
  return s;
}
void Simulation::ageWater(bool ages) {
  for (auto& in : world_->lands)
    if (in->water) in->water->age(ages);
}
Outcome Simulation::design(const Design& how) { return world_->design(how); }
Outcome Simulation::flip(const Switch& how) { return world_->flip(how); }
const Changes& Simulation::catchUp() { return world_->catchUp(); }
Outcome Simulation::press(const Press& how) { return world_->press(how); }
std::optional<ScreenState> Simulation::screen(EntityId id) const { return world_->screen(id); }
std::optional<ProgramState> Simulation::program(EntityId id) const { return world_->program(id); }
Outcome Simulation::set(const Set& how) { return world_->set(how.machine, how.open); }

void Simulation::dig(DVec3 at, float radius, WorldId on) {
  if (Land* in = world_->land(on); in && in->ground && radius > 0) in->cuts.push_back({at, radius, false, on});
}
void Simulation::fill(DVec3 at, float radius, WorldId on) {
  if (Land* in = world_->land(on); in && in->ground && radius > 0) in->cuts.push_back({at, radius, true, on});
}
void Simulation::sculpt(const Cut& cut) {
  if (Land* in = world_->land(cut.on); in && in->ground && (cut.undo || cut.radius > 0) && (cut.shape != Cut::Shape::Stamp || cut.stamp)) in->cuts.push_back(cut);
}
void Simulation::setGeology(uint32_t seed) {
  world_->geologySeed = seed;
  for (auto& in : world_->lands) in->geology.reset(), in->fields.clear(), in->veins.clear();
}
std::vector<OilSpot> Simulation::prospect(DVec3 round, WorldId on) { return world_->prospect(on, round); }
void Simulation::pour(DVec3 at, float radius, WorldId on) {
  if (Land* in = world_->land(on); in && in->water && radius > 0) in->pours.push_back({at, radius});
}

void Simulation::input(EntityId player, const Input& input) {
  Player* p = world_->find<Player>(player);
  // They count round, so that a long game does not end them.
  if (!p || int32_t(input.sequence - p->input.sequence) <= 0) return;
  const Vec3 h = input.heading;
  if (!std::isfinite(h.x + h.y + h.z) || !std::isfinite(input.pitch)) return;
  if ((input.keys & kUp) && !(p->input.keys & kUp)) p->jump = true;
  p->input = input;
  if (std::isfinite(input.yaw + input.nod)) p->yaw += std::clamp(input.yaw, -1.0f, 1.0f), p->nod += std::clamp(input.nod, -1.0f, 1.0f);
}

const Changes& Simulation::step(std::span<const Request> requests) { return world_->step(requests); }
void Simulation::save(const std::filesystem::path& folder) { world_->saves.push_back(folder); }
void Simulation::save(const SceneFile& scene) { world_->saves.push_back(scene); }

std::unique_ptr<Simulation> Simulation::load(const std::filesystem::path& folder, std::shared_ptr<Compute> compute, std::string& error) {
  auto simulation = std::make_unique<Simulation>();
  error = simulation->world_->read(folder, std::move(compute));
  return error.empty() ? std::move(simulation) : nullptr;
}

std::unique_ptr<Simulation> Simulation::open(const SceneSpec& spec, std::shared_ptr<Compute> compute,
                                             std::vector<std::string>& skipped, std::string& error,
                                             std::vector<Pose>* placed) {
  auto simulation = std::make_unique<Simulation>();
  error = simulation->world_->open(spec, std::move(compute), skipped, placed);
  return error.empty() ? std::move(simulation) : nullptr;
}

EntityId Simulation::part(PartRef part) const {
  const Construct::Part* p = world_->find(part);
  return p && p->machine != entt::null ? world_->id(p->machine) : EntityId{};
}
PartRef Simulation::partOf(EntityId machine) const {
  const Machine* m = world_->find<Machine>(machine);
  return m ? m->part : PartRef{};
}
const std::shared_ptr<const Parts>& Simulation::parts() const { return world_->parts; }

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
         .swimming = b.swimming != 0, .standing = {}, .carried = vec(b.carried), .wet = p->wet.has_value(), .over = 0, .flow = {}, .on = on(id)};
  if (const Aboard* a = world_->registry.try_get<Aboard>(world_->directory.find(id))) g.aboard = world_->id(a->ship), g.helm = a->helm, g.seat = Vec3(a->seat.at);
  if (const uint64_t tag = lf_loose_tag(world_->lands[g.on]->physics, b.standing)) g.standing = world_->id(untag(tag));
  if (p->wet) g.over = p->wet->over, g.flow = p->wet->flow;
  return g;
}
std::optional<MachineState> Simulation::machine(EntityId id) const {
  const Machine* machine = world_->find<Machine>(id);
  return machine ? std::optional(machine->state) : std::nullopt;
}

std::optional<ShipState> Simulation::ship(EntityId id) const {
  return world_->find<Ship>(id) ? std::optional(world_->shipState(world_->directory.find(id))) : std::nullopt;
}
std::optional<Flight> Simulation::flight(EntityId id) const {
  const Ship* ship = world_->find<Ship>(id);
  return ship ? std::optional(ship->flight) : std::nullopt;
}

std::optional<double> Simulation::ground(DVec3 at, WorldId on) const {
  const Land* in = world_->land(on);
  if (!in || !in->ground) return std::nullopt;
  const Ray vertical{at, DVec3(in->up(at))};
  const auto solid = [&](double h) { return in->ground->solid(vertical.at(h)); };
  const bool under = solid(0);
  constexpr double kStep = 0.5, kFar = 1000;
  for (double h = kStep; h < kFar; h += kStep) {
    if (solid(under ? h : -h) == under) continue;
    double low = under ? h - kStep : -h, high = low + kStep;
    for (int i = 0; i < 16; ++i) (solid((low + high) / 2) ? low : high) = (low + high) / 2;
    return (low + high) / 2;
  }
  return std::nullopt;
}

std::optional<double> Simulation::waterOver(DVec3 at, WorldId on) const {
  const Land* in = world_->land(on);
  const auto wet = in && in->water ? in->water->at(at) : std::nullopt;
  return wet ? std::optional(wet->over) : std::nullopt;
}

size_t Simulation::worlds() const { return world_->lands.size(); }
const WorldSettings& Simulation::settings(WorldId on) const { return world_->lands.at(on)->settings; }
WorldId Simulation::on(EntityId id) const {
  const On* on = world_->find<On>(id);
  return on ? on->on : WorldId(0);
}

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

std::vector<EntityId> Simulation::ships() const {
  std::vector<EntityId> out;
  for (const auto [e, ship, id] : world_->registry.view<Ship, Id>().each()) out.push_back(id.id);
  std::ranges::sort(out);
  return out;
}

std::optional<Thing> Simulation::thing(EntityId id) const {
  const entt::entity e = world_->directory.find(id);
  if (e == entt::null) return std::nullopt;
  const auto& r = world_->registry;
  if (r.all_of<Player>(e)) return PersonSpec{};
  if (const auto* t = r.try_get<Loose>(e)) {
    if (t->isShip) return ShipSpec{t->spec.pose, t->spec.density, t->spec.awake};
    return t->spec;
  }
  if (const auto* t = r.try_get<Turbine>(e)) return t->spec;  // and it is a box as well
  if (const auto* t = r.try_get<Lamp>(e)) return t->spec;
  if (const auto* t = r.try_get<Plumbing>(e)) return t->spec;
  if (const auto* t = r.try_get<Pole>(e)) return t->spec;
  if (const auto* t = r.try_get<Transformer>(e)) return t->spec;
  if (const auto* t = r.try_get<Spring>(e)) return *t;
  if (const auto* t = r.try_get<Pieces>(e)) return world_->pieces(*t);
  if (const auto* t = r.try_get<Gate>(e)) return t->spec;
  if (const auto* t = r.try_get<LightSpec>(e)) return *t;
  if (const auto* t = r.try_get<CameraSpec>(e)) return *t;
  if (const auto* t = r.try_get<WaxSpec>(e)) return *t;
  if (const auto* t = r.try_get<GroupSpec>(e)) return *t;
  if (const auto* t = r.try_get<SolidMesh>(e)) return *t;
  if (const auto* t = r.try_get<Structure>(e)) return *t;
  if (const auto* t = r.try_get<SolidBox>(e)) return BlocksSpec{t->pose, {{{}, Vec3(t->half), true}}};
  if (const auto* t = r.try_get<Cable>(e))
    return CableSpec{world_->id(t->a), world_->id(t->b), t->metres, t->aSide, t->bSide, t->from, t->to};
  return std::nullopt;
}

std::optional<Guise> Simulation::guise(EntityId id) const {
  const auto it = world_->guises.find(id);
  return it == world_->guises.end() ? std::nullopt : std::optional(it->second);
}

std::optional<GroundSpec> Simulation::groundSpec(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->ground ? std::optional(in->ground->spec()) : std::nullopt;
}
std::shared_ptr<const LFCmsPlanet> Simulation::planet(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->ground ? in->ground->sharedPlanet() : nullptr;
}

bool Simulation::writeCuts(const std::filesystem::path& file, std::string& error, WorldId on) const {
  error.clear();
  const Land* in = world_->land(on);
  if (!in || !in->ground || !lf_cms_has_edits(in->ground->volume())) return false;
  char why[256]{};
  if (lf_cms_save(in->ground->volume(), file.c_str(), why, sizeof why) == 0) return true;
  error = why;
  return false;
}

std::optional<WaterSettings> Simulation::waterSettings(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->water ? std::optional(in->water->settings()) : std::nullopt;
}
std::optional<double> Simulation::sea(WorldId on) const {
  const auto water = waterSettings(on);
  return water ? water->sea : std::nullopt;
}
WaterLook Simulation::waterLook(WorldId on) {
  Land* in = world_->land(on);
  return in && in->water ? in->water->look() : WaterLook{};
}
void Simulation::lookFrom(DVec3 eye, WorldId on) {
  if (Land* in = world_->land(on)) in->watched = eye;
  if (Land* in = world_->land(on); in && in->water) in->water->lookFrom(eye);
}
WaterReport Simulation::water(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->water ? in->water->report() : WaterReport{};
}
std::vector<WaterBody> Simulation::waterBodies(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->water ? in->water->bodies() : std::vector<WaterBody>{};
}
void Simulation::markTiles(bool shown, WorldId on) {
  if (Land* in = world_->land(on); in && in->water) in->water->markTiles(shown);
}
std::span<const Jet> Simulation::jets(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->water ? in->water->jets() : std::span<const Jet>{};
}
std::span<const Line> Simulation::tileMarks(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->water ? in->water->marks() : std::span<const Line>{};
}
void Simulation::awaitWater() {
  for (auto& in : world_->lands)
    if (in->water) in->water->await();
}

Shown::Hit Simulation::cast(DVec3 origin, Vec3 ray, WorldId on) const {
  const Land* in = world_->land(on);
  if (!in) return {1, {}};
  double from[3];
  float along[3];
  put(from, origin), put(along, ray);
  uint64_t body = 0;
  const float far = lf_physics_ray_loose(in->physics, from, along, &body);
  const uint64_t tag = body ? lf_loose_tag(in->physics, body) : 0;
  return {far, tag ? world_->id(untag(tag)) : EntityId{}};
}

std::optional<DVec3> Simulation::groundAlong(DVec3 origin, Vec3 direction, WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->ground ? in->ground->along(origin, direction) : std::nullopt;
}

bool Simulation::inGround(DVec3 at, WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->ground && in->ground->solid(at);
}

void Simulation::shareWater(const std::vector<Spot>& points, float reach) {
  for (auto& in : world_->lands) in->sharedRound.clear();
  for (const Spot& p : points)
    if (Land* in = world_->land(p.on)) in->sharedRound.push_back(p.at);
  world_->sharedReach = reach;
}
std::vector<WaterTile> Simulation::sharedWater(uint64_t& since, WorldId on) const {
  std::vector<WaterTile> out;
  const Land* in = world_->land(on);
  if (!in || !in->water || std::exchange(since, in->water->sharedAt()) == in->water->sharedAt()) return out;
  for (const LFCmsWaterTile& t : in->water->shared())
    out.push_back({t.name, {t.centre[0], t.centre[1], t.centre[2]}, t.version, {t.bytes, t.size}, t.wet != 0});
  return out;
}
std::vector<uint8_t> Simulation::sharedLevels(WorldId on) const {
  const Land* in = world_->land(on);
  return in && in->water ? in->water->packedLevels() : std::vector<uint8_t>{};
}
std::optional<std::vector<uint8_t>> Simulation::sharedRivers(uint64_t& since, WorldId on) const {
  const Land* in = world_->land(on);
  if (!in || !in->water || std::exchange(since, in->water->riversChangedAt()) == in->water->riversChangedAt()) return std::nullopt;
  return in->water->packedRivers();
}

const std::optional<Sky>& Simulation::sky() const { return world_->sky; }
double Simulation::skyTime(double between) const { return world_->sky ? world_->sky->at(double(world_->tick) - 1 + between) : 0; }
const std::string& Simulation::surrounding() const { return world_->surrounding; }
void Simulation::surround(std::string file) { world_->surrounding = std::move(file); }
bool Simulation::setGravity(float gravity, WorldId on) {
  Land* in = world_->land(on);
  if (!in || !(gravity >= 0.1f && gravity <= 100)) return false;
  if (auto& sky = world_->sky; sky && in->settings.body) {
    CelestialBody& body = sky->bodies[size_t(*in->settings.body)];
    body.mu = double(gravity) * body.radius * body.radius;
    world_->next.sky = true;
  }
  in->settings.gravity = gravity;
  if (in->water) in->water->setGravity(gravity);
  return true;
}

bool Simulation::setSky(std::optional<Sky> sky, std::string& error) {
  if (sky && !(settings().planetRadius > 0)) error = "only a planet has a sky";
  else if (sky) error = sky->problem();
  if (!error.empty()) return false;
  if (sky) sky->since = world_->tick, world_->settle(*sky);
  world_->sky = std::move(sky);
  world_->seat();
  world_->next.sky = true;
  return true;
}

}  // namespace forge
