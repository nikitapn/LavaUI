// What Box3D is asked for (CLavaForgePhysics), by itself: walkers and loose
// crates of 0.6 m and 54 kg at the origin and on the side of a planet, where up
// is a slant and floats alone are a millimetre coarse.
#include "lava_forge_physics.h"

#include "forge/math.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <vector>

using namespace forge;

namespace {

struct Walk {
  bool jump = false, rise = false, sink = false;
  double up = 0;
};

struct Crate {
  float side = 0.6f, tall = 0.6f, density = 250;
};

class Place : public testing::TestWithParam<bool> {
 protected:
  LFPhysics* const physics = lf_physics_create();
  std::vector<LFPhysicsMesh*> meshes;
  std::vector<uint64_t> fixed, loose;
  DVec3 origin, up{0, 1, 0}, along{0, 0, 1}, side{1, 0, 0};
  float rotation[4]{0, 0, 0, 1};
  LFWalker walker{};
  /// The water's surface in the place's own axes, and how it runs along Z.
  std::optional<double> water;
  double current = 0, gravity = 9.81;
  /// Held up by hand, and where; flown, and how fast up.
  struct { uint64_t body = 0; DVec3 at; } held;
  struct { uint64_t body = 0; double climb = 0; } flown;

  void SetUp() override {
    if (!GetParam()) return;
    const double a = 0.7;
    up = {0, std::cos(a), std::sin(a)}, along = {0, -std::sin(a), std::cos(a)};
    origin = up * 10'131.7 + DVec3{3000, 0, 0};
    rotation[0] = float(std::sin(a / 2)), rotation[3] = float(std::cos(a / 2));
  }
  ~Place() override {
    lf_physics_destroy(physics);
    for (LFPhysicsMesh* m : meshes) lf_physics_mesh_destroy(m);
  }

