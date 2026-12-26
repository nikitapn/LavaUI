// Terrain, water and electricity with nobody looking (docs/forge-cpp-rewrite.md,
// stage 2).
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <thread>

#include "forge/simulation.hpp"
#include "forge/stamp.hpp"

namespace forge {
namespace {

const std::filesystem::path kExamples = FORGE_EXAMPLES;

std::shared_ptr<Compute> gpu() {
  static std::string error;
  static const std::shared_ptr<Compute> device = Compute::open("", error);
  return device;
}

struct Folder {
  std::filesystem::path path = std::filesystem::temp_directory_path() / ("forge-world-" + std::to_string(getpid()));
  Folder() { std::filesystem::create_directories(path); }
  ~Folder() { std::filesystem::remove_all(path); }
};

/// Flat ground, on the GPU or without one.
struct Flat : testing::TestWithParam<bool> {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::string error;

  void SetUp() override {
    if (GetParam() && !gpu()) GTEST_SKIP() << "no GPU";
    ASSERT_TRUE(sim->setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  }
  void start(WaterSettings settings = {}) {
    ASSERT_TRUE(sim->startWater(device(), settings, error)) << error;
  }
  std::shared_ptr<Compute> device() const { return GetParam() ? gpu() : nullptr; }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
  void wall(DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim->addSolidBox((hi - lo) * 0.5, {(lo + hi) * 0.5, {}})); }
};
INSTANTIATE_TEST_SUITE_P(On, Flat, testing::Bool(), [](const auto& p) { return p.param ? "Gpu" : "Cpu"; });

/// A pool behind a wall with a turbine in it, a crate below, and a lamp.
struct Dam : Flat {
  EntityId turbine, lamp, crate, player;

  void SetUp() override {
    Flat::SetUp();
    if (IsSkipped() || HasFatalFailure()) return;
    start();
    wall({-7, -1, -7}, {-6, 5, 7});
    wall({6, -1, -7}, {7, 5, 7});
    wall({-6, -1, -7}, {6, 5, -6});
    wall({-6, -1, 6}, {-1.5, 5, 7});
    wall({1.5, -1, 6}, {6, 5, 7});
    wall({-1.5, 2, 6}, {1.5, 5, 7});
    TurbineSpec t;
    t.pose.at = {0, 0, 6.5};
    turbine = sim->addTurbine(t);
    lamp = sim->addLamp({{3, 0, 9}, 400, 500});
    ASSERT_TRUE(sim->addCable(turbine, lamp, 20));
    crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {0, 0.31, 12}));
    player = sim->join({3, 0.05, 8}, {0, 0, 1});
  }
  /// Shut, and full.
  void fillPool() {
    run(1);
    ASSERT_EQ(turn(1, false).outcome, Outcome::Done);
    // Little at a time, or it goes over the wall.
    for (int i = 0; i < 60; ++i) sim->pour({0, 1.2, 0}, 1.2), run(15);
    run(120);
  }
  Result turn(uint32_t request, bool on) {
    const Request r{player, request, Switch{turbine, on}};
    return sim->step({&r, 1}).results.at(0);
  }
};
INSTANTIATE_TEST_SUITE_P(On, Dam, testing::Bool(), [](const auto& p) { return p.param ? "Gpu" : "Cpu"; });

TEST_P(Flat, TheGroundIsSolidWhereItIsNeeded) {
  ASSERT_NEAR(sim->ground({100, 30, 40}).value(), -30, 0.05);
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {100, 3, 40}));
  const EntityId one = sim->join({0, 0.05, 0});
  sim->input(one, {1, kForward | kBoost, {1, 0, 0}});
  uint32_t most = 0;
  for (int i = 0; i < 600; ++i) sim->step(), most = i > 30 ? std::max(most, sim->work().blocksMade) : 0;
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 0.3, 0.03);
  EXPECT_NEAR(sim->player(one)->at.x, 54, 3);
  EXPECT_NEAR(sim->player(one)->at.y, 0, 0.05);
  EXPECT_LE(most, 4u) << "no more than a few blocks in a tick";
  // At rest it is asked for nothing any more, and its ground stays.
  sim->input(one, {2, 0, {1, 0, 0}});
  run(30 * kTickRate);
  EXPECT_TRUE(sim->loose(crate)->asleep);
  EXPECT_EQ(sim->work().moved, 0u);
}

