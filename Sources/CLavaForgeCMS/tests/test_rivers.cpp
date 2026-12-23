#include "voxel/cms/erosion_refine.hpp"
#include "voxel/cms/rivers.hpp"
#include "voxel/cms/water_map.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <gtest/gtest.h>
#include <unistd.h>

using namespace cms;

namespace {
// A small eroded planet, baked as planet_bake --erode does.
struct Baked {
  std::string path = std::filesystem::temp_directory_path() / ("rivers_" + std::to_string(getpid()) + ".planet");
  erosion::SphereGrid grid{PlanetAsset::cells << 1, 4000};
  erosion::Result result;
  erosion::Params params;
  Baked() {
    params.steps = 60;
    result = erosion::erode(grid, erosion::synthetic(grid, params), params);
    const auto flow = erosion::flowOf(grid, erosion::snapshot(grid, params, result), 1);
    PlanetAsset::bake(path, grid.radius(), 1, [&](PlanetAsset::Direction d) { return grid.sample(result.elevation, d); },
                      std::cref(flow));
  }
  ~Baked() { std::filesystem::remove(path); }
};
const Baked& baked() {
  static const Baked b;
  return b;
}
constexpr double kMinArea = 1e5;
const RiverNetwork& network() {
  static const RiverNetwork n(PlanetAsset(baked().path), 0, kMinArea);
  return n;
}
} // namespace

// The routes found from the river vertices alone are the baker's.
TEST(CmsRivers, EveryRiverIsFoundAndGrowsDownToTheSea) {
  const auto& b = baked();
  u32 expected = 0;
  for (u32 v = 0; v < b.grid.size(); ++v)
    // Clear of the threshold by more than the stored area's rounding.
    expected += b.result.elevation[v] > 0 && b.result.drainage.area[v] > 1.1 * kMinArea;
  const auto& nodes = network().nodes();
  u32 rivers = 0, shrinking = 0;
  for (u32 v = 0; v < nodes.size(); ++v) {
    if (nodes[v].downstream == RiverNetwork::none) {
      EXPECT_LE(nodes[v].bed, 0) << "a river ends on land";
      continue;
    }
    ++rivers;
    ASSERT_LT(nodes[v].downstream, v) << "downstream first";
    const auto& to = nodes[nodes[v].downstream];
    if (to.downstream != RiverNetwork::none) shrinking += to.area < 0.85f * nodes[v].area;
  }
  EXPECT_GT(expected, 1000u);
  EXPECT_GE(rivers, expected);
  EXPECT_EQ(shrinking, 0u);
}

// Ground the bake had above the sea can be below this one: rivers end there.
TEST(CmsRivers, AHigherSeaCutsRiversShort) {
  const auto& b = baked();
  const double sea = 40;
  u32 expected = 0;
  for (u32 v = 0; v < b.grid.size(); ++v)
    expected += b.result.elevation[v] > sea + 0.1 && b.result.drainage.area[v] > 1.1 * kMinArea;
  u32 rivers = 0;
  const RiverNetwork n(PlanetAsset(b.path), sea, kMinArea);
  for (const auto& node : n.nodes()) {
    if (node.downstream == RiverNetwork::none) {
      EXPECT_LE(node.bed, sea);
    } else {
      ++rivers;
    }
  }
  EXPECT_GT(expected, 100u);
  EXPECT_GE(rivers, expected);
}

TEST(CmsRivers, WaterNeverRunsUphillOrHangsInTheAir) {
  const auto& n = network();
  for (const auto& reach : n.reaches())
    for (u32 i = 0; i < reach.count; ++i) {
      const auto& s = n.sections()[reach.first + i];
      ASSERT_TRUE(std::isfinite(s.level));
      if (i) {
        ASSERT_LE(s.level, n.sections()[reach.first + i - 1].level);
      }
      bool wet = false;
      for (u32 k = 0; k < RiverNetwork::samples; ++k) {
        const float h = RiverNetwork::surface(s, k);
        ASSERT_LE(h, s.level);
        wet |= h > s.ground[k];
      }
      // At either end the water meets the ground or a bank.
      for (const u32 k : {0u, RiverNetwork::samples - 1}) ASSERT_LE(RiverNetwork::surface(s, k), s.ground[k] + 1e-3f);
      EXPECT_TRUE(wet || i + 1 == reach.count) << "a dry section";
    }
}

