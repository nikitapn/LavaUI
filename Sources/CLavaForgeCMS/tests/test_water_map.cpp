// Where a planet holds standing water (voxel/cms/water_map.cpp).

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <optional>

#include <gtest/gtest.h>

#include "lava_forge_cms.h"
#include "voxel/cms/water_map.hpp"

#include <cstring>
#include <unistd.h>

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

// The flood's ground over the same terrain, 1 km datum, with `edit` giving
// a column's new height where it returns one.
WaterGround edited(u32 cells, const std::function<std::optional<double>(const vec3&)>& edit) {
  WaterGround ground(cells, 1000, [cells](u32 face, u32 i, u32 j) {
    return terrain(PlanetAsset::direction(face, 2.0 * i / cells - 1, 2.0 * j / cells - 1));
  });
  const WaterGround& base = ground;
  std::vector<std::pair<size_t, float>> deltas;
  ground.columnsThrough(vec3(-2000.0f), vec3(2000.0f), [&](size_t slot, const vec3& d) {
    if (const auto h = edit(d)) deltas.emplace_back(slot, float(*h) - base.base(slot));
  });
  for (const auto& [slot, delta] : deltas) ground.setDelta(slot, delta);
  return ground;
}

float angle(const vec3& a, const vec3& b) {
  return std::acos(std::clamp(float(hlslpp::dot(a, b)), -1.0f, 1.0f));
}