TEST_P(Flat, DugAwayItFalls) {
  start();
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {0, 0.31, 0}));
  run(200);
  ASSERT_TRUE(sim->loose(crate)->asleep);
  sim->dig({0, 0, 0}, 3);
  run(200);
  EXPECT_LT(sim->loose(crate)->pose.at.y, -2);
  EXPECT_NEAR(sim->ground({0, 1, 0}).value(), -4, 0.3);
}

TEST_P(Dam, WaterDrivesTheTurbineAndWakesTheCrateWithNobodyThere) {
  fillPool();
  ASSERT_TRUE(sim->loose(crate)->asleep) << "nothing got out";
  EXPECT_EQ(sim->machine(turbine)->flow, 0);
  EXPECT_EQ(sim->machine(lamp)->level, 0);
  const Result r = turn(2, true);
  EXPECT_EQ(r.outcome, Outcome::Done);
  sim->remove(player);

  int lit = 0, woke = 0;
  float most = 0;
  for (int i = 1; i <= 900; ++i) {
    const Changes& c = sim->step();
    for (const auto& m : c.machines)
      if (m.id == lamp && m.state.level > 0.9f && !lit) lit = i;
    for (const auto& l : c.loose)
      if (l.id == crate && !l.state.asleep && !woke) woke = i;
    most = std::max(most, sim->machine(turbine)->flow);
  }
  EXPECT_GT(lit, 0);
  EXPECT_LT(lit, 120);
  EXPECT_GT(woke, 0);
  EXPECT_GT(most, 1.0f);
  EXPECT_GT(sim->loose(crate)->pose.at.z, 12.5) << "taken along";
  const WaterReport w = sim->water();
  EXPECT_NEAR(w.error, 0, 1e-6);
  EXPECT_NEAR(w.stored, w.added, 1e-6);
  EXPECT_EQ(w.drawings, 0u);
  EXPECT_EQ(w.onGpu, GetParam());
  EXPECT_EQ(w.steps, sim->tick() / 3 - 1) << "one step every three ticks, each of them once";
}

TEST_P(Dam, FromTooFarNobodySwitchesIt) {
  const EntityId far = sim->join({0, 0.05, 30});
  run(1);
  const Request r{far, 1, Switch{turbine, false}};
  EXPECT_EQ(sim->step({&r, 1}).results.at(0).outcome, Outcome::TooFar);
  const Request c{far, 2, Switch{crate, false}};
  EXPECT_EQ(sim->step({&c, 1}).results.at(0).outcome, Outcome::NoSuchThing);
}

TEST_P(Dam, StillWaterCostsNothing) {
  fillPool();
  int i = 0;
  for (; i < 150 * kTickRate && !sim->water().resting; ++i) sim->step();
  EXPECT_TRUE(sim->water().resting) << "it takes a minute to stop swaying";
  const uint64_t steps = sim->water().steps;
  run(60);
  EXPECT_EQ(sim->water().steps, steps + 20) << "its time goes on";
  EXPECT_EQ(sim->work().pulled, 0u);
  // And it is there again when something happens.
  ASSERT_EQ(turn(2, true).outcome, Outcome::Done);
  run(120);
  EXPECT_GT(sim->machine(turbine)->flow, 0.5f);
}

