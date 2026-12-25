#pragma once
// The sun, planets and moons of a world, on fixed orbits. Where everything is
// follows from the time alone: a save is one number, and nobody has to be told
// anything while it goes on.
//
// Metres, seconds and radians. The system's axes are fixed among the stars,
// with +y out of the plane the planets go round in; a planet's own +y is its
// north pole. Nothing here moves a world: its terrain and what stands on it
// stay, and the sky is turned about whoever looks (docs/forge-sky.md).
#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "forge/model.hpp"

namespace forge {

struct Orbit {
  double semiMajor = 0, eccentricity = 0;
  /// Tilt of its plane, and where it is tilted about.
  double inclination = 0, ascendingNode = 0;
  /// Where along it the body is closest, and where at time 0 (mean anomaly).
  double periapsis = 0, phase = 0;

  /// Once round something that pulls with `mu` (GM, m3/s2).
  double period(double mu) const;
  /// From what it goes round.
  DVec3 position(double time, double mu) const;
  bool valid() const;
  friend bool operator==(const Orbit&, const Orbit&) = default;
};

struct CelestialBody {
  std::string name;
  /// What it goes round, always an earlier one. None for the star, which is
  /// the first.
  std::optional<int> parent;
  std::optional<Orbit> orbit;
  double radius = 0;
  /// GM, m3/s2.
  double mu = 0;
  /// Linear, what it reflects; of the star the colour of its light.
  std::array<float, 3> color{};
  /// The scene's world that it is, when there is one to land on.
  std::optional<int32_t> node;
  friend bool operator==(const CelestialBody&, const CelestialBody&) = default;
};

struct Sky {
  std::vector<CelestialBody> bodies;
  /// Which of them the first world is.
  int home = 1;
  /// Seconds from noon to noon.
  double dayLength = 1440;
  /// How far the planet's axis leans.
  double tilt = 0;
  /// How many times faster than the world the sky goes.
  double speed = 1;
  /// Of the sky at the tick `since`.
  double time = 0;
  Tick since = 0;

  static constexpr double kShortestDay = 60, kLongestDay = 172800, kFastest = 1000;

  /// A star, a planet of this size with two moons, and two planets more.
  static Sky round(double radius, double gravity);
  /// Makes a planet of the scene one of the moons that are only seen: the first
  /// of home whose planet is none of `planets`. False when there is none left.
  bool settle(int32_t node, double radius, double gravity, std::span<const int32_t> planets);
  /// Why it cannot be used, or nothing.
  std::string problem() const;

  /// Its time at a tick, which may be a part of one.
  double at(double tick) const { return time + (tick - double(since)) / double(kTickRate) * speed; }
  /// The same sky, counted from another tick: for its speed to change.
  void rebase(Tick tick) { time = at(double(tick)), since = tick; }

  std::vector<DVec3> positions(double time) const;
  double dayOn(int body) const;
  /// A direction of the system in a body's own axes, which turn with it, and
  /// back.
  DVec3 toSurface(DVec3 v, double time, int body) const;
  DVec3 toSystem(DVec3 v, double time, int body) const;
  /// A direction, a place or a velocity in the space of `a`, in that of `b`.
  DVec3 turned(DVec3 v, int a, int b, double time) const { return toSurface(toSystem(v, time, a), time, b); }
  DVec3 carried(DVec3 p, int a, int b, double time) const;
  DVec3 carriedVelocity(DVec3 v, DVec3 p, int a, int b, double time) const;

  /// One thing in the sky.
  struct Seen {
    int body = 0;
    /// Towards it, in the planet's axes, and from it to the star.
    DVec3 direction, towardsSun;
    /// Half its width.
    double angularRadius = 0;
    double distance = 0;
    /// How much of the star's light reaches it past the planet, 0 to 1.
    double sunlight = 1;
    /// How much of its lit side is turned this way: 0 new, 1 full.
    double phase() const { return 0.5 * (1 - dot(direction, towardsSun)); }
  };
  struct State {
    Seen sun;
    /// How much of the star shows past what is before it, 0 to 1.
    double sunShown = 1;
    /// Farthest first.
    std::vector<Seen> others;
    /// The system's axes in the planet's own.
    std::array<DVec3, 3> toSystem;
  };
  /// From a point in a body's own space.
  State state(double time, DVec3 eye, int body) const;
  /// How much of a disc of radius `a` one of radius `b` covers, `apart`.
  static double covered(double a, double b, double apart);

  /// By the sun over a place, 0 to 24, 12 when it is highest.
  double hour(double time, DVec3 place, int body) const;
  /// The first time from `from` on when it is that hour there.
  double timeOfHour(double hour, DVec3 place, double from, int body) const;

  friend bool operator==(const Sky&, const Sky&) = default;

 private:
  bool locked(int body) const { return body != home && bodies[size_t(body)].parent != 0; }
  /// The planet a moon goes round with, or itself.
  int planetOf(int body) const;
  double turn(double time, int body) const;
};

}  // namespace forge