// A trench from the crater's middle out past its rim, its floor at 50 m.
std::optional<double> trench(const vec3& d) {
  const vec3 out = dir(0, 0, 1);
  const vec3 normal = hlslpp::normalize(hlslpp::cross(kCrater, out));
  if (angle(d, kCrater) < 0.32f && std::abs(float(hlslpp::dot(d, normal))) < 0.03f &&
      float(hlslpp::dot(d, out)) > float(hlslpp::dot(kCrater, out)))
    return 50.0;
  return std::nullopt;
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
  const auto rgba = changeWater(nullptr, 1, map, {}).rgba();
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
  const LakeMesh lake = lakeSurfaces(changeWater(nullptr, 1, map, {}), radius);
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

TEST(CmsWaterMap, APitDugInDryLandStaysDryEvenBelowSeaLevel) {
  const vec3 site = dir(0, 1, 1);
  const WaterMap map = flood(edited(128, [&](const vec3& d) -> std::optional<double> {
    if (angle(d, site) < 0.05f) return -50.0;
    return std::nullopt;
  }), 0);
  EXPECT_EQ(map.sample(site), WaterMap::kDry);
  EXPECT_NEAR(map.sample(kCrater), 160.0f, 0.01f) << "the lake is untouched";
}

TEST(CmsWaterMap, ATrenchThroughTheRimLowersTheLake) {
  // From the crater's middle out past its rim, 50 m deep: the lake now
  // spills over the land beyond, at 100 m.
  const WaterMap map = flood(edited(128, trench), 0);
  EXPECT_NEAR(map.sample(kCrater), 100.0f, 0.01f);
  EXPECT_EQ(map.sample(dir(0, 1, 1)), WaterMap::kDry) << "the land beyond stays dry";
}

TEST(CmsWaterMap, AChannelFromTheShoreLetsTheSeaIn) {
  // From the sea (south of 30° S) north into land at 100 m, 10 m below sea
  // level: the sea fills it. A pit beside it, as deep but closed, stays dry.
  const vec3 pit = dir(0.3, -0.35, 1);
  const WaterMap map = flood(edited(128, [&](const vec3& d) -> std::optional<double> {
    if (std::abs(float(d.x)) < 0.03f && float(d.z) > 0 && float(d.y) > -0.6f && float(d.y) < -0.2f)
      return -10.0;
    if (angle(d, pit) < 0.04f) return -10.0;
    return std::nullopt;
  }), 0);
  EXPECT_EQ(map.sample(dir(0, -0.3, 1)), 0.0f) << "the channel is sea";
  EXPECT_EQ(map.sample(pit), WaterMap::kDry);
}

TEST(CmsWaterMap, ColumnsThroughABoxOnASeamAreOnBothFaces) {
  const WaterGround ground(256, 1000, [](u32, u32, u32) { return 0.0; });
  const vec3 site = dir(1, 1, 0.3) * 1000.0f;
  size_t perFace[6] = {};
  float widest = 0;
  ground.columnsThrough(site - vec3(8.0f), site + vec3(8.0f), [&](size_t slot, const vec3& d) {
    ++perFace[slot / (257 * 257)];
    widest = std::max(widest, angle(d, kCrater));
  });
  EXPECT_GT(perFace[0], 0u);
  EXPECT_GT(perFace[2], 0u);
  EXPECT_EQ(perFace[1] + perFace[3] + perFace[4] + perFace[5], 0u);
  // The box spans about 0.016 rad seen from the centre; a lattice step is
  // under 0.01 here, so the columns found reach no further than both.
  EXPECT_LT(widest, 0.035f);
}

TEST(CmsWaterMap, GroundFollowsAVolumesEditsAndUndo) {
  char path[] = "/tmp/lava-water-test-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  PlanetAsset::bake(path, 1000, 1, terrain);
  char error[256]{};
  LFCmsPlanet* planet = lf_cms_planet_load(path, error, sizeof error);
  ASSERT_TRUE(planet) << error;
  LFCmsVolume* volume = lf_cms_create();
  lf_cms_set_async(volume, 0);
  // A distant, coarse view: without one the volume keeps its uniform cut
  // and meshes the whole planet at full depth, gigabytes for a 1 km world.
  ASSERT_EQ(lf_cms_generate_sources(volume, planet, nullptr, 2048, 10, 0, 8192, 0, 480, 32,
                                    nullptr, error, sizeof error), 0) << error;
  LFCmsGround* ground = lf_cms_planet_ground(planet, 1, error, sizeof error);
  ASSERT_TRUE(ground) << error;

  const auto lakeLevel = [&] {
    LFCmsWater* water = lf_cms_ground_water(ground, 0, nullptr, 1, error, sizeof error);
    EXPECT_TRUE(water) << error;
    WaterMap map;
    const u8* atlas = lf_cms_water_atlas(water, &map.cells, nullptr);
    map.level.resize(size_t(6) * map.cells * map.cells);
    for (u32 j = 0; j < map.cells; ++j)
      for (u32 face = 0; face < 6; ++face)
        for (u32 i = 0; i < map.cells; ++i)
          std::memcpy(&map.level[(size_t(face) * map.cells + j) * map.cells + i],
                      atlas + ((size_t(j) * 6 * map.cells) + size_t(face) * map.cells + i) * 4, 4);
    lf_cms_water_destroy(water);
    return map.sample(kCrater);
  };
  EXPECT_EQ(lf_cms_ground_follow(ground, volume), 0) << "nothing edited yet";
  EXPECT_NEAR(lakeLevel(), 160.0f, 0.5f);

  // A trench of spheres from the crater's middle out past its rim, open to
  // the sky above the rim (a buried tunnel would not count) with its floor
  // 30 m above the datum: the lake spills over the land at 100 m.
  const vec3 out = dir(0, 0, 1);
  const vec3 tangent = hlslpp::normalize(out - kCrater * hlslpp::dot(out, kCrater));
  u32 strokes = 0;
  for (float a = 0; a <= 0.32f; a += 0.015f, ++strokes) {
    const vec3 p = (kCrater * std::cos(a) + tangent * std::sin(a)) * 1120.0f;
    lf_cms_apply_sphere(volume, p.x, p.y, p.z, 90, 0, 0, 0);
  }
  EXPECT_EQ(lf_cms_ground_follow(ground, volume), 1);
  EXPECT_EQ(lf_cms_ground_follow(ground, volume), 0) << "read once";
  EXPECT_NEAR(lakeLevel(), 100.0f, 0.5f);

  for (u32 k = 0; k < strokes; ++k) lf_cms_undo(volume);
  EXPECT_EQ(lf_cms_ground_follow(ground, volume), 1);
  EXPECT_NEAR(lakeLevel(), 160.0f, 0.5f) << "the rim is back";

  lf_cms_ground_destroy(ground);
  lf_cms_destroy(volume);
  lf_cms_planet_destroy(planet);
  std::remove(path);
}

TEST(CmsWaterMap, ALakeDrainsOverTime) {
  // The trench lowers the lake from 160 to 100, easing in a straight line
  // of progress (the engine eases progress itself).
  const WaterGround before = edited(128, [](const vec3&) { return std::nullopt; });
  const WaterGround after = edited(128, trench);
  const WaterChange settled = changeWater(nullptr, 1, flood(before, 0), cellBeds(before));
  ASSERT_TRUE(settled.settled());
  const WaterChange drain = changeWater(&settled, 1, flood(after, 0), cellBeds(after));
  ASSERT_FALSE(drain.settled());
  EXPECT_GT(drain.seconds, 1.5f);
  EXPECT_LE(drain.seconds, 20.0f);
  WaterMap probe;
  probe.cells = drain.cells;
  const size_t middle = probe.cell(kCrater);
  EXPECT_EQ(drain.shown(middle, 0), 160.0f);
  EXPECT_EQ(drain.shown(middle, 0.5f), 130.0f);
  EXPECT_EQ(drain.shown(middle, 1), 100.0f);
}

TEST(CmsWaterMap, ALakeCutToTheSeaSinksIntoItsBed) {
  // A channel 10 m below sea level from the crater to the south pole: the
  // lake runs out, and its floor at 20 m is dry ground again.
  const vec3 south = dir(0, -1, 0);
  const float arc = angle(kCrater, south);
  const vec3 normal = hlslpp::normalize(hlslpp::cross(kCrater, south));
  const WaterGround before = edited(128, [](const vec3&) { return std::nullopt; });
  const WaterGround after = edited(128, [&](const vec3& d) -> std::optional<double> {
    if (std::abs(float(hlslpp::dot(d, normal))) < 0.03f && angle(d, kCrater) + angle(d, south) < arc + 0.01f)
      return -10.0;
    return std::nullopt;
  });
  const WaterChange settled = changeWater(nullptr, 1, flood(before, 0), cellBeds(before));
  const WaterChange drain = changeWater(&settled, 1, flood(after, 0), cellBeds(after));
  ASSERT_FALSE(drain.settled());
  EXPECT_NEAR(drain.seconds, 1.5f * std::sqrt(160.0f), 1e-3f) << "the channel's 160 m fall is the largest";

  // Off the channel, inside the crater.
  WaterMap probe;
  probe.cells = drain.cells;
  const size_t c = probe.cell(hlslpp::normalize(kCrater + normal * 0.08f));
  ASSERT_EQ(drain.from[c], 160.0f);
  ASSERT_EQ(drain.to[c], WaterMap::kDry);
  ASSERT_EQ(drain.bed[c], 20.0f);
  EXPECT_EQ(drain.shown(c, 0.5f), 90.0f);
  EXPECT_EQ(drain.shown(c, 1), WaterMap::kDry);
  EXPECT_EQ(drain.shown(probe.cell(kCrater), 1), 0.0f) << "the channel is sea";

  // The atlas has both layers, the dry end as its bed less the bias.
  const auto rgba = drain.rgba();
  const u32 n = drain.cells;
  ASSERT_EQ(rgba.size(), size_t(6) * n * n * 2 * 4);
  const u32 face = u32(c / (size_t(n) * n)), j = u32(c / n % n), i = u32(c % n);
  float to, from;
  std::memcpy(&to, &rgba[((size_t(j) * 6 * n) + face * n + i) * 4], 4);
  std::memcpy(&from, &rgba[((size_t(n + j) * 6 * n) + face * n + i) * 4], 4);
  EXPECT_EQ(to, 20.0f - WaterChange::kBedBias);
  EXPECT_EQ(from, 160.0f);

  // Its quads settle on the bed and start 140 m above it.
  const LakeMesh lakes = lakeSurfaces(drain, 1000);
  EXPECT_TRUE(std::any_of(lakes.lift.begin(), lakes.lift.end(), [](float l) { return l == 140.0f; }));
}

TEST(CmsWaterMap, AChangeInterruptedStartsFromWhatIsShown) {
  const WaterGround before = edited(128, [](const vec3&) { return std::nullopt; });
  const WaterGround after = edited(128, trench);
  const WaterChange settled = changeWater(nullptr, 1, flood(before, 0), cellBeds(before));
  const WaterChange drain = changeWater(&settled, 1, flood(after, 0), cellBeds(after));
  // Halfway down, the trench is filled again: the lake rises from 130.
  const WaterChange refill = changeWater(&drain, 0.5f, flood(before, 0), cellBeds(before));
  WaterMap probe;
  probe.cells = refill.cells;
  EXPECT_EQ(refill.shown(probe.cell(kCrater), 0), 130.0f);
  EXPECT_EQ(refill.shown(probe.cell(kCrater), 1), 160.0f);
  EXPECT_LT(refill.seconds, drain.seconds);
  // Nothing changing settles at once.
  EXPECT_TRUE(changeWater(&settled, 1, flood(before, 0), cellBeds(before)).settled());
}
