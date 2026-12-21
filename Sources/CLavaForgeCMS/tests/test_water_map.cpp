// Where a planet holds standing water (voxel/cms/water_map.cpp).

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <optional>
#include <random>

#include <gtest/gtest.h>

#include "headless_gpu.hpp"
#include "lava_forge_cms.h"
#include "voxel/cms/water_map.hpp"

#include <cstring>
#include <unistd.h>
#include <chrono>
#include <thread>

using namespace cms;

namespace {

// lf_cms_ground_follow measures columns on a job and answers -1 until its
// result is applied: poll as the engine does every frame.
int32_t follow(LFCmsGround* ground, LFCmsVolume* volume) {
  for (int k = 0; k < 6000; ++k) {
    const int32_t result = lf_cms_ground_follow(ground, volume);
    if (result != -1) return result;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return -1;
}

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

// A box more than a planet's radius across, over the middle of +X,
// straddles the planes through the centre that bound ±Y and ±Z and comes
// within their faces' reach. Only its part in front of each plane can
// reach a face: a strip along the seam with +X, not the whole face.
TEST(CmsWaterMap, ColumnsThroughAHugeBoxTakeOnlyTheStripsItReaches) {
  const WaterGround ground(256, 1000, [](u32, u32, u32) { return 0.0; });
  const vec3 site(1000.0f, 0.0f, 0.0f);
  size_t perFace[6] = {};
  ground.columnsThrough(site - vec3(600.0f), site + vec3(600.0f), [&](size_t slot, const vec3&) {
    ++perFace[slot / (257 * 257)];
  });
  EXPECT_GT(perFace[0], 0u);
  EXPECT_EQ(perFace[1], 0u) << "-X is behind the box";
  // Within +Y, x / y >= 400 / 600 keeps j above (2/3 + 1) / 2 of the face.
  for (u32 face = 2; face < 6; ++face) {
    EXPECT_GT(perFace[face], 0u) << face;
    EXPECT_LT(perFace[face], size_t(257 * 257) / 5) << face;
  }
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
    LFCmsWater* water = lf_cms_ground_water(ground, 0, nullptr, 1, 0, nullptr, nullptr, 0, error, sizeof error);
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
  EXPECT_EQ(follow(ground, volume), 0) << "nothing edited yet";
  EXPECT_NEAR(lakeLevel(), 160.0f, 0.5f);
  auto* initial = lf_cms_ground_water(ground, 0, nullptr, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(initial) << error;
  lf_cms_water_trim(initial);
  auto* still = lf_cms_ground_flow(ground, 0, nullptr, 4, error, sizeof error);
  ASSERT_TRUE(still) << error;
  EXPECT_FALSE(lf_cms_water_moving(still));
  EXPECT_NEAR(lf_cms_water_stats(still).stored, lf_cms_water_stats(initial).stored, 1e-6);
  lf_cms_water_trim(still);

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
  EXPECT_EQ(follow(ground, volume), 1);
  EXPECT_EQ(follow(ground, volume), 0) << "read once";
  EXPECT_NEAR(lakeLevel(), 100.0f, 0.5f);
  auto* draining = lf_cms_ground_water(ground, 0, initial, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(draining) << error;
  lf_cms_water_destroy(initial);
  lf_cms_water_trim(draining);
  const auto drained = lf_cms_water_stats(draining);
  EXPECT_GT(drained.ocean_out, 0);
  EXPECT_GT(drained.stored, 0);
  EXPECT_NEAR(drained.error, 0, 1e-6);
  EXPECT_GT(lf_cms_water_seconds(draining), 0);

  // In W2, the trench receives water over successive snapshots. An
  // unaccepted job leaves its predecessor unchanged and usable for retry.
  auto* opened = lf_cms_ground_flow(ground, 0, still, 0, error, sizeof error);
  ASSERT_TRUE(opened) << error;
  EXPECT_TRUE(lf_cms_water_moving(opened));
  EXPECT_FALSE(lf_cms_water_moving(still));
  lf_cms_water_destroy(still);
  lf_cms_water_trim(opened);
  auto* front = lf_cms_ground_flow(ground, 0, opened, 4, error, sizeof error);
  ASSERT_TRUE(front) << error;
  const auto active = lf_cms_water_stats(front);
  EXPECT_TRUE(lf_cms_water_moving(front));
  EXPECT_EQ(active.ocean_out, 0);
  EXPECT_NEAR(active.stored, drained.initial, 1e-6);
  EXPECT_NEAR(active.error, 0, 1e-6);
  u32 cells = 0, layers = 0;
  EXPECT_NE(lf_cms_water_atlas(front, &cells, &layers), nullptr);
  EXPECT_EQ(cells, 128u);
  EXPECT_EQ(layers, 2u) << "the levels, then the beds";
  lf_cms_water_destroy(front);
  lf_cms_water_destroy(opened);

  for (u32 k = 0; k < strokes; ++k) lf_cms_undo(volume);
  EXPECT_EQ(follow(ground, volume), 1);
  EXPECT_NEAR(lakeLevel(), 160.0f, 0.5f) << "the rim is back";

  // Undo restores the rim and displaces any water left in the trench.
  // The result must be independent of how far the animation progressed.
  auto* restored = lf_cms_ground_water(ground, 0, draining, 0, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(restored) << error;
  const auto stats = lf_cms_water_stats(restored);
  auto* settled = lf_cms_ground_water(ground, 0, draining, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(settled) << error;
  EXPECT_DOUBLE_EQ(stats.stored, lf_cms_water_stats(settled).stored);
  EXPECT_DOUBLE_EQ(stats.ocean_out, lf_cms_water_stats(settled).ocean_out);
  EXPECT_LE(stats.stored, drained.stored + 1e-6);
  EXPECT_GT(stats.stored, 0);
  EXPECT_NEAR(stats.error, 0, 1e-6);
  lf_cms_water_destroy(settled);
  lf_cms_water_destroy(draining);
  lf_cms_water_destroy(restored);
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

// Beside a flood (LF_CMS_WATER_WET_AT_ONCE), the trench the lake runs into
// stands at the new level from the start: the flood holds it full as lake
// water and draws none of it, so rising from the bed showed its ground dry.
// The lake's own fall still eases.
TEST(CmsWaterMap, BesideAFloodNewlyWetCellsStandAtTheirLevelAtOnce) {
  const WaterGround before = edited(128, [](const vec3&) { return std::nullopt; });
  const WaterGround after = edited(128, trench);
  const WaterChange settled = changeWater(nullptr, 1, flood(before, 0), cellBeds(before));
  const vec3 out = dir(0, 0, 1);
  const vec3 along = hlslpp::normalize(out - kCrater * hlslpp::dot(out, kCrater));
  const vec3 inTrench = hlslpp::normalize(kCrater * std::cos(0.29f) + along * std::sin(0.29f));
  WaterMap probe;
  probe.cells = settled.cells;
  const size_t cell = probe.cell(inTrench), middle = probe.cell(kCrater);
  ASSERT_EQ(settled.to[cell], WaterMap::kDry) << "dry land before the trench";

  const WaterChange rising = changeWater(&settled, 1, flood(after, 0), cellBeds(after));
  const WaterChange atOnce = changeWater(&settled, 1, flood(after, 0), cellBeds(after), false);
  ASSERT_EQ(atOnce.to[cell], 100.0f);
  EXPECT_LT(rising.shown(cell, 0), 100.0f) << "rises from the trench's floor";
  EXPECT_EQ(atOnce.shown(cell, 0), 100.0f);
  EXPECT_EQ(atOnce.shown(middle, 0), 160.0f);
  EXPECT_EQ(atOnce.shown(middle, 0.5f), 130.0f);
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

  // The atlas has both layers, the dry end as its bed less the bias, then
  // the beds themselves.
  const auto rgba = drain.rgba();
  const u32 n = drain.cells;
  ASSERT_EQ(drain.layers(), 3u);
  ASSERT_EQ(rgba.size(), size_t(6) * n * n * 3 * 4);
  const u32 face = u32(c / (size_t(n) * n)), j = u32(c / n % n), i = u32(c % n);
  float to, from, bed;
  std::memcpy(&to, &rgba[((size_t(j) * 6 * n) + face * n + i) * 4], 4);
  std::memcpy(&from, &rgba[((size_t(n + j) * 6 * n) + face * n + i) * 4], 4);
  std::memcpy(&bed, &rgba[((size_t(2 * n + j) * 6 * n) + face * n + i) * 4], 4);
  EXPECT_EQ(to, 20.0f - WaterChange::kBedBias);
  EXPECT_EQ(from, 160.0f);
  EXPECT_EQ(bed, 20.0f);

  // Its quads settle on the bed and start 140 m above it.
  const LakeMesh lakes = lakeSurfaces(drain, 1000);
  EXPECT_TRUE(std::any_of(lakes.lift.begin(), lakes.lift.end(), [](float l) { return l == 140.0f; }));
}

namespace {
// The settled level at `direction` in the water's atlas (its first rows).
float atlasLevel(LFCmsWater* water, const vec3& direction) {
  uint32_t cells = 0, layers = 0;
  const u8* atlas = lf_cms_water_atlas(water, &cells, &layers);
  WaterMap map;
  map.cells = cells;
  const size_t c = map.cell(direction);
  const u32 face = u32(c / (size_t(cells) * cells)), j = u32(c / cells % cells), i = u32(c % cells);
  float level;
  std::memcpy(&level, atlas + (size_t(j) * 6 * cells + face * cells + i) * 4, 4);
  return level;
}
} // namespace

// The engine solves the lakes again only once trades move a level by
// sight (lf_cms_water_drift): a flood lapping at a shore trades in and out
// every step, and counted by the cubic metre it re-solved the whole map
// every two seconds while it was awake.
TEST(CmsWaterMap, TradesInAndOutOfALakeCancelInItsDrift) {
  char path[] = "/tmp/lava-water-test-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  PlanetAsset::bake(path, 1000, 1, terrain);
  char error[256]{};
  LFCmsPlanet* planet = lf_cms_planet_load(path, error, sizeof error);
  ASSERT_TRUE(planet) << error;
  LFCmsGround* ground = lf_cms_planet_ground(planet, 1, error, sizeof error);
  ASSERT_TRUE(ground) << error;
  LFCmsWater* water = lf_cms_ground_water(ground, 0, nullptr, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(water) << error;
  uint32_t cells = 0, layers = 0;
  ASSERT_TRUE(lf_cms_water_atlas(water, &cells, &layers));
  WaterMap probe;
  probe.cells = cells;
  const u32 lake = u32(probe.cell(kCrater));
  EXPECT_EQ(lf_cms_water_drift(water, nullptr, nullptr, 0), 0.0f);

  // A wave lapping in and out of the shore.
  for (int k = 0; k < 40; ++k) ASSERT_EQ(lf_cms_water_exchange(water, ground, lake, k % 2 ? -3.0 : 3.0), 1);
  EXPECT_NEAR(lf_cms_water_drift(water, nullptr, nullptr, 0), 0.0f, 1e-9f);

  // Drawn one way, the level falls by the volume over the lake's area:
  // twice the water, twice as far. The crater's lake is about 0.15 rad of
  // a 1000 m planet across, some 70 000 m².
  ASSERT_EQ(lf_cms_water_exchange(water, ground, lake, 700.0), 1);
  const float once = lf_cms_water_drift(water, nullptr, nullptr, 0);
  EXPECT_GT(once, 0.005f);
  EXPECT_LT(once, 0.02f);
  ASSERT_EQ(lf_cms_water_exchange(water, ground, lake, 700.0), 1);
  EXPECT_NEAR(lf_cms_water_drift(water, nullptr, nullptr, 0), 2 * once, 1e-3f * once);

  // Water the flood holds in the lake's depth (a pit at its shore it
  // filled from the lake) still stands in the lake: drawn and held alike,
  // the level does not move.
  const double drawn = 1400.0;
  EXPECT_NEAR(lf_cms_water_drift(water, &lake, &drawn, 1), 0.0f, 1e-6f);

  // Solved again, the new water starts with no drift, and counts what the
  // flood holds: held then let go, the lake falls by it.
  LFCmsWater* again = lf_cms_ground_water(ground, 0, water, 1, 0, &lake, &drawn, 1, error, sizeof error);
  ASSERT_TRUE(again) << error;
  EXPECT_NEAR(lf_cms_water_drift(again, &lake, &drawn, 1), 0.0f, 1e-6f);
  EXPECT_NEAR(lf_cms_water_drift(again, nullptr, nullptr, 0), 2 * once, 1e-2f * once);
  LFCmsWater* paid = lf_cms_ground_water(ground, 0, water, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(paid) << error;
  // The 1400 m³ over some 70 000 m²: about 2 cm.
  EXPECT_NEAR(atlasLevel(again, kCrater) - atlasLevel(paid, kCrater), 0.02f, 0.01f);
  lf_cms_water_destroy(paid);

  lf_cms_water_destroy(again);
  lf_cms_water_destroy(water);
  lf_cms_ground_destroy(ground);
  lf_cms_planet_destroy(planet);
  std::remove(path);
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

namespace {
// A horizontal section across the middle of +X. High ground surrounds
// the profile. Its first vertex is the only sea outlet.
WaterGround section(std::vector<float> beds) {
  return WaterGround(16, 1000, [&](u32 face, u32 i, u32 j) {
    return face == 0 && j == 8 && i >= 1 && i <= beds.size() ? beds[i - 1] : 100.0f;
  });
}

void raise(WaterGround& ground, u32 i, float amount) {
  ground.setDelta(8 * 17 + i, amount);
}

void balanced(const WaterState& state) {
  EXPECT_NEAR(state.error(), 0, 1e-9 * std::max(1.0, state.initial + state.oceanIn));
  for (const auto& basin : state.basins) {
    double sum = 0;
    for (const auto& c : basin.columns) {
      EXPECT_GE(c.volume, 0);
      sum += c.volume;
    }
    EXPECT_NEAR(sum, basin.volume, 1e-9 * std::max(1.0, basin.volume));
  }
}
} // namespace

TEST(CmsWaterBasins, CapacityUsesTheWetPartOfEachCell) {
  const auto lake = settleWater(section({-1, 10, 10, 10, 10, 10, 10, 2}), 0);
  ASSERT_EQ(lake.state.basins.size(), 1u);
  const auto& basin = lake.state.basins[0];
  // One vertex at the centre of +X. Its four quarter cells span
  // [-1/16, 1/16]² on the unit cube face.
  const double area = 4e6 * std::atan(1.0 / (16 * std::sqrt(258.0)));
  EXPECT_NEAR(basin.volume, 8 * area, 1e-8);
  EXPECT_EQ(basin.capacity(1), 0);
  EXPECT_NEAR(basin.capacity(5), 3 * area, 1e-8);
  EXPECT_NEAR(basin.elevation(3 * area), 5, 1e-10);
  EXPECT_EQ(basin.elevation(10 * area), 10);
  EXPECT_EQ(basin.capacity(20), basin.volume);
  balanced(lake.state);
}

TEST(CmsWaterBasins, ADeeperBedAndHigherRimDoNotCreateWater) {
  auto ground = section({-1, 10, 2, 5});
  auto lake = settleWater(ground, 0);
  const double initial = lake.state.stored();
  raise(ground, 2, 20);
  raise(ground, 3, -3);
  raise(ground, 4, -3);
  const auto after = settleWater(ground, 0, &lake.state);
  ASSERT_EQ(after.state.basins.size(), 1u);
  const auto& basin = after.state.basins.front();
  EXPECT_EQ(basin.spill, 30);
  EXPECT_NEAR(basin.volume, initial, 1e-8);
  EXPECT_NEAR(basin.elevation(basin.volume), 7, 1e-8);
  EXPECT_EQ(after.map.at(0, 3, 8), 7);
  EXPECT_EQ(settleWater(ground, 0).map.level, after.map.level) << "saved edits on first load";
  balanced(after.state);
}

// A flood's water in a lake's depth (a pit it filled from the lake) sets
// the level as the lake's own would, yet stays the flood's: the lake keeps
// only its own, and only its own spills when that is too much.
TEST(CmsWaterBasins, HeldWaterSetsTheLevelButStaysTheFloods) {
  const auto ground = section({-1, 10, 2, 2, 2, 2, 2});
  auto half = settleWater(ground, 0).state;
  ASSERT_EQ(half.basins.size(), 1u);
  for (auto& c : half.basins[0].columns) c.volume *= 0.5;
  half.basins[0].volume *= 0.5;
  half.initial = half.stored();
  const double own = half.stored();
  const u32 cell = (0 * 16 + 8) * 16 + 4; // its corner (4, 8) is a lake vertex

  const auto plain = settleWater(ground, 0, &half);
  const HeldWater held{{cell, 0.25 * own}};
  const auto credited = settleWater(ground, 0, &half, &held);
  EXPECT_NEAR(credited.state.stored(), own, 1e-8 * own);
  balanced(credited.state);
  EXPECT_GT(credited.map.at(0, 4, 8), plain.map.at(0, 4, 8));
  // As high as a quarter more water of the lake's own would stand.
  auto more = half;
  for (auto& c : more.basins[0].columns) c.volume *= 1.25;
  more.basins[0].volume *= 1.25;
  EXPECT_NEAR(credited.map.at(0, 4, 8), settleWater(ground, 0, &more).map.at(0, 4, 8), 1e-4);

  // Too much for the basin: it stands full, and of the lake's own water
  // only what the flood's leaves no room for runs on to the sea.
  const double capacity = credited.state.basins[0].capacity(credited.state.basins[0].spill);
  const HeldWater most{{cell, 0.75 * capacity}};
  const auto full = settleWater(ground, 0, &half, &most);
  EXPECT_FLOAT_EQ(full.map.at(0, 4, 8), 10);
  EXPECT_NEAR(full.state.stored(), 0.25 * capacity, 1e-8 * capacity);
  EXPECT_NEAR(full.state.oceanOut + full.state.runoff, own - 0.25 * capacity, 1e-8 * capacity);
  balanced(full.state);
}

// Two pools apart below a dry saddle each keep their own water, whatever
// the flood holds in each: solved again and again, neither drains into
// the other. Over a submerged saddle they are one pool, and stay level.
TEST(CmsWaterBasins, HeldWaterKeepsPoolsApartBelowADrySaddle) {
  const auto ground = section({-1, 10, 2, 9, 2});
  auto state = settleWater(ground, 0).state;
  ASSERT_EQ(state.basins.size(), 1u);
  const u32 left = 8 * 17 + 3, saddle = 8 * 17 + 4, right = 8 * 17 + 5;
  auto at = [](const WaterState& st, u32 slot) {
    for (const auto& c : st.basins[0].columns)
      if (c.slot == slot) return c.volume;
    return -1.0;
  };
  for (auto& c : state.basins[0].columns) c.volume = c.slot == left || c.slot == right ? 10000 : 0;
  state.basins[0].volume = state.initial = 20000;
  const HeldWater held{{8 * 16 + 2, 1000}, {8 * 16 + 5, 5000}};
  for (int solve = 1; solve <= 4; ++solve) {
    const auto next = settleWater(ground, 0, &state, &held);
    ASSERT_EQ(next.state.basins.size(), 1u);
    EXPECT_NEAR(at(next.state, left), 10000, 1e-6) << "solve " << solve;
    EXPECT_NEAR(at(next.state, right), 10000, 1e-6) << "solve " << solve;
    EXPECT_EQ(at(next.state, saddle), 0) << "solve " << solve;
    EXPECT_LT(next.map.at(0, 3, 8), 9);
    EXPECT_GT(next.map.at(0, 5, 8), next.map.at(0, 3, 8)) << "more held on the right";
    balanced(next.state);
    state = next.state;
  }

  // Deep enough to cover the saddle: one pool, one level, the same water.
  auto deep = settleWater(ground, 0).state;
  for (auto& c : deep.basins[0].columns) c.volume *= 0.9;
  deep.basins[0].volume *= 0.9;
  deep.initial = deep.stored();
  const double own = deep.stored();
  float level = 0;
  for (int solve = 1; solve <= 4; ++solve) {
    const auto next = settleWater(ground, 0, &deep, &held);
    EXPECT_NEAR(next.state.stored(), own, 1e-8 * own) << "solve " << solve;
    EXPECT_GT(next.map.at(0, 4, 8), 9) << "the saddle stays submerged";
    EXPECT_EQ(next.map.at(0, 3, 8), next.map.at(0, 5, 8));
    if (solve > 1) EXPECT_NEAR(next.map.at(0, 3, 8), level, 1e-4) << "solve " << solve;
    level = next.map.at(0, 3, 8);
    balanced(next.state);
    deep = next.state;
  }
}

TEST(CmsWaterBasins, DamSplitsAndRejoinsWithoutRefilling) {
  auto ground = section({-1, 10, 2, 2, 2, 2, 2, 2, 2, 2, 2});
  auto lake = settleWater(ground, 0);
  const double initial = lake.state.stored();
  raise(ground, 2, 25);
  raise(ground, 7, 40);
  const auto split = settleWater(ground, 0, &lake.state);
  ASSERT_EQ(split.state.basins.size(), 2u);
  EXPECT_GT(split.state.basins[0].volume, 0);
  EXPECT_GT(split.state.basins[1].volume, 0);
  EXPECT_NEAR(split.state.stored(), initial, 1e-8);
  balanced(split.state);
  raise(ground, 7, 0);
  const auto joined = settleWater(ground, 0, &split.state);
  ASSERT_EQ(joined.state.basins.size(), 1u);
  EXPECT_NEAR(joined.state.stored(), initial, 1e-8);
  EXPECT_FLOAT_EQ(joined.map.at(0, 7, 8), 10);
  balanced(joined.state);
}

TEST(CmsWaterBasins, OverflowFillsTheDownstreamLakeBeforeReachingTheOcean) {
  auto ground = section({-1, 15, 4, 4, 25, 3, 3});
  const auto seed = settleWater(ground, 0);
  ASSERT_EQ(seed.state.basins.size(), 2u);
  EXPECT_EQ(seed.state.basins[1].downstream, 0u);
  EXPECT_EQ(seed.state.basins[1].outlet, 8 * 17 + 5);
  raise(ground, 2, 3);
  raise(ground, 5, -5);
  const auto spill = settleWater(ground, 0, &seed.state);
  ASSERT_EQ(spill.state.basins.size(), 2u);
  const auto& lower = spill.state.basins[0];
  EXPECT_GT(lower.volume, seed.state.basins[0].volume);
  EXPECT_EQ(lower.elevation(lower.volume), 18);
  EXPECT_GT(spill.state.oceanOut, 0);
  EXPECT_NEAR(spill.state.oceanOut, lower.overflow, 1e-8);
  balanced(spill.state);
  ground.clearDeltas();
  const auto restored = settleWater(ground, 0, &spill.state);
  EXPECT_EQ(restored.map.at(0, 6, 8), 20) << "restoring the upper rim cannot undo discharge";
  balanced(restored.state);
}

TEST(CmsWaterBasins, ClosingASeaChannelStrandsItsWater) {
  auto ground = section({-1, 10, 10, 10, 10});
  raise(ground, 2, -15);
  raise(ground, 3, -15);
  raise(ground, 4, -15);
  auto open = settleWater(ground, 0);
  EXPECT_EQ(open.map.at(0, 3, 8), 0);
  raise(ground, 2, 0);
  const auto closed = settleWater(ground, 0, &open.state);
  EXPECT_GT(closed.state.oceanIn, 0);
  EXPECT_NEAR(closed.map.at(0, 3, 8), 0, 1e-6);
  balanced(closed.state);
  raise(ground, 3, -17);
  raise(ground, 4, -17);
  auto deeper = settleWater(ground, 0, &closed.state);
  EXPECT_FLOAT_EQ(deeper.map.at(0, 3, 8), -2);
  EXPECT_FALSE(lakeSurfaces(changeWater(nullptr, 1, deeper.map, {}), 1000).indices.empty());
  balanced(deeper.state);
  raise(ground, 2, -15);
  const auto reopened = settleWater(ground, 0, &deeper.state);
  EXPECT_EQ(reopened.state.stored(), 0);
  EXPECT_NEAR(reopened.state.oceanOut, closed.state.oceanIn, 1e-8);
  balanced(reopened.state);
}

TEST(CmsWaterBasins, SeamAndDryPlanetRunoffAreCountedOnce) {
  const auto before = edited(128, [](const vec3&) { return std::nullopt; });
  const auto lake = settleWater(before, -1000);
  ASSERT_EQ(lake.state.basins.size(), 1u);
  const double area = 2 * std::acos(-1.0) * 1e6 * (1 - std::cos(0.15));
  EXPECT_NEAR(lake.state.stored(), area * 140, area * 140 * 0.02);
  const auto cut = settleWater(edited(128, trench), -1000, &lake.state);
  EXPECT_GT(cut.state.runoff, 0);
  EXPECT_EQ(cut.state.oceanOut, 0);
  balanced(cut.state);
}

TEST(CmsWaterBasins, AnInternalRidgeKeepsANewPitDryUntilWaterReachesIt) {
  auto ground = section({-1, 10, 3, 15, 20, 20});
  const auto lake = settleWater(ground, 0);
  raise(ground, 2, 15);
  raise(ground, 5, -19);
  raise(ground, 6, -19);
  auto isolated = settleWater(ground, 0, &lake.state);
  ASSERT_EQ(isolated.state.basins.size(), 1u) << "the ridge is below the outer spill";
  EXPECT_EQ(isolated.map.at(0, 2, 8), 10);
  EXPECT_EQ(isolated.map.at(0, 5, 8), WaterMap::kDry);
  balanced(isolated.state);
  raise(ground, 4, -7);
  auto spilling = settleWater(ground, 0, &isolated.state);
  EXPECT_EQ(spilling.map.at(0, 2, 8), 8);
  EXPECT_GT(spilling.map.at(0, 5, 8), 1);
  EXPECT_LT(spilling.map.at(0, 5, 8), 8);
  balanced(spilling.state);
  raise(ground, 4, -14);
  auto joined = settleWater(ground, 0, &spilling.state);
  EXPECT_EQ(joined.map.at(0, 3, 8), joined.map.at(0, 5, 8));
  EXPECT_GT(joined.map.at(0, 5, 8), 1);
  balanced(joined.state);
}

TEST(CmsWaterBasins, RepeatedEditsPreserveVolumeAndDrainDownstream) {
  std::mt19937 random(14);
  WaterGround ground(16, 1500, [](u32 face, u32 i, u32 j) {
    return face == 0 && i == 1 && j == 1 ? -1 : 1 + int((face * 557 + i * 71 + j * j) % 21);
  });
  auto snapshot = settleWater(ground, 0);
  for (u32 step = 0; step < 100; ++step) {
    SCOPED_TRACE(step);
    for (u32 k = 0; k < 24; ++k) {
      const u32 face = random() % 6, i = 1 + random() % 15, j = 1 + random() % 15;
      if (face == 0 && i == 1 && j == 1) continue;
      ground.setDelta((face * 17 + j) * 17 + i, float(int(random() % 31) - 15));
    }
    snapshot = settleWater(ground, 0, &snapshot.state);
    balanced(snapshot.state);
    for (size_t i = 0; i < snapshot.state.basins.size(); ++i) {
      const auto& b = snapshot.state.basins[i];
      EXPECT_TRUE(b.downstream == WaterBasin::outside || b.downstream < i);
      EXPECT_LE(b.volume, b.capacity(b.spill));
    }
  }
}

TEST(CmsWaterBasins, DrainingOneArmDoesNotTransferWaterAcrossAnExposedRidge) {
  auto ground = section({-1, 10, 3, 3, 6, 3, 3});
  auto lake = settleWater(ground, 0);
  raise(ground, 2, 15);
  raise(ground, 5, 9);
  const auto separated = settleWater(ground, 0, &lake.state);
  const auto far = separated.map.at(0, 6, 8);
  EXPECT_LT(far, 15);
  raise(ground, 2, -10);
  const auto drained = settleWater(ground, 0, &separated.state);
  EXPECT_EQ(drained.map.at(0, 3, 8), WaterMap::kDry);
  EXPECT_EQ(drained.map.at(0, 6, 8), far);
  EXPECT_GT(drained.state.oceanOut, 0);
  balanced(drained.state);
}

// W5: the crater's lake drains into a cave dug under its floor once a
// shaft opens the floor, through the volumetric solver, and the two
// balances agree on every cubic metre: with W1's basins, with W2's surface
// flow owning the lake, and with the volumetric solver on the GPU (W6).
enum class Owner { Basins, SurfaceFlow, BasinsOnGpu };
class CmsWaterExchange : public testing::TestWithParam<Owner> {};

TEST_P(CmsWaterExchange, ALakeDrainsThroughAShaftIntoACave) {
  const bool surface = GetParam() == Owner::SurfaceFlow, onGpu = GetParam() == Owner::BasinsOnGpu;
  if (onGpu) {
    REQUIRE_GPU();
  }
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
  // A distant, coarse view, as above: never mesh the whole planet.
  ASSERT_EQ(lf_cms_generate_sources(volume, planet, nullptr, 2048, 10, 0, 8192, 0, 480, 32,
                                    nullptr, error, sizeof error), 0) << error;
  LFCmsGround* ground = lf_cms_planet_ground(planet, 1, error, sizeof error);
  ASSERT_TRUE(ground) << error;
  LFCmsWater* water = surface ? lf_cms_ground_flow(ground, 0, nullptr, 0, error, sizeof error)
                               : lf_cms_ground_water(ground, 0, nullptr, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(water) << error;
  const auto initial = lf_cms_water_stats(water);

  // A cave of radius 5 m, its top 12 m under the crater's floor at 20 m.
  const vec3 cave = kCrater * 1003.0f;
  lf_cms_apply_sphere(volume, cave.x, cave.y, cave.z, 5, 0, 0, 0);
  EXPECT_EQ(follow(ground, volume), 0) << "no column top moved";
  if (onGpu) {
    const auto& ctx = test::headless().ctx;
    ASSERT_EQ(lf_cms_set_shared_gpu_context(volume, ctx.physical, ctx.device, ctx.queue, ctx.queueFamily,
                                            ctx.queueMutex, ctx.allocator), 1);
  }
  LFCmsFlood* flood = lf_cms_flood_create(volume, 1.0, onGpu);
  ASSERT_TRUE(flood);
  lf_cms_flood_set_water(flood, water);
  const auto boxAround = [](const vec3& c, float r, float lo[3], float hi[3]) {
    for (int a = 0; a < 3; ++a) lo[a] = float(c[a]) - r, hi[a] = float(c[a]) + r;
  };
  float lo[3], hi[3];
  boxAround(cave, 5, lo, hi);
  EXPECT_EQ(lf_cms_flood_activate(flood, lo, hi), 1) << "under the lake";
  const vec3 dry = dir(0, 1, 1) * 1090.0f; // 10 m under land at 100 m, no lake
  boxAround(dry, 5, lo, hi);
  EXPECT_EQ(lf_cms_flood_activate(flood, lo, hi), 0);

  // Step, handing every exchange to the lake as the engine does.
  const auto run = [&](u32 steps) {
    for (u32 s = 0; s < steps; ++s) {
      ASSERT_EQ(lf_cms_flood_step(flood, 4, cave.x, cave.y, cave.z), 1);
      int32_t done = 0;
      for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      ASSERT_EQ(done, 1) << error;
      const u32* cells = nullptr;
      const double* volumes = nullptr;
      const u32 count = lf_cms_flood_exchange(flood, &cells, &volumes);
      for (u32 k = 0; k < count; ++k) EXPECT_EQ(lf_cms_water_exchange(water, ground, cells[k], volumes[k]), 1);
    }
  };
  run(10);
  auto st = lf_cms_flood_stats(flood);
  EXPECT_EQ(st.stored, 0) << "sealed: dry";
  EXPECT_EQ(st.exchanged, 0);

  // A shaft from the cave up through the floor.
  for (float r = 1006; r <= 1024; r += 1.5f) {
    const vec3 p = kCrater * r;
    lf_cms_apply_sphere(volume, p.x, p.y, p.z, 1.5f, 0, 0, 0);
  }
  const vec3 top = kCrater * 1024.0f;
  boxAround((cave + top) * 0.5f, 12, lo, hi);
  EXPECT_EQ(lf_cms_flood_activate(flood, lo, hi), 1);
  run(60);
  st = lf_cms_flood_stats(flood);
  const double sphere = 4.0 / 3.0 * M_PI * 125;
  EXPECT_GT(st.stored, 0.8 * sphere) << "the cave filled";
  EXPECT_EQ(st.gpu, onGpu ? 1u : 0u);
  EXPECT_NEAR(st.error, 0, 1e-9 * st.stored);
  EXPECT_NEAR(st.exchanged, st.stored + st.pending, 1e-9 * st.stored);
  EXPECT_EQ(st.limited, 0u);

  // The lake lost exactly that, and solving it again keeps the balance.
  auto drained = lf_cms_water_stats(water);
  EXPECT_NEAR(drained.volumetric, st.exchanged, 1e-6);
  EXPECT_NEAR(initial.stored - drained.stored, st.exchanged, 1e-6);
  EXPECT_NEAR(drained.error, 0, 1e-6);
  LFCmsWater* again = surface ? lf_cms_ground_flow(ground, 0, water, 4, error, sizeof error)
                               : lf_cms_ground_water(ground, 0, water, 1, 0, nullptr, nullptr, 0, error, sizeof error);
  ASSERT_TRUE(again) << error;
  const auto solved = lf_cms_water_stats(again);
  EXPECT_NEAR(solved.volumetric, st.exchanged, 1e-6);
  EXPECT_NEAR(solved.error, 0, 1e-6);
  EXPECT_NEAR(solved.stored + solved.volumetric + solved.ocean_out - solved.ocean_in + solved.runoff,
              initial.stored, 1e-6);

  lf_cms_flood_destroy(flood);
  lf_cms_water_destroy(again);
  lf_cms_water_destroy(water);
  lf_cms_ground_destroy(ground);
  lf_cms_destroy(volume);
  lf_cms_planet_destroy(planet);
  std::remove(path);
}

INSTANTIATE_TEST_SUITE_P(Owner, CmsWaterExchange,
                         testing::Values(Owner::Basins, Owner::SurfaceFlow, Owner::BasinsOnGpu),
                         [](const auto& info) {
                           return info.param == Owner::Basins ? "Basins"
                                  : info.param == Owner::SurfaceFlow ? "SurfaceFlow" : "BasinsOnGpu";
                         });
