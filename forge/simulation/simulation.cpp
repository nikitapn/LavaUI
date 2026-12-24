#include "forge/simulation.hpp"

#include <algorithm>
#include <array>
#include <entt/entity/registry.hpp>
#include <utility>

#include "directory.hpp"
#include "walking.hpp"

namespace forge {

namespace {

// What an entity is made of. Bodies are the solver's, and never leave here.
struct Id {
  EntityId id;
};
struct Solid {
  uint64_t body;
  LFPhysicsMesh* mesh;
};
struct Loose {
  uint64_t body;
  float mass, reach;
  DVec3 middle;
  LooseState state;
};
/// The solver moves it. Only these are gone through in a tick.
struct Awake {};
struct HeldBy {
  entt::entity player;
};
struct Hold {
  entt::entity thing;
  /// Turned so against the way they face.
  Quat turn;
  float strained = 0;
};
struct Player {
  Walking walk;
  Input input;
  bool jump = false;
  PlayerState told;
  /// The last answers, by request id.
  std::array<Result, 64> answers{};
};

void put(float (&to)[3], Vec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
void put(double (&to)[3], DVec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
void put(float (&to)[4], Quat q) { to[0] = q.x, to[1] = q.y, to[2] = q.z, to[3] = q.w; }
Vec3 vec(const float (&v)[3]) { return {v[0], v[1], v[2]}; }
DVec3 vec(const double (&v)[3]) { return {v[0], v[1], v[2]}; }

// One more than the entity, as 0 is none.
uint64_t tagOf(entt::entity e) { return uint64_t(entt::to_integral(e)) + 1; }
entt::entity untag(uint64_t tag) { return entt::entity(uint32_t(tag - 1)); }

LooseState looseState(const LFLoose& s) {
  return {{vec(s.position), {s.rotation[0], s.rotation[1], s.rotation[2], s.rotation[3]}}, vec(s.velocity), vec(s.spin), s.awake == 0};
}

}  // namespace

struct Simulation::World {
  WorldSettings settings;
  LFPhysics* physics = lf_physics_create();
  entt::registry registry;
  Directory directory;
  /// In the order they are stepped in, that of their ids.
  std::vector<entt::entity> players;
  Tick tick = 0;
  Work work;
  /// The last tick's, and what has gathered for the next.
  Changes changes, next;
  std::vector<LFPull> pulls;
  std::vector<LFMoved> moved;

  ~World() {
    lf_physics_destroy(physics);  // before the meshes its bodies are made of
    for (auto [e, solid] : registry.view<Solid>().each()) lf_physics_mesh_destroy(solid.mesh);
  }

  Vec3 up(DVec3 at) const { return settings.planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }

  EntityId id(entt::entity e) const {
    const Id* known = registry.valid(e) ? registry.try_get<Id>(e) : nullptr;
    return known ? known->id : EntityId{};
  }

  EntityId enrol(entt::entity e) {
    const EntityId id = directory.add(e);
    registry.emplace<Id>(e, id);
    next.added.push_back(id);
    return id;
  }

  void rouse(entt::entity thing) {
    if (registry.all_of<Awake>(thing)) return;
    registry.emplace<Awake>(thing);
    lf_loose_wake(physics, registry.get<Loose>(thing).body);
  }

  // MARK: Hands

  void take(entt::entity player, entt::entity thing) {
    const Walking& walk = registry.get<Player>(player).walk;
    const Quat turn = normalized(walk.bearing().inverse() * registry.get<Loose>(thing).state.pose.turn);
    registry.emplace<Hold>(player, thing, turn);
    registry.emplace<HeldBy>(thing, player);
    rouse(thing);
    next.holds.push_back({id(thing), id(player)});
  }

  /// It goes on as fast as the hands went, or is thrown.
  void letGo(entt::entity player, bool throwing) {
    const entt::entity thing = registry.get<Hold>(player).thing;
    const Loose& loose = registry.get<Loose>(thing);
    const Walking& walk = registry.get<Player>(player).walk;
    const Vec3 v = throwing ? thrown(walk, loose.mass) : walk.velocity();
    float to[3];
    put(to, v);
    lf_loose_set_velocity(physics, loose.body, to);
    registry.remove<Hold>(player);
    registry.remove<HeldBy>(thing);
    next.holds.push_back({id(thing), {}});
  }

  // MARK: Requests

  Outcome act(entt::entity player, const Lift& lift) {
    if (registry.all_of<Hold>(player)) return Outcome::HandsFull;
    const entt::entity thing = directory.find(lift.thing);
    const Loose* loose = thing == entt::null ? nullptr : registry.try_get<Loose>(thing);
    if (!loose) return Outcome::NoSuchThing;
    if (registry.all_of<HeldBy>(thing)) return Outcome::Taken;
    if (loose->mass * settings.gravity > kStrength) return Outcome::TooHeavy;
    const Walking& walk = registry.get<Player>(player).walk;
    if (length(loose->middle - walk.head()) > kArmsReach + loose->reach) return Outcome::TooFar;
    take(player, thing);
    return Outcome::Done;
  }

  Outcome act(entt::entity player, const LetGo& how) {
    if (!registry.all_of<Hold>(player)) return Outcome::HandsEmpty;
    letGo(player, how.throwing);
    return Outcome::Done;
  }

  void answer(const Request& request) {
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
      const Outcome outcome = std::visit([&](const auto& action) { return act(e, action); }, request.action);
      known = {request.player, request.id, outcome, tick};
    }
    next.results.push_back(known);
  }

  // MARK: A tick

  void walk(entt::entity e) {
    Player& p = registry.get<Player>(e);
    Walking& w = p.walk;
    w.up = up(w.at());
    w.heading = across(p.input.heading, w.up);
    w.pitch = std::clamp(p.input.pitch, -1.4f, 1.3f);
    LFWalkerInput in{};
    put(in.up, w.up);
    put(in.wish, wish(w, p.input.keys));
    in.jump = std::exchange(p.jump, false);
    in.rise = (p.input.keys & kUp) != 0;
    in.sink = (p.input.keys & kDown) != 0;
    in.gravity = settings.gravity;
    lf_walker_step(physics, &w.body, &in, kTickSeconds);
  }

  /// What is caught on something slips out of the hands.
  void strain(entt::entity e) {
    Hold* hold = registry.try_get<Hold>(e);
    if (!hold) return;
    const Loose& loose = registry.get<Loose>(hold->thing);
    const DVec3 to = hands(registry.get<Player>(e).walk, loose.reach);
    hold->strained = length(to - loose.middle) > kStrainMetres ? hold->strained + kTickSeconds : 0;
    if (hold->strained > kStrainSeconds) letGo(e, false);
  }

  void pull() {
    pulls.clear();
    for (auto [e, loose] : registry.view<Loose, Awake>().each()) {
      LFPull& p = pulls.emplace_back();
      p = {};
      p.body = loose.body;
      put(p.gravity, up(loose.middle) * -settings.gravity);
      if (const HeldBy* held = registry.try_get<HeldBy>(e)) {
        const Walking& w = registry.get<Player>(held->player).walk;
        p.carried = 1;
        put(p.hands, hands(w, loose.reach));
        put(p.turn, normalized(w.bearing() * registry.get<Hold>(held->player).turn));
      }
    }
    work.pulled = uint32_t(pulls.size());
  }

  /// Takes in what the solver moved, and nothing else.
  void settle() {
    moved.resize(std::max<size_t>(moved.capacity(), 64));
    uint32_t n = lf_physics_moved(physics, moved.data(), uint32_t(moved.size()));
    if (n > moved.size()) {
      moved.resize(n);
      n = lf_physics_moved(physics, moved.data(), n);
    }
    work.moved = n;
    for (uint32_t i = 0; i < n; ++i) {
      const entt::entity e = untag(moved[i].tag);
      Loose& loose = registry.get<Loose>(e);
      loose.state = looseState(moved[i].state);
      loose.middle = vec(moved[i].state.middle);
      // Held still it would fall asleep, and stay behind when they go on.
      if (loose.state.asleep && registry.all_of<HeldBy>(e)) loose.state.asleep = false;
      if (loose.state.asleep) registry.remove<Awake>(e);
      else registry.emplace_or_replace<Awake>(e);
      next.loose.push_back({id(e), loose.state});
    }
  }

  PlayerState playerState(entt::entity e) const {
    const Player& p = registry.get<Player>(e);
    const Hold* hold = registry.try_get<Hold>(e);
    PlayerState s;
    s.at = p.walk.at(), s.velocity = p.walk.velocity();
    s.up = p.walk.up, s.heading = p.walk.heading, s.pitch = p.walk.pitch;
    s.onGround = p.walk.body.on_ground != 0;
    if (const uint64_t tag = lf_loose_tag(physics, p.walk.body.standing)) s.standing = id(untag(tag));
    if (hold) s.holding = id(hold->thing);
    s.input = p.input.sequence;
    return s;
  }

  const Changes& step(std::span<const Request> requests) {
    ++tick;
    work = {};
    for (const Request& r : requests) answer(r);
    for (entt::entity e : players) walk(e);
    for (entt::entity e : players) strain(e);
    pull();
    lf_physics_step(physics, pulls.data(), uint32_t(pulls.size()), kTickSeconds);
    ++work.physicsSteps;
    settle();
    for (entt::entity e : players) {
      const PlayerState now = playerState(e);
      if (PlayerState& told = registry.get<Player>(e).told; now != told) next.players.push_back({id(e), told = now});
    }
    next.tick = tick;
    std::swap(changes, next);
    next.clear();
    return changes;
  }
};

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

EntityId Simulation::addSolid(std::span<const Vec3> vertices, std::span<const uint32_t> indices, const Pose& pose) {
  static_assert(sizeof(Vec3) == 3 * sizeof(float));
  LFPhysicsMesh* mesh = lf_physics_mesh_create(&vertices.data()->x, sizeof(Vec3), uint32_t(vertices.size()), indices.data(),
                                               uint32_t(indices.size()));
  if (!mesh) return {};
  double at[3];
  float turn[4];
  put(at, pose.at), put(turn, pose.turn);
  const entt::entity e = world_->registry.create();
  world_->registry.emplace<Solid>(e, lf_physics_add(world_->physics, mesh, at, turn), mesh);
  return world_->enrol(e);
}

EntityId Simulation::addSolidBox(DVec3 size, const Pose& at) {
  const Vec3 half(size);
  std::array<Vec3, 8> v;
  for (int i = 0; i < 8; ++i) v[i] = {i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z};
  static constexpr uint32_t sides[] = {0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5, 0, 1, 5, 0, 5, 4,
                                       2, 6, 7, 2, 7, 3, 0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6};
  return addSolid(v, sides, at);
}

EntityId Simulation::addLoose(const LooseSpec& spec) {
  World& w = *world_;
  double at[3];
  float turn[4];
  put(at, spec.pose.at), put(turn, spec.pose.turn);
  const uint32_t count = uint32_t(spec.hull.size());
  if (!count) return {};
  const uint64_t body = lf_loose_add(w.physics, &spec.hull.data()->x, &count, 1, spec.density, spec.friction, at, turn, spec.awake);
  LFLoose s;
  if (!body || !lf_loose_get(w.physics, body, &s)) return {};
  const entt::entity e = w.registry.create();
  lf_loose_set_tag(w.physics, body, tagOf(e));
  w.registry.emplace<Loose>(e, body, s.mass, s.reach, vec(s.middle), looseState(s));
  if (spec.awake) w.registry.emplace<Awake>(e);
  const EntityId id = w.enrol(e);
  w.next.loose.push_back({id, looseState(s)});
  return id;
}

EntityId Simulation::join(DVec3 at, Vec3 heading) {
  World& w = *world_;
  const entt::entity e = w.registry.create();
  Player& p = w.registry.emplace<Player>(e);
  put(p.walk.body.position, at);
  p.walk.up = w.up(at);
  p.walk.heading = p.input.heading = across(heading, p.walk.up);
  const EntityId id = w.enrol(e);
  w.players.insert(std::ranges::upper_bound(w.players, id, {}, [&w](entt::entity other) { return w.id(other); }), e);
  return id;
}

bool Simulation::remove(EntityId id) {
  World& w = *world_;
  const entt::entity e = w.directory.find(id);
  if (e == entt::null) return false;
  if (w.registry.all_of<Hold>(e)) w.letGo(e, false);
  if (const HeldBy* held = w.registry.try_get<HeldBy>(e)) w.letGo(held->player, false);
  if (const Loose* loose = w.registry.try_get<Loose>(e)) lf_physics_remove(w.physics, loose->body);
  if (const Solid* solid = w.registry.try_get<Solid>(e)) {
    lf_physics_remove(w.physics, solid->body);
    lf_physics_mesh_destroy(solid->mesh);
  }
  std::erase(w.players, e);
  w.registry.destroy(e);
  w.directory.remove(id);
  // One that came and went between two ticks was never there.
  if (std::erase(w.next.added, id) == 0) w.next.removed.push_back(id);
  std::erase_if(w.next.loose, [id](const auto& of) { return of.id == id; });
  return true;
}

void Simulation::input(EntityId player, const Input& input) {
  const entt::entity e = world_->directory.find(player);
  Player* p = e == entt::null ? nullptr : world_->registry.try_get<Player>(e);
  // They count round, so that a long game does not end them.
  if (!p || int32_t(input.sequence - p->input.sequence) <= 0) return;
  const Vec3 h = input.heading;
  if (!std::isfinite(h.x + h.y + h.z) || !std::isfinite(input.pitch)) return;
  if ((input.keys & kUp) && !(p->input.keys & kUp)) p->jump = true;
  p->input = input;
}

const Changes& Simulation::step(std::span<const Request> requests) { return world_->step(requests); }
Tick Simulation::tick() const { return world_->tick; }
const Work& Simulation::work() const { return world_->work; }

std::optional<LooseState> Simulation::loose(EntityId id) const {
  const entt::entity e = world_->directory.find(id);
  const Loose* loose = e == entt::null ? nullptr : world_->registry.try_get<Loose>(e);
  return loose ? std::optional(loose->state) : std::nullopt;
}

std::optional<PlayerState> Simulation::player(EntityId id) const {
  const entt::entity e = world_->directory.find(id);
  return e != entt::null && world_->registry.all_of<Player>(e) ? std::optional(world_->playerState(e)) : std::nullopt;
}

}  // namespace forge
