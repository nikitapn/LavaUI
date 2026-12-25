#pragma once
// What a world is made of, and what it does in a tick. Private to the
// simulation: entities, bodies and floods never leave it.
#include <array>
#include <entt/entity/registry.hpp>
#include <limits>
#include <set>

#include "directory.hpp"
#include "forge/ship.hpp"
#include "forge/simulation.hpp"
#include "ground.hpp"
#include "walking.hpp"
#include "water.hpp"

namespace forge {

struct Id {
  EntityId id;
};
/// Which world it is in. All its places are in that one's space.
struct On {
  WorldId on;
};

struct Solid {
  uint64_t body;
  LFPhysicsMesh* mesh;
};
using SolidMesh = MeshSpec;
/// It holds water.
struct SolidBox {
  DVec3 half;
  Pose pose;
};
/// What is built and stays put: boxes along the axes of one frame, and as many
/// as there are, one body.
using Structure = BlocksSpec;

struct Loose {
  LooseSpec spec;
  uint64_t body;
  float mass, reach;
  DVec3 middle;
  LooseState state;
  /// How far the water was over its middle when it was last pulled at, no
  /// less than -reach, and how it ran: what it fell asleep with.
  float sea = -std::numeric_limits<float>::max();
  Vec3 flow{};
  bool isShip = false;
};
/// It is loose as well.
struct Ship {
  Flight flight;
  ShipState told;
  entt::entity pilot = entt::null;
  /// Players, the pilot too, and loose things.
  std::vector<entt::entity> aboard;
};
/// Held in a ship: where, in its space. A loose thing has no body then.
struct Aboard {
  entt::entity ship;
  Pose seat;
  bool helm = false;
  /// Of a loose thing, from its origin.
  Vec3 middle{};
};
/// The solver moves it. Only these are gone through in a tick.
struct Awake {};
/// It sleeps on ground that has to stay.
struct Pinned {
  DVec3 at;
  double reach;
};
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
  /// What they turned a helm by since it was last asked.
  float yaw = 0, nod = 0;
  /// What they stood in at the last step.
  std::optional<Wet> wet;
  PlayerState told;
  /// The last answers, by request id.
  std::array<Result, 64> answers{};
};

using Spring = SpringSpec;
struct Machine {
  DVec3 at;
  MachineState state, told;
  PartRef part{};
};
struct Turbine {
  TurbineSpec spec;
};
struct Lamp {
  LampSpec spec;
};
struct Pole {
  PoleSpec spec;
};
struct Transformer {
  TransformerSpec spec;
};
struct Cable {
  entt::entity a, b;
  float metres;
  int aSide, bSide;
  DVec3 from, to;
};

/// One of the worlds: its ground, its water and the solver for what moves
/// there. Nothing in it says where among the stars it is.
struct Land {
  Land(WorldId id, WorldSettings settings) : id(id), settings(std::move(settings)) {}
  /// Its meshes are its entities', and go after it.
  ~Land() {
    water.reset();   // it reads the ground
    ground.reset();  // and that has bodies
    lf_physics_destroy(physics);
  }
  Land(const Land&) = delete;
  Land& operator=(const Land&) = delete;

  Vec3 up(DVec3 at) const { return settings.planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }

  WorldId id;
  WorldSettings settings;
  LFPhysics* physics = lf_physics_create();
  std::unique_ptr<Ground> ground;
  std::unique_ptr<Water> water;
  bool waterStopped = false;
  std::vector<DVec3> sharedRound;
  std::vector<Cut> cuts;
  std::vector<std::pair<DVec3, float>> pours;
  /// Dug or built, and the lakes have not looked at it yet.
  bool unfollowed = false;
  bool springsChanged = false, pipesChanged = false, boxesChanged = false;
  /// Asleep where water moves.
  std::vector<entt::entity> lapped;

  // Of this tick.
  std::vector<LFPull> pulls;
  std::vector<Ground::Anchor> anchors;
  std::vector<DVec3> eyes;
};

struct Simulation::World {
  /// One at least.
  std::vector<std::unique_ptr<Land>> lands;
  std::optional<Sky> sky;
  entt::registry registry;
  Directory directory;
  /// In the order they are stepped in, that of their ids.
  std::vector<entt::entity> players, machines, cables;
  Tick tick = 0;
  Work work;
  /// The last tick's, and what has gathered for the next.
  Changes changes, next;
  float sharedReach = 0;

  std::vector<std::filesystem::path> saves;
  /// Of the last save, which the next one's files are not called.
  uint64_t serial = 0;

  std::vector<LFMoved> moved;

  explicit World(const WorldSettings& first) { lands.push_back(std::make_unique<Land>(0, first)); }
  ~World();

  Land& on(entt::entity e) { return *lands[registry.get<On>(e).on]; }
  const Land& on(entt::entity e) const { return *lands[registry.get<On>(e).on]; }
  /// Null when there is none.
  Land* land(WorldId id) const { return id < lands.size() ? lands[id].get() : nullptr; }
  void seat();
  /// Gives those of the worlds that it does not know a moon of it each.
  void settle(Sky& sky) const;

