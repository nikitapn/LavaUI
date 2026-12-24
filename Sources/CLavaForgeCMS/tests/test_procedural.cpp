#include <gtest/gtest.h>

#include "lava_forge_cms.h"
#include "voxel/cms/field.hpp"
#include "voxel/cms/procedural.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <unistd.h>
#include <chrono>
#include <thread>
#include <sstream>

using namespace cms;

namespace {
constexpr char planetPath[] = FORGE_RECIPE_DIR "/Planet.procedural";
constexpr char cavesPath[] = FORGE_RECIPE_DIR "/Caves.procedural";
constexpr float extent = 16384;

ProceduralSource parse(std::string_view bytes) {
  return ProceduralRecipe::parse(bytes).source(extent);
}
} // namespace

TEST(CmsRecipe, StandaloneAndTerrainModifierMatchPreset) {
  auto planetRecipe = ProceduralRecipe::load(planetPath);
  auto caves = ProceduralRecipe::load(cavesPath);
  ASSERT_FALSE(planetRecipe.needsTerrain());
  ASSERT_TRUE(caves.needsTerrain());
  BrickField a, b;
  a.generate(FieldSources{std::nullopt, planetRecipe.source(extent)}, extent, 13);
  TerrainSource rock{contentId("noise"), 10000,
                     [](const vec3& p) { return planet::rock(p, 10000); }};
  b.generate(FieldSources{rock, caves.source(extent)}, extent, 13);
  EXPECT_NE(a.sourceIdentity(), b.sourceIdentity());
  for (int i = -100; i <= 100; ++i) {
    vec3 p(i * 11.f, i * -2.f, 9870.f + i * 3.f);
    const auto expected = std::bit_cast<u32>(planet::density(p, extent));
    ASSERT_EQ(std::bit_cast<u32>(a.sample(p)), expected);
    ASSERT_EQ(std::bit_cast<u32>(b.sample(p)), expected);
  }
  EXPECT_GT(a.sample(vec3(0, 0, 9870)), 0);
  EXPECT_LT(a.sample(vec3(0, 0, 9600)), 0);
  // The recipe's edits do not attach to the built-in preset it reproduces.
  Stroke carve;
  carve.sphere = {vec3(0, 0, 9600), 40};
  carve.targetDepth = 8;
  a.applyStroke(carve);
  std::stringstream out;
  a.save(out);
  BrickField preset;
  preset.generate(Scene::Planet, extent, 13);
  EXPECT_THROW(preset.load(out), std::runtime_error);
  EXPECT_FALSE(preset.hasEdits());
  out.clear();
  out.seekg(0);
  BrickField again;
  again.generate(FieldSources{std::nullopt, planetRecipe.source(extent)}, extent, 13);
  again.load(out);
  EXPECT_TRUE(again.hasEdits());
  EXPECT_GT(again.sample(vec3(0, 0, 9600)), 0);
}