TEST_P(Dam, ItCanBeSavedAndGoesOn) {
  Folder folder;
  fillPool();
  ASSERT_EQ(turn(2, true).outcome, Outcome::Done);
  // In the middle of it: water falling, the crate afloat, the lamp lit.
  sim->pour({0, 4, 0}, 2);
  sim->dig({-3, 0, 16}, 2);
  const EntityId thing = sim->addLoose(LooseSpec::box({0.4f, 0.4f, 0.4f}, 250, {3, 0.3, 9}));
  run(150);
  const Request lift{player, 3, Lift{thing}};
  ASSERT_EQ(sim->step({&lift, 1}).results.at(0).outcome, Outcome::Done);
  run(30);

  sim->save(folder.path);
  std::string answer = "none";
  for (int i = 0; i < 3 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  const Tick at = sim->tick();
  auto again = Simulation::load(folder.path, device(), error);
  ASSERT_TRUE(again) << error;
  again->step();
  EXPECT_EQ(again->tick(), at);
  const auto compare = [&](double metres, double flow) {
    for (const EntityId e : {crate, thing}) {
      const auto a = sim->loose(e), b = again->loose(e);
      ASSERT_TRUE(a && b);
      EXPECT_LT(length(a->pose.at - b->pose.at), metres) << e.index;
    }
    EXPECT_NEAR(sim->machine(turbine)->flow, again->machine(turbine)->flow, flow);
    // Groundwater comes into what was dug, and the bit of a quantum that its
    // spring still owes is not saved.
    EXPECT_NEAR(sim->water().stored, again->water().stored, 2.0 / 65536);
    EXPECT_NEAR(again->water().error, 0, 1e-6);
    EXPECT_EQ(sim->water().steps, again->water().steps);
  };
  compare(0.02, 0.01);
  EXPECT_EQ(again->player(player)->holding, thing);
  EXPECT_NEAR(again->ground({-3, 1, 16}).value(), sim->ground({-3, 1, 16}).value(), 1e-6);
  EXPECT_GT(again->machine(lamp)->level, 0.9f) << "no blackout";
  for (int i = 0; i < 120; ++i) sim->step(), again->step();
  // Water that had to start anew left the crate a metre behind.
  // (Two runs on a GPU are some centimetres apart by themselves.)
  compare(GetParam() ? 0.45 : 0.1, 0.1);

  // Ids go on where they were.
  EXPECT_EQ(again->join({0, 1, 30}), sim->join({0, 1, 30}));

  // Saved again over itself, only one save's files are left.
  again->save(folder.path);
  for (int i = 0; i < 3; ++i) again->step();
  EXPECT_EQ(std::distance(std::filesystem::directory_iterator(folder.path), {}), 3);
  EXPECT_TRUE(Simulation::load(folder.path, device(), error)) << error;
}

TEST_P(Dam, ABrokenSaveIsRefusedAndNotWrittenOver) {
  Folder folder;
  sim->save(folder.path);
  run(4);
  const auto manifest = folder.path / "world.json";
  std::ofstream(manifest, std::ios::trunc) << "{\"version\":1,";
  EXPECT_FALSE(Simulation::load(folder.path, device(), error));
  EXPECT_NE(error, "");
  sim->save(folder.path);
  std::string answer;
  for (int i = 0; i < 3; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  EXPECT_NE(answer, "");
  EXPECT_EQ(std::filesystem::file_size(manifest), 13u);
  EXPECT_FALSE(Simulation::load(folder.path / "nothing", device(), error));
}

std::string slurp(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
void spit(const std::filesystem::path& file, const std::string& text) { std::ofstream(file, std::ios::trunc | std::ios::binary) << text; }
/// `text` with the first `a` made `b`, which has to be there.
std::string with(std::string text, const std::string& a, const std::string& b) {
  const size_t at = text.find(a);
  EXPECT_NE(at, std::string::npos) << a << " in " << text.substr(0, 2000);
  return at == std::string::npos ? text : text.replace(at, a.size(), b);
}
/// Steps until the save that was asked for is answered.
std::string answerOf(Simulation& sim) {
  for (int i = 0; i < 400; ++i) {
    // As whoever saves does: that many ticks are over before a GPU is.
    sim.awaitWater();
    if (const Changes& c = sim.step(); !c.saves.empty()) return c.saves[0];
  }
  return "no answer";
}

/// What was asked for just before a save is done after it, once, whenever in
/// the water's turn that was.
TEST_P(Flat, WhatIsStillToBeDoneIsSaved) {
  for (const LateWater late : {LateWater::Wait, LateWater::Lag})
    for (int offset = 0; offset < 3; ++offset) {
      SCOPED_TRACE(testing::Message() << int(late) << " " << offset);
      sim = std::make_unique<Simulation>();
      SetUp();
      start({.late = late, .giveUpSeconds = 60});
      run(3 + offset);
      sim->dig({0, 0, 0}, 3);
      sim->fill({30, 0, 0}, 3);
      sim->dig({30, 3, 0}, 2);
      sim->pour({10, 3, 0}, 2);
      Folder folder;
      sim->save(folder.path);
      ASSERT_EQ(answerOf(*sim), "");
      auto again = Simulation::load(folder.path, device(), error);
      ASSERT_TRUE(again) << error;
      again->step();
      ASSERT_EQ(again->tick(), sim->tick());
      for (int i = 0; i < 30; ++i) {
        sim->step(), again->step();
        if (late == LateWater::Lag) std::this_thread::sleep_for(std::chrono::milliseconds(4));
      }
      for (const Simulation* s : {sim.get(), again.get()}) {
        EXPECT_NEAR(s->ground({0, 1, 0}).value(), -4, 0.3);
        EXPECT_NEAR(s->ground({30, 6, 0}).value(), -5, 0.3) << "filled, and then dug";
        EXPECT_GT(s->water().added, 20);
        EXPECT_NEAR(s->water().error, 0, 1e-6);
      }
      EXPECT_NEAR(again->water().added, sim->water().added, 1e-9);
      if (late == LateWater::Wait) {
        EXPECT_EQ(again->water().steps, sim->water().steps);
      }
    }
}

/// Whoever draws the world learns of every cut, once, when it is made.
TEST_P(Flat, WhatIsDugIsToldOnce) {
  start();
  run(5);
  sim->dig({0, 0, 0}, 3), sim->fill({30, 0, 0}, 2);
  std::vector<Cut> told;
  for (int i = 0; i < 30; ++i) {
    const auto& cuts = sim->step().cuts;
    told.insert(told.end(), cuts.begin(), cuts.end());
    if (told.empty()) {
      EXPECT_NEAR(sim->ground({0, 1, 0}).value(), -1, 0.1) << "not before it is so";
    }
  }
  EXPECT_EQ(told, (std::vector<Cut>{{{0, 0, 0}, 3, false}, {{30, 0, 0}, 2, true}}));
}

/// Every shape, colours, and back again; all of it while the world stands
/// still as well.
TEST_P(Flat, IsSculpted) {
  start();
  run(5);
  const auto high = [&](double x, double z) { return 5 + sim->ground({x, 5, z}).value(); };
  const auto apply = [&](const Cut& cut, bool still) {
    sim->sculpt(cut);
    size_t told = 0;
    if (still) return told = sim->catchUp().cuts.size();
    for (int i = 0; i < 12; ++i) told += sim->step().cuts.size();
    return told;
  };
  const Quat turned = normalized(Quat{0, std::sin(std::numbers::pi_v<float> / 8), 0, std::cos(std::numbers::pi_v<float> / 8)});
  // A roof, half as high as it is long, on its middle.
  const std::vector<PackedVec3> roof{{-2, 0, -1}, {2, 0, -1}, {2, 0, 1}, {-2, 0, 1}, {-2, 2, 0}, {2, 2, 0}};
  const std::vector<uint32_t> sides{0, 1, 2, 0, 2, 3, 0, 4, 5, 0, 5, 1, 2, 5, 4, 2, 4, 3, 0, 3, 4, 1, 5, 2};
  const auto stamp = Stamp::make(roof, sides, 64, error);
  ASSERT_TRUE(stamp) << error;
  EXPECT_FLOAT_EQ(stamp->half(), 2);
  EXPECT_FALSE(Stamp::make(roof, {}, 64, error));
  EXPECT_NE(error, "");
  for (const bool still : {true, false}) {
    const double x = still ? 0 : 60;
    EXPECT_EQ(apply({.at = {x, 0, 0}, .radius = 2, .add = true, .shape = Cut::Shape::Box, .turn = turned}, still), 1u);
    EXPECT_NEAR(high(x, 0), 2, 0.1);
    EXPECT_NEAR(high(x + 2.6, 0), 2, 0.1) << "turned, its corner is there";
    EXPECT_NEAR(high(x + 1.9, 1.9), 0, 0.1);
    EXPECT_EQ(apply({.at = {x + 20, 0, 0}, .radius = 4, .add = true, .shape = Cut::Shape::Stamp, .stamp = stamp}, still), 1u);
    EXPECT_NEAR(high(x + 20, 0), 4, 0.4) << "twice as large as the model";
    EXPECT_NEAR(high(x + 20, 1), 2, 0.3);
    EXPECT_EQ(apply({.at = {x, 2, 0}, .radius = 1, .material = 3, .paint = true}, still), 1u);
    EXPECT_NEAR(high(x, 0), 2, 0.1);
    EXPECT_EQ(apply({.at = {}, .undo = true}, still), 1u);
    EXPECT_NEAR(high(x + 20, 0), 4, 0.4) << "the paint";
    EXPECT_EQ(apply({.at = {}, .undo = true}, still), 1u);
    EXPECT_NEAR(high(x + 20, 0), 0, 0.1) << "the stamp";
    EXPECT_NEAR(high(x, 0), 2, 0.1);
    EXPECT_EQ(apply({.at = {}, .undo = true}, still), 1u);
    EXPECT_NEAR(high(x, 0), 0, 0.1);
    apply({.at = {}, .undo = true}, still);
    EXPECT_NEAR(high(x, 0), 0, 0.1) << "there is no more";
  }
  // What stood on it falls when it is taken back.
  apply({.at = {0, 0, 0}, .radius = 2, .add = true, .shape = Cut::Shape::Box}, false);
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {0, 2.4, 0}));
  run(120);
  ASSERT_TRUE(sim->loose(crate)->asleep);
  apply({.at = {}, .undo = true}, false);
  run(120);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 0.3, 0.05);
}

