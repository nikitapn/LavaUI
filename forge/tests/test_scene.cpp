// The editor's scenes, opened and run by the C++ world.
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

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
  "scale": [1, 1, 1], "color": [1, 1, 1, 1], "voxel": {"veins": [{"cell": [1, -2, 3], "is": {"middle": {"x": 200, "y": -40, "z": 50}, "along": {"x": 1, "y": 0, "z": 0}, "across": {"x": 0, "y": 0, "z": 1}, "halfLength": 40, "halfHeight": 30, "halfThick": 1.25, "seed": 77, "is": 8}, "open": false, "known": true}], "oilFields": [{"middle": {"x": 300, "y": 0, "z": 0}, "rest": -100, "water": -120, "pores": 1000, "oil": 650, "first": 1500000, "pressure": 1300000}],
        "wells": [{"at": {"x": 310, "y": 0, "z": 0}, "is": {"bore": {"depth": 105, "reach": 100, "mud": 1200, "oil": 0.5, "harm": 1}, "given": 40, "spilled": 10, "turn": {"x": 0, "y": 0, "z": 0, "w": 1}}}], "seed": 9, "extent": 16384, "brickDepth": 13, "procedural": ")" +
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
  EXPECT_EQ(skipped, (std::vector<std::string>{"unknown parts \"no.such\""}));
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
  sim = Simulation::open({folder / "none.json", kParts}, nullptr, skipped, error);
  EXPECT_FALSE(sim);
  EXPECT_TRUE(open("{\"version\": 1, \"nodes\": []}")) << error;
}

/// What is not known here stays, and what changed is as it was left.
TEST_F(Scene, SavedForTheEditor) {
  std::filesystem::create_directories(folder / "out");
  ASSERT_TRUE(open(R"({"version": 1, "environment": "sky.hdr", "news": [1, 2.5], "camera": {"target": [0, 0, 0], "yaw": 0.5, "pitch": 0.25, "distance": 3},
    "nodes": [)" + kFlat + R"(,
      {"id": 2, "parent": -1, "name": "Table", "position": [0, 1, 20], "rotation": [0, 0.70710678, 0, 0.70710678], "scale": [2, 2, 2], "color": [0.1, 1, 1, 1]},
      {"id": 3, "parent": 2, "name": "Crate", "position": [0, 2, 1], "rotation": [0, 0, 0, 1], "scale": [0.5, 0.5, 0.5],
       "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "crate"}}, "loose": {"density": 250}},
      {"id": 4, "parent": -1, "name": "Gone", "position": [5, 1, 20], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1],
       "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "cube"}}, "loose": {"density": 250}},
      {"id": 5, "parent": -1, "name": "Lamp", "position": [0, 9, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1],
       "color": [1, 1, 1, 1], "mesh": {"asset": {"path": "lamp.glb", "index": 2}}, "script": {"name": "Glow", "parameters": "a=1"}}],
    "constructs": [{"id": 7, "name": "Dam", "hostNodeId": 1, "origin": [10, 0, 0], "orientation": [0, 0, 0, 1],
      "cellSize": 0.25, "nextPartId": 9, "parts": [
        {"id": 1, "partId": "struct.cement.2", "cell": [0, -4, 0], "rot": 0, "state": {"color": [1, 0, 0, 1]}},
        {"id": 2, "partId": "power.lamp", "cell": [20, 0, 0], "rot": 0},
        {"id": 3, "partId": "struct.gate.sluice", "cell": [40, -4, 0], "rot": 0, "state": {"openFraction": 0.25}},
        {"id": 4, "partId": "no.such", "cell": [60, 0, 0], "rot": 0},
        {"id": 5, "partId": "logic.plc", "cell": [24, 0, 4], "rot": 0, "state": {"program": "PROGRAM Main\nEND_PROGRAM", "programRunning": true, "controllerName": "dam"}},
        {"id": 6, "partId": "pipe.pump", "cell": [30, 0, 9], "rot": 5, "state": {"enabled": false}},
        {"id": 7, "partId": "pipe.tank.small", "cell": [70, 0, 9], "rot": 0, "state": {"oil": 0.25}},
        {"id": 8, "partId": "drill.core", "cell": [48, 0, 9], "rot": 0, "state": {"drilled": 62.5, "enabled": false}}]}],
    "geology": {"seed": 4000000000}})")) << error;
  run(12);
  EXPECT_NEAR(sim->machine(sim->part({7, 7}))->level, 0.25, 1e-3) << "a tank with oil in it";
  std::vector<EntityId> loose;
  for (const EntityId id : sim->everything())
    if (sim->loose(id)) loose.push_back(id);
  ASSERT_EQ(loose.size(), 2u);
  const EntityId gone = std::abs(sim->loose(loose[0])->pose.at.x - 5) < 0.1 ? loose[0] : loose[1], crate = gone == loose[0] ? loose[1] : loose[0];
  run(60);
  sim->remove(gone);
  sim->addLoose(LooseSpec::box({1, 2, 1}, 300, {-6, 1, 0}));
  sim->addSpring({3, 0, 3}, 0.5f);
  ASSERT_EQ(sim->set(Set{sim->part({7, 3}), 0.75f}), Outcome::Done);
  ASSERT_EQ(sim->build(Build{.construct = 7, .kind = "power.lamp", .cell = {34, 0, 0}}).outcome, Outcome::Done);
  ASSERT_EQ(sim->unbuild({7, 1}), Outcome::Done);
  ASSERT_TRUE(sim->addCable(sim->part({7, 2}), sim->part({7, 9}), 4));
  sim->dig({0, 0, 40}, 3);
  run(60);
  const Pose lies = sim->loose(crate)->pose;
  const auto save = [&](const std::filesystem::path& to) {
    sim->save(SceneFile{to, SceneFile::Look{0, {1, 2, 3}, normalized(Quat{0.1f, 0.3f, 0, 1}), 7}});
    for (int i = 0; i < 60; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) return c.saves[0];
    return std::string("never");
  };
  EXPECT_NE(save(folder / "nowhere/scene.json"), "");
  ASSERT_EQ(save(folder / "out/scene.json"), "");
  const auto files = [&] { return std::distance(std::filesystem::directory_iterator(folder / "out"), std::filesystem::directory_iterator{}); };
  EXPECT_EQ(files(), 3) << "the scene, the ground and the water";
  ASSERT_EQ(save(folder / "out/scene.json"), "");
  EXPECT_EQ(files(), 3) << "those of the save before are gone";

  std::stringstream text;
  text << std::ifstream(folder / "out/scene.json").rdbuf();
  std::string json = text.str();
  std::erase_if(json, [](char c) { return c == ' ' || c == '\n'; });
  for (const char* wanted : {"\"environment\":\"../sky.hdr\"", "\"news\":[1,2.5]", "\"path\":\"../lamp.glb\"", "\"script\":{\"name\":\"Glow\",\"parameters\":\"a=1\"}",
                             "\"no.such\"", "\"openFraction\":0.75", "\"enabled\":false", "\"programRunning\":true", "\"controllerName\":\"dam\"", "\"drilled\":62.5", "\"oil\":0.25", "\"veins\":[{", "\"halfThick\":1.25", "\"known\":true", "\"oilFields\":[{", "\"pores\":1000", "\"wells\":[{", "\"given\":40", "\"geology\":{\"seed\":4000000000}", "\"nextPartId\":10",
                             "\"color\":[0.1,1,1,1]", "\"distance\":7", "\"scale\":[1.6666666,3.3333333,1.6666666]"})
    EXPECT_NE(json.find(wanted), std::string::npos) << wanted << "\n" << json;
  EXPECT_EQ(json.find("Gone"), std::string::npos);
  EXPECT_EQ(json.find("struct.cement.2"), std::string::npos);

  // And opened again it goes on from there.
  const double had = sim->water().stored;
  EXPECT_GT(had, 0.3);
  sim = Simulation::open({folder / "out/scene.json", kParts}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  EXPECT_NEAR(sim->water().stored, had, had * 1e-6);
  EXPECT_LT(*sim->ground({0, 5, 40}), -2.5);
  EXPECT_FLOAT_EQ(sim->machine(sim->part({7, 3}))->set, 0.75f);
  EXPECT_FALSE(sim->machine(sim->part({7, 6}))->on);
  EXPECT_EQ(sim->program(sim->part({7, 5}))->name, "dam");
  EXPECT_EQ(sim->machine(sim->part({7, 8}))->head, 62.5f);
  EXPECT_TRUE(sim->part({7, 9}));
  int cables = 0, springs = 0, things = 0;
  double nearest = 1e9;
  for (const EntityId id : sim->everything()) {
    cables += std::holds_alternative<CableSpec>(*sim->thing(id)), springs += std::holds_alternative<SpringSpec>(*sim->thing(id));
    if (const auto l = sim->loose(id)) ++things, nearest = std::min(nearest, length(l->pose.at - lies.at));
  }
  EXPECT_EQ(cables, 1);
  EXPECT_EQ(springs, 1);
  EXPECT_EQ(things, 2);
  EXPECT_LT(nearest, 0.01) << "under a table that is turned and scaled";
}

/// Things fall as hard as it says, now and in the scene that is saved; and a
/// sky that was not there when it was opened is in it.
TEST_F(Scene, GravityAndSkyAreChanged) {
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [{"id": 1, "parent": -1, "name": "Ground", "position": [0, 0, 0], "rotation": [0, 0, 0, 1],
      "scale": [1, 1, 1], "color": [1, 1, 1, 1], "voxel": {"seed": 9, "extent": 4096, "brickDepth": 11}}]})")) << error;
  const auto fallen = [&] {
    const EntityId id = sim->addLoose(LooseSpec::box({1, 1, 1}, 300, {0, 2700, 0}));
    run(60);
    const double fell = 2700 - sim->loose(id)->pose.at.y;
    sim->remove(id);
    return fell;
  };
  EXPECT_NEAR(fallen(), 9.81 / 2, 0.15);
  ASSERT_TRUE(sim->setSky(Sky::round(sim->settings().planetRadius, 9.81), error)) << error;
  const double mu = sim->sky()->bodies[1].mu;
  EXPECT_FALSE(sim->setGravity(0));
  EXPECT_FALSE(sim->setGravity(3, 7));
  ASSERT_TRUE(sim->setGravity(3));
  EXPECT_NEAR(fallen(), 1.5, 0.05);
  EXPECT_NEAR(sim->sky()->bodies[1].mu / mu, 3 / 9.81, 1e-3);
  auto sky = *sim->sky();
  sky.dayLength = 600, sky.time = 1234;
  ASSERT_TRUE(sim->setSky(sky, error));
  const auto again = [&] {
    sim->save(SceneFile{folder / "scene.json"});
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    EXPECT_EQ(answer, "");
    const double time = sim->skyTime();
    sim = Simulation::open({folder / "scene.json", kParts}, nullptr, skipped, error);
    ASSERT_TRUE(sim) << error;
    if (sim->sky()) {
      EXPECT_NEAR(sim->skyTime(), time, 0.1);
    }
  };
  again();
  EXPECT_EQ(sim->settings().gravity, 3);
  ASSERT_TRUE(sim->sky());
  EXPECT_EQ(sim->sky()->dayLength, 600);
  ASSERT_TRUE(sim->setGravity(9.81f) && sim->setSky(std::nullopt, error));
  again();
  EXPECT_EQ(sim->settings().gravity, 9.81f);
  EXPECT_FALSE(sim->sky());
}