TEST(CmsRecipe, AsyncLifetimeAndExactPublishedMeshes) {
  using Volume = std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)>;
  for (bool dc : {false, true}) {
    Volume a(lf_cms_create(), lf_cms_destroy), b(lf_cms_create(), lf_cms_destroy);
    lf_cms_set_dual_contour(a.get(), dc);
    lf_cms_set_dual_contour(b.get(), dc);
    char error[256]{};
    auto* recipe = lf_cms_recipe_load(planetPath, error, sizeof error);
    ASSERT_NE(recipe, nullptr) << error;
    lf_cms_set_async(b.get(), 1);
    ASSERT_EQ(lf_cms_generate_sources(b.get(), nullptr, recipe, extent, 13, 0, 0, 30000, 360, 32, nullptr, error, sizeof error), 0);
    lf_cms_recipe_destroy(recipe);
    lf_cms_generate(a.get(), LF_CMS_SCENE_PLANET, extent, 13, 0, 0, 30000, 360, 32, nullptr, nullptr, 0);
    lf_cms_set_async(b.get(), 0); // publish the initial cut
    for (float z : {30000.f, 9900.f}) {
      if (z == 9900.f) {
        lf_cms_refresh_view(a.get(), 0, 0, z, 360, 32);
        lf_cms_refresh_view(b.get(), 0, 0, z, 360, 32);
      }
      const u32 *ids, *other;
      u32 count, n;
      lf_cms_chunk_ids(a.get(), &ids, &count);
      lf_cms_chunk_ids(b.get(), &other, &n);
      ASSERT_GT(count, 0u);
      ASSERT_EQ(count, n);
      for (u32 i = 0; i < count; ++i) {
        const LFCmsVertex *v, *w;
        const u32 *ix, *iy;
        u32 nv, nw, nx, ny;
        lf_cms_chunk_mesh_data(a.get(), ids[i], &v, &nv, &ix, &nx);
        lf_cms_chunk_mesh_data(b.get(), ids[i], &w, &nw, &iy, &ny);
        ASSERT_EQ(nv, nw);
        ASSERT_EQ(nx, ny);
        if (nv) { ASSERT_EQ(std::memcmp(v, w, nv * sizeof(*v)), 0); }
        if (nx) { ASSERT_EQ(std::memcmp(ix, iy, nx * sizeof(*ix)), 0); }
        float origin[3], otherOrigin[3];
        lf_cms_chunk_origin(a.get(), ids[i], origin);
        lf_cms_chunk_origin(b.get(), ids[i], otherOrigin);
        ASSERT_EQ(std::memcmp(origin, otherOrigin, sizeof origin), 0);
      }
    }
    EXPECT_EQ(lf_cms_has_edits(b.get()), 0);
    lf_cms_apply_sphere(b.get(), 0, 0, 9870, 15, 1, LF_CMS_MAT_ROCK, 0);
    EXPECT_EQ(lf_cms_has_edits(b.get()), 1);
    EXPECT_TRUE(lf_cms_undo(b.get()));
    EXPECT_EQ(lf_cms_has_edits(b.get()), 0);
  }
}

TEST(CmsRecipe, TypedIdentityAndSeed) {
  const auto original = ProceduralRecipe::load(planetPath).source(extent);
  const auto same = parse(R"({"seed":0,"base":"planet","evaluator":1,"version":1,
    "operations":[{"radius":1.2e-2,"orbit":0.9720,"op":"galleries"}]})");
  EXPECT_EQ(original.id, same.id);
  const auto changed = parse(R"({"seed":42,"base":"planet","evaluator":1,"version":1,
    "operations":[{"radius":0.012,"orbit":0.972,"op":"galleries"}]})");
  EXPECT_NE(original.id, changed.id);
  const vec3 pole(0, 10000, 0);
  EXPECT_NE(std::get<Generator>(original.operation).density(pole),
            std::get<Generator>(changed.operation).density(pole));
}

TEST(CmsRecipe, OrderedOperationsRespectTerrainAndEdits) {
  auto recipe = parse(R"({"version":1,"evaluator":1,"base":"terrain","seed":7,
    "requiresTerrain":"BBA687DB0FCFA3A3BF1BD47173E98B8F","operations":[
      {"op":"carve","center":[0,0,0],"radius":1},
      {"op":"fill","center":[0,0,0],"radius":0.25},
      {"op":"paint","center":[0,0,0],"radius":1,"material":"snow"},
      {"op":"paint","center":[0,0,0],"radius":0.25,"material":"ice"}]})");
  TerrainSource terrain{contentId("wrong"), 2, sceneFunction(Scene::Sphere),
                        [](const vec3&) -> u8 { return LF_CMS_MAT_DIRT; }};
  BrickField f;
  EXPECT_THROW(f.generate(FieldSources{terrain, recipe}, 3, 6), std::invalid_argument);
  terrain.id = contentId("sphere");
  f.generate(FieldSources{terrain, recipe}, 3, 6);
  EXPECT_LT(f.sample(vec3(0)), 0);
  EXPECT_GT(f.sample(vec3(0.5f, 0, 0)), 0);
  EXPECT_EQ(f.cornerMaterial(f.cellIndexOf(vec3(0))), LF_CMS_MAT_ICE);
  EXPECT_EQ(f.cornerMaterial(f.cellIndexOf(vec3(0.5f, 0, 0))), LF_CMS_MAT_SNOW);
  EXPECT_EQ(f.cornerMaterial(f.cellIndexOf(vec3(1.5f, 0, 0))), LF_CMS_MAT_DIRT);
  Stroke s;
  s.add = false;
  s.isBox = false;
  s.sphere.center = vec3(0);
  s.sphere.radius = 0.125f;
  f.applyStroke(s);
  EXPECT_GT(f.sample(vec3(0)), 0);
  ASSERT_TRUE(f.undo());
  EXPECT_LT(f.sample(vec3(0)), 0);
}