  EntityId id(entt::entity e) const;
  EntityId enrol(entt::entity e, EntityId as = {});
  void line(std::vector<entt::entity>& in, entt::entity e);
  template <class T>
  T* find(EntityId id) {
    const entt::entity e = directory.find(id);
    return e == entt::null ? nullptr : registry.try_get<T>(e);
  }
  template <class T>
  const T* find(EntityId id) const {
    const entt::entity e = directory.find(id);
    return e == entt::null ? nullptr : registry.try_get<T>(e);
  }

  // Making things. `as`: the id one had in a save.
  entt::entity create(const Land& in);
  EntityId solid(Land& in, SolidMesh mesh, EntityId as = {});
  EntityId box(Land& in, const SolidBox& box, EntityId as = {});
  bool wall(entt::entity e, const SolidBox& box);
  template <class T>
  EntityId machine(Land& in, const T& of, DVec3 at, bool on, EntityId as);
  EntityId loose(Land& in, const LooseSpec& spec, EntityId as = {}, const LooseState* state = nullptr, bool isShip = false);
  EntityId ship(Land& in, const ShipSpec& spec, EntityId as = {}, const LooseState* state = nullptr);
  EntityId player(Land& in, DVec3 at, Vec3 heading, EntityId as = {});
  EntityId spring(Land& in, const Spring& spring, EntityId as = {});
  EntityId turbine(Land& in, const TurbineSpec& spec, bool on, EntityId as = {});
  EntityId lamp(Land& in, const LampSpec& spec, bool on, EntityId as = {});
  EntityId pole(Land& in, const PoleSpec& spec, EntityId as = {});
  EntityId transformer(Land& in, const TransformerSpec& spec, EntityId as = {});
  EntityId structure(Land& in, Structure structure, EntityId as = {});
  EntityId cable(EntityId a, EntityId b, float metres, int aSide = 0, int bSide = 0,
                 const std::pair<DVec3, DVec3>* ends = nullptr, EntityId as = {});
  bool remove(EntityId id);

  // players.cpp
  void take(entt::entity player, entt::entity thing);
  void letGo(entt::entity player, bool throwing);
  Outcome act(entt::entity player, const Lift& lift);
  Outcome act(entt::entity player, const LetGo& how);
  Outcome act(entt::entity player, const Switch& how);
  Outcome act(entt::entity player, const Helm& helm);
  Outcome act(entt::entity player, const LeaveHelm&);
  Outcome act(entt::entity player, const SetDown& how);
  void answer(const Request& request);
  void walk(entt::entity player);
  void strain(entt::entity player);
  PlayerState playerState(entt::entity player) const;

  // loose.cpp
  void rouse(entt::entity thing);
  void rest(entt::entity thing);
  void rouseIn(const Land& in, const Ground::Box& box);
  std::vector<entt::entity> touching(const Land& in, const Ground::Box& box);
  void surround();
  void pull();
  void settle(Land& in);

  // ships.cpp
  bool embody(entt::entity thing, bool awake);
  void disembody(entt::entity thing);
  void seat(entt::entity ship, entt::entity e, const Pose& seat, bool helm);
  void alight(entt::entity e);
  void follow(entt::entity ship);
  void embark(entt::entity player, entt::entity ship);
  void takeOff(entt::entity ship);
  void putDown(entt::entity ship);
  void fly();
  void voyage();
  void carryOver(entt::entity ship, const Nearer& to, double time);
  ShipState shipState(entt::entity ship) const;

  // flow.cpp
  void takeWater(Land& in);
  void giveWater(Land& in);
  Pipes pipes(const Land& in) const;
  std::vector<LFCmsSolid> solids(const Land& in) const;
  void electrify();
  /// Over the middle of a loose thing, no less than its reach under it.
  std::pair<float, Vec3> sea(const Land& in, const Loose& loose) const;
  /// Wakes those of `lapped` whose water is not what they fell asleep with,
  /// and leaves the others in it.
  void rouseLapped(Land& in, bool flooded);
  void gatherSleepers(Land& in, std::span<const Ground::Box> boxes);

  // checkpoint.cpp
  std::string write(const std::filesystem::path& folder);
  std::string read(const std::filesystem::path& folder, std::shared_ptr<Compute> compute);
  /// Starts the water among what is built and who is there already, with what
  /// was saved of it.
  std::string flood(Land& in, std::shared_ptr<Compute> compute, const WaterSettings& settings, const Water::Restored* saved,
                    const std::string& file, const std::string& edits);

  // scene.cpp
  std::string open(const SceneSpec& spec, std::shared_ptr<Compute> compute, std::vector<std::string>& skipped, std::vector<Pose>* placed);

  const Changes& step(std::span<const Request> requests);
};

LooseState looseState(const LFLoose& s, WorldId on);
/// What a body carries of its entity. One more, as 0 is none.
inline uint64_t tagOf(entt::entity e) { return uint64_t(entt::to_integral(e)) + 1; }
inline entt::entity untag(uint64_t tag) { return entt::entity(uint32_t(tag - 1)); }

inline void put(float (&to)[3], Vec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
inline void put(double (&to)[3], DVec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
inline void put(float (&to)[4], Quat q) { to[0] = q.x, to[1] = q.y, to[2] = q.z, to[3] = q.w; }
inline Vec3 vec(const float (&v)[3]) { return {v[0], v[1], v[2]}; }
inline DVec3 vec(const double (&v)[3]) { return {v[0], v[1], v[2]}; }

}  // namespace forge
