#pragma once
// How somebody on foot moves and carries: what is worked out from their input
// and state alone, for the simulation and for a client that guesses ahead.
#include "forge/model.hpp"
#include "lava_forge_physics.h"

namespace forge {

constexpr float kWalkSpeed = 1.8f, kRunSpeed = 5.5f;
constexpr float kHeadHeight = 1.62f;
/// What can be lifted, newtons (90 kg on Earth), and how far from the head.
constexpr float kStrength = 90 * 9.81f, kArmsReach = 2.8f;
/// Caught on something this far from the hands for this long, it slips out.
constexpr float kStrainMetres = 1.2f, kStrainSeconds = 0.6f;

struct Walking {
  LFWalker body{};
  Vec3 up{0, 1, 0};
  Vec3 heading{0, 0, 1};
  float pitch = 0;

  DVec3 at() const { return {body.position[0], body.position[1], body.position[2]}; }
  Vec3 velocity() const { return {body.velocity[0], body.velocity[1], body.velocity[2]}; }
  DVec3 head() const { return at() + DVec3(up * kHeadHeight); }
  Vec3 forward() const { return normalized(heading * std::cos(pitch) + up * std::sin(pitch)); }
  /// The way they face, standing up.
  Quat bearing() const { return fromAxes(normalized(cross(up, heading)), up, heading); }
};

/// `v` along the ground, or anything along it when it points straight up.
inline Vec3 across(Vec3 v, Vec3 up) {
  const Vec3 flat = v - up * dot(v, up);
  if (length(flat) > 1e-3f) return normalized(flat);
  return normalized(cross(up, std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}));
}

inline Vec3 wish(const Walking& w, uint16_t keys) {
  const auto axis = [keys](Keys a, Keys b) { return float((keys & a) != 0) - float((keys & b) != 0); };
  const Vec3 way = w.heading * axis(kForward, kBackward) + cross(w.heading, w.up) * axis(kRight, kLeft);
  return length(way) > 0 ? normalized(way) * (keys & kBoost ? kRunSpeed : kWalkSpeed) : Vec3{};
}

/// Where something `reach` large is held: before the chest, higher as they
/// look up, but never underfoot.
inline DVec3 hands(const Walking& w, float reach) {
  const float look = std::min(std::max(w.pitch, -0.7f), 0.9f), far = reach + 0.75f;
  return w.at() + DVec3(w.up * (1.25f + far * std::sin(look)) + w.heading * (far * std::cos(look)));
}

/// A push of so much, but nothing is thrown like a stone.
inline Vec3 thrown(const Walking& w, float mass) {
  return w.velocity() + normalized(w.forward() + w.up * 0.25f) * std::min(250 / std::max(mass, 1.0f), 9.0f);
}

}  // namespace forge