// A flat world for water experiments: ground at y = 0, no planet radius,
// so the volumetric water falls down -y. Brushes still cut it; galleries,
// which orbit a planet, are refused.
TEST(CmsRecipe, AFlatBaseIsAPlaneAtZero) {
  const auto flat = parse(R"({"version":1,"evaluator":1,"base":"flat","seed":0,"operations":[
      {"op":"carve","center":[0,0,0],"radius":8}]})");
  const auto& g = std::get<Generator>(flat.operation);
  EXPECT_EQ(g.planetRadius, 0);
  EXPECT_FLOAT_EQ(g.density(vec3(100, 3, -40)), 3);
  EXPECT_FLOAT_EQ(g.density(vec3(100, -3, -40)), -3);
  EXPECT_GT(g.density(vec3(0, -4, 0)), 0) << "carved";
  EXPECT_THROW(parse(R"({"version":1,"evaluator":1,"base":"flat","seed":0,
    "operations":[{"op":"galleries","orbit":0.97,"radius":0.01}]})"), std::exception);
}

// Examples/ForgeWater, the flat world for water experiments, through the
// engine's own calls: a pit cut in the plane catches a ball poured over it,
// falling down -y.
TEST(CmsRecipe, TheFlatWaterExampleHoldsAPour) {
  char error[256]{};
  auto* recipe = lf_cms_recipe_load(FORGE_RECIPE_DIR "/../ForgeWater/Flat.procedural", error, sizeof error);
  ASSERT_NE(recipe, nullptr) << error;
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  LFCmsVolume* vol = owner.get();
  ASSERT_EQ(lf_cms_generate_sources(vol, nullptr, recipe, 16384, 13, 0, 40, 0, 360, 32, nullptr, error, sizeof error), 0)
      << error;
  lf_cms_recipe_destroy(recipe);
  lf_cms_apply_sphere(vol, 0, 0, 0, 6, 0, 0, 0);
  LFCmsFlood* flood = lf_cms_flood_create(vol, 1, 0);
  ASSERT_NE(flood, nullptr);
  lf_cms_flood_pour(flood, 0, 4, 0, 2.5f);
  for (int k = 0; k < 10; ++k) {
    ASSERT_EQ(lf_cms_flood_step(flood, 10, 0, 40, 0), 1);
    int32_t done = 0;
    for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(done, 1) << error;
  }
  const LFCmsFloodStats st = lf_cms_flood_stats(flood);
  EXPECT_GT(st.added, 30);
  EXPECT_NEAR(st.stored + st.pending, st.added, 1e-9 * st.added);
  const LFCmsVertex* vertices = nullptr;
  const uint32_t* indices = nullptr;
  uint32_t vertexCount = 0, indexCount = 0;
  lf_cms_flood_mesh(flood, &vertices, &vertexCount, &indices, &indexCount);
  ASSERT_GT(indexCount, 0u);
  for (uint32_t v = 0; v < vertexCount; ++v) EXPECT_LT(vertices[v].position[1], 0.5f) << "in the pit";
  lf_cms_flood_destroy(flood);
}

