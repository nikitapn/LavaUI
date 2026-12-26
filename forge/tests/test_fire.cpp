#include "oil_world.hpp"

namespace forge {
namespace {

/// A gusher, and oil on the ground all round it.
struct Fires : OilWorld {
  PartRef rig;
  void gusher(double seconds, bool rigStays = false) {
    rig = over("drill.oil", oil.at);
    mud(), set(rig, 0);
    run(oil.deep / 0.5 - 4);
    for (int i = 0; i < 80 && !of(wells().at(0)).on; ++i) run(1);
    ASSERT_TRUE(of(wells().at(0)).on);
    if (rigStays) return;
    ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
    run(seconds);
  }
  using OilWorld::of;
  MachineState of(EntityId id) { return *sim->machine(id); }
  size_t burning() { return sim->fires().size(); }
  bool torch() { return std::ranges::any_of(sim->fires(), [](const Fire& f) { return f.size > 1.5f; }); }
  double nearest(DVec3 at) {
    double out = 1e9;
    for (const Fire& f : sim->fires()) out = std::min(out, length(f.at - at));
    return out;
  }
  /// An engine that runs, in the middle of it. It turns without oil for no time.
  PartRef engine(DVec3 at) {
    const PartRef made = over("power.generator", at);
    return made;
  }
};

TEST_F(Fires, NothingBurnsByItself) {
  gusher(200);
  EXPECT_GT(of(wells()[0]).level, 0.3);
  EXPECT_EQ(burning(), 0u);
}

TEST_F(Fires, ARigThatRunsOnSetsItOff) {
  gusher(0, true);
  run(20);
  EXPECT_EQ(burning(), 0u);
  EXPECT_TRUE(of(rig).on);
  run(15);
  EXPECT_TRUE(torch());
  run(2);
  EXPECT_FALSE(of(rig).on) << "nothing runs in a fire";
  flip(rig, true), run(1);
  EXPECT_FALSE(of(rig).on);
  // It burns as it comes up, and soils nothing more.
  run(100);
  const float spilled = of(wells()[0]).level;
  run(60);
  EXPECT_EQ(of(wells()[0]).level, spilled);
  EXPECT_TRUE(torch());
}

TEST_F(Fires, ARigThatIsStoppedInTimeDoesNot) {
  gusher(0, true);
  run(15);
  flip(rig, false);
  run(60);
  EXPECT_EQ(burning(), 0u);
}

/// Set off by the rig, for the tests of what comes then.
struct Burning : Fires {
  PartRef head;
  void light() {
    gusher(300);
    rig = over("drill.oil", oil.at);
    for (int i = 0; i < 60 && !torch(); ++i) run(1);
    ASSERT_TRUE(torch());
  }
};

TEST_F(Burning, ItSpreadsAndBurnsOut) {
  light();
  const size_t first = burning();
  run(20);
  EXPECT_GT(burning(), first + 5);
  EXPECT_TRUE(torch());
  // Capped, the rest of it burns until it is gone.
  ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
  over("well.head", oil.at);
  run(2);
  EXPECT_FALSE(torch());
  EXPECT_GT(burning(), 5u);
  size_t most = 0;
  for (int i = 0; i < 300 && burning(); ++i) run(1), most = std::max(most, burning());
  EXPECT_EQ(burning(), 0u);
  run(60);
  EXPECT_EQ(burning(), 0u) << "and it does not go there again";
}

TEST_F(Burning, EarthPutsItOut) {
  light(), run(15);
  ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
  over("well.head", oil.at), run(1);
  ASSERT_GT(burning(), 3u);
  for (int k = 0; k < 40 && burning(); ++k) sim->fill(sim->fires()[0].at, 3), run(0.6);
  EXPECT_EQ(burning(), 0u);
}

TEST_F(Burning, ItGoesOnAfterASave) {
  light(), run(10);
  const size_t was = burning();
  ASSERT_GT(was, 3u);
  again();
  run(1);
  EXPECT_TRUE(torch());
  EXPECT_GE(burning() + 2, was);
}

TEST_F(Fires, OilOnTheGroundCatchesFromAnEngine) {
  gusher(300);
  // Something that has oil of its own.
  const PartRef engine = over("power.generator", oil.at + DVec3{4, 0, 3});
  ASSERT_TRUE(engine.part);
  run(1);
  if (of(engine).flow <= 0) again([&] {
    std::ifstream in(folder / "world/world.json");
    std::string all(std::istreambuf_iterator<char>(in), {});
    in.close();
    const size_t at = all.find("power.generator");
    ASSERT_NE(at, std::string::npos);
    all = std::regex_replace(all, std::regex(R"re("oil":0([,}]))re"), "\"oil\":0.02$1");
    std::ofstream(folder / "world/world.json") << all;
  });
  EXPECT_EQ(burning(), 0u);
  run(8);
  EXPECT_GT(burning(), 0u);
  run(3);
  EXPECT_FALSE(of(engine).on);
}

struct WetFires : Burning {};
TEST_F(WetFires, WaterPutsItOut) {
  // Down where the oil runs, so that water stays there too.
  ASSERT_TRUE(sim->startWater(nullptr, {}, error)) << error;
  sim->sculpt({.at = oil.at + DVec3{8, 0.5, 0}, .radius = 4});
  light(), run(20);
  const DVec3 pit = oil.at + DVec3{8, -3, 0};
  ASSERT_LT(nearest(pit), 3);
  for (int i = 0; i < 40; ++i) sim->pour(pit + DVec3{0, 1, 0}, 1.8f), run(0.1);
  run(3);
  ASSERT_GT(sim->waterOver(pit).value_or(0), 0.1);
  EXPECT_GT(nearest(pit), 1.5);
  EXPECT_TRUE(torch()) << "but not where there is none";
}

}  // namespace
}  // namespace forge
