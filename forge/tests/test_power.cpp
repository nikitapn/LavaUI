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

TEST(Power, SimultaneousDolMotorsTripSmallHydroGrid) {
  AcGrid grid;
  const int bus = grid.addNode();
  grid.addGenerator({.node = bus, .volts = 400, .maxWatts = 50000, .availableWatts = 50000, .inertiaSeconds = 4.0});
  grid.addResistiveLoad(bus, 400.0 * 400.0 / 10000.0);  // 10 kW base load
  const int pumpA = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 8000, .inrushFactor = 5.0, .spinUpSeconds = 1.0});
  const int pumpB = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 8000, .inrushFactor = 5.0, .spinUpSeconds = 1.0});

  // Settle governor at steady base load.
  for (int i = 0; i < 30; ++i) grid.step(0.1);
  ASSERT_NEAR(grid.nodeFrequency(bus), 50.0, 0.2);

  // Throw both DOL pumps on the same tick: 10 + 40 + 40 kW inrush trips the island.
  grid.setMotorOn(pumpA, true);
  grid.setMotorOn(pumpB, true);
  for (int i = 0; i < 30; ++i) grid.step(0.1);

  EXPECT_TRUE(grid.nodeTripped(bus));
  EXPECT_EQ(grid.nodeFrequency(bus), 0.0);
  EXPECT_NEAR(grid.nodeVolts(bus), 0.0, 1e-6);
}

TEST(Power, StaggeredDolMotorsSurviveOnSameGrid) {
  AcGrid grid;
  const int bus = grid.addNode();
  grid.addGenerator({.node = bus, .volts = 400, .maxWatts = 50000, .availableWatts = 50000, .inertiaSeconds = 4.0});
  grid.addResistiveLoad(bus, 400.0 * 400.0 / 10000.0);
  const int pumpA = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 8000, .inrushFactor = 5.0, .spinUpSeconds = 1.0});
  const int pumpB = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 8000, .inrushFactor = 5.0, .spinUpSeconds = 1.0});

  for (int i = 0; i < 30; ++i) grid.step(0.1);

  double lowestHz = 50.0;
  grid.setMotorOn(pumpA, true);
  for (int i = 0; i < 40; ++i) {
    grid.step(0.1);
    lowestHz = std::min(lowestHz, grid.nodeFrequency(bus));
  }
  grid.setMotorOn(pumpB, true);
  for (int i = 0; i < 50; ++i) {
    grid.step(0.1);
    lowestHz = std::min(lowestHz, grid.nodeFrequency(bus));
  }

  EXPECT_FALSE(grid.nodeTripped(bus));
  EXPECT_LT(lowestHz, 49.5) << "DOL start should visibly dip frequency";
  EXPECT_GT(lowestHz, AcGrid::kUnderHz);
  EXPECT_NEAR(grid.nodeFrequency(bus), 50.0, 0.25);
  EXPECT_NEAR(grid.motor(pumpA).speed, 1.0, 1e-3);
  EXPECT_NEAR(grid.motor(pumpB).speed, 1.0, 1e-3);
}

TEST(Power, VfdMotorsStartSimultaneouslyWithoutTripping) {
  AcGrid grid;
  const int bus = grid.addNode();
  grid.addGenerator({.node = bus, .volts = 400, .maxWatts = 50000, .availableWatts = 50000, .inertiaSeconds = 4.0});
  grid.addResistiveLoad(bus, 400.0 * 400.0 / 10000.0);
  const AcGrid::VfdSpec vfd{.rampSeconds = 4.0, .currentLimit = 1.15, .efficiency = 0.96};
  const int pumpA = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 8000, .inrushFactor = 5.0, .spinUpSeconds = 1.0, .vfd = vfd});
  const int pumpB = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 8000, .inrushFactor = 5.0, .spinUpSeconds = 1.0, .vfd = vfd});

  for (int i = 0; i < 30; ++i) grid.step(0.1);

  grid.setMotorOn(pumpA, true);
  grid.setMotorOn(pumpB, true);
  double lowestHz = 50.0;
  for (int i = 0; i < 60; ++i) {
    grid.step(0.1);
    lowestHz = std::min(lowestHz, grid.nodeFrequency(bus));
  }

  EXPECT_FALSE(grid.nodeTripped(bus));
  EXPECT_GT(lowestHz, 49.0) << "VFDs should prevent deep frequency sag";
  EXPECT_NEAR(grid.nodeFrequency(bus), 50.0, 0.2);
  EXPECT_NEAR(grid.motor(pumpA).speed, 1.0, 1e-3);
  EXPECT_NEAR(grid.motor(pumpB).speed, 1.0, 1e-3);
  // Steady-state draw includes the 4% VFD conversion loss (~8.33 kW each).
  EXPECT_GT(grid.motor(pumpA).watts, 8150.0);
  EXPECT_LT(grid.motor(pumpA).watts, 8500.0);
}