// An edit far from the water must not wake a sleeping flood: waking pages
// all of it back in and uploads it. One within a brick of it must.
TEST(CmsRecipe, OnlyEditsNearTheWaterReachIt) {
  char error[256]{};
  auto* recipe = lf_cms_recipe_load(FORGE_RECIPE_DIR "/../ForgeWater/Flat.procedural", error, sizeof error);
  ASSERT_NE(recipe, nullptr) << error;
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  LFCmsVolume* vol = owner.get();
  ASSERT_EQ(lf_cms_generate_sources(vol, nullptr, recipe, 16384, 13, 0, 40, 0, 360, 32, nullptr, error, sizeof error), 0)
      << error;
  lf_cms_recipe_destroy(recipe);
  lf_cms_apply_sphere(vol, 0, 0, 0, 6, 0, 0, 0);
  LFCmsFlood* flood = lf_cms_flood_create(vol, 1, 0);
  ASSERT_NE(flood, nullptr);
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0) << "no water yet";
  lf_cms_flood_pour(flood, 0, 4, 0, 2.5f);
  const auto step = [&] {
    ASSERT_EQ(lf_cms_flood_step(flood, 10, 0, 40, 0), 1);
    int32_t done = 0;
    for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(done, 1) << error;
  };
  for (int k = 0; k < 4; ++k) step();
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0) << "nothing new since";

  lf_cms_apply_sphere(vol, 120, 0, 40, 4, 0, 0, 0); // a pit 120 m away
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0);
  lf_cms_apply_sphere(vol, 7, -2, 0, 2, 0, 0, 0); // opening the pit's wall
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 1);
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0) << "each edit is answered once";

  // Asleep, its water paged out: the same answers.
  step();
  ASSERT_EQ(lf_cms_flood_sleep(flood, error, sizeof error), 1) << error;
  lf_cms_apply_sphere(vol, -150, 0, -30, 4, 1, 0, 0);
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0);
  lf_cms_apply_sphere(vol, 0, 6, 0, 2, 1, 0, 0); // a lid over the pit
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 1);
  lf_cms_flood_destroy(flood);
}