/// A heap of water runs apart, and dries where it is thin, the faster the
/// heavier it is.
TEST_F(Scene, WaterFeelsAnotherGravity) {
  double left[2];
  for (const int light : {0, 1}) {
    ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + "]}")) << error;
    run(6);
    sim->setGravity(light ? 0.5f : 9.81f);
    sim->pour({0, 0, 0}, 2);
    run(600);
    left[light] = sim->water().stored / sim->water().added;
  }
  std::printf("[scene] of the water %.2f is left, and %.2f where it is light\n", left[0], left[1]);
  EXPECT_GT(left[1], left[0] + 0.1);
}

/// Thin films stay for as long as they are told to, and dry up after that.
TEST_F(Scene, WaterDriesOnlyWhereItMay) {
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + "]}")) << error;
  run(6);
  sim->ageWater(false);
  sim->pour({0, 0, 0}, 1);
  // Most of it would be gone by then.
  run(300);
  EXPECT_GT(sim->water().stored / sim->water().added, 0.99);
  // Some more, as what has come to rest dries only when it is stirred.
  sim->pour({0, 0, 0}, 1);
  sim->ageWater(true);
  run(900);
  EXPECT_LT(sim->water().stored / sim->water().added, 0.3);
}

/// Put down, taken elsewhere, made larger, fixed and let loose, by name, and
/// all of it in the scene that is saved.
TEST_F(Scene, ThingsAreArranged) {
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + R"(,
      {"id": 2, "parent": 1, "name": "Shelf", "position": [0, 2, 20], "rotation": [0, 0, 0, 1], "scale": [4, 0.2, 4],
       "color": [0.2, 1, 1, 1], "mesh": {"primitive": {"_0": "cube"}}},
      {"id": 3, "parent": 2, "name": "Crate", "position": [0, 2, 0], "rotation": [0, 0, 0, 1], "scale": [0.25, 5, 0.25],
       "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "crate"}}, "loose": {"density": 250}}]})")) << error;
  const auto named = [&](const std::string& name) {
    for (const EntityId id : sim->everything())
      if (const auto is = sim->item(id); is && is->name == name) return id;
    return EntityId{};
  };
  EntityId shelf = named("Shelf");
  const EntityId crate = named("Crate");
  ASSERT_TRUE(shelf && crate);
  EXPECT_EQ(sim->item(shelf)->density, 0);
  EXPECT_LT(length(sim->item(shelf)->sides - Vec3{4, 0.2f, 4}), 1e-5f);
  EXPECT_LT(length(sim->item(crate)->sides - Vec3{0.6f, 0.6f, 0.6f}), 1e-5f);
  run(120);
  ASSERT_TRUE(sim->loose(crate)->asleep);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 2.4, 0.02) << "on the shelf";

  // The shelf is taken away from under it.
  Item is = *sim->item(shelf);
  is.pose.at = {8, 1, 20};
  shelf = sim->arrange(is, shelf);
  ASSERT_TRUE(shelf);
  EXPECT_EQ(named("Shelf"), shelf);
  run(120);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 0.3, 0.02);

  // And the crate goes back onto it, as who it is.
  is = *sim->item(crate);
  is.pose.at = {8, 1.5, 20}, is.name = "Box of tea";
  EXPECT_EQ(sim->arrange(is, crate), crate);
  EXPECT_FALSE(sim->loose(crate)->asleep);
  run(120);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 1.4, 0.02);
  EXPECT_EQ(sim->arrange({.pose = {{0, 0, 0}, {}}, .sides = {0, 1, 1}}), EntityId{}) << "of no size";
  EXPECT_EQ(sim->arrange({.pose = {{0, 0, 0}, {}}, .on = 3}), EntityId{}) << "nowhere";
  is.sides = {1, -1, 1};
  EXPECT_EQ(sim->arrange(is, crate), EntityId{});
  EXPECT_TRUE(sim->loose(crate)) << "it is as it was";

  const EntityId ship = sim->arrange({.is = Item::Is::Ship, .pose = {{-20, 2, 0}, {}}, .name = "Swift"});
  ASSERT_TRUE(sim->ship(ship));
  EntityId pillar = sim->arrange({.pose = {{0, 2, 0}, {}}, .sides = {1, 4, 1}, .density = 500, .name = "Pillar"});
  run(60);
  EXPECT_TRUE(sim->loose(pillar));
  is = *sim->item(pillar), is.density = 0, is.sides = {2, 4, 2};
  pillar = sim->arrange(is, pillar);
  EXPECT_FALSE(sim->loose(pillar));
  EXPECT_NEAR(sim->ground({0, 9, 0}).value(), -9, 0.1) << "no ground, but in the way:";
  const EntityId me = sim->join({0, 0, 3}, {0, 0, -1});
  sim->input(me, {1, kForward, {0, 0, -1}, 0});
  run(120);
  EXPECT_NEAR(sim->player(me)->at.z, 1.3, 0.15);
  sim->remove(me);

  const auto kept = [&](const Simulation& in) {
    std::map<std::string, Item> out;
    for (const EntityId id : in.everything())
      if (const auto one = in.item(id)) out[one->name] = *one;
    return out;
  };
  const auto saved = [&](auto to) {
    sim->save(to);
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    EXPECT_EQ(answer, "");
  };
  run(300);
  const auto had = kept(*sim);
  ASSERT_EQ(had.size(), 4u);
  const auto same = [&](const Simulation& in) {
    const auto has = kept(in);
    ASSERT_EQ(has.size(), 4u);
    for (const auto& [name, one] : had) {
      ASSERT_TRUE(has.contains(name)) << name;
      const Item& other = has.at(name);
      EXPECT_LT(length(other.pose.at - one.pose.at), 0.01) << name;
      EXPECT_LT(length(other.sides - one.sides), 1e-4f) << name;
      EXPECT_EQ(other.density, one.density) << name;
      EXPECT_EQ(other.is, one.is) << name;
    }
  };
  saved(folder / "world");
  const auto world = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(world) << error;
  same(*world);
  for (int again = 0; again < 2; ++again) {
    saved(SceneFile{folder / "scene.json"});
    std::stringstream text;
    text << std::ifstream(folder / "scene.json").rdbuf();
    std::string json = text.str();
    std::erase_if(json, [](char c) { return c == ' ' || c == '\n'; });
    EXPECT_NE(json.find("\"color\":[0.2,1,1,1]"), std::string::npos) << "it is the node it was, though it was made anew";
    sim = Simulation::open({folder / "scene.json", kParts}, nullptr, skipped, error);
    ASSERT_TRUE(sim) << error;
    same(*sim);
  }
}

