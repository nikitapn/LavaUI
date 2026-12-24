// Two players and a crate on a floor (docs/forge-cpp-rewrite.md, stage 1): on
// flat ground and on the side of a planet.
#include <gtest/gtest.h>

#include <algorithm>
#include <ranges>

#include "forge/simulation.hpp"

namespace forge {
namespace {

/// A floor whose up, side and ahead are its own, wherever it is.
struct Place : testing::TestWithParam<bool> {
  static constexpr double kRadius = 10000;
  DVec3 origin, up{0, 1, 0}, side{1, 0, 0}, ahead{0, 0, 1};
  Quat turn;
  std::unique_ptr<Simulation> sim;
  EntityId floor;
  uint32_t sequence = 0;

  void SetUp() override { make(); }
  void make() {
    WorldSettings settings;
    if (GetParam()) {
      settings.planetRadius = kRadius;
      up = normalized(DVec3{0.36, 0.8, -0.48});
      side = normalized(cross(up, DVec3{0, 0, 1}));
      ahead = cross(side, up);
      origin = up * kRadius;
      turn = fromAxes(Vec3(side), Vec3(up), Vec3(ahead));
    }
    sim = std::make_unique<Simulation>(settings);
    floor = slab({-30, -1, -30}, {30, 0, 30});
  }
  /// In the place's own axes.
  EntityId slab(DVec3 lo, DVec3 hi) { return sim->addSolidBox((hi - lo) * 0.5, {at(lo, hi), turn}); }
  DVec3 at(DVec3 lo, DVec3 hi) const { return world((lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2); }
  DVec3 world(double x, double y, double z) const { return origin + side * x + up * y + ahead * z; }
  DVec3 local(DVec3 p) const { return {dot(p - origin, side), dot(p - origin, up), dot(p - origin, ahead)}; }

  EntityId crate(double x, double y, double z, float density = 250) {
    LooseSpec spec = LooseSpec::box({0.6f, 0.6f, 0.6f}, density, world(x, y, z));
    spec.pose.turn = turn;
    return sim->addLoose(spec);
  }
  /// Faces along the floor's own Z, or against it.
  EntityId player(double x, double z, bool back = false) { return sim->join(world(x, 0.02, z), Vec3(ahead * (back ? -1 : 1))); }
  void press(EntityId who, uint16_t keys, bool back = false, float pitch = 0) {
    sim->input(who, {++sequence, keys, Vec3(ahead * (back ? -1 : 1)), pitch});
  }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
  const Changes& ask(std::initializer_list<Request> requests) { return sim->step(std::span(requests.begin(), requests.size())); }
  DVec3 at(EntityId thing) const { return local(sim->loose(thing)->pose.at); }
  DVec3 where(EntityId who) const { return local(sim->player(who)->at); }
};
INSTANTIATE_TEST_SUITE_P(Ground, Place, testing::Bool(), [](const auto& p) { return p.param ? "Planet" : "Flat"; });

TEST_P(Place, WhoAskedFirstGetsIt) {
  for (const bool swapped : {false, true}) {
    make();
    const EntityId thing = crate(0, 0.31, 0);
    const EntityId one = player(0, -1.3), two = player(0, 1.3, true);
    run(60);
    const EntityId first = swapped ? two : one, second = swapped ? one : two;
    const Changes& c = ask({{first, 1, Lift{thing}}, {second, 1, Lift{thing}}});
    const Tick now = sim->tick();
    EXPECT_EQ(sim->work().physicsSteps, 1u);
    EXPECT_EQ(c.results, (std::vector<Result>{{first, 1, Outcome::Done, now}, {second, 1, Outcome::Taken, now}}));
    EXPECT_EQ(c.holds, (std::vector<Changes::Hold>{{thing, first}}));
    EXPECT_EQ(sim->player(first)->holding, thing);
    EXPECT_FALSE(sim->player(second)->holding);
    run(60);
    EXPECT_NEAR(at(thing).y, 1.25, 0.05) << "in the hands";

    // Whoever has it leaves: it falls, and the other can have it.
    EXPECT_TRUE(sim->remove(first));
    const Changes& after = sim->step();
    EXPECT_EQ(after.holds, (std::vector<Changes::Hold>{{thing, {}}}));
    EXPECT_EQ(after.removed, std::vector{first});
    EXPECT_FALSE(sim->player(first));
    run(120);
    EXPECT_NEAR(at(thing).y, 0.3, 0.03);
    EXPECT_EQ(ask({{second, 2, Lift{thing}}}).results[0].outcome, Outcome::Done);
    EXPECT_EQ(ask({{first, 2, LetGo{}}}).results[0].outcome, Outcome::NoSuchPlayer);
  }
}

TEST_P(Place, ARequestSentAgainIsNotDoneAgain) {
  const EntityId thing = crate(0, 0.31, 0), one = player(0, -1.3);
  run(60);
  ask({{one, 1, Lift{thing}}});
  run(30);
  const Request thrown{one, 2, LetGo{true}};
  const Result done = ask({thrown, thrown}).results[0];
  EXPECT_EQ(done.outcome, Outcome::Done);
  EXPECT_EQ(sim->step().holds.size(), 0u);
  // It comes down by itself, whatever comes in late.
  std::vector<DVec3> path;
  for (int i = 0; i < 20; ++i) {
    const Changes& c = ask({thrown});
    ASSERT_EQ(c.results, std::vector{done}) << "the first answer";
    path.push_back(at(thing));
  }
  for (size_t i = 2; i < path.size(); ++i) {
    const DVec3 bend = path[i] - path[i - 1] * 2 + path[i - 2];
    ASSERT_NEAR(bend.y * kTickRate * kTickRate, -9.81, 0.6) << "nothing but its weight, tick " << i;
    ASSERT_NEAR(bend.z * kTickRate * kTickRate, 0, 0.6);
  }
  // So old that nobody knows any more.
  for (uint32_t id = 3; id < 80; ++id) ask({{one, id, LetGo{}}});
  EXPECT_EQ(ask({thrown}).results[0].outcome, Outcome::Forgotten);
}

TEST_P(Place, AnOldIdIsNotWhatCameAfter) {
  const EntityId was = crate(0, 0.31, 0), one = player(0, -1.3);
  run(10);
  EXPECT_TRUE(sim->remove(was));
  const EntityId now = crate(0, 0.31, 0);
  EXPECT_EQ(now.index, was.index) << "the slot is used again";
  EXPECT_NE(now, was);
  run(60);
  EXPECT_FALSE(sim->remove(was));
  EXPECT_FALSE(sim->loose(was));
  EXPECT_EQ(ask({{one, 1, Lift{was}}}).results[0].outcome, Outcome::NoSuchThing);
  EXPECT_EQ(ask({{one, 2, Lift{floor}}}).results[0].outcome, Outcome::NoSuchThing);
  EXPECT_EQ(ask({{one, 3, Lift{one}}}).results[0].outcome, Outcome::NoSuchThing);
  EXPECT_EQ(ask({{one, 4, Lift{now}}}).results[0].outcome, Outcome::Done);
}

TEST_P(Place, WhatCannotBeLifted) {
  const EntityId near = crate(0, 0.31, 0), far = crate(0, 0.31, 8), heavy = crate(1, 0.31, 0, 2400), one = player(0.4, -1.3);
  run(60);
  EXPECT_EQ(ask({{one, 1, LetGo{}}}).results[0].outcome, Outcome::HandsEmpty);
  EXPECT_EQ(ask({{one, 2, Lift{far}}}).results[0].outcome, Outcome::TooFar);
  EXPECT_EQ(ask({{one, 3, Lift{heavy}}}).results[0].outcome, Outcome::TooHeavy);
  EXPECT_EQ(ask({{one, 4, Lift{near}}}).results[0].outcome, Outcome::Done);
  EXPECT_EQ(ask({{one, 5, Lift{near}}}).results[0].outcome, Outcome::HandsFull);
  // Taken out of the world, it is out of the hands.
  EXPECT_TRUE(sim->remove(near));
  EXPECT_EQ(sim->step().removed, std::vector{near});
  EXPECT_FALSE(sim->player(one)->holding);
}

TEST_P(Place, WalksRunsAndJumps) {
  const EntityId one = player(0, -20);
  run(30);
  press(one, kForward);
  run(60);
  const double z = where(one).z;
  run(60);
  EXPECT_NEAR(where(one).z - z, 1.8, 0.02);
  press(one, kForward | kBoost);
  run(60);
  const double far = where(one).z;
  run(60);
  EXPECT_NEAR(where(one).z - far, 5.5, 0.03);
  press(one, 0);
  run(60);
  EXPECT_NEAR(length(sim->player(one)->velocity), 0, 1e-3);
  // Space held is one jump.
  press(one, kUp);
  double top = 0;
  int landings = 0;
  bool was = true;
  for (int i = 0; i < 150; ++i) {
    sim->step();
    top = std::max(top, where(one).y);
    const bool now = sim->player(one)->onGround;
    landings += now && !was;
    was = now;
  }
  EXPECT_NEAR(top, 0.97, 0.05);
  EXPECT_EQ(landings, 1);
}

TEST_P(Place, OldInputIsLeftOut) {
  const EntityId one = player(0, -5);
  run(30);
  sim->input(one, {10, kForward, Vec3(ahead)});
  sim->input(one, {9, 0, Vec3(ahead)});
  sim->input(one, {11, kForward, {NAN, 0, 0}});
  run(1);
  EXPECT_EQ(sim->player(one)->input, 10u);
  run(60);
  EXPECT_GT(length(sim->player(one)->velocity), 1.7f);
}

// It once fell asleep in the hands of somebody who stood still.
TEST_P(Place, WhatIsHeldComesAlong) {
  const EntityId thing = crate(0, 0.31, 0), one = player(0, -1.3);
  run(60);
  ask({{one, 1, Lift{thing}}});
  run(300);
  press(one, kForward);
  run(120);
  EXPECT_EQ(sim->player(one)->holding, thing);
  const DVec3 off = at(thing) - where(one);
  EXPECT_NEAR(off.y, 1.25, 0.05);
  EXPECT_NEAR(off.z, 0.52 + 0.75, 0.2);
}

TEST_P(Place, WhatIsCaughtSlipsOut) {
  const EntityId thing = crate(0, 0.31, 0), one = player(0, -1.3);
  run(60);
  ask({{one, 1, Lift{thing}}});
  run(60);
  // A wall between them and what they carry past it.
  press(one, 0, true);
  slab({-3, 0, -1.0}, {3, 3, -0.9});
  bool let = false;
  for (int i = 0; i < 120 && !let; ++i) let = !sim->step().holds.empty();
  EXPECT_TRUE(let);
  EXPECT_FALSE(sim->player(one)->holding);
  EXPECT_GT(at(thing).z, -0.9) << "not through the wall";
}

TEST_P(Place, ACrateUnderfootIsKnown) {
  const EntityId thing = crate(0, 0.31, 0), one = sim->join(world(0, 0.7, 0));
  run(120);
  EXPECT_EQ(sim->player(one)->standing, thing);
  EXPECT_TRUE(sim->player(one)->onGround);
}

/// What lies still costs a tick nothing, however much of it there is.
TEST_P(Place, SleepersAreNotGoneThrough) {
  std::vector<EntityId> crates;
  for (int x = -12; x <= 12; ++x)
    for (int z = -12; z <= 12; ++z) crates.push_back(crate(x * 1.5, 0.3, z * 1.5));
  run(240);
  const Changes& idle = sim->step();
  EXPECT_EQ(sim->work().pulled, 0u);
  EXPECT_EQ(sim->work().moved, 0u);
  EXPECT_TRUE(idle.loose.empty());
  EXPECT_TRUE(std::ranges::all_of(crates, [&](EntityId c) { return sim->loose(c)->asleep; }));

  // One is walked into: only that wakes.
  const EntityId one = player(0, -0.75);
  press(one, kForward);
  run(20);
  EXPECT_EQ(sim->work().pulled, 1u);
  EXPECT_FALSE(sim->loose(crates[12 * 25 + 12])->asleep);

  // The floor goes: all of them fall.
  EXPECT_TRUE(sim->remove(floor));
  run(30);
  EXPECT_EQ(sim->work().pulled, crates.size());
  EXPECT_TRUE(std::ranges::all_of(crates, [&](EntityId c) { return at(c).y < -0.5; }));
}

TEST_P(Place, TheLastPoseOfASleeperIsTold) {
  const EntityId thing = crate(0, 0.8, 0);
  std::optional<LooseState> last;
  for (int i = 0; i < 300; ++i)
    for (const auto& moved : sim->step().loose) last = moved.state;
  ASSERT_TRUE(last);
  EXPECT_TRUE(last->asleep);
  EXPECT_EQ(*last, *sim->loose(thing));
}

/// The same asked at the same ticks gives the same to the last bit.
TEST_P(Place, ItCanBeRepeated) {
  const auto play = [this] {
    make();
    sequence = 0;
    std::vector<Changes> all;
    std::vector<EntityId> pile;
    for (int i = 0; i < 6; ++i) pile.push_back(crate(0.1 * i, 0.31 + 0.62 * i, 0));
    const EntityId one = player(0, -1.3), two = player(0.4, 1.4, true);
    for (int t = 0; t < 400; ++t) {
      if (t == 60) press(one, kForward);
      if (t == 90) press(two, kForward | kBoost, true, 0.3f);
      std::vector<Request> r;
      if (t == 120) r = {{two, 1, Lift{pile[0]}}, {one, 1, Lift{pile[0]}}};
      if (t == 121) r = {{one, 2, Lift{pile[1]}}};
      if (t == 200) r = {{one, 3, LetGo{true}}, {two, 2, LetGo{true}}};
      all.push_back(sim->step(r));
    }
    return all;
  };
  const auto first = play();
  EXPECT_TRUE(first == play());
}

}  // namespace
}  // namespace forge