// Water in a tank and a turbine's flow are the flood's as much as its pools:
// a save keeps them, whether the flood steps, was never stepped since it was
// loaded, or is paged out. As in the engine, the saved water is attached
// before anybody says what pipes there are.
TEST(CmsRecipe, PipesComeBackWithTheFlood) {
  struct Hybrid {
    Hybrid() { setenv("LAVA_FORGE_HYBRID_WATER", "1", 1); }
    ~Hybrid() { unsetenv("LAVA_FORGE_HYBRID_WATER"); }
  } hybrid;
  char error[256]{};
  auto* recipe = lf_cms_recipe_load(FORGE_RECIPE_DIR "/../ForgeWater/Flat.procedural", error, sizeof error);
  ASSERT_NE(recipe, nullptr) << error;
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  LFCmsVolume* vol = owner.get();
  ASSERT_EQ(lf_cms_generate_sources(vol, nullptr, recipe, 16384, 13, 0, 40, 0, 360, 32, nullptr, error, sizeof error), 0)
      << error;
  lf_cms_recipe_destroy(recipe);
  // Two walled yards: a turbine lets the first one's water into the second.
  std::vector<LFCmsSolid> walls;
  for (int k = 0; k < 8; ++k) {
    LFCmsSolid w{};
    const int side = k % 4;
    w.centre[0] = k < 4 ? 0 : 24;
    w.centre[side / 2 * 2] += side % 2 ? 6.1 : -6.1;
    w.centre[1] = 3;
    for (int a = 0; a < 3; ++a) w.axes[a][a] = 1;
    w.half[side / 2 * 2] = 0.125f;
    w.half[1] = 3;
    w.half[2 - side / 2 * 2] = 6.3f;
    walls.push_back(w);
  }
  ASSERT_EQ(lf_cms_set_solids(vol, walls.data(), u32(walls.size())), 1);

  using Flood = std::unique_ptr<LFCmsFlood, decltype(&lf_cms_flood_destroy)>;
  const auto make = [&] { return Flood(lf_cms_flood_create(vol, 1, 0), lf_cms_flood_destroy); };
  // Intake, tank, and the turbine's two ends.
  const auto tell = [](LFCmsFlood* f, bool open) {
    LFCmsPipeNode n[4]{};
    n[0] = {70001, 2, {-3, 0.5f, 0}, {0, 0, -1}, 1, 0, 0, 0, 0.2};
    n[1] = {70002, 1, {-3, 8, 0}, {}, 4, 8, 11, uint64_t(12 * 65536), 0.2};
    n[2] = {70003, 2, {4, 0.5f, 0}, {1, 0, 0}, 1, 0, 0, 0, 0.6};
    n[3] = {70003, 3, {20, 0.5f, 0}, {1, 0, 0}, 1, 0, 0, 0, 0.6};
    LFCmsPipeEdge e[2]{};
    e[0] = {70004, 0, 1, 2, 1, 0.2, 0.00015, 0.4, 1, 1, uint8_t(open), 30, 1.2, 1};
    e[1] = {70003, 2, 3, 3, 1, 0.6, 0, 0, 1, 1, uint8_t(open), 0, 0, 1};
    lf_cms_flood_set_pipes(f, n, 4, e, 2);
  };
  const auto step = [&](LFCmsFlood* f, u32 ticks) {
    int32_t started = -1, done = 0;
    for (int i = 0; i < 3000 && (started = lf_cms_flood_step(f, ticks, 0, 40, 0)) == -1; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(started, 1);
    for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(f, error, sizeof error)); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(done, 1) << error;
  };
  const auto tank = [](LFCmsFlood* f) {
    LFCmsPipeStats st{};
    lf_cms_flood_pipe_stats(f, &st);
    return st.stored_quanta;
  };
  const auto turbine = [](LFCmsFlood* f) {
    LFCmsTurbine t{};
    EXPECT_EQ(lf_cms_flood_turbines(f, &t, 1), 1u);
    return std::pair(t.flow, t.head);
  };
  const auto dir = std::filesystem::temp_directory_path() / ("lava-pipes-" + std::to_string(getpid()));
  std::filesystem::create_directories(dir);
  const std::string edits = (dir / "a.cms").string();
  ASSERT_EQ(lf_cms_save(vol, edits.c_str(), error, sizeof error), 0) << error;
  int files = 0;
  const auto reload = [&](LFCmsFlood* from, bool told = false) {
    Flood to = make();
    if (told) tell(to.get(), true);
    const std::string path = (dir / (std::to_string(files++) + ".water")).string();
    const uint64_t end = lf_cms_checkpoint_save(path.c_str(), 0, edits.c_str(), nullptr, from, nullptr, nullptr, 0,
                                                error, sizeof error);
    EXPECT_NE(end, 0u) << error;
    LFCmsCheckpoint* save = lf_cms_checkpoint_open(path.c_str(), end, edits.c_str(), nullptr, 0, 0, 1, 0, 0,
                                                   error, sizeof error);
    EXPECT_NE(save, nullptr) << error;
    if (save) lf_cms_checkpoint_attach(save, to.get());
    lf_cms_checkpoint_destroy(save);
    return to;
  };

  Flood first = make();
  tell(first.get(), true);
  lf_cms_flood_pour(first.get(), 0, 4, 0, 4.0f);
  for (int k = 0; k < 8; ++k) step(first.get(), 5);
  lf_cms_flood_pour(first.get(), 0, 5, 0, 1.0f); // still coming down when it is saved
  step(first.get(), 1);
  const uint64_t held = tank(first.get());
  const auto [flow, head] = turbine(first.get());
  ASSERT_GT(held, 65536u / 4);
  ASSERT_LT(held, 12u * 65536);
  ASSERT_GT(flow, 0.05f);
  ASSERT_GT(head, 0.1f);
  const LFCmsFloodStats before = lf_cms_flood_stats(first.get());
  EXPECT_NEAR(before.error, 0, 1e-9);

  // Loaded, saved again before its first step, and loaded once more.
  Flood once = reload(first.get());
  EXPECT_EQ(tank(once.get()), held) << "before the pipes are known";
  Flood second = reload(once.get());
  Flood told = reload(once.get(), true); // knows its pipes before the water comes back
  tell(once.get(), true);
  Flood third = reload(once.get());
  for (LFCmsFlood* f : {once.get(), second.get(), third.get(), told.get()}) {
    if (f != told.get()) tell(f, true);
    EXPECT_EQ(tank(f), held);
    EXPECT_EQ(turbine(f), std::pair(flow, head));
    step(f, 0);
    const LFCmsFloodStats after = lf_cms_flood_stats(f);
    EXPECT_DOUBLE_EQ(after.stored, before.stored);
    EXPECT_NEAR(after.error, 0, 1e-9);
  }
  // It goes on as the one that was never saved: the pools keep their motion.
  for (int k = 0; k < 20; ++k) {
    step(first.get(), 1);
    step(once.get(), 1);
    ASSERT_NEAR(turbine(once.get()).first, turbine(first.get()).first, 0.02 * flow) << k;
    ASSERT_NEAR(double(tank(once.get())), double(tank(first.get())), 0.002 * double(held)) << k;
  }
  EXPECT_NEAR(lf_cms_flood_stats(once.get()).error, 0, 1e-9);

  // Everything shut and settled, it pages out; the tank stays full through
  // that, and through a save made meanwhile.
  tell(first.get(), false);
  int32_t slept = 0;
  for (int k = 0; k < 400 && !slept; ++k) {
    step(first.get(), 20);
    slept = lf_cms_flood_sleep(first.get(), error, sizeof error);
  }
  ASSERT_EQ(slept, 1) << error;
  const uint64_t asleep = tank(first.get());
  EXPECT_GE(asleep, held);
  Flood woken = reload(first.get());
  for (LFCmsFlood* f : {first.get(), woken.get()}) {
    tell(f, false);
    step(f, 0);
    EXPECT_EQ(tank(f), asleep);
    EXPECT_DOUBLE_EQ(lf_cms_flood_stats(f).stored, before.stored);
    EXPECT_NEAR(lf_cms_flood_stats(f).error, 0, 1e-9);
  }
  // A tank that is gone by the time the pipes are known takes its water along.
  Flood torn = reload(woken.get());
  lf_cms_flood_set_pipes(torn.get(), nullptr, 0, nullptr, 0);
  EXPECT_EQ(tank(torn.get()), 0u);
  std::filesystem::remove_all(dir);
}

