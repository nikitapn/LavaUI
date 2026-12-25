// Several worlds in one game: each its own ground, water and solver, one
// clock, one list of ids and one sky.
#include <gtest/gtest.h>

#include <fstream>

#include "forge/simulation.hpp"
#include "planets.hpp"

namespace forge {
namespace {

/// A planet of 1000 m with lakes, and a moon the library makes itself.
constexpr double kMoon = 2560 * 0.6103515625 / 4;
GroundSpec moonGround() { return {{}, {}, 640, 8, 10}; }

struct Two : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>(WorldSettings{.name = "Home", .node = 1});
  std::string error;
  WorldId moon = 0;
  void SetUp() override {
    ASSERT_TRUE(sim->setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
    moon = sim->addWorld({.gravity = 1.62f, .name = "Moon", .node = 2, .airless = true}).value();
    ASSERT_TRUE(sim->setGround(moonGround(), error, moon)) << error;
  }
  void save(Simulation& of, const std::filesystem::path& folder) {
    of.save(folder);
    std::vector<std::string> done;
    for (int i = 0; i < 9 && done.empty(); ++i) done = of.step().saves;
    ASSERT_EQ(done, std::vector<std::string>{""});
  }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
  /// A place so high over the ground of one, on its +x.
  DVec3 over(WorldId on, double high) const {
    const DVec3 at{sim->settings(on).planetRadius + 40, 0.3, 0.2};
    return at + normalized(at) * (sim->ground(at, on).value() + high);
  }
};

TEST_F(Two, EachPullsAsItDoes) {
  EXPECT_EQ(sim->worlds(), 2u);
  EXPECT_NEAR(sim->settings(moon).planetRadius, kMoon, 30);
  // Side by side in numbers, and worlds apart.
  const EntityId here = sim->addLoose(LooseSpec::box({1, 1, 1}, 250, over(0, 40)));
  const EntityId there = sim->addLoose(LooseSpec::box({1, 1, 1}, 250, over(moon, 40)), moon);
  EXPECT_EQ(sim->on(here), 0);
  EXPECT_EQ(sim->on(there), moon);
  run(60);
  EXPECT_NEAR(length(sim->loose(here)->velocity), 9.81, 0.1);
  EXPECT_NEAR(length(sim->loose(there)->velocity), 1.62, 0.02);
  EXPECT_EQ(sim->loose(there)->on, moon);
  EXPECT_EQ(sim->work().physicsSteps, 2u);
  run(1800);
  for (const EntityId id : {here, there}) {
    EXPECT_TRUE(sim->loose(id)->asleep);
    EXPECT_NEAR(*sim->ground(sim->loose(id)->pose.at, sim->on(id)), -0.5, 0.45);
  }
  // It costs nothing while nobody is there, wherever its world flies.
  Sky sky = Sky::round(1000, 9.81);
  sky.speed = 1000;
  ASSERT_TRUE(sim->setSky(sky, error)) << error;
  sim->step();
  const LooseState before = *sim->loose(there);
  for (int i = 0; i < 600; ++i) {
    const Changes& changes = sim->step();
    ASSERT_TRUE(changes.loose.empty());
    ASSERT_EQ(sim->work().physicsSteps, 1u) << "only of the first";
    ASSERT_EQ(sim->work().moved + sim->work().pulled + sim->work().sleepersAsked, 0u);
  }
  EXPECT_EQ(*sim->loose(there), before);
}

TEST_F(Two, NothingReachesAcross) {
  const DVec3 at = over(moon, 0);
  const EntityId me = sim->join(at, {0, 0, 1}, moon);
  const EntityId near = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, at + DVec3{0.5, 0, 1.2}), moon);
  const EntityId other = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, at + DVec3{0.5, 0, 1.2}));
  const EntityId lamp = sim->addLamp({at + DVec3{0, 0, 1}, 400, 500}), pole = sim->addPole({at}, moon);
  EXPECT_FALSE(sim->addCable(lamp, pole, 1)) << "a cable between worlds";
  EXPECT_FALSE(sim->addPole({at}, 9)) << "a world that is not there";
  uint32_t n = 0;
  const auto ask = [&](Action action) {
    const Request r{me, ++n, action};
    return sim->step({&r, 1}).results.at(0).outcome;
  };
  EXPECT_EQ(ask(Lift{other}), Outcome::TooFar);
  EXPECT_EQ(ask(Switch{lamp, false}), Outcome::TooFar);
  EXPECT_EQ(ask(Lift{near}), Outcome::Done);
  EXPECT_EQ(sim->player(me)->on, moon);
  EXPECT_EQ(sim->gait(me)->on, moon);
  // Each has its own ground to dig in.
  const DVec3 deep = over(moon, -1);
  sim->dig(deep, 3, moon);
  const auto was = sim->ground(over(0, 0));
  run(6);
  EXPECT_LT(*sim->ground(over(0, 0)), 0.1);
  EXPECT_EQ(sim->ground(over(0, 0)), was);
  std::string wrong;
  const auto file = files().path / "cuts.cms";
  EXPECT_TRUE(sim->writeCuts(file, wrong, moon)) << wrong;
  EXPECT_FALSE(sim->writeCuts(file, wrong, 0));
}

