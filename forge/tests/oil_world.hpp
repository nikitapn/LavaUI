#pragma once
#include <gtest/gtest.h>

#include <unistd.h>

#include <cmath>
#include <fstream>
#include <functional>
#include <regex>

#include "forge/geology.hpp"
#include "forge/lay.hpp"
#include "forge/simulation.hpp"

namespace forge {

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
  /// Beside the well, with its heap away from it.
  PartRef mud() { return over("drill.mud", oil.at + DVec3{0, 0, -10}); }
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
  void again(const std::function<void()>& meanwhile = [] {}) {
    sim->save(folder / "world");
    std::string answer = "none";
    for (int i = 0; i < 200 && answer == "none"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    ASSERT_EQ(answer, "");
    meanwhile();
    sim = Simulation::load(folder / "world", nullptr, error);
    ASSERT_TRUE(sim) << error;
  }
};

}  // namespace forge
