// The sky: where the sun, the moons and the planets are, and when
// (docs/forge-sky.md).
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <numbers>

#include "forge/simulation.hpp"
#include "planets.hpp"

namespace forge {
namespace {

constexpr double kPi = std::numbers::pi;
const Sky kSky = Sky::round(10000, 9.81);
const Sky::Seen& find(const Sky::State& s, int body) { return *std::ranges::find(s.others, body, &Sky::Seen::body); }

TEST(Sky, AnOrbitClosesAndKeepsKeplersLaws) {
  const double mu = 9.81e8;
  const Orbit orbit{1e5, 0.6, 0.4, 1, 2, 0.3};
  const double period = orbit.period(mu);
  EXPECT_NEAR(period, 6343.739849, 1e-5);
  EXPECT_LT(length(orbit.position(0, mu) - orbit.position(period, mu)), 1e-3);
  EXPECT_LT(length(orbit.position(777, mu) - orbit.position(777 + 1000 * period, mu)), 1);
  double first = 0;
  for (int k = 0; k < 40; ++k) {
    const double t = period * k / 40, h = 0.01;
    const DVec3 r = orbit.position(t, mu), v = (orbit.position(t + h, mu) - orbit.position(t - h, mu)) * (1 / (2 * h));
    EXPECT_NEAR(0.5 * dot(v, v) - mu / length(r), -mu / 2e5, 1e-3 * mu / 2e5) << "its energy";
    const double swept = length(cross(r, v));
    if (!k) first = swept;
    EXPECT_NEAR(swept, first, 1e-5 * first);
  }
}

TEST(Sky, TheSunRisesInTheEastAndADayIsADay) {
  const DVec3 place{10000, 0, 0}, east{0, 0, -1};  // north is +y
  for (const double start : {0.0, 5e5, 1e9}) {
    const double six = kSky.timeOfHour(6, place, start, 1);
    EXPECT_GE(six, start - 1);
    EXPECT_LT(six, start + 1.05 * kSky.dayLength);
    EXPECT_GT(dot(kSky.state(six, place, 1).sun.direction, east), 0.9);
    EXPECT_GT(kSky.state(kSky.timeOfHour(12, place, start, 1), place, 1).sun.direction.x, 0.9);
    EXPECT_LT(dot(kSky.state(kSky.timeOfHour(18, place, start, 1), place, 1).sun.direction, east), -0.9);
    for (const double hour : {0.0, 3.5, 12.0, 23.9})
      EXPECT_NEAR(std::remainder(kSky.hour(kSky.timeOfHour(hour, place, start, 1), place, 1) - hour, 24), 0, 0.01);
  }
  const double first = kSky.timeOfHour(12, place, 0, 1);
  double t = first;
  for (int i = 0; i < 30; ++i) t = kSky.timeOfHour(12, place, t + 0.5 * kSky.dayLength, 1);
  EXPECT_NEAR((t - first) / 30, kSky.dayLength, 0.01 * kSky.dayLength);
}

TEST(Sky, LeaningGivesSeasons) {
  const DVec3 place{0, 7071, 7071};  // 45 degrees north
  const double year = kSky.bodies[1].orbit->period(kSky.bodies[0].mu);
  double lo = 90, hi = -90;
  for (int k = 0; k < 16; ++k) {
    const double t = kSky.timeOfHour(12, place, year * k / 16, 1);
    const double high = std::asin(dot(kSky.state(t, place, 1).sun.direction, normalized(place))) * 180 / kPi;
    lo = std::min(lo, high), hi = std::max(hi, high);
  }
  EXPECT_NEAR(hi - lo, 36, 2);
}

TEST(Sky, TheMoonHasPhasesAndGoesDarkInThePlanetsShadow) {
  const double month = kSky.bodies[2].orbit->period(kSky.bodies[1].mu);
  double lo = 1, hi = 0;
  int shadowed = 0;
  for (int k = 0; k < 4000; ++k) {
    const Sky::State s = kSky.state(month * 6 * k / 4000, {10000, 0, 0}, 1);
    const Sky::Seen& moon = find(s, 2);
    lo = std::min(lo, moon.phase()), hi = std::max(hi, moon.phase());
    if (moon.sunlight >= 0.5) continue;
    ++shadowed;
    EXPECT_GT(moon.phase(), 0.9) << "only a full one can be in the planet's shadow";
  }
  EXPECT_LT(lo, 0.05);
  EXPECT_GT(hi, 0.95);
  EXPECT_GT(shadowed, 0);
  EXPECT_LT(shadowed, 400);
}

TEST(Sky, AnEclipseCoversTheSun) {
  EXPECT_EQ(Sky::covered(1, 2, 3), 0);
  EXPECT_EQ(Sky::covered(1, 2, 0.5), 1);
  EXPECT_NEAR(Sky::covered(2, 1, 0.5), 0.25, 1e-12);
  EXPECT_NEAR(Sky::covered(1, 1, 1), 0.391, 1e-3);
  Sky s = kSky;
  s.bodies[2].orbit->inclination = 0;
  const double month = s.bodies[2].orbit->period(s.bodies[1].mu);
  double least = 1;
  for (int k = 0; k < 4000; ++k) {
    const double t = month * k / 4000;
    const auto at = s.positions(t);
    least = std::min(least, s.state(t, normalized(s.toSurface(at[0] - at[1], t, 1)) * 10000, 1).sunShown);
  }
  EXPECT_EQ(least, 0);
}

TEST(Sky, FromAMoonThePlanetHangsStill) {
  const DVec3 eye{-1500, 0, 0};
  const double month = kSky.bodies[2].orbit->period(kSky.bodies[1].mu);
  for (int k = 0; k < 200; ++k) {
    const double t = month * 3 * k / 200;
    const Sky::State there = kSky.state(t, eye, 2);
    const Sky::Seen& home = find(there, 1);
    EXPECT_LT(home.direction.x, -0.99) << "it only sways";
    EXPECT_NEAR(find(kSky.state(t, {}, 2), 1).distance, find(kSky.state(t, {}, 1), 2).distance, 1e-6);
    // The stars are the same stars, and stand still.
    const DVec3 star{0.6, 0, 0.8};
    EXPECT_LT(length(kSky.toSystem(kSky.toSurface(star, t, 2), t, 2) - star), 1e-12);
    const DVec3 seen = kSky.toSurface(star, t, 2);
    EXPECT_NEAR(dot(there.toSystem[0], seen), star.x, 1e-12);
  }
  EXPECT_GT(kSky.dayOn(2), month);
}

TEST(Sky, CarriedToAnotherWorldEverythingIsSeenWhereItWas) {
  const DVec3 eye{30000, 21000, -44000}, v{-300, 900, 120};
  for (const double t : {0.0, 777.0, 98765.0}) {
    const DVec3 there = kSky.carried(eye, 1, 2, t);
    EXPECT_LT(length(kSky.carried(there, 2, 1, t) - eye), 1e-6);
    const Sky::State before = kSky.state(t, eye, 1), after = kSky.state(t, there, 2);
    for (const int body : {3, 4, 5}) {
      EXPECT_NEAR(find(before, body).distance, find(after, body).distance, 1e-3);
      EXPECT_LT(length(kSky.turned(find(before, body).direction, 1, 2, t) - find(after, body).direction), 1e-9);
    }
    EXPECT_NEAR(length(there), find(before, 2).distance, 1e-6);
  }
  Sky sky = kSky;
  for (const double speed : {0.0, 1.0, 40.0}) {
    sky.speed = speed;
    const double t = 4321;
    const DVec3 there = sky.carriedVelocity(v, eye, 1, 2, t), here = sky.carried(eye + v * 0.1, 1, 2, t + 0.1 * speed);
    EXPECT_LT(length(sky.carried(eye, 1, 2, t) + there * 0.1 - here), 0.05 * std::max(1.0, speed * speed));
  }
}

TEST(Sky, NonsenseIsRefused) {
  EXPECT_EQ(kSky.problem(), "");
  EXPECT_NE(Sky{}.problem(), "");
  Sky bad = kSky;
  bad.bodies[2].parent = 4;
  EXPECT_NE(bad.problem(), "");
  bad = kSky, bad.bodies[1].orbit->eccentricity = 1;
  EXPECT_NE(bad.problem(), "");
  bad = kSky, bad.home = 9;
  EXPECT_NE(bad.problem(), "");
  bad = kSky, bad.bodies[3].orbit.reset();
  EXPECT_NE(bad.problem(), "");
  bad = kSky, bad.speed = std::nan("");
  EXPECT_NE(bad.problem(), "");
  Simulation flat;
  std::string error;
  EXPECT_FALSE(flat.setSky(kSky, error)) << "over no planet";
}

/// Its clock is the world's, and a save goes on at the same moment.
TEST(Sky, GoesWithTheTicksAndASaveKeepsTheTime) {
  Simulation sim;
  std::string error;
  ASSERT_TRUE(sim.setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
  for (int i = 0; i < 50; ++i) sim.step();
  Sky sky = Sky::round(1000, 9.81);
  sky.time = 500, sky.speed = 20;
  ASSERT_TRUE(sim.setSky(sky, error)) << error;
  EXPECT_EQ(sim.skyTime(), 500);
  EXPECT_TRUE(sim.step().sky);
  EXPECT_FALSE(sim.step().sky) << "said once";
  for (int i = 0; i < 598; ++i) sim.step();
  EXPECT_NEAR(sim.skyTime(), 500 + 20 * 10, 1e-6);
  EXPECT_NEAR(sim.skyTime(0), sim.skyTime() - 20.0 / 60, 1e-6);

  const auto folder = files().path / "sky";
  sim.save(folder);
  ASSERT_EQ(sim.step().saves, std::vector<std::string>{""});
  auto again = Simulation::load(folder, nullptr, error);
  ASSERT_TRUE(again) << error;
  again->step();
  EXPECT_EQ(again->skyTime(), sim.skyTime());
  EXPECT_EQ(again->sky()->bodies, sim.sky()->bodies);
}

}  // namespace
}  // namespace forge
