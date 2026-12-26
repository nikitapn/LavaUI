#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <regex>

#include "forge/geology.hpp"
#include "forge/lay.hpp"
#include "forge/simulation.hpp"
#include "planets.hpp"

namespace forge {
namespace {

/// A flat world with a canal, and room for a pit beside it.
struct Groundwater : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-ground-" + std::to_string(getpid()));
  std::string error;
  inline static const DVec3 kCanal{0, -3, 0}, kPit{26, -5, 0};
  EntityId source;
  void SetUp() override {
    std::filesystem::create_directories(folder);
    std::ifstream in(FORGE_PARTS);
    std::string all(std::istreambuf_iterator<char>(in), {});
    all = std::regex_replace(all, std::regex(R"re("power": [^\n]*"motor"[^\n]*\n)re"), "");
    std::ofstream(folder / "parts.json") << all;
    ASSERT_TRUE(sim->setParts(folder / "parts.json", error)) << error;
    ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
    ASSERT_TRUE(sim->startWater(nullptr, {}, error)) << error;
    sim->setGeology(3);
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  void run(double seconds) {
    for (int i = 0; i < int(seconds * kTickRate); ++i) sim->step();
  }
  void canal() {
    for (const double z : {-6.0, 0.0, 6.0}) sim->dig(kCanal + DVec3{0, 0, z}, 5);
    run(0.2);
    for (int i = 0; i < 40; ++i) sim->pour(kCanal + DVec3{0, 0, double(i % 3 - 1) * 5}, 1.6f), run(0.1);
    run(5);
  }
  /// A pit to seven metres down.
  void pit() { sim->dig(kPit + DVec3{0, 2.5, 0}, 3.5f), sim->dig(kPit, 2), run(0.2); }
  double deep(DVec3 at) { return std::max(0.0, sim->waterOver(at).value_or(0)); }
  std::optional<Seep> seep() {
    for (const Seep& s : sim->seeps())
      if (std::hypot(s.at.x - kPit.x, s.at.z - kPit.z) < 3) return s;
    return {};
  }
  double level(DVec3 at) { return at.y + sim->waterOver(at).value_or(-100); }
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

TEST_F(Groundwater, APitByACanalDrowns) {
  pit(), run(30);
  ASSERT_TRUE(seep());
  EXPECT_EQ(seep()->flow, 0) << "there is no water anywhere";
  canal(), run(20);
  ASSERT_TRUE(seep());
  const Seep s = *seep();
  std::printf("[ground] canal at %.2f m, table %.2f, %.1f l/s for each m, %.1f l/s\n", level(kCanal), s.table, s.through * 1000, s.flow * 1000);
  EXPECT_NEAR(s.table, level(kCanal) - 26 * 0.04, 0.5);
  EXPECT_GT(s.flow, 0.001);
  const double had = sim->water().stored;
  run(60);
  EXPECT_GT(sim->water().stored, had + 0.5);
  EXPECT_NEAR(sim->water().error, 0, 1e-6);
  // Less and less, the higher it stands in there.
  const double first = s.flow, was = level(s.at);
  run(240);
  std::printf("[ground] %.2f m deep and %.1f l/s\n", deep(s.at), seep()->flow * 1000);
  EXPECT_GT(level(s.at), was + 0.8);
  EXPECT_LT(level(s.at), level(kCanal));
  EXPECT_LT(seep()->flow, 0.7 * first);
  EXPECT_GT(seep()->drawn, 0.3);
}

TEST_F(Groundwater, FilledItIsNone) {
  canal(), pit(), run(10);
  ASSERT_TRUE(seep());
  EXPECT_GT(seep()->flow, 0);
  sim->fill(kPit, 5), sim->fill(kPit + DVec3{0, 3, 0}, 5), run(3);
  EXPECT_FALSE(seep());
  const double had = sim->water().stored;
  run(20);
  EXPECT_NEAR(sim->water().stored, had, 0.1);
}

TEST_F(Groundwater, FilledALittleItIsLessDeep) {
  pit(), run(3);
  const DVec3 was = seep()->at;
  sim->fill(was, 1), run(3);
  ASSERT_TRUE(seep());
  EXPECT_NEAR(seep()->at.y, was.y + 1.2, 0.5);
  EXPECT_FALSE(sim->inGround(seep()->at));
}

TEST_F(Groundwater, ManyCutsAreOnePit) {
  for (int i = 0; i < 40; ++i) sim->dig(kPit + DVec3{0.1 * (i % 7), 4 - 0.1 * i, 0.1 * (i % 5)}, 2), run(0.1);
  EXPECT_EQ(sim->seeps().size(), 1u);
  ASSERT_TRUE(seep());
  EXPECT_LT(seep()->at.y, kPit.y - 1);
}

/// Where the water engine knew the ground before, it once made up a floor at
/// the top of the newest cut.
TEST_F(Groundwater, WhatIsDugDeeperHasItsFloorAtTheBottom) {
  canal(), sim->dig(kPit + DVec3{0, 2.5, 0}, 3.5f), run(5), sim->dig(kPit, 2), run(5);
  const DVec3 bottom = seep()->at;
  EXPECT_NEAR(bottom.y, -6.8, 0.2);
  EXPECT_GT(deep(bottom), 0.1);
  EXPECT_LT(level(bottom), -5.5);
}

TEST_F(Groundwater, KeptInASave) {
  canal(), pit(), run(40);
  const Seep was = *seep();
  ASSERT_GT(was.drawn, 0);
  again();
  ASSERT_TRUE(seep());
  EXPECT_NEAR(seep()->drawn, was.drawn, 0.05);
  const double had = sim->water().stored;
  run(10);
  EXPECT_GT(sim->water().stored, had + 0.02) << "it runs on";
}

/// The same pit, and what is pumped out of it goes far away.
TEST_F(Groundwater, PumpsKeepItDry) {
  canal(), pit(), run(60);
  const DVec3 bottom = seep()->at;
  ASSERT_GT(deep(bottom), 0.3);
  const PartDef* def = sim->parts()->find("pipe.pump");
  const DVec3 corner{kPit.x + 8, 0, 0};
  uint32_t of = 0;
  uint8_t rot = 0;
  // Its way in towards the pit.
  while (Turned::at(rot)(Way(5)) != 1 || Turned::at(rot)(Way(4)) != 0) ++rot;
  const auto add = [&](const char* kind, Cell cell) {
    const auto made = sim->build({.construct = of, .pose = {corner, {}}, .kind = kind, .cell = cell, .rot = rot});
    EXPECT_EQ(made.outcome, Outcome::Done) << kind;
    of = made.part.construct;
    return made.part;
  };
  ASSERT_TRUE(def);
  const int down = int(std::floor(bottom.y / 0.25));
  const auto at = [&](double x, double y, double z) { return corner + DVec3{x + 0.5, y + 0.5, z + 0.5} * 0.25; };
  const auto lay = [&](DVec3 a, DVec3 b) {
    const auto p = pipeEnd(*sim, a, 0), q = pipeEnd(*sim, b, 0);
    ASSERT_TRUE(p && q);
    const auto way = layPipe(*sim, *p, *q);
    ASSERT_TRUE(way);
    ASSERT_EQ(sim->build(*way).outcome, Outcome::Done);
  };
  std::vector<PartRef> pumps;
  for (int k = 0; k < 3; ++k) {
    const int z = 4 * k - 4;
    pumps.push_back(add("pipe.pump", {2, 3, z})), add("pipe.intake", {-32, down, z}), add("pipe.outlet", {60, 3, z});
    lay(at(-30.5, down, z), at(1.5, 3, z)), lay(at(4.5, 3, z), at(59.5, 3, z));
  }
  run(240);
  double out = 0;
  for (const PartRef p : pumps) out += double(sim->machine(sim->part(p))->flow);
  std::printf("[ground] pumped %.1f l/s, %.1f come in, %.2f m deep\n", out * 1000, seep()->flow * 1000, deep(bottom));
  EXPECT_GT(out, seep()->flow);
  EXPECT_LT(deep(bottom), 0.4) << "what the intakes leave";
  EXPECT_NEAR(sim->water().error, 0, 1e-6);
  // Without them it drowns.
  for (const PartRef p : pumps) EXPECT_EQ(sim->flip({sim->part(p), false}), Outcome::Done);
  run(120);
  EXPECT_GT(deep(bottom), 0.9);
}

struct WaterWells : Groundwater {
  PartRef well(DVec3 at) {
    const PartDef* def = sim->parts()->find("well.water");
    const auto made = sim->build({.construct = 0, .pose = {at - DVec3((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f), {}}, .kind = "well.water", .cell = {0, 0, 0}});
    EXPECT_EQ(made.outcome, Outcome::Done);
    return made.part;
  }
  /// On its own pipe.
  void outlet(PartRef of) {
    const auto made = sim->build({.construct = of.construct, .kind = "pipe.outlet", .cell = {20, 5, 9}, .rot = [] {
      uint8_t rot = 0;
      while (Turned::at(rot)(Way(5)) != 1) ++rot;
      return rot;
    }()});
    ASSERT_EQ(made.outcome, Outcome::Done);
  }
  MachineState of(PartRef part) { return *sim->machine(sim->part(part)); }
};

TEST_F(WaterWells, OneGivesWaterFarFromAnyRiver) {
  const PartRef w = well({300, 0, 300});
  EXPECT_FALSE(of(w).flow > 0);
  outlet(w), run(20);
  EXPECT_NEAR(of(w).head, 9, 2) << "half a metre a second";
  EXPECT_EQ(of(w).flow, 0);
  run(85);
  std::printf("[well] %.0f m deep, water at %.1f m, %.1f l/s\n", double(of(w).head), double(of(w).pressure), double(of(w).flow) * 1000);
  EXPECT_NEAR(of(w).head, 45, 2) << "ten into the water";
  EXPECT_NEAR(of(w).pressure, 35.5, 1.5);
  EXPECT_GT(of(w).flow, 0.003);
  const double had = sim->water().stored;
  run(30);
  EXPECT_NEAR(sim->water().stored - had, 30 * double(of(w).flow), 0.15 * 30 * double(of(w).flow) + 0.05);
  EXPECT_NEAR(sim->water().error, 0, 1e-6);
  again();
  run(5);
  EXPECT_NEAR(of(w).head, 45, 2) << "it does not begin anew";
  EXPECT_GT(of(w).flow, 0.003);
  ASSERT_EQ(sim->flip({sim->part(w), false}), Outcome::Done);
  run(12);
  EXPECT_LT(of(w).flow, 0.0005);
}

TEST_F(WaterWells, WithNowhereToGoItWaits) {
  const PartRef w = well({300, 0, 300});
  run(130);
  EXPECT_LT(of(w).flow, 0.0005);
}

TEST_F(WaterWells, SomeRoundAPitTakeItsWater) {
  canal(), pit(), run(210);
  const double without = seep()->flow;
  sim = std::make_unique<Simulation>(), SetUp();
  canal(), pit(), run(10);
  std::vector<PartRef> all;
  for (const double z : {-9.0, 9.0}) all.push_back(well(kPit + DVec3{4, 5, z})), outlet(all.back());
  run(200);
  double gives = 0;
  for (const PartRef w : all) gives += double(of(w).flow);
  std::printf("[well] %.1f l/s from two, %.1f into the pit, and %.1f without\n", gives * 1000, seep()->flow * 1000, without * 1000);
  EXPECT_GT(gives, 0.02);
  EXPECT_LT(seep()->flow, without * 0.75);
}

}  // namespace
}  // namespace forge