TEST(CmsRivers, MeshHoldsWhatIsNear) {
  const auto& n = network();
  const auto& s = n.sections()[n.reaches()[0].first];
  const vec3 eye = vec3(float(s.direction[0]), float(s.direction[1]), float(s.direction[2])) * 4100.0f;
  const auto near = n.mesh(eye, 500), all = n.mesh(eye, 1e6);
  ASSERT_FALSE(near.indices.empty());
  EXPECT_LT(near.indices.size(), all.indices.size() / 10);
  EXPECT_EQ(all.vertices.size(), n.sections().size() * RiverNetwork::samples);
  for (const u32 i : near.indices) ASSERT_LT(i, near.vertices.size());
}

TEST(CmsRivers, WaderFindsTheWaterThatIsDrawn) {
  const auto& n = network();
  const double radius = n.radius();
  u32 asked = 0, found = 0;
  for (const auto& r : n.reaches())
    for (u32 i = 1; i + 2 < r.count; i += 7) {
      const auto& s = n.sections()[r.first + i];
      const u32 mid = RiverNetwork::samples / 2;
      const double height = radius + s.ground[mid] + 0.1;
      const vec3 feet(float(s.direction[0] * height), float(s.direction[1] * height), float(s.direction[2] * height));
      if (RiverNetwork::surface(s, mid) < s.ground[mid] + 0.15f) continue;
      ++asked;
      const auto w = n.at(feet);
      if (!w) continue;
      ++found;
      EXPECT_GE(w->surface, RiverNetwork::surface(s, mid) - 0.1f);
      EXPECT_GT(float(hlslpp::length(w->velocity)), 0.2f);
      EXPECT_FALSE(n.at(feet * float((height + 60) / height))) << "far above it";
    }
  EXPECT_GT(asked, 100u);
  EXPECT_GE(found, asked * 95 / 100);
  // What the flood simulates is not here as well.
  const auto& r = n.reaches()[0];
  const auto& s = n.sections()[r.first + r.count / 2];
  RiverChanges live;
  for (u32 k = 0; k < n.reaches().size(); ++k) live.hidden.push_back({k, 0, n.reaches()[k].count});
  EXPECT_FALSE(n.at(vec3(float(s.direction[0] * radius), float(s.direction[1] * radius), float(s.direction[2] * radius)), live));
}

TEST(CmsRivers, APlanetWithoutChannelsHasNone) {
  const std::string path = baked().path + ".dry";
  PlanetAsset::bake(path, 4000, 0, PlanetAsset::synthetic);
  EXPECT_TRUE(RiverNetwork(PlanetAsset(path), 0).nodes().empty());
  std::filesystem::remove(path);
}

// Dips in a channel are the river's to draw, whatever the water map's coarse
// lattice makes of them; a real lake stays.
TEST(CmsRivers, SmallLakesStartEmpty) {
  const u32 n = 64;
  WaterGround ground(n, 4000, [&](u32 face, u32 i, u32 j) {
    if (face == 0 && i == 32 && j == 32) return 90.0; // one vertex
    if (face == 5) return -10.0;
    return face == 2 && i > 20 && i < 40 && j > 20 && j < 40 ? 80.0 : 100.0;
  });
  const auto wet = [&](const WaterMap& map, u32 face) { return map.at(face, 32, 32) != WaterMap::kDry; };
  const auto all = settleWater(ground, 0);
  EXPECT_TRUE(wet(all.map, 0) && wet(all.map, 2));
  ground.smallestLake = 1e5;
  const auto large = settleWater(ground, 0);
  EXPECT_FALSE(wet(large.map, 0));
  EXPECT_TRUE(wet(large.map, 2));
  EXPECT_LT(large.state.initial, all.state.initial);
  EXPECT_NEAR(large.state.error(), 0, 1e-6);
}
