// The editor's scenes, opened and run by the C++ world.
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>

#include "forge/simulation.hpp"

namespace forge {
namespace {

const std::filesystem::path kExamples = FORGE_EXAMPLES, kParts = FORGE_PARTS;

struct Scene : testing::Test {
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-scene-" + std::to_string(getpid()));
  std::unique_ptr<Simulation> sim;
  std::vector<std::string> skipped;
  std::string error;

  void SetUp() override { std::filesystem::create_directories(folder); }
  void TearDown() override { std::filesystem::remove_all(folder); }
  bool open(const std::string& json, std::shared_ptr<Compute> compute = nullptr) {
    std::ofstream(folder / "scene.json") << json;
    sim = Simulation::open({folder / "scene.json", kParts}, std::move(compute), skipped, error);
    return sim != nullptr;
  }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
};

const std::string kFlat = R"({"id": 1, "parent": -1, "name": "Ground", "position": [0, 0, 0], "rotation": [0, 0, 0, 1],
  "scale": [1, 1, 1], "color": [1, 1, 1, 1], "voxel": {"seed": 9, "extent": 16384, "brickDepth": 13, "procedural": ")" +
                          (kExamples / "ForgeWater/Flat.procedural").string() + "\"}}";

/// Turned a quarter about Y (5: X goes to -Z), a wall two metres wide is so
/// along Z.
TEST_F(Scene, PartsStandWhereTheEditorHasThem) {
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + R"(,
      {"id": 2, "parent": -1, "name": "Box", "position": [0, 1, 20], "rotation": [0, 0, 0, 1], "scale": [2, 2, 2],
       "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "cube"}}},
      {"id": 3, "parent": 2, "name": "Crate", "position": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [0.5, 0.5, 0.5],
       "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "crate"}}, "loose": {"density": 250}},
      {"id": 4, "parent": -1, "name": "Ball", "position": [0, 9, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1],
       "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "sphere"}}}],
    "constructs": [{"id": 7, "name": "Dam", "hostNodeId": 1, "origin": [10, 0, 0], "orientation": [0, 0, 0, 1],
      "cellSize": 0.25, "nextPartId": 5, "parts": [
        {"id": 1, "partId": "struct.cement.2", "cell": [0, -4, 0], "rot": 0},
        {"id": 2, "partId": "power.lamp", "cell": [20, 0, 0], "rot": 0},
        {"id": 3, "partId": "pipe.tank.small", "cell": [40, 0, 0], "rot": 0},
        {"id": 4, "partId": "no.such", "cell": [60, 0, 0], "rot": 0}]}]})"))
      << error;
  EXPECT_EQ(skipped, (std::vector<std::string>{"meshes that are no boxes", "pipes, pumps and tanks: they stand there, and run dry",
                                               "unknown parts \"no.such\""}));
  // On the wall, two metres high, from x = 10 to 12.
  const EntityId on = sim->join({11, 2.5, 0.5}), beside = sim->join({9, 0.5, 0.5});
  run(120);
  EXPECT_NEAR(sim->player(on)->at.y, 2, 0.03);
  EXPECT_NEAR(sim->player(beside)->at.y, 0, 0.03);
  const Changes& c = sim->step();
  EXPECT_TRUE(c.loose.empty()) << "at rest";
  EXPECT_TRUE(sim->part({7, 2}));
  EXPECT_FALSE(sim->part({7, 1})) << "a wall is no machine";
  EXPECT_FALSE(sim->part({}));
  EXPECT_EQ(sim->machine(sim->part({7, 2}))->level, 0);
}

TEST_F(Scene, WhatCannotBeRunIsRefused) {
  EXPECT_FALSE(open("{\"version\": 1, \"nodes\": ["));
  EXPECT_NE(error, "");
  EXPECT_FALSE(open("{\"version\": 2, \"nodes\": []}"));
  EXPECT_NE(error.find("version 2"), std::string::npos) << error;
  EXPECT_FALSE(open("{\"version\": 1, \"nodes\": [" + kFlat + "," + kFlat + "]}"));
  EXPECT_NE(error.find("several worlds"), std::string::npos) << error;
  sim = Simulation::open({folder / "none.json", kParts}, nullptr, skipped, error);
  EXPECT_FALSE(sim);
  EXPECT_TRUE(open("{\"version\": 1, \"nodes\": []}")) << error;
}

/// A dam on a planet with its lake, a turbine at work, and seven cables to a
/// lamp far away: what somebody built and saved in the editor.
TEST_F(Scene, TheRiversExampleRunsWithNobodyThere) {
  const auto planet = kExamples / "ForgeTerrain/Eroded.planet", scene = kExamples / "ForgeRivers/scene.json";
  if (!std::filesystem::exists(planet) || !std::filesystem::exists(scene)) GTEST_SKIP() << "no " << planet;
  const auto compute = Compute::open("", error);
  if (!compute) GTEST_SKIP() << "no GPU";
  sim = Simulation::open({scene, kParts}, compute, skipped, error);
  ASSERT_TRUE(sim) << error;
  for (const auto& s : skipped) std::printf("[scene] left out: %s\n", s.c_str());
  const EntityId turbine = sim->part({1, 4}), lamp = sim->part({5, 3}), far = sim->part({6, 1});
  ASSERT_TRUE(turbine && lamp && far);
  const double had = sim->water().stored;
  EXPECT_GT(had, 1000);
  run(10 * kTickRate);
  const auto report = [&](const Simulation& s) {
    const WaterReport w = s.water();
    const MachineState t = *s.machine(turbine), l = *s.machine(lamp), p = *s.machine(far);
    std::printf("[scene] %.0f m3, %.2f m3/s falling %.2f m make %.0f W; the pylon has %.0f V, the lamp %.3f\n", w.stored, t.flow, t.head,
                t.watts, p.level, l.level);
    EXPECT_GT(t.flow, 0.5);
    EXPECT_GT(p.level, 9000);
    EXPECT_GT(l.level, 0.95);
    EXPECT_NEAR(w.error, 0, 1e-6);
    EXPECT_EQ(w.drawings, 0u);
  };
  std::printf("[scene] %.0f m3 at first\n", had);
  report(*sim);

  // Saved as a world of its own, which needs the scene no more.
  sim->save(folder / "world");
  std::string answer = "none";
  for (int i = 0; i < 400 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  const auto again = Simulation::load(folder / "world", compute, error);
  ASSERT_TRUE(again) << error;
  EXPECT_EQ(again->part({5, 3}), lamp);
  EXPECT_NEAR(again->water().stored, sim->water().stored, 2);
  for (int i = 0; i < 120; ++i) again->step();
  report(*again);
}

}  // namespace
}  // namespace forge
