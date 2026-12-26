#pragma once
// The small ship as it is to touch and to be in: a cabin open
// at the back over a ramp, a helm behind a window, an engine on each side. Its
// nose is towards -Z and up is +Y; the origin is in the middle of the cabin.
#include <array>
#include <span>

#include "forge/model.hpp"

namespace forge::ship {

constexpr float kFloor = -1.0f;
/// What it stands on, under the origin.
constexpr float kFeet = -1.6f;
/// Where the pilot stands, between the feet.
constexpr Vec3 kHelm{0, kFloor, -1.75f};
/// The cabin's inside, whose things fly along.
constexpr Vec3 kHoldLow{-1.5f, kFloor - 0.1f, -3.25f}, kHoldHigh{1.5f, 1.35f, 3.2f};
constexpr bool inHold(Vec3 p) {
  return p.x > kHoldLow.x && p.x < kHoldHigh.x && p.y > kHoldLow.y && p.y < kHoldHigh.y && p.z > kHoldLow.z && p.z < kHoldHigh.z;
}
/// The engines and the lifters, for their flames.
constexpr std::array<Vec3, 2> kEngines{{{-2.25f, -0.2f, 3.3f}, {2.25f, -0.2f, 3.3f}}};
constexpr std::array<Vec3, 4> kLifters{{{-2.25f, -0.62f, -0.2f}, {2.25f, -0.62f, -0.2f}, {-2.25f, -0.62f, 2.4f}, {2.25f, -0.62f, 2.4f}}};
/// A ship's floor holds what is in it when it stands on a slope.
constexpr float kFriction = 1.6f;

/// What it is to touch: convex, eight points each.
using Hull = std::array<PackedVec3, 8>;
std::span<const Hull> hulls();
/// Between two upright rectangles, by two corners of each.
constexpr Hull corners(Vec3 a, Vec3 b, Vec3 c, Vec3 d) {
  return {packed(a), {b.x, a.y, a.z}, packed(b), {a.x, b.y, a.z}, packed(c), {d.x, c.y, c.z}, packed(d), {c.x, d.y, c.z}};
}
constexpr Hull box(Vec3 lo, Vec3 hi) { return corners(lo, {hi.x, hi.y, lo.z}, {lo.x, lo.y, hi.z}, hi); }
constexpr Hull kNose = corners({-1.65f, -1.2f, -3.4f}, {1.65f, -0.1f, -3.4f}, {-0.75f, -1.0f, -4.9f}, {0.75f, -0.55f, -4.9f});
constexpr Hull kRamp = corners({-1.3f, -1.2f, 2.95f}, {1.3f, kFloor, 2.95f}, {-1.3f, kFeet, 4.7f}, {1.3f, kFeet + 0.04f, 4.7f});

/// A direction or a place in the space of something that stands at `at`, and
/// back from there.
inline Pose within(const Pose& at, const Pose& p) {
  const Quat back = at.turn.inverse();
  return {DVec3(back.turn(Vec3(p.at - at.at))), normalized(back * p.turn)};
}
inline Pose outside(const Pose& at, const Pose& p) { return {at.at + DVec3(at.turn.turn(Vec3(p.at))), normalized(at.turn * p.turn)}; }

/// Somebody or something aboard, whose place is told in the ship's space, where
/// it is as the ship is.
PlayerState ashore(PlayerState in, const LooseState& ship);
LooseState ashore(LooseState in, const LooseState& ship);
/// And in the ship's space. Rounded, for it to stay the same while the ship moves.
PlayerState aboard(PlayerState is, const LooseState& ship);
LooseState aboard(LooseState is, const LooseState& ship);

}  // namespace forge::ship