/// What there is to draw is there, and the same after a save.
TEST_P(Dam, EverythingCanBeAskedFor) {
  run(5);
  const auto kinds = [](const Simulation& s) {
    std::map<size_t, int> out;
    for (const EntityId id : s.everything()) ++out[s.thing(id).value().index()];
    return out;
  };
  const auto cable = [](const Simulation& s) {
    for (const EntityId id : s.everything())
      if (const auto thing = s.thing(id); std::get_if<CableSpec>(&*thing)) return std::get<CableSpec>(*thing);
    return CableSpec{};
  };
  const auto had = kinds(*sim);
  int all = 0;
  for (const auto& [kind, n] : had) all += n;
  EXPECT_EQ(all, 11) << "six walls, a turbine, a lamp, a cable, a crate and somebody";
  EXPECT_EQ(sim->machines(), (std::vector<EntityId>{turbine, lamp}));
  const CableSpec wire = cable(*sim);
  EXPECT_EQ(wire.a, turbine);
  EXPECT_EQ(wire.b, lamp);
  EXPECT_LT(length(wire.from - DVec3(0, 0, 6.5)), 4);
  EXPECT_LT(length(wire.to - DVec3(3, 0, 9)), 4);

  Folder folder;
  sim->save(folder.path);
  ASSERT_EQ(answerOf(*sim), "");
  const auto again = Simulation::load(folder.path, device(), error);
  ASSERT_TRUE(again) << error;
  EXPECT_EQ(kinds(*again), had);
  EXPECT_EQ(cable(*again).from, wire.from);
  EXPECT_EQ(cable(*again).to, wire.to);

  EXPECT_TRUE(sim->remove(crate));
  EXPECT_FALSE(sim->thing(crate)) << "gone";
}