// A structure through the engine's calls: it changes the water like an edit,
// once, wherever it is put or taken away, and a flood made or woken later
// finds it there.
TEST(CmsRecipe, StructuresHoldTheFlood) {
  setenv("LAVA_FORGE_HYBRID_WATER", "1", 1);
  char error[256]{};
  auto* recipe = lf_cms_recipe_load(FORGE_RECIPE_DIR "/../ForgeWater/Flat.procedural", error, sizeof error);
  ASSERT_NE(recipe, nullptr) << error;
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  LFCmsVolume* vol = owner.get();
  ASSERT_EQ(lf_cms_generate_sources(vol, nullptr, recipe, 16384, 13, 0, 40, 0, 360, 32, nullptr, error, sizeof error), 0)
      << error;
  lf_cms_recipe_destroy(recipe);
  // A yard of four thin walls around the origin, 12 m across and 6 high.
  std::vector<LFCmsSolid> walls;
  for (int k = 0; k < 4; ++k) {
    LFCmsSolid w{};
    const float side = k % 2 ? 1.0f : -1.0f;
    w.centre[k / 2 * 2] = 6.1 * side;
    w.centre[1] = 3;
    for (int a = 0; a < 3; ++a) w.axes[a][a] = 1;
    w.half[k / 2 * 2] = 0.125f;
    w.half[1] = 3;
    w.half[2 - k / 2 * 2] = 6.3f;
    walls.push_back(w);
  }
  EXPECT_EQ(lf_cms_set_solids(vol, walls.data(), 4), 1);
  EXPECT_EQ(lf_cms_set_solids(vol, walls.data(), 4), 0) << "the same again";
  LFCmsFlood* flood = lf_cms_flood_create(vol, 1, 0);
  unsetenv("LAVA_FORGE_HYBRID_WATER");
  ASSERT_NE(flood, nullptr);
  lf_cms_flood_pour(flood, 0, 3, 0, 3.0f);
  const auto step = [&] {
    int32_t started = -1, done = 0;
    for (int i = 0; i < 3000 && (started = lf_cms_flood_step(flood, 20, 0, 40, 0)) == -1; ++i) // going to sleep
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(started, 1);
    for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(done, 1) << error;
  };
  const auto reach = [&] {
    const LFCmsVertex* v = nullptr;
    const uint32_t* i = nullptr;
    uint32_t vertices = 0, indices = 0;
    lf_cms_flood_mesh(flood, &v, &vertices, &i, &indices);
    float far = 0;
    for (uint32_t k = 0; k < vertices; ++k) far = std::max({far, std::abs(v[k].position[0]), std::abs(v[k].position[2])});
    return far;
  };
  for (int k = 0; k < 10; ++k) step();
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0);
  EXPECT_GT(reach(), 5.5f);
  EXPECT_LT(reach(), 6.3f);

  LFCmsSolid away = walls[0];
  away.centre[0] = 300;
  walls.push_back(away);
  EXPECT_EQ(lf_cms_set_solids(vol, walls.data(), 5), 1);
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 0) << "nowhere near it";

  // Asleep, once it is calm, then a wall is taken away.
  int32_t asleep = 0;
  for (int k = 0; k < 200 && !asleep; ++k) {
    step();
    asleep = lf_cms_flood_sleep(flood, error, sizeof error);
  }
  ASSERT_EQ(asleep, 1) << error;
  EXPECT_EQ(lf_cms_set_solids(vol, walls.data() + 1, 4), 1);
  EXPECT_EQ(lf_cms_flood_edits_reach_water(flood), 1);
  for (int k = 0; k < 6; ++k) step();
  EXPECT_GT(reach(), 8.0f) << "it ran out";
  const LFCmsFloodStats st = lf_cms_flood_stats(flood);
  EXPECT_NEAR(st.stored + st.pending, st.added, 1e-6 * st.added);
  lf_cms_flood_destroy(flood);
}

