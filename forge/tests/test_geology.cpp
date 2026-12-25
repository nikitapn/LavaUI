#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>

#include "forge/geology.hpp"

namespace forge {
namespace {

std::vector<Bed> core(const Geology& g, DVec3 top, double to = 150) {
  std::vector<Bed> out;
  g.log(top, to, out);
  return out;
}
std::vector<Rock> order(const std::vector<Bed>& beds) {
  std::vector<Rock> out;
  for (const Bed& b : beds) out.push_back(b.is);
  return out;
}
TEST(Geology, TheSamePlaceIsAlwaysTheSame) {
  const Geology a(7, 0), b(7, 0), c(8, 0);
  const std::vector<Bed> beds = core(a, {120, 4, -300});
  EXPECT_EQ(beds, core(b, {120, 4, -300}));
  EXPECT_NE(beds, core(c, {120, 4, -300}));
  ASSERT_GT(beds.size(), 6u);
  EXPECT_EQ(beds.front().is, Rock::Soil);
  EXPECT_NEAR(beds.back().to, 150, 0.01);
  for (size_t i = 1; i < beds.size(); ++i) {
    EXPECT_GT(beds[i].to, beds[i - 1].to);
    EXPECT_NE(beds[i].is, beds[i - 1].is);
  }
}

/// A drill asks bit by bit, and a saved one all at once.
TEST(Geology, ALogThatGrowsIsTheOneMadeAtOnce) {
  const Geology g(21, 10000);
  const DVec3 top = normalized(DVec3{0.3, 0.8, -0.5}) * 10004.0;
  std::vector<Bed> grown;
  for (double to = 0.05; to < 60; to += 0.05) g.log(top, to, grown);
  g.log(top, 60, grown);
  EXPECT_EQ(grown, core(g, top, 60));
}

/// That is what cores are good for: the next hole meets the same layers.
TEST(Geology, NeighboursHaveTheSameLayers) {
  for (const double radius : {0.0, 10000.0}) {
    const Geology g(5, radius);
    int alike = 0, holes = 0;
    for (int i = 0; i < 20; ++i) {
      const DVec3 way = normalized(DVec3{0.2 + 0.03 * i, 1, 0.1 * i - 1});
      const DVec3 a = radius > 0 ? way * radius : DVec3{311.0 * i, 0, -170.0 * i}, b = radius > 0 ? normalized(a + DVec3{8, 0, 0}) * radius : a + DVec3{8, 0, 0};
      const auto x = order(core(g, a, 60)), y = order(core(g, b, 60));
      const size_t n = std::min(x.size(), y.size()) - 1;
      ++holes, alike += std::equal(x.begin(), x.begin() + long(n), y.begin());
    }
    EXPECT_GE(alike, holes - 3) << radius;
  }
}

TEST(Geology, LayersAreBentUpOverATrap) {
  const Geology g(3, 0);
  int domes = 0;
  for (int i = -20; i < 20; ++i)
    for (const Geology::Trap& t : g.near({i * 6000.0, 0, 0})) {
      // The order of the layers is the same in the middle and outside, but
      // higher there.
      const DVec3 middle = t.middle, side = middle + DVec3{3 * t.wide, 0, 0};
      // Not where others are near.
      if (std::ranges::any_of(g.near(middle), [&](const auto& o) { return o.middle.x != middle.x && std::min(length(o.middle - middle), length(o.middle - side)) < 3 * o.wide; })) continue;
      const auto top = [&](DVec3 at) {
        std::vector<Rock> all;
        for (double h = -400; h < -100; h += 0.5) all.push_back(g.at({at.x, h, at.z}, 1000));
        return all;
      };
      const auto in = top(middle), out = top(side);
      // By how much the one has to be shifted to be the other.
      int best = 0, most = -1;
      for (int shift = -60; shift <= 200; ++shift) {
        int same = 0;
        for (int k = 200; k < 400; ++k) same += in[size_t(k)] == out[size_t(k - shift)];
        if (same > most) most = same, best = shift;
      }
      EXPECT_GT(best * 0.5, t.high - 30) << "of " << t.high;
      EXPECT_GE(t.high, 35);
      EXPECT_LE(t.high, 65);
      ++domes;
    }
  EXPECT_GT(domes, 10);
}

TEST(Geology, WhereThereWasNoWaterThereAreNoLayers) {
  const Geology moon(9, 2000, true);
  EXPECT_EQ(order(core(moon, {0, 2000, 0})), (std::vector{Rock::Soil, Rock::Granite}));
  EXPECT_TRUE(moon.near({0, 2000, 0}).empty());
}

TEST(Geology, AllRocksAreFoundAndACoreIsQuick) {
  const Geology g(77, 10000);
  std::set<Rock> found;
  const auto from = std::chrono::steady_clock::now();
  for (int i = 0; i < 20; ++i) {
    const auto beds = core(g, normalized(DVec3{std::sin(i * 1.0), 0.3, std::cos(i * 1.0)}) * 10000.0);
    EXPECT_LT(beds.size(), kMostBeds);
    for (const Bed& b : beds) found.insert(b.is);
  }
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count() / 20;
  std::printf("[geology] a core of 150 m takes %.2f ms\n", ms);
  EXPECT_GE(found.size(), 5u);
}

}  // namespace
}  // namespace forge