/// Of other shapes than boxes, of glass and gold, and what shines on them: as
/// the scene has it, solid as it looks, and the same again from every save.
TEST_F(Scene, ThingsLookAsTheyDid) {
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + R"(,
      {"id": 2, "parent": -1, "name": "Dome", "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [8, 4, 8],
       "color": [1, 0.75, 0.3, 1], "metallic": 1, "roughness": 0.25, "mesh": {"primitive": {"_0": "sphere"}}, "future": "kept"},
      {"id": 3, "parent": -1, "name": "Table", "position": [20, 1.5, 0], "rotation": [0, 0, 0, 1], "scale": [4, 1, 2],
       "color": [0.9, 1, 0.95, 0.5], "glass": {"ior": 1.5, "thickness": 0.2}, "mesh": {"primitive": {"_0": "plane"}}},
      {"id": 4, "parent": -1, "name": "Marble", "position": [20, 2.5, 0], "rotation": [0, 0, 0, 1], "scale": [0.5, 0.5, 0.5],
       "color": [0.2, 0.3, 0.9, 1], "emissive": 0.5, "mesh": {"primitive": {"_0": "sphere"}}, "loose": {"density": 2000}},
      {"id": 5, "parent": -1, "name": "Tiles", "position": [40, 0.1, 0], "rotation": [0, 0, 0, 1], "scale": [6, 0.2, 6],
       "color": [0.3, 0.3, 0.4, 1], "checker": 12, "mesh": {"primitive": {"_0": "cube"}}},
      {"id": 6, "parent": -1, "name": "Spot", "position": [0, 5, 9], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1], "color": [1, 1, 1, 1],
       "light": {"kind": 2, "color": [1, 0.5, 0.25], "intensity": 9, "range": 30, "radius": 0.1, "innerAngleDegrees": 10, "outerAngleDegrees": 25}},
      {"id": 7, "parent": -1, "name": "Case", "position": [-20, 0.6, 0], "rotation": [0, 0, 0, 1], "scale": [2, 2, 2],
       "color": [0.5, 0.5, 0.5, 1], "mesh": {"primitive": {"_0": "crate"}}},
      {"id": 8, "parent": -1, "name": "Pebble", "position": [-20, 2, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1],
       "color": [0.5, 0.5, 0.5, 1], "mesh": {"primitive": {"_0": "crate"}}, "loose": {"density": 250}},
      {"id": 9, "parent": -1, "name": "Eye", "position": [0, 2, 30], "rotation": [0, 0.6, 0, 0.8], "scale": [1, 1, 1], "color": [1, 1, 1, 1],
       "camera": {"fovDegrees": 30, "near": 0.5, "far": 90, "width": 320, "height": 200, "transparent": true, "future": 2}}]})")) << error;
  EXPECT_TRUE(skipped.empty()) << skipped[0];
  const auto kept = [&](const Simulation& in) {
    std::map<std::string, Item> out;
    for (const EntityId id : in.everything())
      if (const auto one = in.item(id)) out[one->name] = *one;
    return out;
  };
  run(180);
  const auto had = kept(*sim);
  ASSERT_EQ(had.size(), 8u);
  EXPECT_EQ(had.at("Eye").lens, (Lens{30, 0.5f, 90, 320, 200, true}));
  EXPECT_LT(length(had.at("Eye").pose.turn.turn({0, 0, -1}) - Vec3{-0.96f, 0, -0.28f}), 1e-5f);
  EXPECT_EQ(had.at("Dome").is, Item::Is::Ball);
  EXPECT_EQ(had.at("Dome").surface, (Surface{.color = {1, 0.75f, 0.3f}, .metallic = 1, .roughness = 0.25f}));
  EXPECT_EQ(had.at("Table").surface, (Surface{.color = {0.9f, 1, 0.95f}, .opacity = 0.5f, .bends = 1.5f, .thickness = 0.2f}));
  EXPECT_EQ(had.at("Tiles").surface.checker, 12);
  EXPECT_EQ(had.at("Spot").light, (Light{Light::Kind::Spot, {1, 0.5f, 0.25f}, 9, 30, 0.1f, 10, 25}));
  EXPECT_NEAR(had.at("Marble").pose.at.y, 1.75, 0.03) << "it lies on the table";
  EXPECT_NEAR(had.at("Pebble").pose.at.y, 1.5, 0.03) << "and that on the case";

  // Round: half as high two thirds of the way out.
  const auto top = [&](double x) {
    const auto hit = sim->cast({x, 10, 0}, {0, -20, 0});
    return 10 - 20 * double(hit.far);
  };
  EXPECT_NEAR(top(0.01), 2, 0.02);
  EXPECT_NEAR(top(3), 2 * std::sqrt(1 - 0.5625), 0.06);
  EXPECT_LT(top(4.1), 0.1);

  const auto named = [&](const std::string& name) {
    for (const EntityId id : sim->everything())
      if (const auto is = sim->item(id); is && is->name == name) return id;
    return EntityId{};
  };
  // It rolls down the dome's side, where a box would lie.
  const EntityId rolls = sim->arrange({.is = Item::Is::Ball, .pose = {{1.6, 2.3, 0}, {}}, .sides = {0.6f, 0.6f, 0.6f}, .density = 500, .name = "Rolls"});
  run(240);
  EXPECT_GT(sim->loose(rolls)->pose.at.x, 4);
  sim->remove(rolls);
  const EntityId lies = sim->arrange({.is = Item::Is::Box, .pose = {{1.6, 2.3, 0}, {}}, .sides = {0.6f, 0.6f, 0.6f}, .density = 500, .name = "Lies"});
  run(240);
  EXPECT_LT(sim->loose(lies)->pose.at.x, 2);
  sim->remove(lies);

  // Painted, it is there anew, and once.
  Item is = had.at("Dome");
  is.surface.color = {0, 1, 0};
  ASSERT_TRUE(sim->arrange(is, named("Dome")));
  is = had.at("Spot"), is.light.intensity = 3;
  ASSERT_TRUE(sim->arrange(is, named("Spot")));
  is = had.at("Table"), is.surface.bends = 0;
  ASSERT_TRUE(sim->arrange(is, named("Table")));
  is = had.at("Eye"), is.lens.fov = 60, is.lens.clear = false;
  ASSERT_TRUE(sim->arrange(is, named("Eye")));
  EXPECT_EQ(kept(*sim).size(), 8u);
  // Not those.
  is.density = 100;
  EXPECT_FALSE(sim->arrange(is)) << "a sheet that is loose";
  is = had.at("Spot"), is.density = 100;
  EXPECT_FALSE(sim->arrange(is));
  is = had.at("Eye"), is.lens.far = is.lens.near;
  EXPECT_FALSE(sim->arrange(is));
  is = had.at("Dome"), is.surface.color.x = std::nanf("");
  EXPECT_FALSE(sim->arrange(is));
  ASSERT_TRUE(sim->arrange({.is = Item::Is::Light, .pose = {{1, 2, 3}, {}}, .density = 0, .name = "New", .light = {.kind = Light::Kind::Sun, .range = 0}}));
  ASSERT_TRUE(sim->arrange({.is = Item::Is::Camera, .pose = {{1, 2, 3}, {}}, .density = 0, .name = "Other"}));
  ASSERT_TRUE(sim->arrange({.is = Item::Is::Crate, .pose = {{-30, 2, 3}, {}}, .sides = {1.2f, 0.6f, 0.6f}, .density = 0, .name = "Long"}));
  run(120);

  const auto saved = [&](auto to) {
    sim->save(to);
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    EXPECT_EQ(answer, "");
  };
  const auto now = kept(*sim);
  ASSERT_EQ(now.size(), 11u);
  const auto same = [&](const Simulation& in) {
    const auto has = kept(in);
    EXPECT_EQ(has.size(), 11u);
    for (const auto& [name, one] : now) {
      ASSERT_TRUE(has.contains(name)) << name;
      Item other = has.at(name);
      EXPECT_LT(length(other.pose.at - one.pose.at), 0.01) << name;
      EXPECT_LT(length(other.sides - one.sides), 1e-4f) << name;
      other.pose = one.pose, other.sides = one.sides;
      EXPECT_EQ(other, one) << name;
    }
  };
  saved(folder / "world");
  const auto world = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(world) << error;
  same(*world);
  for (int again = 0; again < 2; ++again) {
    saved(SceneFile{folder / "scene.json"});
    std::stringstream text;
    text << std::ifstream(folder / "scene.json").rdbuf();
    std::string json = text.str();
    std::erase_if(json, [](char c) { return c == ' ' || c == '\n'; });
    EXPECT_NE(json.find("\"future\":\"kept\""), std::string::npos);
    EXPECT_EQ(json.find("glass"), std::string::npos) << "it is none any more";
    sim = Simulation::open({folder / "scene.json", kParts}, nullptr, skipped, error);
    ASSERT_TRUE(sim) << error;
    same(*sim);
  }
}

