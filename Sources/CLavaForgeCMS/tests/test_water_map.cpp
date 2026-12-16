// Where a planet holds standing water (voxel/cms/water_map.cpp).

#include <algorithm>
#include <bit>
#include <cmath>

#include <gtest/gtest.h>

#include "voxel/cms/water_map.hpp"

using namespace cms;

namespace {

vec3 dir(double x, double y, double z) {
  const double l = std::sqrt(x * x + y * y + z * z);
  return vec3(float(x / l), float(y / l), float(z / l));
}

// Land at 100 m; a sea floor at -50 m south of 30° S; a crater on the seam
// between the +X and +Y faces, its floor at 20 m inside a rim at 160 m.
const vec3 kCrater = dir(1, 1, 0.3);

double terrain(const PlanetAsset::Direction& d) {
  const vec3 v = dir(d[0], d[1], d[2]);
  if (v.y < -0.5f) return -50;
  const double angle = std::acos(std::clamp(double(hlslpp::dot(v, kCrater)), -1.0, 1.0));
  if (angle < 0.15) return 20;
  if (angle < 0.25) return 160;
  return 100;
}

WaterMap flood(u32 cells, double seaLevel) {
  return floodLattice(cells, seaLevel, [cells](u32 face, u32 i, u32 j) {
    return terrain(PlanetAsset::direction(face, 2.0 * i / cells - 1, 2.0 * j / cells - 1));
  });
}

} // namespace

TEST(CmsWaterMap, SeaFillsBelowSeaLevelAndLakesFillToTheirSpill) {
  const WaterMap map = flood(128, 0);
  EXPECT_EQ(map.sample(dir(0.2, -1, 0.1)), 0.0f) << "sea";
  EXPECT_EQ(map.sample(dir(0, 1, 1)), WaterMap::kDry) << "dry land";
  // The crater holds a lake up to its rim, on both faces of the seam.
  const float onX = map.sample(dir(1, 0.9, 0.3));
  const float onY = map.sample(dir(0.9, 1, 0.3));
  EXPECT_NEAR(onX, 160.0f, 0.01f);
  EXPECT_NEAR(onY, 160.0f, 0.01f);
  EXPECT_NEAR(map.sample(kCrater), 160.0f, 0.01f) << "on the seam itself";
}

TEST(CmsWaterMap, RaisingTheSeaDrownsTheLand) {
  const WaterMap map = flood(64, 120);
  EXPECT_EQ(map.sample(dir(0, 1, 1)), 120.0f) << "land at 100 m is under a 120 m sea";
  // As level 1 erosion counts it, ground below sea level is sea even inside
  // the crater's rim; the rim itself stands above the water.
  EXPECT_EQ(map.sample(kCrater), 120.0f);
}

TEST(CmsWaterMap, ADryPlanetDrainsToItsLowestPoint) {
  // No vertex at or below sea level: depressions still fill, open ground
  // stays dry, as erosion's drain() treats a planet without an ocean.
  const WaterMap map = flood(64, -1000);
  EXPECT_EQ(map.sample(dir(0.2, -1, 0.1)), WaterMap::kDry);
  EXPECT_NEAR(map.sample(kCrater), 160.0f, 0.01f);
}

TEST(CmsWaterMap, AtlasHoldsTheLevelsBits) {
  const WaterMap map = flood(32, 0);
  const auto rgba = map.rgba();
  ASSERT_EQ(rgba.size(), size_t(6) * 32 * 32 * 4);
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j < 32; j += 7)
      for (u32 i = 0; i < 32; i += 5) {
        const u8* t = &rgba[(size_t(j) * 6 * 32 + face * 32 + i) * 4];
        const u32 bits = u32(t[0]) | u32(t[1]) << 8 | u32(t[2]) << 16 | u32(t[3]) << 24;
        EXPECT_EQ(bits, std::bit_cast<u32>(map.at(face, i, j)));
      }
}

TEST(CmsWaterMap, LakeSurfacesStandFlatAtTheirLevelAcrossTheSeam) {
  const double radius = 1000;
  const WaterMap map = flood(128, 0);
  const LakeMesh lake = lakeSurfaces(map, radius);
  ASSERT_FALSE(lake.indices.empty()) << "the crater's lake";
  ASSERT_EQ(lake.indices.size() % 6, 0u);
  // Only the crater's lake: the sea is the ocean's.
  for (size_t v = 0; v < lake.positions.size(); ++v) {
    const vec3 p = lake.positions[v];
    EXPECT_NEAR(double(hlslpp::length(p)), radius + 160, 1e-3);
    EXPECT_GT(float(hlslpp::dot(lake.normals[v], kCrater)), 0.9f);
  }
  // Every triangle faces up, and the two faces either side of the seam
  // share corners: no crack runs through the lake.
  std::vector<u8> faces(lake.positions.size(), 0);
  for (size_t t = 0; t < lake.indices.size(); t += 3) {
    const vec3 a = lake.positions[lake.indices[t]];
    const vec3 b = lake.positions[lake.indices[t + 1]];
    const vec3 c = lake.positions[lake.indices[t + 2]];
    EXPECT_GT(float(hlslpp::dot(hlslpp::cross(b - a, c - a), a)), 0.0f);
    const vec3 m = (a + b + c) / 3.0f;
    const u8 face = std::abs(float(m.x)) > std::abs(float(m.y)) ? 1 : 2;
    for (u32 k = 0; k < 3; ++k) faces[lake.indices[t + k]] |= face;
  }
  EXPECT_TRUE(std::count(faces.begin(), faces.end(), u8(3)) > 0) << "corners shared across the seam";
  EXPECT_LT(lake.positions.size(), lake.indices.size() / 6 * 2) << "a lake's cells share corners";
}