/// An id means one thing, or the save is not opened.
TEST_P(Dam, ASaveThatNamesTwoThingsAlikeIsRefused) {
  Folder folder;
  const EntityId gone = sim->addLoose(LooseSpec::box({0.4f, 0.4f, 0.4f}, 250, {5, 0.3, 20}));
  run(1);
  sim->remove(gone);
  sim->save(folder.path);
  ASSERT_EQ(answerOf(*sim), "");
  const auto manifest = folder.path / "world.json";
  const std::string good = slurp(manifest);
  EXPECT_EQ(good.find("\"spare\""), std::string::npos);
  const auto refused = [&](const std::string& text) {
    spit(manifest, text);
    error.clear();
    EXPECT_FALSE(Simulation::load(folder.path, device(), error));
    EXPECT_NE(error, "");
  };
  const size_t at = good.find("\"lamps\":[") + 9;
  const std::string one = good.substr(at, good.find("],\"poles\"") - at);
  refused(with(good, "\"lamps\":[" + one, "\"lamps\":[" + one + "," + one));
  const std::string slot = std::to_string(lamp.index), free = "\"free\":[" + std::to_string(gone.index) + "]";
  refused(with(good, free, "\"free\":[" + slot + "]"));
  refused(with(good, free, "\"free\":[" + std::to_string(gone.index) + "," + std::to_string(gone.index) + "]"));
  refused(with(good, free, "\"free\":[999]"));
  refused(with(good, free, "\"free\":[]"));
  refused(with(good, "\"lamps\":[" + one, "\"lamps\":["));

  // As it was, it opens, and gives the free place to the next with another id.
  spit(manifest, good);
  const auto again = Simulation::load(folder.path, device(), error);
  ASSERT_TRUE(again) << error;
  const EntityId next = again->join({0, 1, 30});
  EXPECT_EQ(next.index, gone.index);
  EXPECT_GT(next.generation, gone.generation);
  EXPECT_TRUE(again->machine(lamp));
}