/// Things on groups on things, moved and turned: what is saved is where they
/// are on what they hang on, and again and again the same.
TEST_F(Scene, WhatHangsOnWhatStays) {
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + R"(,
      {"id": 5, "parent": 3, "name": "Knob", "position": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [0.5, 0.5, 0.5], "color": [1, 0, 0, 1], "mesh": {"primitive": {"_0": "cube"}}},
      {"id": 2, "parent": -1, "name": "Set", "position": [4, 0, 0], "rotation": [0, 0.7071068, 0, 0.7071068], "scale": [2, 2, 2], "color": [1, 1, 1, 1], "future": "kept"},
      {"id": 3, "parent": 2, "name": "Post", "mark": "stays", "position": [1, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 2, 1], "color": [1, 1, 1, 1], "mesh": {"primitive": {"_0": "cube"}}},
      {"id": 4, "parent": 2, "name": "Empty", "position": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1], "color": [1, 1, 1, 1]},
      {"id": 6, "parent": 4, "name": "Lamp", "position": [0, 1, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1], "color": [1, 1, 1, 1],
       "light": {"kind": 1, "color": [1, 1, 1], "intensity": 1, "range": 3, "radius": 0.1, "innerAngleDegrees": 10, "outerAngleDegrees": 25}}]})")) << error;
  EXPECT_TRUE(skipped.empty()) << skipped[0];
  const auto id = [&](const std::string& name) {
    for (const EntityId id : sim->everything())
      if (const auto is = sim->item(id); is && is->name == name) return id;
    return EntityId{};
  };
  const auto at = [&](const std::string& name) { return *sim->item(id(name)); };
  EXPECT_EQ(at("Set").is, Item::Is::Group);
  EXPECT_LT(length(at("Post").pose.at - DVec3{4, 2, -2}), 1e-5) << "a metre aside, twice as large, and turned";
  EXPECT_LT(length(at("Post").sides - Vec3{2, 4, 2}), 1e-5f);
  EXPECT_LT(length(at("Knob").pose.at - DVec3{4, 6, -2}), 1e-5) << "it comes before what it hangs on";
  EXPECT_EQ(at("Knob").under, id("Post"));
  EXPECT_EQ(at("Post").under, id("Set"));
  EXPECT_EQ(at("Lamp").under, id("Empty"));
  EXPECT_FALSE(at("Set").under);

  // Not on itself, nor on what hangs on it, nor on what is not there.
  Item wrong = at("Set");
  wrong.under = id("Knob");
  EXPECT_FALSE(sim->arrange(wrong, id("Set")));
  wrong.under = {12345, 1};
  EXPECT_FALSE(sim->arrange(wrong));
  // Changed, it is another thing, and what hung on it does still.
  Item post = at("Post");
  post.surface.color = {0, 1, 0}, post.script = {"Bob", "speed = 3"};
  EXPECT_FALSE(sim->scripted());
  ASSERT_TRUE(sim->arrange(post, id("Post")));
  EXPECT_TRUE(sim->scripted());
  EXPECT_EQ(at("Knob").under, id("Post"));
  // The place of what is moved is its own: who moves the rest is an editor.
  Item set = at("Set");
  set.pose.at.x += 1;
  ASSERT_TRUE(sim->arrange(set, id("Set")));
  Item fresh{.is = Item::Is::Ball, .pose = {{0, 9, 0}, {}}, .sides = {1, 1, 1}, .density = 0, .name = "Fresh", .under = {}};
  Item holds{.is = Item::Is::Group, .pose = {{0, 8, 0}, normalized(Quat{0, 0, 1, 1})}, .sides = {2, 2, 2}, .density = 0, .name = "Holds", .under = id("Post")};
  // What comes later may be what an earlier one hangs on.
  const EntityId first = sim->arrange(fresh);
  fresh.under = sim->arrange(holds);
  ASSERT_TRUE(fresh.under && sim->arrange(fresh, first));

  std::map<std::string, Item> now;
  for (const char* name : {"Set", "Post", "Knob", "Empty", "Lamp", "Fresh", "Holds"}) now[name] = at(name);
  const auto same = [&] {
    for (const auto& [name, was] : now) {
      ASSERT_TRUE(id(name)) << name;
      const Item is = at(name);
      EXPECT_LT(length(is.pose.at - was.pose.at), 1e-5) << name;
      EXPECT_GT(std::abs((is.pose.turn.inverse() * was.pose.turn).w), 1 - 1e-6f) << name;
      EXPECT_LT(length(is.sides - was.sides), 1e-5f) << name;
      EXPECT_EQ(is.script, was.script) << name;
    }
    EXPECT_EQ(at("Fresh").under, id("Holds"));
    EXPECT_EQ(at("Holds").under, id("Post"));
    EXPECT_EQ(at("Knob").under, id("Post"));
    EXPECT_EQ(at("Lamp").under, id("Empty"));
  };
  const auto saved = [&](auto to) {
    sim->save(to);
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    EXPECT_EQ(answer, "");
  };
  saved(folder / "world");
  std::string text[3];
  for (std::string& t : text) {
    saved(SceneFile{folder / "scene.json"});
    std::stringstream read;
    read << std::ifstream(folder / "scene.json").rdbuf();
    t = read.str().substr(std::min(read.str().find("\"id\": 5"), read.str().size()));  // past the ground, whose files are called anew
    sim = Simulation::open({folder / "scene.json", kParts}, nullptr, skipped, error);
    ASSERT_TRUE(sim) << error;
    same();
  }
  EXPECT_NE(text[0].find("kept"), std::string::npos);
  EXPECT_TRUE(text[0] == text[1] && text[1] == text[2]) << "nobody touched it";
  // One that is taken away leaves what hung on it where it is.
  ASSERT_TRUE(sim->remove(id("Set")));
  EXPECT_FALSE(at("Post").under);
  now.erase("Set");
  saved(SceneFile{folder / "scene.json"});
  std::stringstream last;
  last << std::ifstream(folder / "scene.json").rdbuf();
  EXPECT_NE(last.str().find("stays"), std::string::npos);
  sim = Simulation::open({folder / "scene.json", kParts}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  same();
  sim = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(sim) << error;
  same();
}

