#pragma once
// The one world that is right. It is told what players ask for, steps by whole
// ticks, and says what changed. Whoever runs it keeps the time; it draws
// nothing and sends nothing. All calls are made from one thread, and what is
// added or taken away between two ticks shows up in the next one's changes.
#include <memory>
#include <optional>
#include <span>

#include "forge/model.hpp"

namespace forge {

struct WorldSettings {
  float gravity = 9.81f;
  /// Down is towards the origin when there is a radius, else along -Y.
  double planetRadius = 0;
};

struct LooseSpec {
  Pose pose;
  /// The corners of a convex shape, in its own space.
  std::vector<Vec3> hull;
  float density = 250;  ///< kg/m3
  float friction = 0.6f;
  bool awake = true;

  /// A box round its own middle.
  static LooseSpec box(Vec3 size, float density, DVec3 at);
};

/// Counts of what the last tick touched: what lies still should not be in it.
struct Work {
  uint32_t physicsSteps = 0;
  uint32_t pulled = 0;
  uint32_t moved = 0;
};

class Simulation {
 public:
  explicit Simulation(const WorldSettings& settings = {});
  ~Simulation();
  Simulation(const Simulation&) = delete;
  Simulation& operator=(const Simulation&) = delete;

  /// Something that stays where it is: triangles, counter-clockwise from
  /// their front.
  EntityId addSolid(std::span<const Vec3> vertices, std::span<const uint32_t> indices, const Pose& at = {});
  /// A box round its own middle, `half` to each side.
  EntityId addSolidBox(DVec3 half, const Pose& at);
  /// Nothing when the shape has no room in it.
  EntityId addLoose(const LooseSpec& spec);
  EntityId join(DVec3 at, Vec3 heading = {0, 0, 1});
  /// False for an id of something that is gone. A player lets go of everything.
  bool remove(EntityId id);

  /// What a player holds down from the next tick on. Older than what is known
  /// already, it is left out.
  void input(EntityId player, const Input& input);

  /// One tick: the requests in the order given, then everything that moves.
  /// The answer is good until the next call.
  const Changes& step(std::span<const Request> requests = {});

  Tick tick() const;
  std::optional<LooseState> loose(EntityId id) const;
  std::optional<PlayerState> player(EntityId id) const;
  const Work& work() const;

 private:
  struct World;
  std::unique_ptr<World> world_;
};

}  // namespace forge
