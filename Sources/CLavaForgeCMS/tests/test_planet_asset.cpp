#include <gtest/gtest.h>
#include <fstream>
#include <cstring>
#include <random>
#include <unistd.h>

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/planet_asset.hpp"
#include "voxel/cms/procedural.hpp"

using namespace cms;

namespace {
constexpr char example[] = FORGE_RECIPE_DIR "/../ForgeTerrain/Synthetic.planet";
struct Temp {
  char path[64] = "/tmp/lava-planet-test-XXXXXX";
  Temp() { int fd = mkstemp(path); if (fd >= 0) close(fd); }
  ~Temp() { std::remove(path); }
};

std::string bytes(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace

TEST(CmsPlanetAsset, DeterministicBakeAndImmutableOpenFile) {
  Temp a, b;
  const auto id = PlanetAsset::bake(a.path, 10000, 1, PlanetAsset::synthetic);
  EXPECT_EQ(id, PlanetAsset::bake(b.path, 10000, 1, PlanetAsset::synthetic));
  EXPECT_EQ(bytes(a.path), bytes(b.path));
  PlanetAsset old(a.path);
  EXPECT_EQ(old.source().id, id);
  EXPECT_EQ(old.stats().reads, 6u);
  const auto replacement = PlanetAsset::bake(a.path, 10000, 1, [](auto) { return 42.; });
  EXPECT_NE(replacement, id);
  EXPECT_EQ(PlanetAsset(a.path).elevation(0, 0, 0, 1), 42.);
  EXPECT_EQ(old.elevation(0, 0, 0, 1), float(PlanetAsset::synthetic({1, 0, 0})));
  EXPECT_THROW(PlanetAsset::bake(a.path, 10000, 1, [](auto) { return -10001.; }), std::runtime_error);
  EXPECT_EQ(PlanetAsset(a.path).source().id, replacement);
}

TEST(CmsPlanetAsset, NestedSamplesAndAllCubeSeams) {
  PlanetAsset planet(example);
  ASSERT_EQ(planet.levels(), 2u);
  for (u32 face = 0; face < 6; ++face) {
    for (int i = -32; i <= 32; ++i) {
      const double t = i / 32.;
      EXPECT_EQ(planet.elevation(face, 0, t, 0), planet.elevation(face, 0, t, 1));
      EXPECT_EQ(planet.elevation(face, t, 0, 0), planet.elevation(face, t, 0, 1));
    }
    // On a U boundary the adjacent face is the next axis. Its U is
    // this face's V, and its V is the sign of this face's major axis.
    for (u32 level : {0u, 1u}) for (u32 sign : {0u, 1u}) {
      const auto next = 2 * ((face / 2 + 1) % 3) + sign;
      for (int i = -127; i <= 127; ++i) {
        const double t = i / 127.;
        ASSERT_EQ(planet.elevation(face, sign ? -1 : 1, t, level),
                  planet.elevation(next, t, face % 2 ? -1 : 1, level));
      }
    }
  }
}

TEST(CmsPlanetAsset, ResolvesUncertainSignsAndBoundsSteps) {
  Temp file;
  PlanetAsset::bake(file.path, 10000, 2, PlanetAsset::synthetic);
  PlanetAsset asset(file.path);
  auto src = asset.source();
  // Far from the surface and for coarse Hermite probes only roots are needed.
  EXPECT_GT(src.density(vec3(16000, 0, 0)), 0);
  EXPECT_LT(src.density(vec3(0)), 0);
  src.edgeDensity(vec3(10000, 0, 0), 10000);
  EXPECT_EQ(asset.stats().reads, 6u);
  std::mt19937 rng(248);
  std::uniform_real_distribution<double> coord(-1, 1);
  int ambiguous = 0;
  for (int i = 0; i < 2000; ++i) {
    const auto dir = PlanetAsset::direction(i % 6, coord(rng), coord(rng));
    const double length = 10000 + PlanetAsset::synthetic(dir) + coord(rng) * 40;
    vec3 p(dir[0] * length, dir[1] * length, dir[2] * length);
    double d = src.density(p), exact = src.edgeDensity(p, 0);
    ASSERT_EQ(d < 0, exact < 0);
    ASSERT_LE(std::abs(d), std::abs(exact) + 1e-8);
    ambiguous += (src.edgeDensity(p, 10000) < 0) != (exact < 0);
  }
  EXPECT_GT(ambiguous, 0);
  EXPECT_GT(asset.stats().reads, 6u);
}

TEST(CmsPlanetAsset, PinnedRootsEvictionAndCorruption) {
  PlanetAsset asset(example, 7 * PlanetAsset::tileBytes);
  const double first = asset.elevation(0, -0.7, 0.3, 1);
  asset.elevation(1, 0.1, 0.1, 1);
  EXPECT_EQ(asset.elevation(0, -0.7, 0.3, 1), first);
  const auto stats = asset.stats();
  EXPECT_EQ(stats.pinnedBytes, 6 * PlanetAsset::tileBytes);
  EXPECT_EQ(stats.residentBytes, 7 * PlanetAsset::tileBytes);
  EXPECT_EQ(stats.reads, 9u);
  EXPECT_EQ(stats.evictions, 2u);

  Temp file;
  auto data = bytes(example);
  data.back() ^= 1;
  std::ofstream(file.path, std::ios::binary).write(data.data(), data.size());
  PlanetAsset cold(file.path);
  EXPECT_EQ(cold.stats().reads, 6u);
  EXPECT_THROW(cold.elevation(5, 0.5, 0.5, 1), std::runtime_error);
  data[50] ^= 1;
  std::ofstream(file.path, std::ios::binary).write(data.data(), data.size());
  EXPECT_THROW(PlanetAsset{file.path}, std::runtime_error);
  std::ofstream(file.path, std::ios::binary).write(data.data(), 24);
  EXPECT_THROW(PlanetAsset{file.path}, std::runtime_error);
}

TEST(CmsPlanetAsset, MixedCutAndIndependentEdits) {
  Temp file;
  PlanetAsset::bake(file.path, 10000, 3, PlanetAsset::synthetic);
  PlanetAsset asset(file.path);
  auto recipe = ProceduralRecipe::load(FORGE_RECIPE_DIR "/Caves.procedural");
  FieldSources sources{asset.source(), recipe.source(16384)};
  BrickField a, b;
  a.generate(sources, 16384, 13);
  b.generate(sources, 16384, 13);
  const vec3 p(0, 0, 9870);
  ASSERT_LT(sources.terrain->density(p), 0);
  ASSERT_GT(a.sample(p), 0);
  const auto hit = a.raycast(vec3(0, 30000, 0), vec3(0, -1, 0), 60000);
  ASSERT_TRUE(hit);
  EXPECT_NEAR(float(hit->y), 10000 + asset.elevation(2, 0, 0, 3), 0.5);
  BrickMesher m;
  m.setView(LodView{vec3(0, 30000, 0), 480, 32});
  m.rebuild(a);
  const auto orbit = asset.stats().reads;
  EXPECT_LT(orbit, 510u);
  m.setView(LodView{*hit + vec3(0, 4, 0), 480, 32});
  m.refreshView(a);
  EXPECT_GT(asset.stats().reads, orbit);
  EXPECT_EQ(m.stats().openLoops, 0u);
  EXPECT_GT(m.stats().maxLevel, m.stats().minLevel);
  Stroke fill;
  fill.add = true;
  fill.isBox = false;
  fill.sphere.center = p;
  fill.sphere.radius = 20;
  a.applyStroke(fill);
  EXPECT_LT(a.sample(p), 0);
  EXPECT_GT(b.sample(p), 0);
  EXPECT_TRUE(a.undo());
  EXPECT_GT(a.sample(p), 0);
}

TEST(CmsPlanetAsset, ValidatesAndRetainsSourcesAcrossAsyncLoad) {
  char error[256]{};
  auto* planet = lf_cms_planet_load(example, error, sizeof error);
  ASSERT_TRUE(planet) << error;
  EXPECT_EQ(lf_cms_validate_sources(planet, nullptr, 16384, error, sizeof error), 0);
  EXPECT_NE(lf_cms_validate_sources(planet, nullptr, 9000, error, sizeof error), 0);
  auto* preset = lf_cms_recipe_load(FORGE_RECIPE_DIR "/Planet.procedural", error, sizeof error);
  ASSERT_TRUE(preset);
  EXPECT_NE(lf_cms_validate_sources(planet, preset, 16384, error, sizeof error), 0);
  lf_cms_recipe_destroy(preset);
  auto* recipe = lf_cms_recipe_load(FORGE_RECIPE_DIR "/Caves.procedural", error, sizeof error);
  ASSERT_TRUE(recipe);
  auto* volume = lf_cms_create();
  lf_cms_set_async(volume, 1);
  EXPECT_EQ(lf_cms_generate_sources(volume, planet, recipe, 16384, 13, 0, 30000, 0,
                                     480, 32, nullptr, error, sizeof error), 0) << error;
  lf_cms_recipe_destroy(recipe);
  lf_cms_planet_destroy(planet);
  lf_cms_set_async(volume, 0);
  LFCmsStats stats{};
  lf_cms_stats(volume, &stats);
  EXPECT_GT(stats.triangles, 0u);
  EXPECT_EQ(stats.open_loops, 0u);
  lf_cms_destroy(volume);
}

TEST(CmsPlanetAsset, FailedFineReadKeepsLastPublication) {
  Temp file;
  auto data = bytes(example);
  // Damage all fine payloads while preserving the six roots and directory.
  u64 firstFine;
  std::memcpy(&firstFine, data.data() + 56 + 6 * 44, sizeof firstFine); // header, then the six roots
  ASSERT_LT(firstFine, data.size());
  std::fill(data.begin() + firstFine, data.end(), 0);
  std::ofstream(file.path, std::ios::binary).write(data.data(), data.size());
  char error[256]{};
  auto* planet = lf_cms_planet_load(file.path, error, sizeof error);
  ASSERT_TRUE(planet) << error;
  auto* volume = lf_cms_create();
  lf_cms_generate(volume, LF_CMS_SCENE_SPHERE, 3, 3, 0, 0, 9, 240, 16, nullptr, nullptr, 0);
  const u32* ids;
  u32 count;
  lf_cms_chunk_ids(volume, &ids, &count);
  ASSERT_GT(count, 0u);
  const u32 id = ids[0];
  const LFCmsVertex* before;
  lf_cms_chunk_mesh_data(volume, id, &before, nullptr, nullptr, nullptr);
  ASSERT_TRUE(before);
  lf_cms_clear_dirty_chunks(volume);
  lf_cms_set_async(volume, 1);
  EXPECT_EQ(lf_cms_generate_sources(volume, planet, nullptr, 16384, 13, 0, 10160, 0,
                                     480, 32, nullptr, error, sizeof error), 0);
  lf_cms_planet_destroy(planet);
  LFCmsStats stats{};
  lf_cms_stats(volume, &stats); // waits for the worker without publishing
  EXPECT_EQ(lf_cms_poll(volume), -2);
  const LFCmsVertex* after;
  lf_cms_chunk_mesh_data(volume, id, &after, nullptr, nullptr, nullptr);
  EXPECT_EQ(before, after);
  lf_cms_dirty_chunks(volume, &ids, &count);
  EXPECT_EQ(count, 0u);
  lf_cms_destroy(volume);
}

TEST(CmsPlanetAsset, FlowChannelsRoundTripAndStayOffTheGeometryPath) {
  // Flow along +U with area growing along it and a deposit rising along V,
  // as functions of the lattice so every level samples the same field.
  const auto channels = [](u32 face, u32 level, u32 i, u32 j) {
    const double n = double(PlanetAsset::cells << level);
    return PlanetAsset::Flow{1, 0, float(std::exp2(4 + 20 * i / n)), float(face) + float(8 * j / n - 4),
                             float(0.2 + 0.5 * j / n)};
  };
  Temp plain, flowing;
  const auto plainId = PlanetAsset::bake(plain.path, 10000, 2, PlanetAsset::synthetic);
  const auto flowId = PlanetAsset::bake(flowing.path, 10000, 2, PlanetAsset::synthetic, channels);
  EXPECT_NE(plainId, flowId) << "level 3 detail reads the channels, so they are part of the terrain";
  EXPECT_FALSE(PlanetAsset(plain.path).hasChannels());
  EXPECT_THROW(PlanetAsset(plain.path).flow(0, 0, 0, 0), std::runtime_error);

  PlanetAsset a(flowing.path);
  ASSERT_TRUE(a.hasChannels());
  EXPECT_EQ(a.elevation(2, 0.3, -0.4, 2), PlanetAsset(plain.path).elevation(2, 0.3, -0.4, 2));
  // Elevation and density probes alone never read a channel tile.
  const auto density = a.source().density;
  for (int k = 0; k < 200; ++k) density(vec3(10000.f * std::cos(k * 0.1f), 50.f * k, 9000.f * std::sin(k * 0.1f)));
  EXPECT_EQ(a.stats().flowReads, 0u);

  for (u32 level = 0; level < 3; ++level)
    for (u32 face = 0; face < 6; ++face) {
      const auto f = a.flow(face, 0.25, -0.5, level);
      const auto want = channels(face, level, u32(0.625 * (64 << level)), u32(0.25 * (64 << level)));
      EXPECT_NEAR(f.u, 1, 0.01);
      EXPECT_NEAR(f.v, 0, 0.01);
      EXPECT_NEAR(std::log2(f.area), std::log2(want.area), 0.1);
      // Square-root companding: about 1% of the value at this size.
      EXPECT_NEAR(f.deposit, want.deposit, 0.02 * std::abs(want.deposit) + 0.01);
      EXPECT_NEAR(f.slope, want.slope, 0.01);
    }
  EXPECT_GT(a.stats().flowReads, 0u);
}