/// Of both lamps of the demo, one of which has clips: no wax is lost, none is
/// outside of the glass, and nothing that is drawn ever jumps.
TEST_F(Scene, LavaLampsGoOn) {
  sim = Simulation::open({kExamples / "ForgeDemo/scene.json", kParts}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  std::vector<Item> lamps;
  for (const EntityId id : sim->everything())
    if (const auto is = sim->item(id); is && is->is == Item::Is::Wax) lamps.push_back(*is);
  ASSERT_EQ(lamps.size(), 2u);
  EXPECT_NEAR(std::max(lamps[0].wax.drive.heater, lamps[1].wax.drive.heater), 1.5213169, 1e-6);
  const auto wide = [](const WaxBone& b) { return std::ranges::max(b.radii); };
  for (const Item& is : lamps) {
    LavaLamp lamp(is.wax);
    const float all = lamp.volume();
    size_t most = 0, least = 9, changes = 0, blobs = lamp.blobs();
    std::set<std::string> clips;
    auto before = lamp.bones();
    for (int i = 0; i < 60 * 600; ++i) {
      lamp.step(1.0f / 60);
      ASSERT_NEAR(lamp.volume(), all, all * 0.01f) << i;
      if (lamp.blobs() != blobs) ++changes, blobs = lamp.blobs();
      most = std::max(most, blobs), least = std::min(least, blobs);
      if (const auto at = lamp.playing()) clips.insert(at->clip);
      const auto& now = lamp.bones();
      for (const WaxBone& b : now) {
        const auto had = std::ranges::find(before, b.id, &WaxBone::id);
        if (had == before.end()) ASSERT_LT(wide(b), 0.05f) << "it is there at once, at " << i;
        else ASSERT_LT(length(b.from - had->from) + std::abs(wide(b) - wide(*had)), 0.05f) << b.id << " jumped at " << i;
        ASSERT_TRUE(b.glow >= 0 && b.glow <= 1);
        if (b.id > 2 && wide(b) > 0.05f) {
          ASSERT_LT(std::hypot(b.from.x, b.from.z) + 0.5f * wide(b), lamp.glass(b.from.y) + 0.05f) << b.id << " at " << i;
        }
      }
      for (const WaxBone& b : before)
        if (std::ranges::find(now, b.id, &WaxBone::id) == now.end()) {
          ASSERT_LT(wide(b), 0.05f) << "it is gone at once, at " << i;
        }
      before = now;
    }
    EXPECT_GT(changes, 12u) << "blobs rise and come down again";
    EXPECT_GE(most, 3u);
    EXPECT_LE(most, 7u);
    EXPECT_LE(least, 2u);
    EXPECT_EQ(clips.size(), is.wax.clips.empty() ? 0u : 3u);
  }

  // Looked at: held still where it is asked for, and played over and over.
  const Item& with = lamps[0].wax.clips.empty() ? lamps[1] : lamps[0];
  LavaLamp lamp(with.wax);
  lamp.show(LavaLamp::Show::Hold, "mushroom and drip", 5.5f);
  for (int i = 0; i < 100; ++i) lamp.step(1.0f / 60);
  EXPECT_EQ(lamp.playing()->time, 5.5f);
  const float all = lamp.volume();
  Wax other = with.wax;
  other.clips = R"([{"name": "mushroom and drip", "keys": [{"time": 0, "bones": [{"name": "head", "at": [0, 0, 0], "radius": 0.1}]}, {"time": 2, "bones": []}]}])";
  lamp.set(other);
  ASSERT_TRUE(lamp.playing()) << "it goes on as what it is now";
  lamp.show(LavaLamp::Show::Loop, "mushroom and drip", 0);
  for (int i = 0; i < 600; ++i) lamp.step(1.0f / 60);
  EXPECT_EQ(lamp.shown(), LavaLamp::Show::Loop);
  lamp.show(LavaLamp::Show::Once, "mushroom and drip", 1);
  for (int i = 0; i < 600; ++i) lamp.step(1.0f / 60);
  EXPECT_EQ(lamp.shown(), LavaLamp::Show::Off);
  EXPECT_NEAR(lamp.volume(), all, all * 0.01f);
  for (const char* bad : {"{", "[{\"name\": 3}]", R"([{"name": "a", "keys": [{"time": 1e9, "bones": []}]}])", R"([{"name": "a", "keys": [{"time": 1, "bones": [{"name": "b", "at": [0, 0, 0], "radius": -1}]}]}])"})
    EXPECT_FALSE(LampClip::read(bad, error)) << bad;
  Item wrong = with;
  wrong.wax.clips = "{";
  EXPECT_FALSE(sim->arrange(wrong));
  wrong = with, wrong.wax.cells[1] = 1000;
  EXPECT_FALSE(sim->arrange(wrong));

  // Changed, and saved both ways. What nobody changed is as it was written.
  Item to = with;
  to.wax.bulb = 3, to.wax.drive.heater = 1, to.name = "Mine";
  const auto find = [&](const std::string& name) {
    for (const EntityId id : sim->everything())
      if (const auto is = sim->item(id); is && is->is == Item::Is::Wax && (is->name == name || is->wax.clips == name)) return id;
    return EntityId{};
  };
  ASSERT_TRUE(sim->arrange(to, find(with.wax.clips)));
  const auto saved = [&](auto where) {
    sim->save(where);
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    EXPECT_EQ(answer, "");
  };
  saved(SceneFile{folder / "scene.json"});
  saved(folder / "world");
  for (const bool scene : {true, false}) {
    sim = scene ? Simulation::open({folder / "scene.json", kParts}, nullptr, skipped, error) : Simulation::load(folder / "world", nullptr, error);
    ASSERT_TRUE(sim) << error;
    const auto again = sim->item(find("Mine"));
    ASSERT_TRUE(again);
    EXPECT_EQ(again->surface, to.surface);
    EXPECT_EQ(again->wax.drive, to.wax.drive);
    EXPECT_EQ(again->wax.bulb, 3);
    ASSERT_EQ(LampClip::read(again->wax.clips, error)->size(), 3u);
    EXPECT_LT(length(again->sides - to.sides), 1e-6f);
  }
}

/// What of a world stays when it is made another, in the file.
TEST_F(Scene, AWorldIsChangedInItsFile) {
  const std::string was = R"({"news": 7, "nodes": [{"id": 1, "name": "Home", "parent": -1, "position": [0, 0, 0], "voxel": {"seed": 9, "extent": 4096, "brickDepth": 11,
      "file": "a.cms", "waterFile": "a.water", "waterEnd": 9, "waterRivers": [1], "seaLevel": 3, "springs": [{"x": 1, "y": 2, "z": 3, "flow": 4}], "future": 1}},
      {"id": 4, "name": "Hut", "parent": 1}, {"id": 5, "name": "Door", "parent": 4}, {"id": 6, "name": "Free", "parent": -1}],
      "constructs": [{"id": 1, "hostNodeId": 1}, {"id": 2, "hostNodeId": -1}],
      "cables": [{"a": {"construct": 2, "part": 1}, "b": {"construct": 1, "part": 1}}, {"a": {"construct": 2, "part": 1}, "b": {"construct": 2, "part": 2}}],
      "sky": {"bodies": [{"name": "Sun"}, {"name": "Home", "node": 1, "radius": 2500, "mu": 100}]}})";
  const auto file = folder / "scene.json";
  const auto after = [&](const Reworld& how) {
    std::ofstream(file) << was;
    int32_t node = -1;
    EXPECT_EQ(reworld(file, how, node), "");
    std::stringstream text;
    text << std::ifstream(file).rdbuf();
    std::string json = text.str();
    std::erase_if(json, [](char c) { return c == ' ' || c == '\n'; });
    return [json](const char* what) { return json.find(what) != std::string::npos; };
  };
  std::function<bool(const char*)> has = after({.node = 1, .name = "Mine", .gravity = 4.905f});
  for (const char* kept : {"\"news\":7", "\"Mine\"", "a.cms", "a.water", "\"future\":1", "springs", "\"seaLevel\":3", "\"gravity\":4.905", "\"mu\":50", "\"radius\":2500"}) EXPECT_TRUE(has(kept)) << kept;
  has = after({.node = 1, .sea = std::optional(3.0)});
  EXPECT_TRUE(has("a.water")) << "it is the sea that it had";
  has = after({.node = 1, .sea = std::optional(5.0)});
  EXPECT_TRUE(has("\"seaLevel\":5") && has("a.cms") && has("springs"));
  EXPECT_FALSE(has("water")) << "it ran into another sea";
  has = after({.node = 1, .sea = std::optional<double>()});
  EXPECT_FALSE(has("seaLevel") || has("water"));
  has = after({.node = 1, .extent = 8192});
  EXPECT_TRUE(has("\"radius\":5000") && has("\"mu\":400") && has("\"seaLevel\":3") && has("\"future\":1"));
  EXPECT_FALSE(has("a.cms") || has("water") || has("springs"));
  has = after({.node = 1, .gone = true});
  EXPECT_TRUE(has("Free") && has("\"radius\":2500") && has("\"part\":2"));
  EXPECT_FALSE(has("Hut") || has("Door") || has("\"node\"") || has("hostNodeId\":1") || has("\"construct\":1,"));
  has = after({.name = "Home", .seed = 10, .extent = 2560, .depth = 10});
  EXPECT_TRUE(has("\"Home2\"") && has("\"id\":7") && has("[60000,0,0]")) << "apart from the other";
  int32_t node = 0;
  EXPECT_NE(reworld(file, {.node = 6, .gravity = 3}, node), "") << "that is no world";
}