TEST(CmsRecipe, InvalidInputsNeverBecomePresets) {
  for (const char* bad : {
      R"({"version":2,"evaluator":1,"base":"planet","seed":0,"operations":[]})",
      R"({"version":1,"evaluator":2,"base":"planet","seed":0,"operations":[]})",
      R"({"version":1,"evaluator":1,"base":"planet","operations":[]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":4294967296,"operations":[]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":-1,"operations":[]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"seed":1,"operations":[]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"operations":[]}x)",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"operations":[],"typo":0})",
      R"({"version":1,"evaluator":1,"base":"terrain","seed":0,"operations":[]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"operations":[{"op":"unknown","radius":1}]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"operations":[{"op":"carve","radius":-1,"center":[0,0,0]}]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"operations":[{"op":"fill","radius":1,"center":[0]}]})",
      R"({"version":1,"evaluator":1,"base":"planet","seed":0,"operations":[{"op":"galleries","radius":0.1,"orbit":1,"orbit":2}]})"}) {
    EXPECT_THROW(parse(bad), std::invalid_argument) << bad;
  }
  EXPECT_THROW(parse(std::string(65537, ' ')), std::invalid_argument);
  char error[256]{};
  EXPECT_EQ(lf_cms_recipe_load(FORGE_RECIPE_DIR "/missing", error, sizeof error), nullptr);
  EXPECT_STRNE(error, "");
  auto* caves = lf_cms_recipe_load(cavesPath, error, sizeof error);
  ASSERT_NE(caves, nullptr);
  EXPECT_NE(lf_cms_validate_sources(nullptr, caves, extent, error, sizeof error), 0);
  lf_cms_recipe_destroy(caves);
  EXPECT_NE(std::strstr(error, "terrain"), nullptr);
}