TEST_P(Dam, SavingTakesAwayNothingThatIsNotItsOwn) {
  Folder folder;
  sim->save(folder.path);
  ASSERT_EQ(answerOf(*sim), "");
  const auto manifest = folder.path / "world.json";
  const std::string good = slurp(manifest);
  const auto left = [&](const std::string& text) {
    spit(manifest, text);
    sim->save(folder.path);
    EXPECT_NE(answerOf(*sim), "") << text.substr(0, 60);
    EXPECT_EQ(slurp(manifest), text) << "left as it was";
    EXPECT_TRUE(std::filesystem::exists(folder.path / "ground-1.cms"));
  };
  left(with(good, "\"version\":1", "\"version\":2"));
  left("{\"version\":2,\"something\":\"new\"}");
  left("");
  spit(folder.path / "mine.txt", "mine");
  left(with(good, "ground-1.cms", "mine.txt"));
  left(with(good, "water-1.water", "../../mine.txt"));
  EXPECT_EQ(slurp(folder.path / "mine.txt"), "mine");
  // A file that happens to be there is not written over.
  spit(manifest, good);
  spit(folder.path / "ground-2.cms", "mine as well");
  sim->save(folder.path);
  EXPECT_EQ(answerOf(*sim), "");
  EXPECT_EQ(slurp(folder.path / "ground-2.cms"), "mine as well");
  EXPECT_FALSE(std::filesystem::exists(folder.path / "ground-1.cms"));
  EXPECT_TRUE(Simulation::load(folder.path, device(), error)) << error;
}

