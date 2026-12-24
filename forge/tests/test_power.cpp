#include <gtest/gtest.h>

#include <chrono>

#include "../simulation/power.hpp"

namespace forge {
namespace {

TEST(Power, VoltsFallAlongALineAsOhmHasIt) {
  PowerGrid grid;
  const int a = grid.addNode(), b = grid.addNode();
  grid.addSource(a, 400, 0.02, 1e9);
  grid.addLine(a, b, 1);
  grid.addLoad(b, 18.98);  // 20 ohms in all: 20 A
  const auto s = grid.solve();
  EXPECT_NEAR(s.volts[size_t(a)], 399.6, 1e-3);
  EXPECT_NEAR(s.volts[size_t(b)], 379.6, 1e-3);
  EXPECT_NEAR(s.given[0], 399.6 * 20, 0.1);
}

TEST(Power, AnOverloadedSourceSagsToWhatItHas) {
  PowerGrid grid;
  const int a = grid.addNode();
  grid.addSource(a, 400, 0.02, 1000);
  grid.addLoad(a, 40);  // would draw 4 kW
  const auto s = grid.solve();
  EXPECT_NEAR(s.given[0], 1000, 5);
  EXPECT_NEAR(s.volts[0], 200, 1);
}

TEST(Power, ASourceWithoutPowerIsNoLoad) {
  PowerGrid grid;
  const int a = grid.addNode(), b = grid.addNode(), c = grid.addNode();
  grid.addSource(a, 400, 0.02, 1e6);
  grid.addSource(b, 400, 0.02, 0);
  grid.addLine(a, b, 0.1);
  const auto s = grid.solve();
  EXPECT_NEAR(s.volts[size_t(b)], 400, 0.01);
  EXPECT_EQ(s.given[1], 0);
  EXPECT_NEAR(s.volts[size_t(c)], 0, 1e-9) << "tied to nothing";
}

TEST(Power, ATransformerTradesVoltsForAmps) {
  PowerGrid grid;
  const int low = grid.addNode(), high = grid.addNode();
  grid.addSource(low, 400, 1e-6, 1e9);
  grid.addTransformer(low, high, 25, 1e-6);
  grid.addLoad(high, 10000);  // 10 kV: 1 A, 10 kW
  const auto s = grid.solve();
  EXPECT_NEAR(s.volts[size_t(high)], 10000, 1);
  EXPECT_NEAR(s.given[0], 10000, 5);
}

TEST(Power, WhatIsMadeIsUsedInALoopedGridOfThousands) {
  PowerGrid grid;
  constexpr int kSide = 60;
  for (int i = 0; i < kSide * kSide; ++i) grid.addNode();
  for (int y = 0; y < kSide; ++y)
    for (int x = 0; x < kSide; ++x) {
      if (x + 1 < kSide && (y % 10 == 0 || x % 2)) grid.addLine(y * kSide + x, y * kSide + x + 1, 0.05);
      if (y + 1 < kSide && x % 10 == 0) grid.addLine(y * kSide + x, (y + 1) * kSide + x, 0.05);
      grid.addLoad(y * kSide + x, 1600);
    }
  grid.addSource(0, 400, 0.02, 1e9);
  grid.addSource(kSide * kSide - 10, 400, 0.02, 1e9);
  const auto start = std::chrono::steady_clock::now();
  const auto s = grid.solve();
  EXPECT_LT(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), 1.0);
  double used = 0;
  for (const double v : s.volts) {
    used += v * v / 1600;
    EXPECT_LE(v, 400.001);
  }
  EXPECT_GT(s.given[0], 0);
  EXPECT_LE(used, s.given[0] + s.given[1] + 1e-3);
}

}  // namespace
}  // namespace forge
