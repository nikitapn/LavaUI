#include <chrono>

#include "forge/screen.hpp"
#include "oil_world.hpp"

namespace forge {
namespace {

struct Seismic : OilWorld {
  PartRef made;
  void place(DVec3 at) { made = over("seismic.thumper", at); }
  std::optional<Section> heard() { return sim->heard(sim->part(made)); }
  /// How much of them is the same.
  static double share(const Section& a, const Section& b) {
    size_t same = 0, all = 0;
    for (size_t i = 0; i < a.rocks.size(); ++i)
      if (a.rocks[i] != Section::kNothing || b.rocks[i] != Section::kNothing) ++all, same += a.rocks[i] == b.rocks[i];
    return double(same) / double(std::max<size_t>(all, 1));
  }
  /// What a perfect ear would hear, from a core at each place.
  Section truth(DVec3 at, uint32_t seed, const Section& like) {
    const Geology rock(seed, 0);
    Section out = like;
    for (size_t c = 0; c < Section::kAcross; ++c)
      for (size_t r = 0; r < Section::kDown; ++r) {
        const DVec3 p{at.x + (double(c) + 0.5 - 30) * Section::kApart, double(like.top) - (double(r) + 0.5) * double(like.tall), at.z};
        const double under = at.y - p.y;
        out.rocks[c * Section::kDown + r] = under < 0 || under >= 150 ? Section::kNothing : uint8_t(rock.at(p, under));
      }
    return out;
  }
};

TEST_F(Seismic, EveryBlowMakesItClearerAndThenItStops) {
  place(oil.at);
  EXPECT_FALSE(heard());
  run(4.5);
  ASSERT_TRUE(heard());
  EXPECT_EQ(of(made).head, 1);
  uint32_t seed = 0;  // the one the world was given
  for (uint32_t s = 1; s < 60 && !seed; ++s) {
    Simulation other;
    ASSERT_TRUE(other.setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error));
    other.setGeology(s);
    for (const OilSpot& spot : other.prospect({0, 0, 0}))
      if (length(spot.at - oil.at) < 1e-6) seed = s;
  }
  ASSERT_GT(seed, 0u);
  const double first = share(*heard(), truth(oil.at, seed, *heard()));
  run(70);
  EXPECT_EQ(of(made).head, 16);
  EXPECT_FALSE(of(made).on);
  const double last = share(*heard(), truth(oil.at, seed, *heard()));
  std::printf("[seismic] right after one blow %.0f %%, after 16 %.0f %%\n", first * 100, last * 100);
  EXPECT_LT(first, 0.8);
  EXPECT_GT(last, first + 0.1);
  EXPECT_LT(last, 0.93) << "it stays blurred";
  // And from the beginning when it is asked again.
  flip(made, true);
  run(5);
  EXPECT_EQ(of(made).head, 1);
  EXPECT_TRUE(of(made).on);
}

TEST_F(Seismic, ItSaysNothingOfOil) {
  place(oil.at), run(72);
  ASSERT_TRUE(heard());
  for (const uint8_t r : heard()->rocks) EXPECT_TRUE(r == Section::kNothing || r <= uint8_t(Rock::Granite)) << int(r);
}

TEST_F(Seismic, TheGroundGivesWayUnderIt) {
  place(oil.at);
  const auto high = [&] { return sim->groundAlong(oil.at + DVec3{0, 1, 0}, {0, -1, 0}, 0)->y - oil.at.y; };
  run(3);
  EXPECT_NEAR(high(), 0, 0.02);
  run(2);
  EXPECT_NEAR(high(), -0.25, 0.08);
  run(66);
  EXPECT_NEAR(high(), -0.6, 0.1);
  const double was = high();
  flip(made, true), run(72);
  EXPECT_NEAR(high(), was, 0.02) << "not deeper each time";
}

TEST_F(Seismic, KeptInASave) {
  place(oil.at), run(30);
  const Section was = *heard();
  const float blows = of(made).head;
  again();
  EXPECT_EQ(of(made).head, blows);
  run(1.5);
  ASSERT_TRUE(heard());
  EXPECT_GT(share(*heard(), was), 0.97);
}

TEST_F(Seismic, WithoutPowerItDoesNothing) {
  sim = std::make_unique<Simulation>();
  ASSERT_TRUE(sim->setParts(FORGE_PARTS, error)) << error;
  ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  place(oil.at), run(20);
  EXPECT_FALSE(heard());
  EXPECT_EQ(of(made).head, 0);
}

TEST(Screens, ALineIsReadAndWritten) {
  const ScreenLayout is = ScreenLayout::thumper({3, 4});
  EXPECT_TRUE(is.sound());
  const auto back = ScreenLayout::read(is.written());
  ASSERT_TRUE(back);
  EXPECT_EQ(*back, is);
}

}  // namespace
}  // namespace forge
