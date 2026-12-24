#pragma once
// What a world is made of, and what it does in a tick. Private to the
// simulation: entities, bodies and floods never leave it.
#include <array>
#include <entt/entity/registry.hpp>
#include <limits>
#include <set>

#include "directory.hpp"
#include "forge/simulation.hpp"
#include "ground.hpp"
#include "walking.hpp"
#include "water.hpp"

namespace forge {

struct Id {
  EntityId id;
};

struct Solid {
  uint64_t body;
  LFPhysicsMesh* mesh;
};
/// Triangles it was made of, or a box, which holds water.
struct SolidMesh {
  std::vector<Vec3> vertices;
  std::vector<uint32_t> indices;
  Pose pose;
};
struct SolidBox {
  DVec3 half;
  Pose pose;
};
/// What is built and stays put: boxes along the axes of one frame, and as many
/// as there are, one body.
struct Structure {
  struct Block {
    Vec3 middle, half;
    bool stopsWater = true;
  };
  Pose pose;
  std::vector<Block> blocks;
  uint32_t construct = 0;
};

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
  PlayerState told;
  /// The last answers, by request id.
  std::array<Result, 64> answers{};
};

struct Spring {
  DVec3 at;
  float flow;
};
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
};

struct Simulation::World {
  WorldSettings settings;
  LFPhysics* physics = lf_physics_create();
  entt::registry registry;
  Directory directory;
  /// In the order they are stepped in, that of their ids.
  std::vector<entt::entity> players, machines, cables;
  Tick tick = 0;
  Work work;
  /// The last tick's, and what has gathered for the next.
  Changes changes, next;

  std::unique_ptr<Ground> ground;
  std::unique_ptr<Water> water;
  bool waterStopped = false;
  struct Cut {
    DVec3 at;
    float radius;
    bool add;
  };
  std::vector<Cut> cuts;
  std::vector<std::pair<DVec3, float>> pours;
  /// Dug or built, and the lakes have not looked at it yet.
  bool unfollowed = false;
  bool springsChanged = false, pipesChanged = false, boxesChanged = false;
  /// Asleep where water moves.
  std::vector<entt::entity> lapped;

  std::vector<std::filesystem::path> saves;
  /// Of the last save, which the next one's files are not called.
  uint64_t serial = 0;

  std::vector<LFPull> pulls;
  std::vector<LFMoved> moved;
  std::vector<Ground::Anchor> anchors;

  ~World();

  Vec3 up(DVec3 at) const { return settings.planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }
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
  EntityId solid(SolidMesh mesh, EntityId as = {});
  EntityId box(const SolidBox& box, EntityId as = {});
  bool wall(entt::entity e, const SolidBox& box);
  template <class T>
  EntityId machine(const T& of, DVec3 at, bool on, EntityId as);
  EntityId loose(const LooseSpec& spec, EntityId as = {}, const LooseState* state = nullptr);
  EntityId player(DVec3 at, Vec3 heading, EntityId as = {});
  EntityId spring(const Spring& spring, EntityId as = {});
  EntityId turbine(const TurbineSpec& spec, bool on, EntityId as = {});
  EntityId lamp(const LampSpec& spec, bool on, EntityId as = {});
  EntityId pole(const PoleSpec& spec, EntityId as = {});
  EntityId transformer(const TransformerSpec& spec, EntityId as = {});
  EntityId structure(Structure structure, EntityId as = {});
  EntityId cable(EntityId a, EntityId b, float metres, int aSide = 0, int bSide = 0, EntityId as = {});
  bool remove(EntityId id);

  // players.cpp
  void take(entt::entity player, entt::entity thing);
  void letGo(entt::entity player, bool throwing);
  Outcome act(entt::entity player, const Lift& lift);
  Outcome act(entt::entity player, const LetGo& how);
  Outcome act(entt::entity player, const Switch& how);
  void answer(const Request& request);
  void walk(entt::entity player);
  void strain(entt::entity player);
  PlayerState playerState(entt::entity player) const;

  // loose.cpp
  void rouse(entt::entity thing);
  void rest(entt::entity thing);
  void rouseIn(const Ground::Box& box);
  std::vector<entt::entity> touching(const Ground::Box& box);
  void surround();
  void pull();
  void settle();

  // flow.cpp
  void takeWater();
  void giveWater();
  Pipes pipes() const;
  std::vector<LFCmsSolid> solids() const;
  void electrify();
  /// Over the middle of a loose thing, no less than its reach under it.
  std::pair<float, Vec3> sea(const Loose& loose) const;
  /// Wakes those of `lapped` whose water is not what they fell asleep with,
  /// and leaves the others in it.
  void rouseLapped(bool flooded);
  void gatherSleepers(std::span<const Ground::Box> boxes);

  // checkpoint.cpp
  std::string write(const std::filesystem::path& folder);
  std::string read(const std::filesystem::path& folder, std::shared_ptr<Compute> compute);
  /// Starts the water among what is built and who is there already, with what
  /// was saved of it.
  std::string flood(std::shared_ptr<Compute> compute, const WaterSettings& settings, const Water::Restored* saved,
                    const std::string& file, const std::string& edits);

  // scene.cpp
  std::string open(const SceneSpec& spec, std::shared_ptr<Compute> compute, std::vector<std::string>& skipped);

  const Changes& step(std::span<const Request> requests);
};

LooseState looseState(const LFLoose& s);
/// What a body carries of its entity. One more, as 0 is none.
inline uint64_t tagOf(entt::entity e) { return uint64_t(entt::to_integral(e)) + 1; }
inline entt::entity untag(uint64_t tag) { return entt::entity(uint32_t(tag - 1)); }

inline void put(float (&to)[3], Vec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
inline void put(double (&to)[3], DVec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
inline void put(float (&to)[4], Quat q) { to[0] = q.x, to[1] = q.y, to[2] = q.z, to[3] = q.w; }
inline Vec3 vec(const float (&v)[3]) { return {v[0], v[1], v[2]}; }
inline DVec3 vec(const double (&v)[3]) { return {v[0], v[1], v[2]}; }

}  // namespace forge