TEST(Power, BlackStartRecoversTrippedIsland) {
  AcGrid grid;
  const int bus = grid.addNode();
  const int gen = grid.addGenerator({.node = bus, .volts = 400, .maxWatts = 50000, .availableWatts = 50000, .inertiaSeconds = 2.0});
  const int pumpA = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 15000, .inrushFactor = 5.0, .spinUpSeconds = 1.5});
  const int pumpB = grid.addMotor({.node = bus, .volts = 400, .ratedWatts = 15000, .inrushFactor = 5.0, .spinUpSeconds = 1.5});

  grid.setMotorOn(pumpA, true);
  grid.setMotorOn(pumpB, true);
  for (int i = 0; i < 30; ++i) grid.step(0.1);
  ASSERT_TRUE(grid.nodeTripped(bus));

  // Shed loads and reset the breaker to black-start the island.
  grid.setMotorOn(pumpA, false);
  grid.setMotorOn(pumpB, false);
  grid.resetGenerator(gen);
  for (int i = 0; i < 20; ++i) grid.step(0.1);

  EXPECT_FALSE(grid.nodeTripped(bus));
  EXPECT_NEAR(grid.nodeFrequency(bus), 50.0, 0.2);
  EXPECT_NEAR(grid.nodeVolts(bus), 400.0, 2.0);
}

TEST(Power, IslandsHoldIndependentFrequencies) {
  AcGrid grid;
  const int busA = grid.addNode();
  const int busB = grid.addNode();
  grid.addGenerator({.node = busA, .volts = 400, .maxWatts = 30000, .availableWatts = 30000, .inertiaSeconds = 2.0});
  grid.addGenerator({.node = busB, .volts = 400, .maxWatts = 30000, .availableWatts = 30000, .inertiaSeconds = 2.0});
  const int overloadA = grid.addMotor({.node = busA, .volts = 400, .ratedWatts = 20000, .inrushFactor = 5.0, .spinUpSeconds = 2.0});

  for (int i = 0; i < 10; ++i) grid.step(0.1);
  grid.setMotorOn(overloadA, true);
  for (int i = 0; i < 30; ++i) grid.step(0.1);

  EXPECT_TRUE(grid.nodeTripped(busA));
  EXPECT_FALSE(grid.nodeTripped(busB));
  EXPECT_NEAR(grid.nodeFrequency(busB), 50.0, 0.1);
}

TEST(Power, LightCopperMeltsUnderSustainedOverload) {
  AcGrid grid;
  const int genBus = grid.addNode();
  const int loadBus = grid.addNode();
  grid.addGenerator({.node = genBus, .volts = 400, .maxWatts = 100000, .availableWatts = 100000});
  const int wire = grid.addCable(genBus, loadBus, 20.0, AcGrid::CableGrade::lightCopper());  // 35 A rated
  grid.addResistiveLoad(loadBus, 400.0 * 400.0 / 25000.0);  // ~62 A overload

  for (int i = 0; i < 120; ++i) grid.step(0.1);

  EXPECT_TRUE(grid.cable(wire).blown);
  EXPECT_FALSE(grid.cable(wire).arcFault);
  EXPECT_NEAR(grid.nodeVolts(loadBus), 0.0, 1e-6);
  EXPECT_FALSE(grid.nodeTripped(genBus));
}

TEST(Power, LowVoltageCableArcsOnHighVoltageSide) {
  AcGrid grid;
  const int low = grid.addNode();
  const int high = grid.addNode();
  const int far = grid.addNode();
  grid.addGenerator({.node = low, .volts = 400, .maxWatts = 50000, .availableWatts = 50000});
  grid.addTransformer(low, high, 25.0, 0.04);  // 400 V -> 10 kV
  const int badWire = grid.addCable(high, far, 50.0, AcGrid::CableGrade::lightCopper());  // 500 V max!

  grid.step(0.1);
  EXPECT_TRUE(grid.cable(badWire).blown);
  EXPECT_TRUE(grid.cable(badWire).arcFault);
  grid.step(0.1);
  EXPECT_NEAR(grid.nodeVolts(far), 0.0, 1e-6);
}

TEST(Power, AluminumHvTransmitsLongDistanceWithLowLoss) {
  AcGrid grid;
  const int genBus = grid.addNode();
  const int hvStart = grid.addNode();
  const int hvEnd = grid.addNode();
  const int mineBus = grid.addNode();
  grid.addGenerator({.node = genBus, .volts = 400, .maxWatts = 100000, .availableWatts = 100000});
  grid.addTransformer(genBus, hvStart, 25.0, 0.038);     // 400 V -> 10 kV
  const int hvLine = grid.addCable(hvStart, hvEnd, 300.0, AcGrid::CableGrade::aluminumHv());
  grid.addTransformer(hvEnd, mineBus, 1.0 / 25.0, 0.038 * 625.0);  // 10 kV -> 400 V
  grid.addResistiveLoad(mineBus, 400.0 * 400.0 / 20000.0);  // 20 kW at the mine

  for (int i = 0; i < 60; ++i) grid.step(0.1);

  EXPECT_FALSE(grid.cable(hvLine).blown);
  EXPECT_FALSE(grid.cable(hvLine).arcFault);
  EXPECT_NEAR(grid.nodeVolts(mineBus), 400.0, 10.0);
  EXPECT_LT(grid.cable(hvLine).amps, 2.5) << "10 kV carries 20 kW at ~2 A";
  EXPECT_LT(grid.cable(hvLine).lossWatts, 5.0) << "tiny I^2 R loss over 300 m of aluminum";
  EXPECT_LT(grid.cable(hvLine).heat, 0.01);
}

}  // namespace
}  // namespace forge