TEST_F(Two, OneSkyIsOverBoth) {
  ASSERT_TRUE(sim->setSky(Sky::round(1000, 9.81), error)) << error;
  EXPECT_EQ(sim->settings(0).body, 1);
  ASSERT_EQ(sim->settings(moon).body, 2) << "it is a moon now";
  const Sky& sky = *sim->sky();
  EXPECT_EQ(sky.bodies[2].radius, sim->settings(moon).planetRadius);
  EXPECT_NEAR(sky.bodies[2].mu, 1.62 * std::pow(sky.bodies[2].radius, 2), 1);
  // Asked again it stays that one.
  ASSERT_TRUE(sim->setSky(sky, error));
  EXPECT_EQ(sim->settings(moon).body, 2);
  ASSERT_TRUE(sim->setSky({}, error));
  EXPECT_FALSE(sim->settings(moon).body);
}

TEST_F(Two, ASaveHasThemAll) {
  ASSERT_TRUE(sim->setSky(Sky::round(1000, 9.81), error)) << error;
  const EntityId me = sim->join(over(moon, 0), {0, 0, 1}, moon);
  const EntityId crate = sim->addLoose(LooseSpec::box({1, 1, 1}, 250, over(moon, 5)), moon);
  const EntityId wall = sim->addSolidBox({1, 1, 1}, {over(moon, 1) + DVec3{0, 9, 0}, {}}, moon);
  run(30);
  sim->dig(over(moon, 0) + DVec3{0, 30, 0}, 4, moon);
  run(300);
  const auto folder = files().path / "two";
  save(*sim, folder);
  auto again = Simulation::load(folder, nullptr, error);
  ASSERT_TRUE(again) << error;
  again->step();
  EXPECT_EQ(again->worlds(), 2u);
  EXPECT_EQ(again->settings(moon).name, "Moon");
  EXPECT_TRUE(again->settings(moon).airless);
  EXPECT_EQ(again->settings(moon).body, 2);
  EXPECT_EQ(again->on(wall), moon);
  EXPECT_EQ(again->player(me)->on, moon);
  EXPECT_LT(length(again->player(me)->at - sim->player(me)->at), 1e-3);
  EXPECT_LT(length(again->loose(crate)->pose.at - sim->loose(crate)->pose.at), 1e-6);
  const DVec3 pit = over(moon, 0) + DVec3{0, 30, 0};
  EXPECT_EQ(again->ground(pit, moon), sim->ground(pit, moon));
  EXPECT_LT(*again->ground(pit, moon), -1);
  // Saved again and again the files of the one before go.
  save(*again, folder);
  size_t left = 0;
  for (const auto& e : std::filesystem::directory_iterator(folder)) left += e.path().extension() == ".cms";
  EXPECT_EQ(left, 2u);
}