TEST_P(Dam, WhatWasAskedBeforeARestartIsNotDoneAgain) {
  Folder folder;
  const auto light = [&](Simulation& s, uint32_t request, bool on) {
    const Request r{player, request, Switch{lamp, on}};
    return s.step({&r, 1}).results.at(0);
  };
  const Result first = light(*sim, 1, false);
  light(*sim, 2, true);
  sim->input(player, {9, kForward, {0, 0, 1}});
  sim->save(folder.path);
  ASSERT_EQ(answerOf(*sim), "");
  const auto again = Simulation::load(folder.path, device(), error);
  ASSERT_TRUE(again) << error;
  EXPECT_EQ(light(*again, 1, false), first) << "sent again, and late";
  EXPECT_TRUE(again->machine(lamp)->on);
  again->input(player, {5, kForward, {0, 0, 1}});
  again->step();
  EXPECT_EQ(again->player(player)->input, 9u) << "older than what was known";
  EXPECT_EQ(light(*again, 3, false).outcome, Outcome::Done);
  EXPECT_FALSE(again->machine(lamp)->on);
}

/// The world goes on while the water is late, and what it takes in is whole.
TEST_P(Flat, LateWaterDoesNotStopASoloGame) {
  start({.late = LateWater::Lag, .giveUpSeconds = 30});
  const EntityId one = sim->join({0, 0.05, -40});
  sim->input(one, {1, kForward, {0, 0, 1}});
  sim->pour({0, 6, 0}, 5);
  double slowest = 0;
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 300; ++i) {
    // As fast as it goes, which no water keeps up with.
    const auto start = std::chrono::steady_clock::now();
    sim->step();
    slowest = std::max(slowest, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    if (i % 60 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  RecordProperty("seconds", int(std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count()));
  const WaterReport w = sim->water();
  EXPECT_GT(w.late, 0u);
  EXPECT_GT(w.steps, 0u);
  EXPECT_LT(w.steps, 99u);
  EXPECT_LT(slowest, 0.05);
  EXPECT_NEAR(sim->player(one)->at.z, -40 + 1.8 * 5, 0.3) << "walked as if nothing were";
  EXPECT_NEAR(w.error, 0, 1e-6);
}

TEST_P(Flat, WaterThatNeverComesFails) {
  start({.late = LateWater::Wait, .giveUpSeconds = 0});
  sim->pour({0, 6, 0}, 5);
  std::string why;
  int times = 0;
  for (int i = 0; i < 30; ++i)
    if (const Changes& c = sim->step(); !c.waterFailure.empty()) why = c.waterFailure, ++times;
  EXPECT_EQ(times, 1);
  EXPECT_NE(why, "");
  EXPECT_EQ(sim->tick(), 30u) << "the world is still there";
}

/// Ten kilometres from its middle, on ground that is not level.
TEST_P(Flat, OnAPlanetItIsTheSame) {
  sim = std::make_unique<Simulation>();
  ASSERT_TRUE(sim->setGround({kExamples / "ForgeProcedural/Planet.procedural", {}, 16384, 13}, error)) << error;
  start();
  const DVec3 up = normalized(DVec3{0.36, 0.8, -0.48});
  // Its surface, from well over it.
  const DVec3 high = up * 14000;
  DVec3 at = high;
  for (int i = 0; i < 12 && !sim->ground(at); ++i) at = at - up * 900.0;
  ASSERT_TRUE(sim->ground(at));
  at = at + up * *sim->ground(at);
  EXPECT_GT(length(at), 5000);
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, at + up * 1.5));
  const EntityId one = sim->join(at + up * 0.3 + normalized(cross(up, DVec3{0, 0, 1})) * 2.0);
  run(180);
  EXPECT_LT(length(sim->loose(crate)->pose.at - at), 8);
  EXPECT_LT(std::abs(sim->ground(sim->player(one)->at).value()), 0.6);
  sim->pour(at + up * 5.0, 3);
  run(300);
  const WaterReport w = sim->water();
  EXPECT_NEAR(w.added, 113, 15);
  EXPECT_NEAR(w.error, 0, 1e-6);
  EXPECT_EQ(w.drawings, 0u);

  Folder folder;
  sim->save(folder.path);
  run(4);
  const auto again = Simulation::load(folder.path, device(), error);
  ASSERT_TRUE(again) << error;
  EXPECT_NEAR(again->water().stored, sim->water().stored, 1);
}

}  // namespace
}  // namespace forge