namespace {
std::string fileBytes(const char* path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
} // namespace

// Edits bind to the recipe that produced them. The C API checks the binding
// from metadata before touching the volume, and never rewrites the file.
TEST(CmsRecipe, EditsSaveAgainstTheRecipeAndRejectOtherSources) {
  using Volume = std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)>;
  char error[512]{};
  auto* recipe = lf_cms_recipe_load(planetPath, error, sizeof error);
  ASSERT_NE(recipe, nullptr) << error;
  const vec3 eye(0, 10400, 0);
  Volume a(lf_cms_create(), lf_cms_destroy);
  ASSERT_EQ(lf_cms_generate_sources(a.get(), nullptr, recipe, extent, 13, eye.x, eye.y, eye.z, 480, 24,
                                    nullptr, error, sizeof error), 0) << error;
  float hit[3];
  ASSERT_EQ(lf_cms_raycast(a.get(), eye.x, eye.y, eye.z, 0, -1, 0, 1000, hit), 1);
  lf_cms_apply_sphere(a.get(), hit[0], hit[1], hit[2], 6, 0, 3, 0);
  ASSERT_EQ(lf_cms_has_edits(a.get()), 1);
  LFCmsStats edited{};
  lf_cms_stats(a.get(), &edited);

  char path[] = "/tmp/cms-recipe-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  ASSERT_EQ(lf_cms_save(a.get(), path, error, sizeof error), 0) << error;
  const auto saved = fileBytes(path);

  EXPECT_EQ(lf_cms_check_edits(path, LF_CMS_SCENE_PLANET, nullptr, recipe, extent, 13, error, sizeof error), 0)
    << error;
  // The built-in preset produces the same planet but is a different source.
  EXPECT_EQ(lf_cms_check_edits(path, LF_CMS_SCENE_PLANET, nullptr, nullptr, extent, 13, error, sizeof error), -1);
  EXPECT_NE(std::strstr(error, "edits were made for"), nullptr) << error;
  EXPECT_EQ(lf_cms_check_edits(path, LF_CMS_SCENE_PLANET, nullptr, recipe, extent, 12, error, sizeof error), -1);
  EXPECT_EQ(lf_cms_check_edits("/tmp/cms-missing-file", LF_CMS_SCENE_PLANET, nullptr, recipe, extent, 13,
                               error, sizeof error), -1);

  Volume preset(lf_cms_create(), lf_cms_destroy);
  EXPECT_EQ(lf_cms_generate(preset.get(), LF_CMS_SCENE_PLANET, extent, 13, eye.x, eye.y, eye.z, 480, 24, path,
                            error, sizeof error), -1);
  EXPECT_FALSE(lf_cms_is_generated(preset.get()));
  EXPECT_EQ(fileBytes(path), saved);

  Volume b(lf_cms_create(), lf_cms_destroy);
  lf_cms_set_edit_cache_budget(b.get(), 0);
  ASSERT_EQ(lf_cms_generate_sources(b.get(), nullptr, recipe, extent, 13, eye.x, eye.y, eye.z, 480, 24,
                                    path, error, sizeof error), 0) << error;
  lf_cms_recipe_destroy(recipe);
  std::remove(path); // pages come from the open file
  EXPECT_EQ(lf_cms_has_edits(b.get()), 1);
  LFCmsStats loaded{};
  lf_cms_stats(b.get(), &loaded);
  EXPECT_EQ(loaded.triangles, edited.triangles);
  EXPECT_EQ(loaded.open_loops, 0u);
  float again[3];
  ASSERT_EQ(lf_cms_raycast(b.get(), eye.x, eye.y, eye.z, 0, -1, 0, 1000, again), 1);
  EXPECT_LT(again[1], hit[1] - 4);
}

// The shipped examples must stay in the current format and bound to the
// sources their scenes name.
TEST(CmsRecipe, ExampleEditsMatchTheirScenes) {
  char error[512]{};
  EXPECT_EQ(lf_cms_check_edits(FORGE_RECIPE_DIR "/../ForgePlanet/Planet_1.cms", LF_CMS_SCENE_PLANET, nullptr,
                               nullptr, 16384, 13, error, sizeof error), 0) << error;
  EXPECT_EQ(lf_cms_check_edits(FORGE_RECIPE_DIR "/../ForgeDemo/Terrain_41.cms", LF_CMS_SCENE_TERRAIN, nullptr,
                               nullptr, 487.79944f, 5, error, sizeof error), 0) << error;
}