/// What a scene has beside each other are worlds of their own.
TEST(Worlds, OfAScene) {
  const auto folder = files().path / "scene";
  std::filesystem::create_directories(folder);
  std::ofstream(folder / "scene.json") << R"({"version":1,"nodes":[
    {"id":7,"parent":-1,"name":"Luna","position":[9000,0,0],"voxel":{"seed":10,"extent":640,"brickDepth":8}},
    {"id":3,"parent":-1,"name":"Terra","voxel":{"seed":9,"extent":1024,"brickDepth":8}},
    {"id":4,"parent":7,"name":"on it","position":[500,1,0],"mesh":{"primitive":{"_0":"crate"}},"loose":{"density":250}},
    {"id":5,"parent":-1,"name":"by it","position":[9000,500,2],"mesh":{"primitive":{"_0":"crate"}},"loose":{"density":250}},
    {"id":6,"parent":-1,"name":"at home","position":[0,800,3],"mesh":{"primitive":{"_0":"cube"}}}]})";
  std::string error;
  std::vector<std::string> skipped;
  const auto sim = Simulation::open({.scene = folder / "scene.json", .parts = {}}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  ASSERT_EQ(sim->worlds(), 2u);
  EXPECT_EQ(sim->settings(0).name, "Terra") << "a planet before its moon";
  EXPECT_EQ(sim->settings(1).gravity, 1.62f);
  EXPECT_TRUE(sim->settings(1).airless);
  EXPECT_EQ(skipped.size(), 1u) << "without a sky there is no way between them";
  std::vector<DVec3> crates;
  for (const EntityId id : sim->everything()) {
    const auto loose = sim->loose(id);
    if (!loose) {
      EXPECT_EQ(sim->on(id), 0);
      continue;
    }
    EXPECT_EQ(loose->on, 1);
    crates.push_back(loose->pose.at);
  }
  ASSERT_EQ(crates.size(), 2u);
  EXPECT_LT(length(crates[0] - DVec3{500, 1, 0}), 1e-3);
  EXPECT_LT(length(crates[1] - DVec3{0, 500, 2}), 1e-3);
}

/// The scene has its worlds turned and far apart: what is saved is where the
/// scene would have it.
TEST(Worlds, BackIntoAScene) {
  const auto folder = files().path / "back";
  std::filesystem::create_directories(folder);
  std::ofstream(folder / "scene.json") << R"({"version":1,"nodes":[
    {"id":7,"parent":-1,"name":"Luna","position":[9000,50,-20],"rotation":[0,0.6,0,0.8],"voxel":{"seed":10,"extent":640,"brickDepth":8}},
    {"id":3,"parent":-1,"name":"Terra","position":[1,2,3],"rotation":[0.6,0,0,0.8],"voxel":{"seed":9,"extent":1024,"brickDepth":8}},
    {"id":4,"parent":7,"name":"on it","position":[500,1,0],"rotation":[0,0,0,1],"mesh":{"primitive":{"_0":"crate"}},"loose":{"density":250}},
    {"id":5,"parent":3,"name":"at home","position":[0,800,3],"rotation":[0,0,0,1],"mesh":{"primitive":{"_0":"crate"}},"loose":{"density":250}}]})";
  std::string error;
  std::vector<std::string> skipped;
  auto sim = Simulation::open({.scene = folder / "scene.json", .parts = {}}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  sim->addLoose(LooseSpec::box({1, 2, 3}, 100, {700, 9, 1}), 0);
  sim->addShip({.pose = {{4, 480, 5}, normalized(Quat{0, 0, 0.3f, 1})}}, 1);
  const auto where = [&] {
    std::vector<LooseState> out;
    for (const EntityId id : sim->everything())
      if (const auto l = sim->loose(id)) out.push_back(*l);
    std::ranges::sort(out, {}, [](const LooseState& l) { return std::pair(l.on, l.pose.at.x); });
    return out;
  };
  const SceneFile to{folder / "scene.json", SceneFile::Look{1, {3, 600, 8}, {}, 20}};
  for (int again = 0; again < 2; ++again) {
    sim->save(to);
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    ASSERT_EQ(answer, "");
    // It was written before the tick that says so.
    const auto had = where();
    ASSERT_EQ(had.size(), 4u);
    std::vector<Pose> placed;
    sim = Simulation::open({.scene = folder / "scene.json", .parts = {}}, nullptr, skipped, error, &placed);
    ASSERT_TRUE(sim) << error;
    EXPECT_NEAR(placed[1].at.x, 9000, 1e-9);
    const auto has = where();
    ASSERT_EQ(has.size(), 4u);
    for (size_t i = 0; i < 4; ++i) {
      EXPECT_EQ(has[i].on, had[i].on);
      EXPECT_LT(length(has[i].pose.at - had[i].pose.at), 0.1) << i;
      EXPECT_GT(std::abs((has[i].pose.turn.inverse() * had[i].pose.turn).w), 0.9999) << i;
    }
  }
}

}  // namespace
}  // namespace forge
