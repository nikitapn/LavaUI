// W5: the volumetric solver trading water with a reservoir standing over
// it, such as a lake. Lengths in metres, volumes in m³, gravity along −y.
#include <gtest/gtest.h>

#include "voxel/cms/volume_flow.hpp"
#include "voxel/sdf.hpp"

#include <algorithm>
#include <cmath>

using namespace cms;
using d3 = VolumeFlow::d3;
namespace {

struct Box {
  vec3 lo, hi;
  float sdf(const vec3& p) const { return sdf::box(p, 0.5f * (lo + hi), 0.5f * (hi - lo)); }
};

// A lake basin 6 m by 2 m with its floor at y = 2, a 1.5 m slab of rock
// under it, and a cave beneath the slab; `shaft` cuts through the slab.
const Box kLake{vec3(-3, 2, -1), vec3(3, 6, 1)};
const Box kShaft{vec3(-0.5f, 0, -0.5f), vec3(0.5f, 2.5f, 0.5f)};
constexpr double kFloor = 2, kArea = 12;

DensityFn ground(const Box& cave, bool shaft) {
  return [cave, shaft](const vec3& p) {
    float d = std::min(kLake.sdf(p), cave.sdf(p));
    if (shaft) d = std::min(d, kShaft.sdf(p));
    return -d;
  };
}

// The lake as the reservoir sees it: everywhere over its footprint, at
// `level`, as W1's columns are.
VolumeFlow::Reservoir lake(double level) {
  return [level](const d3& p) -> std::optional<VolumeFlow::Standing> {
    if (std::abs(p[0]) > 3 || std::abs(p[2]) > 1) return std::nullopt;
    return VolumeFlow::Standing{7, level - p[1], p[1] - kFloor};
  };
}

VolumeFlow::Settings fine() {
  VolumeFlow::Settings s;
  s.spacing = 0.25;
  s.drag = 0.5;
  return s;
}

void checkBalance(const VolumeFlow& flow) {
  EXPECT_NEAR(flow.stored() + flow.pending(), flow.added() + flow.exchanged(),
              1e-9 * std::max(1.0, flow.added() + std::abs(flow.exchanged())));
}

double total(const HashMap<u32, double>& exchange) {
  double s = 0;
  for (const auto& [key, v] : exchange) s += v;
  return s;
}

// A finite lake of constant area, as a W1 basin keeps one: its volume
// follows the exchange, its level the volume.
struct FiniteLake {
  double volume;
  double level() const { return kFloor + volume / kArea; }
  void trade(VolumeFlow& flow) {
    const auto exchange = flow.takeExchange();
    for (const auto& [key, v] : exchange) {
      EXPECT_EQ(key, 7u);
      volume -= v;
    }
    flow.setReservoir(lake(level()));
  }
};

} // namespace

TEST(CmsVolumeExchange, ASealedCaveUnderALakeStaysDry) {
  const Box cave{vec3(-3, -1.5f, -1), vec3(3, 0.5f, 1)};
  VolumeFlow flow(ground(cave, false), VolumeFlow::uniform({0, -9.81, 0}), fine());
  flow.setReservoir(lake(4));
  flow.activate({-3, -1.5, -1}, {3, 3, 1});
  flow.advance(100);
  EXPECT_EQ(flow.stored(), 0);
  EXPECT_EQ(flow.exchanged(), 0);
  EXPECT_TRUE(flow.takeExchange().empty());
  EXPECT_LT(flow.maxSpeed(), 1e-9);
}

TEST(CmsVolumeExchange, AShaftDrainsALakeIntoTheCave) {
  const Box cave{vec3(-3, -1.5f, -1), vec3(3, 0.5f, 1)};
  VolumeFlow flow(ground(cave, false), VolumeFlow::uniform({0, -9.81, 0}), fine());
  flow.setReservoir(lake(4));
  flow.activate({-3, -1.5, -1}, {3, 3, 1});
  flow.advance(20);
  flow.setDensity(ground(cave, true), {-1, 0, -1}, {1, 2.5, 1});
  double given = 0;
  for (int i = 0; i < 30; ++i) {
    flow.advance(10);
    given += total(flow.takeExchange());
    checkBalance(flow);
  }
  // A lake at a fixed level fills the cave and the shaft below its floor.
  const double space = 6 * 2 * 2 + 1 * 1.5 * 1;
  EXPECT_NEAR(given, flow.exchanged(), 1e-9);
  EXPECT_GT(flow.stored(), 0.95 * space);
  EXPECT_LT(flow.stored(), space + 1e-6);
  EXPECT_EQ(flow.stats().limited, 0u);
}

