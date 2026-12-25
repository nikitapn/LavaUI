#pragma once
// How a ship flies: what is worked out from its state and its helm alone, for
// the simulation and for a client that guesses ahead. It is flown by velocity
// and not by forces, slower the nearer the ground is and what is ahead.
#include <algorithm>
#include <cmath>

#include "forge/ship.hpp"
#include "forge/simulation.hpp"
#include "lava_forge_physics.h"

namespace forge {

class Ground;

/// The fastest it goes, and as many times that with Shift, m/s.
constexpr float kShipSpeed = 1000, kShipBoost = 2.5f;
/// How fast it comes to a speed, by so much of what is missing a second.
constexpr float kEager = 1.6f;

/// Its world, as far as it matters to a ship. The solver has what is built, and
/// near what moves the ground.
struct Skies {
  LFPhysics* physics = nullptr;
  /// The ship's own, when it has one there.
  uint64_t body = 0;
  const Ground* ground = nullptr;
  double planetRadius = 0;
  std::optional<double> sea;
  Vec3 up(DVec3 at) const { return planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }
};
/// What somebody does at its helm.
struct Helming {
  uint16_t keys = 0;
  float yaw = 0, nod = 0;
};
/// Nobody at the helm: it lands. `afloat`: the water carries it.
void fly(Flight& f, const std::optional<Helming>& pilot, const Skies& skies, bool afloat);

/// What the solver makes of a tick of it in free air, near enough to guess by.
void glide(Flight& f);

/// From its origin: the middle of the box round it, how far it reaches from
/// there, and what it turns about.
struct ShipBody {
  Vec3 middle, centre;
  float reach;
};
const ShipBody& shipBody();
/// Nothing is solid round one that is high and fast: it sees the ground ahead
/// and comes to it slowly, and to make some all along its way takes long.
inline bool needsGround(const Flight& f) { return !f.engines || f.height < 30 || length(f.body.velocity) < 60; }
/// For lf_loose_add.
uint64_t addShip(LFPhysics* physics, const LooseState& state, float density, bool awake);

}  // namespace forge
