#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <regex>

#include "forge/geology.hpp"
#include "forge/simulation.hpp"

namespace forge {
namespace {

struct Ore : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-ore-" + std::to_string(getpid()));
  std::string error;
  Vein vein;
  void SetUp() override {
    std::filesystem::create_directories(folder);
    std::ifstream in(FORGE_PARTS);
    std::string all(std::istreambuf_iterator<char>(in), {});
    all = std::regex_replace(all, std::regex(R"re("power": [^\n]*"motor"[^\n]*\n)re"), "");
    std::ofstream(folder / "parts.json") << all;
    ASSERT_TRUE(sim->setParts(folder / "parts.json", error)) << error;
    ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  /// The first there is of a kind that shows at the top of the ground, or not.
  void look(bool open) {
    for (uint32_t seed = 1; seed < 60; ++seed) {
      sim->setGeology(seed);
      for (const OreSpot& s : sim->lodes({0, 0, 0}))
        if ((s.vein.middle.y + s.vein.halfHeight > 5) == open && length(DVec3{s.vein.middle.x, 0, s.vein.middle.z}) < 400) return vein = s.vein, void();
    }
    FAIL() << "no seed has one";
  }
  void run(double seconds) {
    for (int i = 0; i < int(seconds * kTickRate); ++i) heed(sim->step());
  }
  void heed(const Changes& c) {
    found += c.veins.size();
    for (const EntityId id : c.added)
      if (const auto g = sim->guise(id); g && sim->loose(id)) lumps.push_back(id);
  }
  /// Digs a ball, and how much ore was in it by the vein's own numbers.
  double dig(DVec3 at, float radius) {
    double ore = 0;
    constexpr double kStep = 0.2;
    for (double x = -radius; x <= radius; x += kStep)
      for (double y = -radius; y <= radius; y += kStep)
        for (double z = -radius; z <= radius; z += kStep)
          if (const DVec3 off{x, y, z}; length(off) <= radius && sim->inGround(at + off) && vein.share(at + off) >= 0.5) ore += kStep * kStep * kStep;
    sim->dig(at, radius), run(0.1);
    return ore;
  }
  std::optional<DVec3> top(double x, double z) { return sim->groundAlong({x, 60, z}, {0, -1, 0}); }
  /// Where it comes out of the ground.
  DVec3 outcrop() {
    for (double u = 0; u < vein.halfLength; u += 0.5)
      for (double w = -40; w < 40; w += 0.2) {
        const DVec3 p = vein.middle + DVec3(vein.along) * u + DVec3(normalized(Vec3{vein.across.x, 0, vein.across.z})) * w;
        if (const auto t = top(p.x, p.z); t && vein.share(*t - DVec3{0, 0.3, 0}) > 0.9) return *t;
      }
    ADD_FAILURE() << "it does not come out";
    return {};
  }
  size_t found = 0;
  std::vector<EntityId> lumps;
};

/// A big one, for its middle is far from any wall there was.
TEST_F(Ore, ABigHoleFilledHasNoneInItsMiddle) {
  look(true);
  const DVec3 at = outcrop() - DVec3{0, 6, 0};
  sim->dig(at, 9), run(0.2);
  const size_t first = lumps.size();
  EXPECT_GT(first, 1u);
  sim->sculpt({.at = at, .radius = 9, .add = true, .material = 1}), run(0.2);
  ASSERT_TRUE(sim->inGround(at));
  // Nor after it was saved.
  sim->save(folder / "world");
  std::string answer = "none";
  for (int i = 0; i < 200 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  sim = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(sim) << error;
  ASSERT_TRUE(sim->inGround(at));
  for (const float radius : {2.0f, 4.0f, 7.5f}) sim->dig(at, radius), run(0.2);
  EXPECT_FALSE(sim->inGround(at));
  EXPECT_EQ(lumps.size(), first);
}

/// What step 5 is for: with nothing but what is seen on the walls.
TEST_F(Ore, AVeinIsFollowedThirtyMetresIn) {
  look(true);
  DVec3 at = outcrop();
  EXPECT_TRUE(sim->veins().empty());
  sim->join({at.x + 30, at.y + 1, at.z});
  run(1.5);
  ASSERT_EQ(std::ranges::count(sim->veins(), vein), 1) << "it can be seen from there";
  EXPECT_EQ(found, sim->veins().size());
  double there = dig(at, 1.5f);
  // Down it and along it.
  Vec3 way = normalized(vein.along * 0.8f - normalized(cross(vein.along, vein.across)) * (cross(vein.along, vein.across).y > 0 ? 0.6f : -0.6f));
  const DVec3 from = at;
  int steps = 0;
  for (; length(at - from) < 32 && steps < 60; ++steps) {
    DVec3 best{};
    double most = 0;
    // The wall ahead: where most of it is ore.
    for (int i = -6; i <= 6; ++i)
      for (int k = -2; k <= 2; ++k) {
        const Vec3 to = normalized(way + vein.across * (0.12f * float(i)) + normalized(cross(way, vein.across)) * (0.12f * float(k)));
        double ore = 0;
        for (double far = 1.4; far < 2.0; far += 0.1) ore += sim->inGround(at + DVec3(to) * far) ? vein.share(at + DVec3(to) * far) : 0;
        if (ore -= 0.01 * std::abs(i); ore > most) most = ore, best = at + DVec3(to) * 1.4;
      }
    ASSERT_GT(most, 0) << "lost it after " << length(at - from) << " m";
    at = best;
    there += dig(at, 1.5f);
  }
  run(0.5);
  std::printf("[ore] %.0f m3 of %s on %.0f m, %.0f m deep: %zu lumps\n", there, nameOf(vein.is), length(at - from), from.y - at.y, lumps.size());
  EXPECT_GT(length(at - from), 30);
  EXPECT_GT(there, 30);
  EXPECT_NEAR(double(lumps.size()) * 0.5, there, there * 0.12 + 0.5) << "a lump for each half of a m3";
  // One can carry them.
  EXPECT_FALSE(lumps.empty());
}

TEST_F(Ore, FilledGroundHasNone) {
  look(true);
  const DVec3 at = outcrop() - DVec3{0, 1, 0};
  EXPECT_GT(dig(at, 1.5f), 1);
  const size_t first = lumps.size();
  EXPECT_GT(first, 1u);
  for (const uint8_t of : {uint8_t(1), uint8_t(0)}) {
    sim->sculpt({.at = at, .radius = 1.8f, .add = true, .material = of}), run(0.1);
    ASSERT_TRUE(sim->inGround(at));
    // Dug a little, so that its wall is of what was filled, and painted.
    sim->dig(at + DVec3{0, 1, 0}, 0.7f), run(0.1);
    sim->sculpt({.at = at, .radius = 1.2f, .paint = true}), run(0.1);
    sim->dig(at, 1.2f), run(0.1);
    EXPECT_EQ(lumps.size(), first) << int(of);
  }
  // Filled over natural ground the ore below is still there.
  const DVec3 beside = at + DVec3(vein.along) * 6;
  DVec3 there = beside;
  double most = 0;
  for (double w = -3; w < 3; w += 0.2)
    if (const DVec3 p = beside + DVec3(vein.across) * w; sim->inGround(p) && vein.share(p) > most) most = vein.share(p), there = p;
  ASSERT_GT(most, 0.9);
  sim->sculpt({.at = there, .radius = 3, .add = true}), run(0.1);
  EXPECT_GT(dig(there, 1.5f), 1);
  EXPECT_GT(lumps.size(), first);
}

TEST_F(Ore, ACoreShowsItAndItIsKept) {
  look(false);
  // Over its middle, for a drill goes straight down.
  const auto ground = top(vein.middle.x, vein.middle.z);
  ASSERT_TRUE(ground);
  const EntityId somebody = sim->join({ground->x + 4, ground->y + 1, ground->z});
  run(2.5);
  EXPECT_EQ(std::ranges::count(sim->veins(), vein), 0) << "nobody sees through the ground";
  sim->remove(somebody);
  const PartDef* def = sim->parts()->find("drill.core");
  const auto made = sim->build({.construct = 0, .pose = {*ground - DVec3((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f), {}}, .kind = "drill.core", .cell = {0, 0, 0}});
  ASSERT_EQ(made.outcome, Outcome::Done);
  const double deep = ground->y - vein.middle.y;
  run(deep / 0.5 + 12);
  ASSERT_EQ(std::ranges::count(sim->veins(), vein), 1) << "its hole laid it bare";
  EXPECT_TRUE(lumps.empty()) << "what a drill grinds is dust";
  sim->save(folder / "world");
  std::string answer = "none";
  for (int i = 0; i < 200 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  const auto veins = sim->veins();
  const size_t all = sim->lodes({0, 0, 0}).size();
  sim = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(sim) << error;
  EXPECT_EQ(sim->veins(), veins);
  EXPECT_EQ(sim->lodes({0, 0, 0}).size(), all) << "and none is there twice";
}

TEST_F(Ore, ACoreSaysWhichKind) {
  look(false);
  const Geology rock(1, 0);
  std::vector<Bed> beds;
  rock.log({vein.middle.x, 0, vein.middle.z}, 120, beds, [&](DVec3 p) { return vein.share(p) >= 0.5 ? std::optional(vein.is) : std::nullopt; });
  EXPECT_EQ(std::ranges::count(beds, vein.is, &Bed::is) > 0, true);
}

}  // namespace
}  // namespace forge