TEST(CmsVolumeExchange, AFiniteLakeLosesWhatTheCaveGains) {
  const Box cave{vec3(-3, -0.5f, -1), vec3(3, 0.5f, 1)};
  VolumeFlow flow(ground(cave, false), VolumeFlow::uniform({0, -9.81, 0}), fine());
  FiniteLake lakeWater{2.0 * kArea}; // 2 m deep
  const double before = lakeWater.volume;
  flow.setReservoir(lake(lakeWater.level()));
  flow.activate({-3, -0.5, -1}, {3, 4.5, 1});
  flow.setDensity(ground(cave, true), {-1, 0, -1}, {1, 2.5, 1});
  for (int i = 0; i < 40; ++i) {
    flow.advance(5);
    lakeWater.trade(flow);
    EXPECT_NEAR(lakeWater.volume + flow.stored() + flow.pending(), before, 1e-9);
  }
  // The cave (12 m³) and shaft (1.5 m³) fill; the rest stays in the lake.
  EXPECT_NEAR(flow.stored(), 13.5, 0.7);
  EXPECT_NEAR(lakeWater.level(), kFloor + (before - flow.stored()) / kArea, 1e-12);
  EXPECT_GT(lakeWater.level(), 2.8);

  // Plug the shaft. The cave keeps its water, and the balance holds while
  // the lake rises and falls over boundary cells (other sources of its
  // own, such as rain, would move it too).
  flow.setDensity(ground(cave, false), {-1, 0, -1}, {1, 2.5, 1});
  flow.advance(10);
  lakeWater.trade(flow);
  const double sealed = flow.volume({-3, -0.5, -1}, {3, 0.5, 1});
  for (double rain : {6.0, -9.0, 4.0}) {
    lakeWater.volume += rain;
    lakeWater.trade(flow);
    flow.advance(10);
    lakeWater.trade(flow);
    EXPECT_NEAR(flow.volume({-3, -0.5, -1}, {3, 0.5, 1}), sealed, 1e-9) << "the cave is sealed";
  }
  EXPECT_NEAR(lakeWater.volume + flow.stored() + flow.pending(), before + 1, 1e-9);
}

TEST(CmsVolumeExchange, WaterFallingIntoTheLakeJoinsIt) {
  const Box cave{vec3(-3, -0.5f, -1), vec3(3, 0.5f, 1)};
  VolumeFlow flow(ground(cave, false), VolumeFlow::uniform({0, -9.81, 0}), fine());
  FiniteLake lakeWater{1.0 * kArea};
  const double before = lakeWater.volume;
  flow.setReservoir(lake(lakeWater.level()));
  // Half a cubic metre poured 2 m above the surface.
  const double poured = flow.fill({-0.5, 4.5, -0.5}, {0.5, 5, 0.5});
  ASSERT_NEAR(poured, 0.5, 1e-9);
  for (int i = 0; i < 20; ++i) {
    flow.advance(5);
    lakeWater.trade(flow);
    EXPECT_NEAR(lakeWater.volume + flow.stored() + flow.pending(), before + poured, 1e-9);
  }
  EXPECT_LT(flow.stored(), 0.02 * poured) << "the lake took it";
  EXPECT_NEAR(lakeWater.volume, before + poured, 0.02 * poured);
}

// With surface flow, water resting on open ground leaves for it; water
// under a roof or under standing water stays.
TEST(CmsVolumeExchange, RestingWaterUnderTheSkyRunsOffToTheSurface) {
  const Box cave{vec3(-3, -1.5f, -1), vec3(3, 0.5f, 1)};
  // Open ground beside the lake, above its surface: a terrace at y = 4.5,
  // 4 m wide, open above.
  const Box terrace{vec3(3, 4.5f, -1), vec3(7, 40, 1)};
  const DensityFn density = [cave, terrace](const vec3& p) {
    return -std::min({kLake.sdf(p), cave.sdf(p), terrace.sdf(p)});
  };
  VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fine());
  flow.setReservoir(lake(4));
  u32 calls = 0;
  flow.setRunoff([&](const d3&) -> std::optional<u32> {
    ++calls;
    return 9;
  });
  // Into the sealed cave, onto the terrace, and above the lake.
  const double inCave = flow.fill({-1, -1.5, -0.5}, {1, -1, 0.5});
  const double onTerrace = flow.fill({4.5, 4.5, -0.5}, {5.5, 5, 0.5});
  const double aboveLake = flow.fill({-0.5, 5, -0.5}, {0.5, 5.5, 0.5});
  double surface = 0, lakeWater = 0;
  for (int i = 0; i < 20; ++i) {
    flow.advance(5);
    for (const auto& [key, v] : flow.takeExchange()) (key == 9 ? surface : lakeWater) -= v;
    checkBalance(flow);
  }
  EXPECT_GT(calls, 0u);
  EXPECT_NEAR(surface, onTerrace, 0.02 * onTerrace) << "the terrace's water ran off";
  EXPECT_NEAR(lakeWater, aboveLake, 0.02 * aboveLake) << "the lake took what fell in";
  EXPECT_NEAR(flow.stored(), inCave, 0.02 * inCave) << "the cave kept its own";
}
