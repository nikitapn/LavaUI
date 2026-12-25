#include "forge/sky.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace forge {

namespace {
constexpr double kTurn = 2 * std::numbers::pi;

DVec3 turnedX(DVec3 v, double a) { return {v.x, std::cos(a) * v.y - std::sin(a) * v.z, std::sin(a) * v.y + std::cos(a) * v.z}; }
DVec3 turnedY(DVec3 v, double a) { return {std::cos(a) * v.x + std::sin(a) * v.z, v.y, -std::sin(a) * v.x + std::cos(a) * v.z}; }
/// The part of a turn left over after whole ones, for a sky that has gone on
/// for a long time.
double part(double turns) { return std::fmod(turns, 1.0); }
/// Good for small ones too, unlike the arc cosine of a product.
double angle(DVec3 a, DVec3 b) { return 2 * std::asin(std::min(0.5 * length(a - b), 1.0)); }
bool finite(double v) { return std::isfinite(v); }
}  // namespace

double Orbit::period(double mu) const { return kTurn * std::sqrt(semiMajor * semiMajor * semiMajor / mu); }

DVec3 Orbit::position(double time, double mu) const {
  const double mean = std::remainder(phase + kTurn * part(time / period(mu)), kTurn);
  // Kepler's equation, E - e sin E = M, by Newton from a start that converges
  // for every e below 1.
  double anomaly = eccentricity < 0.8 ? mean : mean < 0 ? -std::numbers::pi : std::numbers::pi;
  for (int i = 0; i < 30; ++i) {
    const double step = (anomaly - eccentricity * std::sin(anomaly) - mean) / (1 - eccentricity * std::cos(anomaly));
    anomaly -= step;
    if (std::abs(step) < 1e-14) break;
  }
  const double x = semiMajor * (std::cos(anomaly) - eccentricity);
  const double z = semiMajor * std::sqrt(1 - eccentricity * eccentricity) * std::sin(anomaly);
  // Counter-clockwise seen from +y: from +x towards -z.
  return turnedY(turnedX(turnedY({x, 0, -z}, periapsis), inclination), ascendingNode);
}

bool Orbit::valid() const {
  return finite(semiMajor) && semiMajor > 0 && eccentricity >= 0 && eccentricity < 1 && finite(inclination) && finite(ascendingNode) &&
         finite(periapsis) && finite(phase);
}

Sky Sky::round(double radius, double gravity) {
  const double s = radius / 10000;  // everything keeps its size in the sky
  const auto deg = [](double d) { return d * std::numbers::pi / 180; };
  const auto pulls = [&](double g, double r) { return g * r * s * r * s; };
  Sky sky;
  sky.bodies = {
      {"Sun", {}, {}, 87000 * s, 2.1e13 * s * s * s, {1, 0.96f, 0.9f}, {}},
      {"Home", 0, Orbit{.semiMajor = 1e7 * s, .eccentricity = 0.02}, radius, gravity * radius * radius, {0.16f, 0.2f, 0.24f}, {}},
      {"Moon", 1, Orbit{80000 * s, 0.05, deg(9), deg(70), 0, deg(150)}, 1500 * s, pulls(1.6, 1500), {0.42f, 0.41f, 0.39f}, {}},
      {"Ember", 1, Orbit{165000 * s, 0.12, deg(-21), deg(10), 0, deg(260)}, 1300 * s, pulls(1.2, 1300), {0.42f, 0.2f, 0.13f}, {}},
      {"Dune", 0, Orbit{1.45e7 * s, 0.06, deg(2), 0, 0, deg(35)}, 14000 * s, pulls(7, 14000), {0.55f, 0.36f, 0.2f}, {}},
      {"Colossus", 0, Orbit{2.9e7 * s, 0.03, deg(1.3), 0, 0, deg(100)}, 160000 * s, pulls(20, 160000), {0.5f, 0.43f, 0.33f}, {}},
  };
  sky.tilt = deg(18);
  return sky;
}

bool Sky::settle(int32_t node, double radius, double gravity, std::span<const int32_t> planets) {
  for (CelestialBody& b : bodies) {
    if (b.parent != home || (b.node && std::ranges::find(planets, *b.node) != planets.end())) continue;
    b.node = node, b.radius = radius, b.mu = gravity * radius * radius;
    return true;
  }
  return false;
}

std::string Sky::problem() const {
  if (bodies.empty() || bodies[0].parent || bodies[0].orbit) return "the first body must be the star";
  if (bodies.size() > 256) return "there are too many bodies";
  if (home <= 0 || size_t(home) >= bodies.size()) return "home must be a body going round the star";
  for (size_t i = 0; i < bodies.size(); ++i) {
    const CelestialBody& b = bodies[i];
    if (!finite(b.radius) || !(b.radius > 0) || !finite(b.mu) || !(b.mu > 0) ||
        !std::ranges::all_of(b.color, [](float c) { return std::isfinite(c) && c >= 0; }))
      return b.name + " needs a size, gravity and colour";
    if (i && !(b.parent && *b.parent >= 0 && size_t(*b.parent) < i && b.orbit && b.orbit->valid())) return b.name + " must go round a body before it";
  }
  if (!(dayLength >= kShortestDay && dayLength <= kLongestDay && speed >= 0 && speed <= kFastest) || !finite(tilt) || !finite(time))
    return "the day, speed, tilt or time is out of range";
  return {};
}

std::vector<DVec3> Sky::positions(double time) const {
  std::vector<DVec3> out;
  out.reserve(bodies.size());
  for (const CelestialBody& b : bodies)
    out.push_back(b.parent && b.orbit ? out[size_t(*b.parent)] + b.orbit->position(time, bodies[size_t(*b.parent)].mu) : DVec3{});
  return out;
}