/// Out of a file, solid as it looks, and found again from wherever it is saved.
TEST_F(Scene, ModelsAreThere) {
  const std::string file = (kExamples / "ForgeDemo/Assets/lava_lamp.glb").string();
  const auto glb = readGlb(file, error);
  ASSERT_TRUE(glb) << error;
  ASSERT_EQ(glb->meshes.size(), 6u);
  EXPECT_EQ(glb->meshes[5].name, "TableTop");
  EXPECT_GE(glb->meshes[5].albedo, 0);
  EXPECT_EQ(glb->meshes[0].surface.metallic, 1) << "Blender leaves that out";
  EXPECT_NEAR(glb->meshes[2].surface.bends, 1.38, 1e-4);
  const Vec3 lo = glb->meshes[5].lo, hi = glb->meshes[5].hi;
  std::filesystem::create_directories(folder / "Assets");
  std::filesystem::copy_file(file, folder / "Assets/lamp.glb");
  ASSERT_TRUE(open(R"({"version": 1, "nodes": [)" + kFlat + R"(,
      {"id": 2, "parent": -1, "name": "Set", "position": [0, 3, 0], "rotation": [0, 0, 0, 1], "scale": [2, 2, 2], "color": [1, 1, 1, 1]},
      {"id": 3, "parent": 2, "name": "Top", "position": [1, 0, 0], "rotation": [0, 0, 0, 1], "scale": [2, 1, 2], "color": [1, 1, 1, 1],
       "mesh": {"asset": {"path": "Assets/lamp.glb", "index": 5}}},
      {"id": 4, "parent": -1, "name": "None", "position": [0, 3, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1], "color": [1, 1, 1, 1],
       "mesh": {"asset": {"path": "Assets/none.glb", "index": 0}}}]})")) << error;
  ASSERT_EQ(skipped.size(), 1u);
  EXPECT_NE(skipped[0].find("none.glb"), std::string::npos) << skipped[0];
  const auto named = [&](const std::string& name) {
    for (const EntityId id : sim->everything())
      if (const auto is = sim->item(id); is && is->name == name) return id;
    return EntityId{};
  };
  const Item top = *sim->item(named("Top"));
  EXPECT_EQ(top.is, Item::Is::Model);
  EXPECT_LT(length(top.sides - Vec3{4, 2, 4}), 1e-5f);
  // Upon it, and beside it past it.
  const auto down = [&](double x) { return 10 - 20 * double(sim->cast({x, 10, 0}, {0, -20, 0}).far); };
  EXPECT_NEAR(down(2), 3 + hi.y * 2, 0.02);
  EXPECT_LT(down(2 + hi.x * 4 + 0.05), 0.02);
  EXPECT_LT(lo.y, hi.y);

  // Loose, it lies on its flat side.
  Item falls = top;
  falls.name = "Falls", falls.pose = {{20, 3, 0}, {}}, falls.density = 500, falls.sides = {1, 1, 1};
  const EntityId fallen = sim->arrange(falls);
  ASSERT_TRUE(fallen);
  run(240);
  EXPECT_NEAR(sim->loose(fallen)->pose.at.y, -lo.y, 0.02);
  falls.mesh = 6;
  EXPECT_FALSE(sim->arrange(falls)) << "it has no such mesh";
  falls.mesh = 0, falls.model = "none.glb";
  EXPECT_FALSE(sim->arrange(falls));

  const auto saved = [&](auto to) {
    sim->save(to);
    std::string answer = "never";
    for (int i = 0; i < 60 && answer == "never"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    EXPECT_EQ(answer, "");
  };
  std::filesystem::create_directories(folder / "else");
  saved(SceneFile{folder / "else/scene.json"});
  saved(folder / "world");
  std::stringstream text;
  text << std::ifstream(folder / "else/scene.json").rdbuf();
  const std::string json = text.str();
  size_t times = 0;
  for (size_t at = 0; (at = json.find("\"../Assets/lamp.glb\"", at)) != std::string::npos; ++at) ++times;
  EXPECT_EQ(times, 2u) << json;
  for (const bool scene : {true, false}) {
    sim = scene ? Simulation::open({folder / "else/scene.json", kParts}, nullptr, skipped, error) : Simulation::load(folder / "world", nullptr, error);
    ASSERT_TRUE(sim) << error;
    const auto again = sim->item(named("Falls"));
    ASSERT_TRUE(again);
    EXPECT_EQ(std::filesystem::path(again->model), folder / "Assets/lamp.glb");
    EXPECT_NEAR(again->pose.at.y, -lo.y, 0.02);
    EXPECT_NEAR(down(2), 3 + hi.y * 2, 0.02);
  }
}