  static void put(float (&to)[3], DVec3 v) { to[0] = float(v.x), to[1] = float(v.y), to[2] = float(v.z); }
  static void put(double (&to)[3], DVec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
  DVec3 world(double x, double y, double z) const { return origin + side * x + up * y + along * z; }
  DVec3 local(const double (&p)[3]) const {
    const DVec3 d = DVec3{p[0], p[1], p[2]} - origin;
    return {dot(d, side), dot(d, up), dot(d, along)};
  }

  /// A box between two corners, in the place's own axes.
  void box(Vec3 lo, Vec3 hi) {
    std::vector<float> xyz;
    for (int i = 0; i < 8; ++i) xyz.insert(xyz.end(), {i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z});
    constexpr uint32_t kSides[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    std::vector<uint32_t> indices;
    for (const auto& q : kSides) indices.insert(indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
    meshes.push_back(lf_physics_mesh_create(xyz.data(), 12, 8, indices.data(), uint32_t(indices.size())));
    const double at[3]{origin.x, origin.y, origin.z};
    fixed.push_back(lf_physics_add(physics, meshes.back(), at, rotation));
  }
  void field() { box({-20, -1, -20}, {20, 0, 20}); }

  uint64_t crate(double x, double y, double z, Crate is = {}) {
    std::vector<float> xyz;
    for (int i = 0; i < 8; ++i) xyz.insert(xyz.end(), {(i & 1 ? 1 : -1) * is.side / 2, (i & 2 ? 1 : -1) * is.tall / 2, (i & 4 ? 1 : -1) * is.side / 2});
    double at[3];
    put(at, world(x, y, z));
    const uint32_t count = 8;
    return loose.emplace_back(lf_loose_add(physics, xyz.data(), &count, 1, is.density, 0.6f, at, rotation, 1));
  }

  void step() {
    std::vector<LFPull> pulls;
    for (const uint64_t id : loose) {
      LFPull& p = pulls.emplace_back();
      p.body = id;
      put(p.gravity, up * -gravity);
      if (water) p.wet = 1, put(p.surface, world(0, *water, 0)), put(p.flow, along * current);
      if (held.body == id) p.carried = 1, put(p.hands, held.at), std::copy_n(rotation, 4, p.turn);
      if (flown.body == id) p.driven = 1, put(p.velocity, up * flown.climb), p.eager = 1.6f, std::copy_n(rotation, 4, p.turn);
    }
    lf_physics_step(physics, pulls.data(), uint32_t(pulls.size()), 1.0f / 60);
  }
  void run(double seconds) {
    for (int i = 0; i < int(seconds * 60); ++i) step();
  }

  LFLoose state(uint64_t id) const {
    LFLoose out{};
    EXPECT_EQ(lf_loose_get(physics, id, &out), 1u);
    return out;
  }
  /// Where the middle of a crate is.
  DVec3 at(uint64_t id) const { return local(state(id).middle); }
  DVec3 feet() const { return local(walker.position); }

  void stand(double x, double y, double z) { walker = {}, put(walker.position, world(x, y, z)); }
  void walk(double x, double z, double seconds, Walk how = {}) {
    for (int k = 0; k < std::lround(seconds * 60); ++k) {
      LFWalkerInput in{};
      put(in.up, up), put(in.wish, side * x + along * z + up * how.up), put(in.flow, along * current);
      in.jump = how.jump && k == 0, in.rise = how.rise, in.sink = how.sink;
      in.depth = float(water.value_or(-1e6) - feet().y), in.gravity = float(gravity);
      lf_walker_step(physics, &walker, &in, 1.0f / 60);
      if (!loose.empty()) step();
    }
  }
  float ray(DVec3 from, DVec3 way, uint64_t* body = nullptr) const {
    const double o[3]{from.x, from.y, from.z};
    const float r[3]{float(way.x), float(way.y), float(way.z)};
    return body ? lf_physics_ray_loose(physics, o, r, body) : lf_physics_ray(physics, o, r);
  }
};
INSTANTIATE_TEST_SUITE_P(Physics, Place, testing::Values(false, true), [](const auto& is) { return is.param ? "Planet" : "Flat"; });

}  // namespace

// MARK: Walkers

TEST_P(Place, WalksStandsAndStopsAtWalls) {
  field();
  box({-20, 0, 6}, {20, 3, 7});
  stand(0, 1, 0);
  walk(0, 0, 1.5);
  EXPECT_TRUE(walker.on_ground);
  EXPECT_NEAR(feet().y, 0, 0.01);
  const DVec3 still = feet();
  walk(0, 0, 2);
  EXPECT_NEAR(feet().y, still.y, 1e-3) << "it does not tremble";
  EXPECT_NEAR(feet().x, still.x, 1e-3);

  walk(0, 2.5, 1);
  EXPECT_NEAR(feet().z, 2.5, 0.15);
  // Into the wall at a slant: along it, not through it.
  walk(2, 4, 3);
  EXPECT_NEAR(feet().z, 6 - LF_WALKER_RADIUS, 0.03);
  EXPECT_GT(feet().x, 4);
  EXPECT_NEAR(feet().y, 0, 0.02);
}

TEST_P(Place, ClimbsStepsButNotAWall) {
  field();
  // A cell of the grid each, 0.25 m.
  for (int k = 1; k <= 8; ++k) box({-2, 0, float(k)}, {2, float(k) * 0.25f, 20});
  box({4, 0, 2}, {8, 0.75f, 20});
  stand(0, 0.2, 0);
  walk(0, 3, 4);
  EXPECT_NEAR(feet().y, 2, 0.03);
  // Down again, on its feet.
  walk(0, -3, 4);
  EXPECT_NEAR(feet().y, 0, 0.03);
  EXPECT_TRUE(walker.on_ground);

  stand(6, 0.2, 0);
  walk(0, 3, 3);
  EXPECT_NEAR(feet().y, 0, 0.05) << "too tall to step on";
  walk(0, 3, 2, {.jump = true});
  EXPECT_NEAR(feet().y, 0.75, 0.05) << "not to jump on";
}

TEST_P(Place, JumpsAndFallsAsThePlanetPulls) {
  field();
  // As fast off the ground, so 1/g as high and as long in the air.
  for (const auto& [pull, high] : {std::pair{1.62, 5.97}, {9.81, 0.95}, {25.0, 0.37}}) {
    gravity = pull;
    stand(0, 0.1, 0);
    walk(0, 0, 1);
    EXPECT_NEAR(feet().y, 0, 0.03) << "stands as high, whatever it weighs";
    double top = 0;
    int frames = 0;
    walk(0, 0, 1.0 / 60, {.jump = true});
    do walk(0, 0, 1.0 / 60), top = std::max(top, feet().y), ++frames;
    while (!walker.on_ground && frames < 900);
    EXPECT_NEAR(top, high, 0.04 + 0.02 * high);
    EXPECT_NEAR(frames / 60.0, 2 * 4.4 / pull, 0.1);
  }
  // The camera's ray sees the floor.
  EXPECT_NEAR(ray(world(0, 2, 0), up * -4), 0.5, 1e-3);
}

TEST_P(Place, FloatsDivesAndIsCarried) {
  box({-30, -11, -30}, {30, -10, 30});
  water = 0;
  stand(0, 6, 0);
  walk(0, 0, 1.4);
  EXPECT_LT(feet().y, -2) << "it goes under";
  walk(0, 0, 12);
  EXPECT_TRUE(walker.swimming);
  EXPECT_NEAR(feet().y, -LF_WALKER_FLOAT, 0.05) << "and comes up";
  walk(0, 0, 2, {.rise = true});
  EXPECT_NEAR(feet().y, -LF_WALKER_FLOAT, 0.05) << "not thrown out of the water";

  walk(0, 1.2, 3);
  EXPECT_NEAR(feet().z, 3.6, 0.5);
  walk(0, 0.8, 3, {.up = -0.9});
  EXPECT_LT(feet().y, -3) << "head first";
  walk(0, 0, 8, {.sink = true});
  EXPECT_GT(feet().y, -10.6) << "not through the bottom";
  walk(0, 0, 10, {.rise = true});
  EXPECT_NEAR(feet().y, -LF_WALKER_FLOAT, 0.05);

  const double z = feet().z;
  current = 2;
  walk(0, -1.2, 4);
  EXPECT_NEAR(feet().z - z, 0.8 * 4, 0.8) << "a river wins";
}

TEST_P(Place, WaterPushesFromTheKneesUp) {
  box({-3, -1, -30}, {3, 0, 30});
  current = 2, water = 0.3;
  stand(0, 0, 0);
  walk(0, 0, 3);
  EXPECT_NEAR(feet().z, 0, 0.02);
  water = 1.2;
  walk(0, 0, 3);
  EXPECT_FALSE(walker.swimming);
  EXPECT_GT(feet().z, 1);
}

TEST_P(Place, WadesInAndOutAndClimbsOverAnEdge) {
  // Steps under water down to 3 m, and a quay 0.4 m over it.
  for (int k = 0; k < 12; ++k) box({-3, -4, float(k)}, {3, -0.25f * float(k), k == 11 ? 30 : float(k + 1)});
  box({-3, -4, 20}, {3, 0.4f, 30});
  box({-3, -4, -60}, {3, 0.25f, 0});
  water = 0;
  stand(0, 0.4, -2);
  walk(0, 0, 1);
  walk(0, 1.8, 2.5);
  EXPECT_FALSE(walker.swimming);
  EXPECT_LT(feet().z, 2.45) << "slower than on land";
  walk(0, 1.8, 14);
  EXPECT_TRUE(walker.swimming);
  EXPECT_NEAR(feet().z, 20 - LF_WALKER_RADIUS, 0.05) << "the quay is in the way";
  walk(0, 1.2, 3, {.rise = true});
  EXPECT_NEAR(feet().y, 0.4, 0.05) << "out";
  EXPECT_TRUE(walker.on_ground);
  walk(0, -1.8, 25);
  EXPECT_NEAR(feet().y, 0.25, 0.05) << "back up the steps";
  EXPECT_FALSE(walker.swimming);
}

// MARK: Loose things

TEST_P(Place, AStackSettlesAndSleepsUntilItsSupportGoes) {
  field();
  std::vector<uint64_t> stack;
  for (int i = 0; i < 5; ++i) stack.push_back(crate(0, 0.31 + 0.62 * i, 0));
  run(4);
  std::vector<DVec3> rest;
  for (int i = 0; i < 5; ++i) {
    rest.push_back(at(stack[size_t(i)]));
    EXPECT_NEAR(rest.back().y, 0.3 + 0.6 * i, 0.03);
    EXPECT_FALSE(state(stack[size_t(i)]).awake) << i;
  }
  run(5);
  for (size_t i = 0; i < 5; ++i) EXPECT_EQ(length(at(stack[i]) - rest[i]), 0) << "asleep, it does not drift";
  lf_physics_remove(physics, fixed[0]);
  run(1);
  EXPECT_LT(at(stack[0]).y, -3);
  EXPECT_LT(at(stack[4]).y, 0);
}

TEST_P(Place, AFastFallDoesNotGoThroughTheGround) {
  field();
  const uint64_t id = crate(0, 200, 0);
  run(9);
  EXPECT_NEAR(at(id).y, 0.3, 0.05);
}

TEST_P(Place, AWalkerPushesACrateButNotAHeavyOne) {
  field();
  const uint64_t light = crate(0, 0.3, 1.5), safe = crate(4, 0.3, 1.5, {.density = 4000});
  run(1);
  stand(0, 0, 0);
  walk(0, 1.8, 4);
  EXPECT_GT(at(light).z, 3);
  EXPECT_GT(at(light).z, feet().z + 0.4) << "not walked through";
  EXPECT_NEAR(at(light).y, 0.3, 0.05) << "nor tipped over";
  stand(4, 0, 0);
  walk(0, 1.8, 3);
  EXPECT_NEAR(at(safe).z, 1.5, 0.05);
  EXPECT_LT(feet().z, 1);
}

TEST_P(Place, AWalkerStandsOnACrate) {
  field();
  const uint64_t id = crate(0, 0.3, 0);
  run(1);
  stand(0, 1, 0);
  walk(0, 0, 3);
  EXPECT_TRUE(walker.on_ground);
  EXPECT_EQ(walker.standing, id);
  EXPECT_NEAR(feet().y, 0.6, 0.03);
  EXPECT_NEAR(at(id).y, 0.3, 0.03);
}

TEST_P(Place, WoodFloatsAndDriftsAndStoneSinks) {
  field();
  water = 3;
  const uint64_t wood = crate(0, 1, -10), stone = crate(5, 2.5, -10, {.density = 2400});
  run(8);
  // A quarter as heavy as water, a quarter of it is under.
  EXPECT_NEAR(at(wood).y, 3.15, 0.04);
  EXPECT_NEAR(at(stone).y, 0.3, 0.05);
  run(6);
  EXPECT_FALSE(state(wood).awake) << "it sleeps on still water";
  current = 1;
  lf_loose_wake(physics, wood);
  const double from = at(wood).z;
  run(5);
  EXPECT_NEAR(at(wood).z - from, 5, 1.2);
}

TEST_P(Place, ARaftCarriesWhoeverStandsOnIt) {
  field();
  water = 3, current = 0.8;
  const uint64_t raft = crate(0, 3, -10, {.side = 3, .tall = 0.5f, .density = 300});
  run(3);
  stand(0, at(raft).y + 0.3, at(raft).z);
  walk(0, 0, 6);
  EXPECT_TRUE(walker.on_ground);
  EXPECT_EQ(walker.standing, raft);
  EXPECT_NEAR(feet().z, at(raft).z, 0.6);
  EXPECT_GT(feet().z, -7);
}

TEST_P(Place, ACarriedCrateIsHeldAndLetGo) {
  field();
  const uint64_t id = crate(0, 0.3, 1);
  run(1);
  held = {id, world(0, 1.2, 0.2)};
  run(1);
  EXPECT_NEAR(at(id).y, 1.2, 0.05);
  // Who carries it is not in its way.
  stand(0, 0, 0);
  walk(0, 0, 0.5);
  EXPECT_NEAR(feet().z, 0, 0.02);
  uint64_t seen = 0;
  EXPECT_EQ(ray(world(0, 1.2, -3), along * 6, &seen), 1) << "nor in the way of who looks";
  // But walls are.
  box({-2, 0, 2}, {2, 3, 2.5f});
  held.at = world(0, 1.2, 4);
  run(1);
  EXPECT_LT(at(id).z, 1.75);
  held = {};
  run(3);
  EXPECT_NEAR(at(id).y, 0.3, 0.05);
  EXPECT_LT(ray(world(0, 0.3, -3), along * 6, &seen), 1);
  EXPECT_EQ(seen, id);
  EXPECT_FALSE(state(id).awake) << "being looked at wakes nothing";
}

TEST_P(Place, WhatIsFlownClimbsHoversAndSetsItselfDown) {
  field();
  const uint64_t ship = crate(0, 1, 0, {.side = 4, .tall = 2});
  run(1);
  flown = {ship, 10};
  run(4);
  EXPECT_GT(at(ship).y, 25);
  flown.climb = 0;
  run(5);
  const double still = at(ship).y;
  run(3);
  EXPECT_NEAR(at(ship).y, still, 0.05);
  flown.climb = -4;
  run(12);
  EXPECT_NEAR(at(ship).y, 1, 0.1);
  flown = {};
  run(2);
  EXPECT_FALSE(state(ship).awake);
}

TEST_P(Place, SleepersAreFree) {
  field();
  for (int x = 0; x < 20; ++x)
    for (int z = 0; z < 20; ++z) crate(x * 1.5 - 14, 0.3, z * 1.5 - 14);
  run(2);
  for (const uint64_t id : loose) EXPECT_FALSE(state(id).awake);
  const auto began = std::chrono::steady_clock::now();
  for (int i = 0; i < 600; ++i) lf_physics_step(physics, nullptr, 0, 1.0f / 60);
  const double each = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count() / 600;
  std::printf("[physics] 400 sleeping crates: %.1f us a step\n", each);
  EXPECT_LT(each, 200);
}