int Sky::planetOf(int body) const {
  while (bodies[size_t(body)].parent.value_or(0) != 0) body = *bodies[size_t(body)].parent;
  return body;
}

double Sky::dayOn(int body) const {
  if (!locked(body)) return dayLength;
  const CelestialBody &b = bodies[size_t(body)], &planet = bodies[size_t(planetOf(body))];
  return 1 / (1 / b.orbit->period(bodies[size_t(*b.parent)].mu) - 1 / planet.orbit->period(bodies[0].mu));
}

/// Among the stars. Noon to noon is a little more than once round, as the
/// planet has moved on along its orbit.
double Sky::turn(double time, int body) const {
  const double year = bodies[size_t(planetOf(body))].orbit->period(bodies[0].mu);
  return kTurn * (part(time / dayLength) + part(time / year));
}

/// A moon always turns the same side, its -x, to what it goes round.
DVec3 Sky::toSurface(DVec3 v, double time, int body) const {
  if (!locked(body)) return turnedY(turnedX(v, -tilt), -turn(time, body));
  const Orbit& o = *bodies[size_t(body)].orbit;
  // Evenly, while it goes round unevenly: what it goes round sways.
  const double round = kTurn * part(time / o.period(bodies[size_t(*bodies[size_t(body)].parent)].mu));
  return turnedY(turnedX(turnedY(v, -o.ascendingNode), -o.inclination), -(o.phase + round + o.periapsis));
}

DVec3 Sky::toSystem(DVec3 v, double time, int body) const {
  return {dot(toSurface({1, 0, 0}, time, body), v), dot(toSurface({0, 1, 0}, time, body), v), dot(toSurface({0, 0, 1}, time, body), v)};
}

DVec3 Sky::carried(DVec3 p, int a, int b, double time) const {
  const auto at = positions(time);
  return toSurface(toSystem(p, time, a) + (at[size_t(a)] - at[size_t(b)]), time, b);
}

/// The two worlds turn and pass each other, `speed` seconds of theirs in one of
/// the clock's: so it is from where it was and will be a moment off.
DVec3 Sky::carriedVelocity(DVec3 v, DVec3 p, int a, int b, double time) const {
  constexpr double h = 1.0 / 64;
  return (carried(p + v * h, a, b, time + h * speed) - carried(p - v * h, a, b, time - h * speed)) * (1 / (2 * h));
}

double Sky::covered(double a, double b, double d) {
  if (d >= a + b) return 0;
  if (d <= b - a) return 1;
  if (d <= a - b) return b * b / (a * a);
  const double x = (d * d + a * a - b * b) / (2 * d), y = (d * d + b * b - a * a) / (2 * d);
  const double lens = a * a * std::acos(std::clamp(x / a, -1.0, 1.0)) + b * b * std::acos(std::clamp(y / b, -1.0, 1.0)) -
                      d * std::sqrt(std::max(a * a - x * x, 0.0));
  return std::clamp(lens / (std::numbers::pi * a * a), 0.0, 1.0);
}

Sky::State Sky::state(double time, DVec3 eye, int body) const {
  const auto at = positions(time);
  const DVec3 here = at[size_t(body)];
  const auto wide = [&](int i, double far) { return std::asin(std::min(bodies[size_t(i)].radius / far, 1.0)); };
  const auto seen = [&](int i) {
    const DVec3 to = toSurface(at[size_t(i)] - here, time, body) - eye;
    const double far = std::max(length(to), 1.0);
    const DVec3 sun = toSurface(at[0] - at[size_t(i)], time, body);
    return Seen{i, to * (1 / far), i ? sun * (1 / std::max(length(sun), 1.0)) : to * (-1 / far), wide(i, far), far, 1};
  };
  State out;
  out.sun = seen(0);
  for (int i = 1; size_t(i) < bodies.size(); ++i) {
    if (i == body) continue;
    Seen s = seen(i);
    if (s.distance < out.sun.distance)
      out.sunShown = std::min(out.sunShown, 1 - covered(out.sun.angularRadius, s.angularRadius, angle(s.direction, out.sun.direction)));
    // In the planet's shadow: the star and the planet as seen from it.
    const DVec3 toHere = here - at[size_t(i)], toSun = at[0] - at[size_t(i)];
    const double dh = length(toHere), ds = length(toSun);
    if (dh < ds) s.sunlight = 1 - covered(wide(0, ds), wide(body, dh), angle(toHere * (1 / dh), toSun * (1 / ds)));
    out.others.push_back(s);
  }
  std::ranges::stable_sort(out.others, std::greater{}, &Seen::distance);
  out.toSystem = {toSurface({1, 0, 0}, time, body), toSurface({0, 1, 0}, time, body), toSurface({0, 0, 1}, time, body)};
  return out;
}

double Sky::hour(double time, DVec3 place, int body) const {
  const auto at = positions(time);
  const DVec3 sun = toSurface(at[0] - at[size_t(body)], time, body);
  // Longitude grows eastwards, the way the planet turns: from +x to -z.
  const double ahead = std::atan2(-place.z, place.x) - std::atan2(-sun.z, sun.x);
  const double h = 12 + ahead * 12 / std::numbers::pi;
  return h - 24 * std::floor(h / 24);
}

double Sky::timeOfHour(double hour, DVec3 place, double from, int body) const {
  double t = from;
  const double day = dayOn(body);
  // Hours by the sun are not quite even through the year: some passes are
  // within a second.
  for (int pass = 0; pass < 5; ++pass) {
    double ahead = (hour - this->hour(t, place, body)) / 24;
    ahead -= pass ? std::round(ahead) : std::floor(ahead);
    t += ahead * day;
  }
  return t;
}

}  // namespace forge