/// The world one begins in: a planet of 30 km with its sea, and a moon. A basin is
/// put on its ground, whose water drives a turbine and lights a lamp.
TEST_F(Scene, TheWorldOneBeginsInHasRoomForADam) {
  const auto planet = kExamples / "ForgeWorld/Home.planet", scene = kExamples / "ForgeWorld/scene.json";
  if (!std::filesystem::exists(planet)) GTEST_SKIP() << "no " << planet;
  const auto compute = Compute::open("", error);
  if (!compute) GTEST_SKIP() << "no GPU";
  sim = Simulation::open({scene, kParts}, compute, skipped, error);
  ASSERT_TRUE(sim) << error;
  EXPECT_EQ(skipped, std::vector<std::string>{});
  ASSERT_EQ(sim->worlds(), 2u);
  EXPECT_NEAR(sim->settings(0).planetRadius, 30000, 1);
  EXPECT_NEAR(sim->settings(1).gravity, 1.62, 1e-3);
  EXPECT_TRUE(sim->settings(1).airless);
  ASSERT_TRUE(sim->sky());
  EXPECT_EQ(sim->sky()->bodies[size_t(sim->sky()->home)].radius, sim->settings(0).planetRadius);

  // One can stand on the Moon, after a long fall.
  const EntityId visitor = sim->join({0, 0, 5150}, {1, 0, 0}, 1);
  run(25 * kTickRate);
  const PlayerState moon = *sim->player(visitor);
  EXPECT_TRUE(moon.onGround);
  EXPECT_NEAR(length(moon.at), 5000, 140);
  sim->remove(visitor);

  // Low ground by no river, where somebody comes down first.
  const DVec3 up = normalized(DVec3{0.870256, -0.417723, -0.261077});
  const EntityId who = sim->join(up * 30200.0);
  run(8 * kTickRate);
  const PlayerState at = *sim->player(who);
  ASSERT_TRUE(at.onGround);
  std::printf("[scene] the ground is %.1f m over the sea\n", length(at.at) - 30000);
  sim->remove(who);

  // Its floor is three metres up, so that it does not matter how steep that is.
  const Vec3 y = Vec3(up), x = normalized(cross(y, Vec3{0, 0, 1})), z = cross(x, y);
  const Quat turn = fromAxes(x, y, z);
  const auto there = [&](DVec3 p) { return Pose{at.at + up * 3.0 + DVec3(turn.turn(Vec3(p))), turn}; };
  const auto wall = [&](DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim->addSolidBox((hi - lo) * 0.5, there((lo + hi) * 0.5))); };
  wall({-7, -6, -7}, {7, 0, 7});
  wall({-7, 0, -7}, {-6, 5, 7}), wall({6, 0, -7}, {7, 5, 7}), wall({-6, 0, -7}, {6, 5, -6});
  wall({-6, 0, 6}, {-1.5, 5, 7}), wall({1.5, 0, 6}, {6, 5, 7}), wall({-1.5, 2, 6}, {1.5, 5, 7});
  const auto turbine = sim->build({.construct = 0, .pose = there({-1.5, 0, 6}), .kind = "power.turbine", .cell = {0, -4, 0}});
  const auto lamp = sim->build({.construct = 0, .pose = there({20, 6, 0}), .kind = "power.lamp", .cell = {0, 0, 0}});
  ASSERT_EQ(turbine.outcome, Outcome::Done);
  ASSERT_EQ(lamp.outcome, Outcome::Done);
  ASSERT_EQ(sim->tie({sim->part(turbine.part), sim->part(lamp.part)}), Outcome::Done);
  const auto fill = [&](Simulation& s) {
    for (int i = 0; i < 80; ++i) {
      s.pour(there({0, 1.2, 0}).at, 1.4);
      for (int k = 0; k < 6; ++k) s.step();
    }
  };
  const auto report = [&](const Simulation& s) {
    const MachineState t = *s.machine(s.part(turbine.part)), l = *s.machine(s.part(lamp.part));
    std::printf("[scene] %.0f m3, %.2f m3/s falling %.2f m make %.0f W; the lamp %.3f\n", s.water().stored, t.flow, t.head, t.watts, l.level);
    EXPECT_GT(t.flow, 0.5);
    EXPECT_GT(l.level, 0.9);
    EXPECT_NEAR(s.water().error, 0, 1e-6);
  };
  fill(*sim);
  report(*sim);

  // Saved as a world of its own, which needs the scene no more.
  const double saved = sim->water().stored;
  sim->save(folder / "world");
  std::string answer = "none";
  for (int i = 0; i < 400 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  const auto again = Simulation::load(folder / "world", compute, error);
  ASSERT_TRUE(again) << error;
  for (int i = 0; i < 6; ++i) again->step();
  std::printf("[scene] saved with %.0f m3, and %.0f after\n", saved, again->water().stored);
  EXPECT_GT(saved, 50);
  EXPECT_NEAR(again->water().stored, saved, saved * 0.15);
  EXPECT_EQ(again->worlds(), 2u);
  fill(*again);
  report(*again);
}

}  // namespace
}  // namespace forge
