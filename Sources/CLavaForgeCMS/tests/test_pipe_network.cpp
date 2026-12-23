#include <gtest/gtest.h>

#include "voxel/cms/hybrid_water.hpp"
#include "voxel/cms/pipe_network.hpp"
#include "voxel/cms/water_pages.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>

namespace cms {
namespace {

// Flat horizontal floor at y = 0 (solid below y = 0, air above).
DensityFn flatFloor(float y0 = 0.0f) {
  return [y0](const vec3& p) -> float { return float(p.y) - y0; };
}

// Stepped terrain: walled upper basin at y = 10 for x in [1,7], z in [1,7]; lower basin at y = 0 for x >= 8.
DensityFn steppedCliff() {
  return [](const vec3& p) -> float {
    if (float(p.x) < 8.0f) {
      const bool inBasin = float(p.x) > 1.0f && float(p.x) < 7.0f && float(p.z) > 1.0f && float(p.z) < 7.0f;
      const float ground = inBasin ? 10.0f : 13.0f;
      return float(p.y) - ground;
    }
    return float(p.y) - 0.0f;
  };
}

TEST(CmsPipeNetwork, GravitySiphonAndExactConservation) {
  // Upper pool on plateau (x in [2, 6], y in [10, 12]) siphoning down to lower basin (x = 12, y = 0.5).
  HybridWater::Settings hs{};
  hs.spacing = 1.0;
  hs.scanMinY = -2.0;
  hs.scanMaxY = 16.0;
  auto dens = steppedCliff();
  HybridWater water(dens, hs, nullptr);

  const double added = water.fillBox({2.0, 10.0, 2.0}, {6.0, 12.0, 6.0});
  ASSERT_GT(added, 20.0);

  PipeNetwork net;
  std::vector<PipeNetwork::Node> nodes(2);
  nodes[0].id = 1;
  nodes[0].kind = PipeNetwork::NodeKind::Intake;
  nodes[0].pos = vec3(4.0f, 10.5f, 4.0f);
  nodes[1].id = 2;
  nodes[1].kind = PipeNetwork::NodeKind::Outlet;
  nodes[1].pos = vec3(12.0f, 2.0f, 4.0f); // open-air outlet 2m above lower basin!
  nodes[1].nozzleDir = vec3(1.0f, 0.0f, 0.0f);
  nodes[1].nozzleDiameter = 0.18;

  std::vector<PipeNetwork::Edge> edges(1);
  edges[0].id = 10;
  edges[0].u = 0;
  edges[0].v = 1;
  edges[0].kind = PipeNetwork::EdgeKind::Pipe;
  edges[0].length = 12.0;
  edges[0].diameter = 0.20;
  net.setTopology(nodes, edges);

  for (int t = 0; t < 40; ++t) {
    net.step(0.05, water, dens);
    water.advance(1);
  }

  // Water must have flowed out of the open-air outlet via a ballistic stream!
  EXPECT_GT(net.stats().activeStreams, 0u);
  ASSERT_FALSE(net.streams().empty());
  EXPECT_GT(net.streams()[0].points.size(), 2u);
  // Impact should be on or near the lower basin floor (y ~ 0).
  EXPECT_NEAR(net.streams()[0].impactPos.y, 0.0f, 0.8f);

  // Lower basin around impact point must now hold deposited water!
  double lowerSurf = 0.0;
  u64 lowerAvail = 0;
  bool isBnd = false;
  const vec3 imp = net.streams()[0].impactPos;
  EXPECT_TRUE(water.swe().queryWaterSurface3D(vec3(imp.x, 0.05f, imp.z), lowerSurf, lowerAvail, isBnd));
  EXPECT_GT(lowerAvail, 0u);

  // Exact 0-quanta conservation across SWE + MPM + Pipes!
  const u64 lhs = water.addedQuanta() + u64(std::max<i64>(0, water.exchangedQuanta()));
  const u64 rhs = water.storedQuanta() + water.pendingQuanta() + water.dispersedQuanta() + net.storedQuanta();
  EXPECT_EQ(lhs, rhs);
}

// A turbine in a dam between two basins: it passes what its head pushes, stops
// before it draws air, loses nothing, and on a river settles at passing just
// what comes, with the pool still up.
TEST(CmsPipeNetwork, ATurbinePassesWaterAsThePlanetPulls) {
  double flow[2];
  for (const int moon : {0, 1}) {
    HybridWater::Settings hs{};
    hs.scanMinY = -2.0;
    hs.scanMaxY = 16.0;
    hs.gravity = moon ? 1.62 : 9.81;
    HybridWater water([](const vec3& p) -> float {
      const float x = float(p.x), y = float(p.y), z = float(p.z);
      if (!(z > 0 && z < 40 && x > 0 && x < 100)) return y - 8;
      return x > 40 && x < 41 ? y - 6 : y;
    }, hs, nullptr);
    water.fillBox({0, 0, 0}, {40, 5, 40});
    PipeNetwork net;
    net.setGravity(hs.gravity);
    std::vector<PipeNetwork::Node> nodes(2);
    nodes[0].kind = PipeNetwork::NodeKind::Intake;
    nodes[1].kind = PipeNetwork::NodeKind::Outlet;
    nodes[0].pos = vec3(39.25f, 0.86f, 20.5f);
    nodes[1].pos = vec3(41.75f, 0.86f, 20.5f);
    nodes[1].nozzleDir = vec3(1, 0, 0);
    nodes[0].nozzleDiameter = nodes[1].nozzleDiameter = 1.32;
    std::vector<PipeNetwork::Edge> edges(1);
    edges[0].v = 1;
    edges[0].kind = PipeNetwork::EdgeKind::Turbine;
    net.setTopology(nodes, edges);
    for (int t = 0; t < 40; ++t) net.step(0.25, water, nullptr), water.advance(5);
    flow[moon] = net.edges()[0].flowM3s / std::sqrt(net.edges()[0].headM);
  }
  EXPECT_GT(flow[0], 0.5);
  EXPECT_NEAR(flow[1] / flow[0], std::sqrt(1.62 / 9.81), 0.02);
}

TEST(CmsPipeNetwork, ATurbineRunsOnItsHeadAndHoldsThePool) {
  for (const double river : {0.0, 0.8}) {
    HybridWater::Settings hs{};
    hs.scanMinY = -2.0;
    hs.scanMaxY = 16.0;
    // A trough 8 m wide with a dam a metre thick across it and a deep end.
    const DensityFn dens = [](const vec3& p) -> float {
      const float x = float(p.x), y = float(p.y), z = float(p.z);
      const bool in = z > 0 && z < 8 && x > 0 && x < 60;
      if (!in) return y - 8;
      if (x > 20 && x < 21) return y - 2;
      return y - (x > 24 ? -1.5f : 0.0f);
    };
    HybridWater water(dens, hs, nullptr);
    water.fillBox({0, 0, 0}, {20, 1.9, 8});
    const double pool = water.stored();
    PipeNetwork net;
    std::vector<PipeNetwork::Node> nodes(4);
    std::vector<PipeNetwork::Edge> edges(2);
    for (int lane = 0; lane < 2; ++lane) {
      auto &in = nodes[lane * 2], &out = nodes[lane * 2 + 1];
      in.kind = PipeNetwork::NodeKind::Intake;
      out.kind = PipeNetwork::NodeKind::Outlet;
      in.pos = vec3(19.25f, 0.86f, 3.5f + float(lane));
      out.pos = vec3(21.75f, 0.86f, 3.5f + float(lane));
      out.nozzleDir = vec3(1, 0, 0);
      in.nozzleDiameter = out.nozzleDiameter = 1.32;
      auto& e = edges[lane];
      e.id = 7 + lane;
      e.u = lane * 2;
      e.v = lane * 2 + 1;
      e.kind = PipeNetwork::EdgeKind::Turbine;
      e.share = 0.5;
    }
    net.setTopology(nodes, edges);
    if (river > 0) water.setSprings({{vec3(3, 0.5f, 4), river}});
    double most = 0, flow = 0, last = 0;
    const int seconds = river > 0 ? 400 : 120;
    for (int t = 0; t < seconds * 4; ++t) {
      net.step(0.25, water, dens);
      water.advance(5);
      flow = net.edges()[0].flowM3s + net.edges()[1].flowM3s;
      most = std::max(most, flow);
      if (t >= (seconds - 40) * 4) last += flow / 160;
    }
    double level = 0;
    u64 avail = 0;
    bool lake = false;
    ASSERT_TRUE(water.swe().queryWaterSurface3D(vec3(10.5f, 0.5f, 4.5f), level, avail, lake));
    std::printf("[turbine] river %.1f: %.2f m3/s at most, %.2f at the end, pool at %.2f m, head %.2f m, %.1f kW of water\n",
                river, most, last, level, net.edges()[0].headM, 9.81 * last * net.edges()[0].headM);
    EXPECT_GT(most, 1.2);
    EXPECT_LT(most, 3.0);
    EXPECT_NEAR(last, river, 0.05);
    EXPECT_GT(level, 1.45) << "the top of the bore is at 1.52";
    EXPECT_NEAR(water.stored() + water.pending(), water.added(), 1e-6 * pool);
    // Shut, it stops, and keeps on through other building.
    for (auto& e : edges) e.pumpEnabled = false;
    net.setTopology(nodes, edges);
    EXPECT_NEAR(net.edges()[0].flowM3s + net.edges()[1].flowM3s, flow, 1e-12);
    for (int t = 0; t < 40; ++t) net.step(0.25, water, dens), water.advance(5);
    EXPECT_EQ(net.edges()[0].flowM3s, 0.0);
  }
}

TEST(CmsPipeNetwork, UphillPumpAndValveClosureAndTankCheckpoint) {
  // Lower pool at y = 0..2, pumping UP to an elevated tank at y = 12..13.5!
  HybridWater::Settings hs{};
  hs.spacing = 1.0;
  hs.scanMinY = -2.0;
  hs.scanMaxY = 18.0;
  auto dens = flatFloor(0.0f);
  HybridWater water(dens, hs, nullptr);

  const double added = water.fillBox({2.0, 0.0, 2.0}, {6.0, 2.0, 6.0});
  ASSERT_GT(added, 20.0);

  PipeNetwork net;
  std::vector<PipeNetwork::Node> nodes(4);
  nodes[0].id = 1;
  nodes[0].kind = PipeNetwork::NodeKind::Intake;
  nodes[0].pos = vec3(4.0f, 0.5f, 4.0f);
  nodes[1].id = 2;
  nodes[1].kind = PipeNetwork::NodeKind::Junction;
  nodes[1].pos = vec3(4.0f, 1.0f, 5.0f);
  nodes[2].id = 3;
  nodes[2].kind = PipeNetwork::NodeKind::Junction;
  nodes[2].pos = vec3(4.0f, 12.0f, 5.0f);
  nodes[3].id = 4;
  nodes[3].kind = PipeNetwork::NodeKind::Tank;
  nodes[3].pos = vec3(4.0f, 12.0f, 6.0f);
  nodes[3].tankArea = 1.0;
  nodes[3].tankBaseElev = 12.0;
  nodes[3].tankTopElev = 13.5;
  nodes[3].capQ = u64(std::round(1.5 / PipeNetwork::kQuantum));

  std::vector<PipeNetwork::Edge> edges(3);
  // Edge 0: Intake -> Pump -> Junction 1 (30 m shutoff head easily overcomes 12 m lift)
  edges[0].id = 100;
  edges[0].u = 0;
  edges[0].v = 1;
  edges[0].kind = PipeNetwork::EdgeKind::Pump;
  edges[0].length = 1.0;
  edges[0].diameter = 0.20;
  edges[0].pumpEnabled = true;
  edges[0].pumpMaxHead = 30.0;
  edges[0].pumpMaxFlow = 1.2;

  // Edge 1: Valve between Junction 1 and Junction 2
  edges[1].id = 101;
  edges[1].u = 1;
  edges[1].v = 2;
  edges[1].kind = PipeNetwork::EdgeKind::Valve;
  edges[1].length = 11.0;
  edges[1].diameter = 0.20;
  edges[1].openFraction = 1.0;

  // Edge 2: Pipe from Junction 2 into elevated Tank
  edges[2].id = 102;
  edges[2].u = 2;
  edges[2].v = 3;
  edges[2].kind = PipeNetwork::EdgeKind::Pipe;
  edges[2].length = 1.0;
  edges[2].diameter = 0.20;

  net.setTopology(nodes, edges);

  // Pump for 20 ticks -> tank must fill significantly.
  for (int t = 0; t < 20; ++t) {
    net.step(0.05, water, dens);
  }
  const u64 filledQ = net.storedQuanta();
  EXPECT_GT(filledQ, u64(0.1 / PipeNetwork::kQuantum));

  // Close the valve -> flow must stop completely and tank volume stay constant.
  ASSERT_TRUE(net.setValveState(101, 0.0, false));
  for (int t = 0; t < 10; ++t) {
    net.step(0.05, water, dens);
  }
  EXPECT_EQ(net.storedQuanta(), filledQ);

  // Exact 0-quanta conservation before checkpoint.
  EXPECT_EQ(water.addedQuanta(), water.storedQuanta() + water.pendingQuanta() + net.storedQuanta());

  // Round-trip .water v2 checkpoint with kPipeState = 7!
  const auto tmpPath = (std::filesystem::temp_directory_path() / "lava_test_pipes_v2.water").string();
  const auto editsPath = (std::filesystem::temp_directory_path() / "lava_test_pipes_v2.cms").string();
  std::filesystem::remove(tmpPath);
  {
    std::ofstream f(editsPath, std::ios::binary);
    f << "dummy-terrain-checkpoint";
  }
  WaterPages archive;
  water.capture(archive);
  net.capture(archive);
  const u64 end = archive.commit(tmpPath, 0, editsPath);
  ASSERT_GT(end, 0u);

  const WaterPages reopened = WaterPages::open(tmpPath, end, editsPath);
  PipeNetwork restoredNet;
  restoredNet.setTopology(nodes, edges);
  restoredNet.restore(reopened);
  EXPECT_EQ(restoredNet.storedQuanta(), filledQ);
  std::filesystem::remove(tmpPath);
  std::filesystem::remove(editsPath);
}

} // namespace
} // namespace cms
