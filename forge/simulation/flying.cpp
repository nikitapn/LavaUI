#include "flying.hpp"

#include <utility>

#include "ground.hpp"

namespace forge {

namespace ship {

std::span<const Hull> hulls() {
  static constexpr std::array kAll{
      box({-1.65f, -1.2f, -3.4f}, {1.65f, kFloor, 3}),
      box({-1.65f, kFloor, -3.4f}, {-1.5f, 1.3f, 3}),
      box({1.5f, kFloor, -3.4f}, {1.65f, 1.3f, 3}),
      box({-1.65f, 1.3f, -3.4f}, {1.65f, 1.5f, 3}),
      // Under the window, and the window.
      box({-1.5f, kFloor, -3.4f}, {1.5f, -0.1f, -3.25f}),
      box({-1.5f, -0.1f, -3.36f}, {1.5f, 1.3f, -3.29f}),
      kNose, kRamp,
      box({-0.55f, kFloor, -2.7f}, {0.55f, -0.05f, -2.4f}),
      box({-2.75f, -0.62f, -1.2f}, {-1.75f, 0.3f, 3.2f}), box({1.75f, -0.62f, -1.2f}, {2.75f, 0.3f, 3.2f}),
      box({-2.4f, kFeet, -2.6f}, {-2.1f, -1.45f, 2.8f}), box({2.1f, kFeet, -2.6f}, {2.4f, -1.45f, 2.8f}),
  };
  return kAll;
}

namespace {
Vec3 rounded(Vec3 v) {
  const auto one = [](float x) { return std::round(x * 4096) / 4096; };
  return {one(v.x), one(v.y), one(v.z)};
}
Vec3 level(Vec3 v) {
  const Vec3 flat{v.x, 0, v.z};
  return length(flat) > 1e-3f ? normalized(flat) : Vec3{0, 0, -1};
}
}  // namespace

PlayerState ashore(PlayerState in, const LooseState& ship) {
  in.at = outside(ship.pose, {in.at, {}}).at, in.velocity = ship.velocity, in.on = ship.on;
  in.up = ship.pose.turn.turn({0, 1, 0}), in.heading = ship.pose.turn.turn(in.heading);
  return in;
}
PlayerState aboard(PlayerState is, const LooseState& ship) {
  is.at = DVec3(rounded(Vec3(within(ship.pose, {is.at, {}}).at))), is.velocity = {}, is.up = {0, 1, 0};
  is.heading = is.helm ? Vec3{0, 0, -1} : rounded(level(ship.pose.turn.inverse().turn(is.heading)));
  return is;
}
LooseState ashore(LooseState in, const LooseState& ship) {
  in.pose = outside(ship.pose, in.pose), in.velocity = ship.velocity, in.on = ship.on;
  return in;
}
LooseState aboard(LooseState is, const LooseState& ship) {
  is.pose = within(ship.pose, is.pose), is.pose.at = DVec3(rounded(Vec3(is.pose.at))), is.velocity = is.spin = {};
  return is;
}

}  // namespace ship

namespace {

float ease(float eager) { return 1 - std::exp(-eager * kTickSeconds); }
Quat about(Vec3 axis, float angle) {
  const Vec3 v = axis * std::sin(angle / 2);
  return {v.x, v.y, v.z, std::cos(angle / 2)};
}

/// How far it is from `p` along `way` to the ground or the sea, roughly, or
/// `most`.
double clearance(const Skies& s, DVec3 p, Vec3 way, double most) {
  const double sea = s.planetRadius > 0 && s.sea ? s.planetRadius + *s.sea : 0;
  if (!s.ground && sea == 0) return most;
  for (double far = 0.5; far < most; far = far * 1.12 + 0.3) {
    const DVec3 q = p + DVec3(way) * far;
    if ((s.ground && s.ground->solid(q)) || length(q) < sea) return far;
  }
  return most;
}
/// The same to what is built.
double cast(const Skies& s, DVec3 p, Vec3 way, double most) {
  const double from[3] = {p.x, p.y, p.z};
  const Vec3 ray = way * float(most);
  const float along[3] = {ray.x, ray.y, ray.z};
  return double(lf_physics_ray_past(s.physics, from, along, s.body)) * most;
}

constexpr double kSees = 3000;

void turnOff(Flight& f) {
  f.engines = f.landing = f.righting = false;
  f.still = f.push = f.lift = 0;
  f.wish = {};
}

}  // namespace

void fly(Flight& f, const std::optional<Helming>& pilot, const Skies& skies, bool afloat) {
  const Pose& is = f.body.pose;
  const Vec3 up = skies.up(is.at), own = is.turn.turn({0, 1, 0}), velocity = f.body.velocity;
  const uint16_t keys = pilot ? pilot->keys : uint16_t(0), pressed = uint16_t(keys & ~std::exchange(f.keys, keys));
  const float climb = dot(velocity, up), upright = dot(own, up);
  const bool tipped = upright < 0.6f;

  const double down = std::min(clearance(skies, is.at, -up, kSees), cast(skies, is.at, -up, kSees));
  f.height = std::max(0.0, down + double(ship::kFeet));
  if (f.height > 2000 && skies.planetRadius > 0) f.height = std::max(f.height, length(is.at) - skies.planetRadius - 1000);

  if (!f.engines) {
    // Nobody falls out of the sky in it. From a wall it was set down on the
    // edge of it does: caught at once it would be put back there, for ever.
    const bool falls = f.height > 6 && climb < -12;
    f.still = tipped && length(velocity) < 0.5f ? f.still + kTickSeconds : 0;
    if (!falls && f.still <= 1 && !(keys & kUp)) return;
    f.righting = f.still > 1;
    f.engines = true;
    f.landing = falls && !(keys & kUp);
    f.turn = is.turn;
    f.still = 0;
  }
  if (pilot && !f.landing) f.turn = normalized(f.turn * about({0, 1, 0}, pilot->yaw) * about({1, 0, 0}, pilot->nod));

  const auto axis = [keys](Keys a, Keys b) { return float((keys & a) != 0) - float((keys & b) != 0); };
  const float ahead = axis(kForward, kBackward), aside = axis(kRight, kLeft), rise = axis(kUp, kDown), roll = axis(kRollLeft, kRollRight);
  if (!pilot) f.landing = true;
  else if (pressed & ~(kDown | kBoost)) f.landing = false;
  const float height = float(f.height);
  f.turn = normalized(f.turn * about({0, 0, 1}, roll * 1.2f * kTickSeconds));
  const Vec3 nose = f.turn.turn({0, 0, -1}), top = f.turn.turn({0, 1, 0}), right = f.turn.turn({1, 0, 0});
  if (f.landing || height < 10) {
    // Level, to stand on its feet.
    const Vec3 tilt = cross(top, up);
    const float angle = std::atan2(length(tilt), dot(top, up));
    if (angle > 1e-3f) f.turn = normalized(about(length(tilt) > 1e-4f ? normalized(tilt) : right, angle * ease(2.5f)) * f.turn);
  } else if (roll == 0 && height < 4000) {
    // The horizon comes level by itself where there is one.
    if (const Vec3 flat = cross(nose, up); length(flat) > 0.25f) {
      const Vec3 want = normalized(flat);
      f.turn = normalized(about(nose, std::atan2(dot(cross(right, want), nose), dot(right, want)) * ease(0.9f)) * f.turn);
    }
  }

  // Up and down are the planet's near it, and the ship's own far out.
  Vec3 way = nose * ahead + right * aside + (height < 4000 ? up : top) * rise;
  if (f.landing) way = -up;
  if (f.righting) {
    way = up, f.landing = true;
    f.righting = upright < 0.97f;
  }
  const bool boost = keys & kBoost;
  f.wish = {};
  if (length(way) > 1e-3f) {
    way = normalized(way);
    // Slower the nearer the ground is, and what is ahead.
    const float most = kShipSpeed * (boost ? kShipBoost : 1);
    float speed = f.righting ? 3 : std::min(8 + 0.7f * height, most) * (boost ? 1.6f : 1);
    const float sinks = -dot(way, up);
    if (sinks > 0.1f) speed = std::min(speed, (1.2f + 0.45f * height) / sinks);
    if (height < float(kSees)) {
      const ShipBody& body = shipBody();
      const DVec3 middle = is.at + DVec3(is.turn.turn(body.middle));
      const double free = std::min(clearance(skies, middle, way, kSees), cast(skies, middle, way, kSees));
      speed = std::min(speed, 1.2f + 0.6f * std::max(0.0f, float(free) - body.reach) + (sinks > 0.5f ? 0.45f * height : 0));
    }
    f.wish = way * std::min(speed, most);
  }
  f.push += ((f.landing ? 0.12f : ahead > 0 ? (boost ? 1 : 0.75f) : 0.18f) - f.push) * ease(6);
  f.lift += ((rise > 0 ? 1 : height < 4000 ? 0.5f : 0) - f.lift) * ease(6);

  // Down when it is told to go down and does not: on the ground, or on
  // something built.
  const bool stands = (!f.righting && f.landing) || (rise < 0 && ahead == 0 && aside == 0);
  const bool touches = (height < 3 && climb > -0.3f) || length(velocity) < 0.3f;
  f.still = stands && touches ? f.still + kTickSeconds : 0;
  if (f.still > 0.5f || (stands && afloat)) turnOff(f);
}

void glide(Flight& f) {
  LooseState& s = f.body;
  s.velocity = s.velocity + (f.wish - s.velocity) * ease(kEager);
  Quat q = f.turn * s.pose.turn.inverse();
  if (q.w < 0) q = {-q.x, -q.y, -q.z, -q.w};
  s.spin = (s.spin + (Vec3{q.x, q.y, q.z} * 10.0f - s.spin) * ease(10)) * (1 / (1 + 0.1f * kTickSeconds));
  const Vec3 centre = shipBody().centre;
  const DVec3 about(s.pose.turn.turn(centre));
  const float fast = length(s.spin);
  if (fast > 1e-6f) s.pose.turn = normalized(forge::about(s.spin * (1 / fast), fast * kTickSeconds) * s.pose.turn);
  s.pose.at += about + DVec3(s.velocity) * double(kTickSeconds) - DVec3(s.pose.turn.turn(centre));
}

const ShipBody& shipBody() {
  static const ShipBody body = [] {
    ShipBody b{};
    LFPhysics* physics = lf_physics_create();
    const uint64_t id = addShip(physics, {}, 250, false);
    LFLoose s{};
    float centre[3];
    if (lf_loose_get(physics, id, &s)) b.middle = Vec3{float(s.middle[0]), float(s.middle[1]), float(s.middle[2])}, b.reach = s.reach;
    if (lf_loose_centre(physics, id, centre)) b.centre = {centre[0], centre[1], centre[2]};
    lf_physics_destroy(physics);
    return b;
  }();
  return body;
}

uint64_t addShip(LFPhysics* physics, const LooseState& state, float density, bool awake) {
  const auto hulls = ship::hulls();
  const std::vector<uint32_t> counts(hulls.size(), 8);
  const Pose& p = state.pose;
  const double at[3] = {p.at.x, p.at.y, p.at.z};
  const float turn[4] = {p.turn.x, p.turn.y, p.turn.z, p.turn.w};
  return lf_loose_add(physics, &hulls[0][0].x, counts.data(), uint32_t(counts.size()), density, ship::kFriction, at, turn, awake);
}

}  // namespace forge
