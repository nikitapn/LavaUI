#include <gtest/gtest.h>

#include <unistd.h>

#include <cmath>
#include <fstream>
#include <regex>
#include <sstream>

#include "../simulation/oil.hpp"
#include "forge/geology.hpp"
#include "forge/screen.hpp"
#include "forge/simulation.hpp"
#include "forge/snap.hpp"

namespace forge {
namespace {

constexpr double kStep = 0.1;

/// The first field of docs/forge-geology.md.
OilField first() { return {.middle = {}, .pores = 1000, .oil = 700, .first = 1.5e6, .pressure = 1.5e6}; }

TEST(Oil, AFinishedWellFlowsUntilThePressureIsGone) {
  OilField field = first();
  Bore well{.depth = 125, .reach = 120};
  double given = 0, at = 0, best = 0;
  for (; at < 30 * 3600; at += kStep) {
    const auto out = well.run(&field, {.open = 1, .lets = true}, kStep);
    given += out.oil * kStep, best = std::max(best, out.oil);
    if (at > 60 && out.oil < 1e-5) break;
  }
  std::printf("[oil] %.1f l/s at first, and %.0f m3 in %.1f h\n", best * 1000, given, at / 3600);
  EXPECT_NEAR(best, 0.005, 0.0004);
  EXPECT_NEAR(given, 105, 8);
  EXPECT_NEAR(field.oil + given, 700, 1);
}

/// Ten seconds to a minute, or nobody could do anything about it.
TEST(Oil, LightMudIsAKickAndThenAGusher) {
  OilField field = first();
  Bore well{.depth = 125, .reach = 120};
  double at = 0;
  EXPECT_GT(well.run(&field, {.pumps = true}, kStep).flow, 0.002) << "that can be seen at once";
  while (well.oil < 1 && at < 300) well.run(&field, {.pumps = true}, kStep), at += kStep;
  std::printf("[oil] a kick takes %.0f s\n", at);
  EXPECT_GT(at, 12);
  EXPECT_LT(at, 60);
  EXPECT_GT(well.run(&field, {.pumps = true}, kStep).oil, 0.004);
}

TEST(Oil, ShutInTimeItIsAScare) {
  OilField field = first();
  Bore well{.depth = 125, .reach = 120};
  for (int i = 0; i < 80; ++i) well.run(&field, {.pumps = true}, kStep);
  EXPECT_GT(well.oil, 0.1);
  const auto shut = well.run(&field, {.open = 0}, kStep);
  EXPECT_EQ(shut.flow, 0);
  EXPECT_GT(shut.pressure, 1e5) << "it stands under the preventer";
  // Heavier mud goes round, and then it can be opened.
  for (int i = 0; i < 400; ++i) well.run(&field, {.open = 0, .pumps = true, .mud = 1400}, kStep);
  EXPECT_EQ(well.oil, 0);
  EXPECT_EQ(well.run(&field, {.open = 1, .pumps = true, .mud = 1400}, kStep).flow, 0);
  EXPECT_EQ(well.harm, 1);
}

TEST(Oil, TooHeavyMudSpoilsTheWellForGood) {
  OilField field = first();
  Bore well{.depth = 125, .reach = 120, .mud = 2000};
  for (int i = 0; i < 600; ++i) well.run(&field, {.pumps = true, .mud = 2000}, kStep);
  EXPECT_NEAR(well.harm, 0.2, 1e-9);
  for (int i = 0; i < 300; ++i) well.run(&field, {.open = 1, .lets = true}, kStep);
  EXPECT_NEAR(well.run(&field, {.open = 1, .lets = true}, kStep).oil, 0.001, 0.0002);
}

TEST(Oil, AChokeAndADryHole) {
  OilField field = first();
  Bore well{.depth = 125, .reach = 120, .oil = 1}, dry{.depth = 200}, above{.depth = 100, .reach = 120};
  const double all = well.run(&field, {.open = 1, .lets = true}, kStep).oil;
  EXPECT_NEAR(well.run(&field, {.open = 0.5, .lets = true}, kStep).oil, all / 2, all * 0.01);
  EXPECT_EQ(dry.run(nullptr, {}, kStep).flow, 0);
  EXPECT_EQ(above.run(&field, {}, kStep).flow, 0);
}

/// On flat ground, with the oil where a seed puts it.
struct OilWorld : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-oil-" + std::to_string(getpid()));
  std::string error;
  OilSpot oil;
  void SetUp() override {
    std::filesystem::create_directories(folder);
    // They run by themselves: there is no dam here.
    std::ifstream in(FORGE_PARTS);
    std::string all(std::istreambuf_iterator<char>(in), {});
    all = std::regex_replace(all, std::regex(R"re("power": [^\n]*"motor"[^\n]*\n)re"), "");
    std::ofstream(folder / "parts.json") << all;
    ASSERT_TRUE(sim->setParts(folder / "parts.json", error)) << error;
    ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
    for (uint32_t seed = 1; seed < 60 && oil.deep == 0; ++seed) {
      sim->setGeology(seed);
      for (const OilSpot& s : sim->prospect({0, 0, 0}))
        if (s.deep > 0 && length(s.at) < 2500) {
          oil = s;
          break;
        }
    }
    ASSERT_GT(oil.deep, 0) << "no seed has any";
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  void run(double seconds) {
    for (int i = 0; i < int(seconds * kTickRate); ++i) sim->step();
  }
  PartRef put(const std::string& kind, DVec3 at) {
    const auto made = sim->build({.construct = 0, .pose = {at, {}}, .kind = kind, .cell = {0, 0, 0}});
    EXPECT_EQ(made.outcome, Outcome::Done) << kind;
    return made.part;
  }
  /// With its middle there, and its feet in the ground.
  PartRef over(const std::string& kind, DVec3 at) {
    const PartDef* def = sim->parts()->find(kind);
    return put(kind, at - DVec3((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f));
  }
  MachineState of(PartRef part) { return *sim->machine(sim->part(part)); }
  std::vector<EntityId> wells() {
    std::vector<EntityId> out;
    for (const EntityId id : sim->everything())
      if (const auto t = sim->thing(id))
        if (const auto* p = std::get_if<PlumbingSpec>(&*t); p && p->is == PlumbingSpec::Is::Well) out.push_back(id);
    return out;
  }
  void set(PartRef part, float to) { ASSERT_EQ(sim->set({sim->part(part), to}), Outcome::Done); }
  void flip(PartRef part, bool on) { ASSERT_EQ(sim->flip({sim->part(part), on}), Outcome::Done); }
  void again() {
    sim->save(folder / "world");
    std::string answer = "none";
    for (int i = 0; i < 200 && answer == "none"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    ASSERT_EQ(answer, "");
    sim = Simulation::load(folder / "world", nullptr, error);
    ASSERT_TRUE(sim) << error;
  }
};

TEST_F(OilWorld, ACarelessWellBlowsOutAndStaysWhenTheRigIsGone) {
  std::printf("[oil] %.0f m down, at %.1f bar\n", oil.deep, oil.pressure / 1e5);
  const PartRef rig = over("drill.oil", oil.at);
  set(rig, 0);
  run(oil.deep / 0.5 - 4);
  ASSERT_EQ(wells().size(), 1u);
  EXPECT_FALSE(sim->machine(wells()[0])->on);
  EXPECT_EQ(of(rig).flow, 0);
  run(80);
  EXPECT_TRUE(sim->machine(wells()[0])->on) << "a gusher";
  EXPECT_GT(of(rig).flow, 0.002);
  ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
  run(20);
  const float spilled = sim->machine(wells()[0])->level;
  EXPECT_GT(spilled, 0);
  again();
  ASSERT_EQ(wells().size(), 1u);
  run(60);
  EXPECT_GT(sim->machine(wells()[0])->level, spilled) << "and after a save";
  // Only something on it ends that. It goes there by itself, turned as wanted.
  const auto snapped = snap(*sim, {oil.at + DVec3{3, 4, 2}, normalized(Vec3{-3, -4.5f, -1.2f}), 0, 20}, {.kind = "well.head", .rot = 0});
  ASSERT_TRUE(snapped);
  const auto capped = sim->build(snapped->build);
  ASSERT_EQ(capped.outcome, Outcome::Done);
  const PartRef head = capped.part;
  run(1);
  EXPECT_FALSE(sim->machine(wells()[0])->on);
  EXPECT_EQ(of(head).flow, 0);
  EXPECT_GT(of(head).pressure, 1);
}

TEST_F(OilWorld, ACarefulOneFlowsAsMuchAsIsWanted) {
  const PartRef rig = over("drill.oil", oil.at);
  // As heavy as it has to be here: what presses is known from the test alone.
  set(rig, float(oil.pressure / (9.81 * oil.deep) / 1000 - 1 + 0.06));
  run(oil.deep / 0.5 + 40);
  ASSERT_EQ(wells().size(), 1u);
  EXPECT_NEAR(of(rig).head, oil.deep + 5, 0.3);
  EXPECT_EQ(of(rig).flow, 0);
  ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
  run(5);
  EXPECT_FALSE(sim->machine(wells()[0])->on) << "the mud holds it";
  const PartRef head = over("well.head", oil.at);
  const auto beside = [&](const char* kind, Cell cell) { EXPECT_EQ(sim->build({.construct = head.construct, .kind = kind, .cell = cell}).outcome, Outcome::Done); };
  beside("oil.separator", {11, 2, 2}), beside("pipe.tank.large", {31, 3, -4});
  run(5);
  EXPECT_EQ(of(head).flow, 0);
  set(head, 1);
  run(60);
  const float all = of(head).flow;
  EXPECT_GT(all, 0.002);
  set(head, 0.5f);
  run(2);
  EXPECT_NEAR(of(head).flow, all / 2, all * 0.05);
  const float given = of(head).head;
  EXPECT_GT(given, 0);
  again();
  run(120);
  EXPECT_GT(of(head).head, given);
  EXPECT_EQ(sim->machine(wells()[0])->level, 0) << "nothing was spilled";
}

/// A well that is ready, its head, and what stands on the head's own grid.
struct Refinery : OilWorld {
  PartRef head, separator, tank, generator, lamp;
  void SetUp() override {
    OilWorld::SetUp();
    const PartRef rig = over("drill.oil", oil.at);
    set(rig, float(oil.pressure / (9.81 * oil.deep) / 1000 - 1 + 0.06));
    run(oil.deep / 0.5 + 40);
    ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
    head = over("well.head", oil.at);
  }
  Simulation::Made add(const std::string& kind, Cell cell, uint8_t rot = 0) { return sim->build({.construct = head.construct, .kind = kind, .cell = cell, .rot = rot}); }
  void separate() { separator = add("oil.separator", {11, 2, 2}).part, tank = add("pipe.tank.large", {31, 3, -4}).part; }
  /// Turned so that the way in of a pipe is on the side of -X.
  static uint8_t alongX() {
    uint8_t rot = 0;
    while (Turned::at(rot)(Way(5)) != 1 || Turned::at(rot)(Way(4)) != 0) ++rot;
    return rot;
  }
  double inTank() { return double(of(tank).level) * 70; }
  double inGenerator() { return double(of(generator).head) / 1000; }
};

TEST_F(Refinery, ADarkGridIsStartedWithoutADam) {
  lamp = add("power.lamp", {60, 2, 20}).part;
  run(1);
  ASSERT_EQ(of(lamp).watts, 0);
  generator = add("power.generator", {51, 2, 2}).part;
  ASSERT_TRUE(generator.part);
  ASSERT_EQ(sim->tie({sim->part(generator), sim->part(lamp)}), Outcome::Done);
  separate();
  ASSERT_TRUE(separator.part && tank.part);
  run(5);
  EXPECT_EQ(of(generator).hertz, 0) << "it has no oil yet";
  EXPECT_EQ(of(lamp).watts, 0);
  EXPECT_FALSE(of(separator).on);
  set(head, 1);
  double burnt = 0;
  for (int i = 0; i < 90 * 10; ++i) run(0.1), burnt += double(of(generator).flow) * 0.1;
  EXPECT_TRUE(of(separator).on) << "its gas burns";
  EXPECT_GT(of(separator).flow, 0.002);
  EXPECT_NEAR(of(generator).hertz, 50, 0.5);
  EXPECT_GT(of(lamp).watts, 10);
  EXPECT_GT(inTank(), 0.1);
  EXPECT_GT(burnt, 1e-5);
  // Every drop of it is somewhere. A tank says it to 7 l.
  EXPECT_NEAR(double(of(head).head), inTank() + inGenerator() + burnt, 0.012);

  // The well is shut: it runs on what is in the tank.
  set(head, 0);
  run(5);
  EXPECT_FALSE(of(separator).on);
  EXPECT_EQ(of(separator).flow, 0);
  EXPECT_GT(of(lamp).watts, 10);
  const double had = inTank();
  again();
  EXPECT_NEAR(inTank(), had, 0.01);
  run(2);
  EXPECT_NEAR(of(generator).hertz, 50, 0.5) << "and it did not stop for that";
  EXPECT_GT(of(lamp).watts, 10);
  flip(generator, false);
  run(1);
  EXPECT_EQ(of(lamp).watts, 0);
  EXPECT_EQ(of(generator).flow, 0);
  flip(generator, true);
  run(6);
  EXPECT_GT(of(lamp).watts, 10) << "from nothing but its own battery";
}

TEST_F(Refinery, AWellGivesWhatThereIsRoomFor) {
  set(head, 1);
  run(10);
  EXPECT_EQ(of(head).flow, 0) << "it goes nowhere";
  separator = add("oil.separator", {11, 2, 2}).part;
  generator = add("power.generator", {31, 2, 2}).part;
  run(120);
  EXPECT_NEAR(inGenerator(), 0.02, 0.0005) << "full";
  EXPECT_LT(of(head).flow, 0.0005) << "and it only idles";
  EXPECT_NEAR(double(of(head).head), 0.03, 0.015);
  EXPECT_GT(of(head).pressure, 1) << "it stands behind its choke";
  // Turning for nothing takes 3 kW, a quarter of a millilitre a second.
  set(head, 0);
  run(1);
  const double had = inGenerator();
  run(800);
  EXPECT_NEAR(had - inGenerator(), 0.00019, 0.00006);
}

TEST_F(Refinery, OneLineIsForOneFluid) {
  // A tank straight on the well, and a generator.
  EXPECT_EQ(add("power.generator", {11, 5, 2}).outcome, Outcome::WrongPipe) << "that has to go through a separator";
  separate();
  // The pipe that would join an outlet to it, then the outlet.
  EXPECT_EQ(add("pipe.outlet", {51, 4, 5}, alongX()).outcome, Outcome::WrongPipe);
  EXPECT_EQ(add("pipe.outlet", {52, 4, 5}, alongX()).outcome, Outcome::Done) << "it only stands near";
  EXPECT_EQ(add("pipe.straight.1", {51, 4, 5}, alongX()).outcome, Outcome::WrongPipe);
  // From a tank with oil in it nobody makes one for water by taking the rest.
  set(head, 1);
  run(30);
  ASSERT_GT(inTank(), 0.01);
  ASSERT_EQ(sim->unbuild(separator), Outcome::Done);
  EXPECT_EQ(add("pipe.straight.1", {51, 4, 5}, alongX()).outcome, Outcome::WrongPipe);
}

TEST_F(Refinery, AValveShutsALineOfOil) {
  separator = add("oil.separator", {11, 2, 2}).part;
  const PartDef* def = sim->parts()->find("pipe.valve");
  ASSERT_TRUE(def);
  const uint8_t rot = alongX();
  const Cell in = Turned::at(rot)(def->ports[0].cell), out = Turned::at(rot)(def->ports[1].cell);
  const Cell at{31 - in[0], 4 - in[1], 5 - in[2]};
  const auto valve = add("pipe.valve", at, rot);
  ASSERT_EQ(valve.outcome, Outcome::Done);
  tank = add("pipe.tank.large", {at[0] + out[0] + 1, at[1] + out[1] - 1, at[2] + out[2] - 9}).part;
  ASSERT_TRUE(tank.part);
  set(valve.part, 0), set(head, 1);
  run(20);
  EXPECT_EQ(inTank(), 0);
  set(valve.part, 1);
  run(20);
  EXPECT_GT(inTank(), 0.02);
}

TEST_F(OilWorld, APreventerShutsItInTimeAndWithoutPower) {
  const PartRef rig = over("drill.oil", oil.at), lever = over("well.preventer", oil.at + DVec3{9, 0, 0});
  set(rig, 0);
  run(oil.deep / 0.5 + 2);
  int waited = 0;
  while (of(rig).flow == 0 && ++waited < 100) run(0.1);
  ASSERT_LT(waited, 100);
  flip(lever, false);
  run(1);
  EXPECT_EQ(of(rig).flow, 0);
  EXPECT_GT(of(rig).pressure, 0.5f);
  const float deep = of(rig).head;
  set(rig, float(oil.pressure / (9.81 * oil.deep) / 1000 - 1 + 0.08));
  run(60);
  EXPECT_EQ(of(rig).pressure, 0);
  EXPECT_EQ(of(rig).head, deep) << "nothing turns in a hole that is shut";
  flip(lever, true);
  run(30);
  EXPECT_EQ(of(rig).flow, 0);
  EXPECT_GT(of(rig).head, deep);
  EXPECT_EQ(sim->machine(wells()[0])->level, 0);
}

/// A core drill has no mud, and so it stops.
TEST_F(OilWorld, ACoreDrillStopsAtTheOil) {
  const PartRef drill = over("drill.core", oil.at);
  run(oil.deep / 0.5 + 20);
  EXPECT_FALSE(of(drill).on);
  EXPECT_NEAR(of(drill).head, oil.deep + 1, 0.2);
  EXPECT_TRUE(wells().empty());
  again();
  EXPECT_NEAR(of(drill).head, oil.deep + 1, 0.2);
}

}  // namespace
}  // namespace forge
