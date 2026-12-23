// Forge Planetary Water v2 (Phase H3): End-to-end two-way SWE <-> MLS-MPM
// coupling, surface meshing, optical grid, slot recycling, and benchmarks.

#include "headless_gpu.hpp"

#include "voxel/cms/hybrid_water.hpp"
#include "voxel/sdf.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace cms;

namespace {

struct Box {
  vec3 lo, hi;
  float sdf(const vec3& p) const { return sdf::box(p, 0.5f * (lo + hi), 0.5f * (hi - lo)); }
};

DensityFn terrainWithBlocks(std::vector<Box> solids, std::vector<Box> carves) {
  return [solids = std::move(solids), carves = std::move(carves)](const vec3& p) {
    float d = p.y;
    for (const auto& s : solids) d = std::min(d, s.sdf(p));
    for (const auto& c : carves) d = std::max(d, -c.sdf(p));
    return d;
  };
}

void checkExactHybridBudget(const HybridWater& hw) {
  const i64 expected = i64(hw.addedQuanta()) + hw.exchangedQuanta();
  const i64 held = i64(hw.storedQuanta() + hw.pendingQuanta() + hw.dispersedQuanta());
  EXPECT_EQ(held, expected);
}

} // namespace

TEST(CmsHybridWater, PourIntoDeepWellSplashesAndAbsorbsExactly) {
  REQUIRE_GPU();
  // Deep 20 m stone well [-8..8] x [0..24] x [-8..8] carved into a rock slab.
  auto well = [](const vec3& p) {
    return -sdf::box(p, vec3(0.0f, 12.0f, 0.0f), vec3(8.0f, 12.0f, 8.0f));
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.scanMinY = -2.0;
  s.scanMaxY = 26.0;
  s.absorbTime = 0.25f;

  HybridWater hw(well, s, &test::headless().ctx);
  // Deep bulk water sits cheaply in 2.5D SWE (16x16x12 m = 3,072 m^3 in 1 layer/col!).
  const double baseVol = hw.fillBox({-8, 0, -8}, {8, 12, 8});
  ASSERT_NEAR(baseVol, 16.0 * 16.0 * 12.0, 2.0);
  checkExactHybridBudget(hw);

  // Pour a 2.5 m radius sphere into the well from 5 m above its surface -> MLS-MPM!
  const double pourVol = hw.pourSphere(vec3(0.0f, 17.0f, 0.0f), 2.5f);
  ASSERT_GT(pourVol, 50.0);
  ASSERT_GT(hw.mpm()->particleCount(), 1000u);
  checkExactHybridBudget(hw);

  // Mid-splash (0.6 s): MPM particles are splashing on the 2.5D surface & meshing works!
  hw.advance(12);
  checkExactHybridBudget(hw);
  const auto midMesh = hw.buildSurface();
  EXPECT_GT(midMesh.indices.size(), 100u);
  const auto midGrid = hw.buildGrid(vec3(0.0f, 12.0f, 0.0f));
  EXPECT_FALSE(midGrid.empty());

  // Settle (3.0 s more): calm splash particles absorb back into the 2.5D well!
  hw.advance(60);
  checkExactHybridBudget(hw);
  EXPECT_GT(hw.sweStoredQuanta(), u64(std::llround(baseVol / HybridWater::kQuantum)) + 1000u)
      << "absorbed MPM pour must raise the 2.5D well volume";
  EXPECT_LT(hw.stats().mpmParticles, 500u) << "calm splash particles should absorb back into 2.5D SWE";
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, TankWithWallHoleEmitsMpmJetAndFormsPuddle) {
  REQUIRE_GPU();
  // Exact Screenshot 2 scenario: raised stone block [0..60] x [0..24] x [0..60],
  // tank cavity [8..52] x [0..24] x [8..52], submerged wall tunnel [52..60] x [4..7] x [28..32].
  auto scene = terrainWithBlocks(
      {{vec3(0, 0, 0), vec3(60, 24, 60)}},
      {{vec3(8, 0, 8), vec3(52, 30, 52)}, {vec3(51, 4, 28), vec3(61, 7, 32)}});

  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.scanMinY = -2.0;
  s.scanMaxY = 30.0;
  s.absorbTime = 0.25f;

  HybridWater hw(scene, s, &test::headless().ctx);
  hw.activateBox(-4, -4, 76, 64);
  const double filled = hw.fillBox({8, 0, 8}, {52, 18, 52});
  ASSERT_NEAR(filled, 44.0 * 44.0 * 18.0, 200.0);

  // Advance 5.0 simulated seconds (100 ticks):
  // Tank -> Preissmann wall tunnel -> DROP portal -> MLS-MPM arcing jet -> splash & absorb -> snow puddle!
  u32 peakMpmParticles = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (int step = 0; step < 20; ++step) {
    hw.advance(5);
    checkExactHybridBudget(hw);
    peakMpmParticles = std::max(peakMpmParticles, hw.stats().mpmParticles);
  }
  const double avgMs =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 100.0;

  const double outsidePuddle = hw.swe().volumeInBox(60.0, 0.0, 96.0, 60.0);
  const auto surf = hw.buildSurface();
  const auto grid = hw.buildGrid(vec3(60.0f, 5.0f, 30.0f));

  std::printf("[Bench] Hybrid wall-hole tank (SWE tiles=%zu, peak MPM=%u, puddle=%.1f m^3, mesh=%zu tris): "
              "%.3f ms/tick (VRAM=%.1f MiB)\n",
              hw.stats().activeSweTiles, peakMpmParticles, outsidePuddle, surf.indices.size() / 3, avgMs,
              double(hw.stats().deviceBytes) / (1024.0 * 1024.0));

  EXPECT_GT(peakMpmParticles, 200u) << "wall hole must emit live MLS-MPM jet particles";
  EXPECT_GT(outsidePuddle, 20.0) << "MPM jet must land and absorb into the outside 2.5D puddle";
  EXPECT_GT(surf.indices.size(), 1000u);
  EXPECT_FALSE(grid.empty());
  EXPECT_LT(avgMs, 15.0);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, ContinuousWaterfallRecyclesMpmSlotsUnderTightCap) {
  REQUIRE_GPU();
  // Elevated ledge [8..24] x [6..20] x [8..24] pouring continuously onto y=0 floor
  // with a tight 2,048-particle MPM cap so slot compaction & overflow fallback are exercised!
  auto ledge = terrainWithBlocks({{vec3(8, 0, 8), vec3(24, 6, 24)}}, {});

  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.mpmMaxParticles = 2048;
  s.mpmMaxBricks = 512;
  s.scanMinY = -2.0;
  s.scanMaxY = 24.0;
  s.absorbTime = 0.15f;

  HybridWater hw(ledge, s, &test::headless().ctx);
  hw.activateBox(0, 0, 32, 32);
  hw.fillBox({8, 6, 8}, {24, 10, 24});

  hw.advance(80); // 4.0 simulated seconds
  checkExactHybridBudget(hw);
  EXPECT_LE(hw.mpm()->particleCount(), s.mpmMaxParticles);
  EXPECT_GT(hw.swe().volumeInBox(-8.0, -8.0, 8.0, 32.0), 50.0);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, CarveNearDryTerrainIsFastAndLazy) {
  test::gValidationErrors = 0;
  std::atomic<u64> samples{0};
  auto makeDensity = [&](float pitDepth) -> DensityFn {
    return [&samples, pitDepth](const vec3& p) {
      samples.fetch_add(1, std::memory_order_relaxed);
      float d = float(p.y);
      if (pitDepth > 0.0f) {
        const float dx = float(p.x) - 16.0f, dz = float(p.z) - 16.0f;
        const float r = std::hypot(dx, dz);
        if (r < 6.0f) d = std::max(d, float(p.y) + pitDepth);
      }
      return d;
    };
  };

  // Large +/-1024 m extent simulating a full world volume.
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.scanMinY = -1024.0;
  s.scanMaxY = 1024.0;

  HybridWater hw(makeDensity(0.0f), s, &test::headless().ctx);
  hw.activateBox3D({0.0, -8.0, 0.0}, {64.0, 8.0, 64.0});
  samples.store(0);

  // Simulate a brush stroke logging 15 overlapping 11.6 m edit boxes while dry.
  std::vector<std::array<double, 6>> stroke;
  for (int i = 0; i < 15; ++i) {
    const double cx = 12.0 + double(i) * 0.6;
    stroke.push_back({cx - 5.8, -6.0, 10.2, cx + 5.8, 5.6, 21.8});
  }
  const auto t0 = std::chrono::steady_clock::now();
  hw.setDensity(makeDensity(4.0f), stroke);
  const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
  const u64 carveSamples = samples.load();

  std::printf("[Bench] 15-box brush carve (+/-1024 m world, dry): %.2f ms, %llu density samples, %u MPM SDF bricks\n",
              ms, static_cast<unsigned long long>(carveSamples), hw.mpm()->sdfBrickCount());

  // Lazy MPM SDF cache must allocate 0 bricks when there are no particles.
  EXPECT_EQ(hw.mpm()->sdfBrickCount(), 0u);
  // Band-limited + merged + column-scoped scan must stay far below old millions-of-samples cost.
  EXPECT_LT(carveSamples, 30000ull);
  EXPECT_LT(ms, 200.0f);

  // Dry tick outputs must early-out with zero mesh/grid/wetBoxes.
  hw.advance(2);
  EXPECT_FALSE(hw.hasAnyWater());
  EXPECT_TRUE(hw.buildSurface().indices.empty());
  EXPECT_TRUE(hw.buildGrid(vec3(16.0f, 0.0f, 16.0f)).empty());
  EXPECT_TRUE(hw.wetBoxes().empty());
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, MpmSdfCacheEvictsAndStaysBoundedAcrossManyCarves) {
  test::gValidationErrors = 0;
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.mpmMaxParticles = 4096;
  s.mpmMaxBricks = 256;
  s.mpmMaxSdfBricks = 64; // tiny 512 KiB SDF brick cap to force heavy eviction
  s.scanMinY = -8.0;
  s.scanMaxY = 32.0;

  auto flatFloor = [](const vec3& p) { return float(p.y); };
  HybridWater hw(flatFloor, s, &test::headless().ctx);

  // Sample > 30 distant regions (well above maxSdfBricks=64) to exercise FIFO eviction.
  for (int i = 0; i < 30; ++i) {
    const float ox = float(i) * 32.0f;
    hw.mpm()->ensureSdf(flatFloor, vec3(ox, -2.0f, 0.0f), vec3(ox + 6.0f, 6.0f, 6.0f));
    EXPECT_LE(hw.mpm()->sdfBrickCount(), s.mpmMaxSdfBricks);
  }
  EXPECT_EQ(hw.mpm()->sdfBrickCount(), s.mpmMaxSdfBricks);

  // Now carve a brand-new raised floor at y = 4 at a fresh site, invalidate, pour, and verify
  // particles collide cleanly with y = 4 (not falling through) and conserve exact mass!
  auto raisedFloor = [](const vec3& p) { return float(p.y) - 4.0f; };
  hw.setDensity(raisedFloor, {940.0, -4.0, -8.0}, {980.0, 16.0, 8.0});
  const double added = hw.pourSphere(vec3(960.0f, 7.0f, 0.0f), 1.5f);
  EXPECT_GT(added, 10.0);
  hw.advance(25);

  checkExactHybridBudget(hw);
  EXPECT_LE(hw.mpm()->sdfBrickCount(), s.mpmMaxSdfBricks);
  // All remaining MPM particles should stay above the raised floor y = 4 (within 1.5*dx margin).
  for (const auto& p : hw.mpm()->downloadParticles()) {
    EXPECT_GT(float(p.pos.y), 3.0f);
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, PlanetEquatorRadialDrainageAndLakeReservoir) {
  test::gValidationErrors = 0;
  constexpr double kRadius = 1000.0;

  // Spherical planet of radius 1000 m with a carved pit on the +X equator (y < -2, |z| < 8).
  // Lake sits on the +X equator for y >= 0 at elevation +2 m above datum.
  auto planetDensity = [](const vec3& p) {
    const float r = float(hlslpp::length(p));
    float elev = r - float(kRadius);
    // Raised shelf at +2 m outside the pit, carved basin down to -5 m for y in [-14, -2], |z| < 6.
    const bool inPit = float(p.x) > 900.0f && float(p.y) >= -14.0f && float(p.y) <= -1.0f &&
                       std::abs(float(p.z)) <= 6.0f;
    const bool inLake = float(p.x) > 900.0f && float(p.y) >= 0.0f && float(p.y) <= 14.0f &&
                        std::abs(float(p.z)) <= 6.0f;
    const float ground = inPit ? -5.0f : (inLake ? -1.0f : 4.0f);
    // Open channel connecting lake (y >= 0) to pit (y <= -1) at y in [-1, 0], |z| <= 4.
    const bool inChannel = float(p.x) > 900.0f && float(p.y) >= -1.0f && float(p.y) <= 0.0f &&
                           std::abs(float(p.z)) <= 4.0f;
    const float g = inChannel ? -1.0f : ground;
    return elev - g;
  };

  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.mpmMaxParticles = 16384;
  s.mpmMaxBricks = 512;
  s.planet = true;
  s.planetRadius = kRadius;
  s.scanMinY = -64.0;
  s.scanMaxY = 64.0;

  HybridWater hw(planetDensity, s, &test::headless().ctx);
  EXPECT_TRUE(hw.swe().isPlanet());
  EXPECT_GT(hw.swe().settings().planetFaceTiles, 0u);

  // Standing lake on the +X equator for upDir.y > 0 at elevation +2 m, bed -4 m.
  hw.setReservoir3D([](const vec3&, const vec3& upDir) -> std::optional<LayeredFlow::Standing> {
    if (float(upDir.x) > 0.9f && float(upDir.y) >= 0.0f && float(upDir.y) <= 0.015f &&
        std::abs(float(upDir.z)) <= 0.008f) {
      return LayeredFlow::Standing{1u, 2.0, -4.0};
    }
    return std::nullopt;
  });

  // Activate around the +X equator (1000, 0, 0).
  hw.activateBox3D({985.0, -18.0, -12.0}, {1015.0, 18.0, 12.0});
  hw.advance(40); // 2.0 simulated seconds

  checkExactHybridBudget(hw);
  EXPECT_GT(hw.exchanged(), 10.0) << "lake reservoir on planet equator should drain into carved pit";
  EXPECT_GT(hw.stored(), 10.0);

  // Surface mesh must live on the +X equator (r ~= 1000, x > 980) with radial outward normals!
  const VolumeSurface surf = hw.buildSurface();
  EXPECT_GT(surf.indices.size(), 12u);
  for (size_t i = 0; i < surf.positions.size(); ++i) {
    const vec3& p = surf.positions[i];
    const float r = float(hlslpp::length(p));
    EXPECT_GT(r, 990.0f);
    EXPECT_LT(r, 1015.0f);
    EXPECT_GT(float(p.x), 980.0f);
  }
  // Second buildSurface() without stepping must hit the tile mesh cache and match identically.
  const VolumeSurface surf2 = hw.buildSurface();
  EXPECT_EQ(surf2.positions.size(), surf.positions.size());
  EXPECT_EQ(surf2.indices.size(), surf.indices.size());
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, LargeLakeReservoirDoesNotExpandOrWakeWholeLake) {
  test::gValidationErrors = 0;
  // Flat walled shore basin next to a 1 km x 1 km lake reservoir (2 m deep):
  // Lake sits inside x in [0, 1000], z in [0, 1000] bounded by terrain banks at y = 6 m,
  // with a small carved shore pocket at x in [-5, 0], z in [0, 5].
  auto density = [](const vec3& p) {
    const bool inLake = float(p.x) >= 0.0f && float(p.x) <= 1000.0f &&
                        float(p.z) >= 0.0f && float(p.z) <= 1000.0f;
    const bool inPocket = float(p.x) >= -5.0f && float(p.x) <= 0.0f &&
                          float(p.z) >= 0.0f && float(p.z) <= 5.0f;
    return (inLake || inPocket) ? float(p.y) : (float(p.y) - 6.0f);
  };

  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.scanMinY = -4.0;
  s.scanMaxY = 12.0;

  HybridWater hw(density, s, &test::headless().ctx);
  // 1 km x 1 km standing lake reservoir on x in [0, 1000], z in [0, 1000] at level = 2.0 m.
  hw.setReservoir([](double x, double z) -> std::optional<LayeredFlow::Standing> {
    if (x >= 0.0 && x <= 1000.0 && z >= 0.0 && z <= 1000.0)
      return LayeredFlow::Standing{1u, 2.0, -4.0};
    return std::nullopt;
  });

  // Fill the shore pocket to lake level (2.0 m) so it equilibrates with the 1 km reservoir.
  hw.activateBox(-6.0, -2.0, 6.0, 6.0);
  hw.fillBox({-5.0, 0.0, 0.0}, {0.0, 2.0, 5.0});

  const auto t0 = std::chrono::steady_clock::now();
  hw.advance(80); // 4.0 simulated seconds: wet tile sleeps at tick 20, then neighbors sleep at tick 40
  const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();

  std::printf("[Bench] 1km x 1km lake + shore pocket (80 ticks): %.2f ms/tick, tiles=%zu, sleeping=%zu, active=%zu\n",
              ms / 80.0f, hw.stats().sweTiles, hw.stats().sleepingSweTiles, hw.stats().activeSweTiles);

  checkExactHybridBudget(hw);
  // Tile count MUST stay tiny around the shore pocket — never expanding across the 1 km lake!
  EXPECT_LT(hw.stats().sweTiles, 20u);
  // Tiles must settle and go to sleep!
  EXPECT_GT(hw.stats().sleepingSweTiles, 0u);
  EXPECT_EQ(hw.stats().activeSweTiles, 0u);
  // wetBoxes must cover only the shore solver tiles, NOT the 1 km lake.
  for (const auto& b : hw.wetBoxes()) {
    EXPECT_LT(b[3], 64.0f);
    EXPECT_LT(b[5], 64.0f);
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, PlanetCubeFaceSeamFlowCpuAndGpu) {
  test::gValidationErrors = 0;
  constexpr double kRadius = 200.0;

  // Spherical planet with a smooth channel sloping across the +X / +Y cube-sphere seam
  // (where x == y > 0, z ~= 0): higher on +X (elev = 0), lower on +Y (elev = -2).
  auto planetSlope = [](const vec3& p) {
    const float r = float(hlslpp::length(p));
    const float elev = r - float(kRadius);
    const vec3 d = r > 1e-4f ? p / r : vec3(1, 0, 0);
    // Floor slopes smoothly from 0 m on +X face toward -2 m on +Y face.
    const float floorY = -2.0f * std::clamp((float(d.y) - float(d.x)) * 3.0f + 0.5f, 0.0f, 1.0f);
    // Keep channel bounded in z so water stays near the +X/+Y seam.
    if (std::abs(float(d.z)) > 0.12f) return elev - 8.0f;
    return elev - floorY;
  };

  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.planet = true;
  s.planetRadius = kRadius;
  s.planetFaceTiles = 4; // 64 cells per face edge -> clear, compact seam
  s.scanMinY = -16.0;
  s.scanMaxY = 16.0;

  auto runSeam = [&](bool useGpu, bool moved = false) -> std::pair<double, size_t> {
    LayeredFlow flow(planetSlope, s);
    std::unique_ptr<GpuLayeredFlow> gpu;
    if (useGpu) {
      gpu = std::make_unique<GpuLayeredFlow>(test::headless().ctx);
      flow.useGpu(gpu.get(), true);
    }
    // Seed ~3 m deep water on face 0 (+X), right next to the +u (+Y) seam (cells are ~20 m^2).
    const LayeredFlow::TileKey srcTile{0, 3, 2, 0};
    for (i32 lz = 0; lz < 6; ++lz)
      for (i32 lx = 12; lx < 16; ++lx)
        flow.addVolume(srcTile, lx, lz, 0, 60.0);

    flow.advance(1);
    std::unique_ptr<GpuLayeredFlow> other;
    if (moved) {
      // A new device has neither tiles nor seams: it must get both.
      other = std::make_unique<GpuLayeredFlow>(test::headless().ctx);
      flow.useGpu(other.get(), true);
    }
    flow.advance(39);
    EXPECT_EQ(flow.storedQuanta() + flow.pendingQuanta() + flow.droppedQuanta(),
              flow.addedQuanta() + u64(flow.exchangedQuanta()));
    EXPECT_GT(flow.seamCount(), 0u);

    // Measure how much water crossed onto face 2 (+Y)!
    flow.syncToCpu();
    u64 faceYQuanta = 0;
    flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
      if (v.key.face != 2) return;
      for (const auto& L : *v.layers)
        if ((L.flags & LayeredFlow::kLayerValid) && !(L.flags & LayeredFlow::kLayerBoundary))
          faceYQuanta += L.waterQ;
    }, false);
    return {double(faceYQuanta) * LayeredFlow::kQuantum, flow.seamCount()};
  };

  const auto [cpuFaceY, cpuSeams] = runSeam(false);
  const auto [gpuFaceY, gpuSeams] = runSeam(true);
  const auto [movedFaceY, movedSeams] = runSeam(true, true);
  EXPECT_NEAR(movedFaceY, gpuFaceY, 1.0);
  EXPECT_EQ(movedSeams, gpuSeams);
  std::printf("[H4] Cube-sphere +X -> +Y seam flow: CPU=%.2f m^3 (%zu seams), GPU=%.2f m^3 (%zu seams)\n",
              cpuFaceY, cpuSeams, gpuFaceY, gpuSeams);

  EXPECT_GT(cpuFaceY, 15.0) << "water must flow across the +X/+Y cube-sphere seam on CPU";
  EXPECT_GT(gpuFaceY, 15.0) << "water must flow across the +X/+Y cube-sphere seam on GPU";
  EXPECT_NEAR(cpuFaceY, gpuFaceY, std::max(5.0, cpuFaceY * 0.15));
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, PlanetThreeSimultaneousCraterLakeBreaches) {
  test::gValidationErrors = 0;
  constexpr double kRadius = 1000.0;

  // Three crater lakes on +X, +Y, and +Z faces of a 1 km radius planet, each breached
  // into a carved downhill pit right beside its rim.
  auto density = [](const vec3& p) {
    const float r = float(hlslpp::length(p));
    const float elev = r - float(kRadius);
    const vec3 d = r > 1e-4f ? p / r : vec3(1, 0, 0);

    auto craterFloor = [&](float aAxis, float bTan, float cTan) -> float {
      if (aAxis < 0.9f) return 6.0f;
      const float x = bTan * float(kRadius);
      const float z = cTan * float(kRadius);
      if (std::abs(z) > 6.0f) return 6.0f;
      if (x >= 0.0f && x <= 14.0f) return -1.0f;   // lake basin
      if (x >= -1.0f && x < 0.0f) return -1.0f;    // breach channel
      if (x >= -14.0f && x < -1.0f) return -5.0f;  // carved downhill pit
      return 6.0f;
    };

    float g = 6.0f;
    g = std::min(g, craterFloor(float(d.x), float(d.y), float(d.z))); // +X crater
    g = std::min(g, craterFloor(float(d.y), float(d.z), float(d.x))); // +Y crater
    g = std::min(g, craterFloor(float(d.z), float(d.x), float(d.y))); // +Z crater
    return elev - g;
  };

  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.mpmMaxParticles = 16384;
  s.mpmMaxBricks = 512;
  s.planet = true;
  s.planetRadius = kRadius;
  s.scanMinY = -64.0;
  s.scanMaxY = 64.0;

  HybridWater hw(density, s, &test::headless().ctx);
  hw.setReservoir3D([](const vec3&, const vec3& upDir) -> std::optional<LayeredFlow::Standing> {
    const float R = float(kRadius);
    if (float(upDir.x) > 0.9f && float(upDir.y) * R >= 0.0f && float(upDir.y) * R <= 14.0f &&
        std::abs(float(upDir.z) * R) <= 6.0f)
      return LayeredFlow::Standing{1u, 2.0, -4.0};
    if (float(upDir.y) > 0.9f && float(upDir.z) * R >= 0.0f && float(upDir.z) * R <= 14.0f &&
        std::abs(float(upDir.x) * R) <= 6.0f)
      return LayeredFlow::Standing{2u, 2.0, -4.0};
    if (float(upDir.z) > 0.9f && float(upDir.x) * R >= 0.0f && float(upDir.x) * R <= 14.0f &&
        std::abs(float(upDir.y) * R) <= 6.0f)
      return LayeredFlow::Standing{3u, 2.0, -4.0};
    return std::nullopt;
  });

  // Activate all 3 crater breaches simultaneously across 3 planet faces.
  hw.activateBox3D({985.0, -18.0, -10.0}, {1015.0, 18.0, 10.0});   // +X
  hw.activateBox3D({-10.0, 985.0, -18.0}, {10.0, 1015.0, 18.0});   // +Y
  hw.activateBox3D({-18.0, -10.0, 985.0}, {18.0, 10.0, 1015.0});   // +Z

  const auto t0 = std::chrono::steady_clock::now();
  hw.advance(40);
  const float tickMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count() / 40.0f;
  const auto trades = hw.takeExchange();
  const VolumeSurface surf = hw.buildSurface();
  const VolumeGrid grid = hw.buildGrid(vec3(1000.0f, 0.0f, 0.0f), 128);

  std::printf("[Bench] 3 simultaneous planet crater-lake breaches: %.2f ms/tick, tiles=%zu, tris=%zu, exchanged=%.1f m^3\n",
              tickMs, hw.stats().sweTiles, surf.indices.size() / 3, hw.exchanged());

  checkExactHybridBudget(hw);
  EXPECT_GT(trades.count(1u) ? trades.at(1u) : 0.0, 10.0);
  EXPECT_GT(trades.count(2u) ? trades.at(2u) : 0.0, 10.0);
  EXPECT_GT(trades.count(3u) ? trades.at(3u) : 0.0, 10.0);
  EXPECT_LT(hw.stats().sweTiles, 60u);
  EXPECT_GT(surf.indices.size(), 36u);
  EXPECT_FALSE(grid.empty());
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, PlanetMultiEdgeCaveAndDropSeamGpuAndCpu) {
  test::gValidationErrors = 0;
  constexpr double kRadius = 200.0;

  // Multi-edge planet scene near the (+X, +Y, +Z) cube corner so seams span ALL 3 cube
  // edges (forcing sort reordering -> catches stale portalId bugs!), AND on face +Y right
  // across the +X/+Y seam a rock roof splits the column into a cave + open sky facing a
  // single tall open layer on face +X (two seams sharing one (tile, col, layer) -> catches
  // GPU seam write races!). A deep pit on +Z catches cross-face DROP event placement!
  auto density = [](const vec3& p) {
    const float r = float(hlslpp::length(p));
    const float elev = r - float(kRadius);
    const vec3 d = r > 1e-4f ? p / r : vec3(1, 0, 0);

    // Base open floor: -2 m on +X, -8 m deep pit on +Z (triggers DROP over +X/+Z seam!),
    // and on +Y a cave [-2, +1] under a 2 m roof [+1, +3] with open sky above +3.
    const bool onZ = float(d.z) >= float(d.x) && float(d.z) >= float(d.y);
    const bool onY = float(d.y) >= float(d.x) && float(d.y) >= float(d.z);
    if (onZ) return elev - (-8.0f);
    if (onY) {
      // Signed distance to solid floor (elev < -2) and solid roof slab (elev in [1, 3]).
      const float dFloor = elev - (-2.0f);
      const float dRoof = std::abs(elev - 2.0f) - 1.0f; // negative inside [1, 3]
      return std::min(dFloor, dRoof);
    }
    return elev - (-2.0f); // face +X: single tall open layer [-2, +sky)
  };

  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.planet = true;
  s.planetRadius = kRadius;
  s.planetFaceTiles = 4;
  s.scanMinY = -16.0;
  s.scanMaxY = 16.0;
  s.emitDrops = true;

  auto run = [&](bool useGpu) {
    LayeredFlow flow(density, s);
    std::unique_ptr<GpuLayeredFlow> gpu;
    if (useGpu) {
      gpu = std::make_unique<GpuLayeredFlow>(test::headless().ctx);
      flow.useGpu(gpu.get(), true);
    }
    // Activate corner tiles on +X (face 0), +Y (face 2), +Z (face 4) meeting at (+1, +1, +1).
    const LayeredFlow::TileKey tX{0, 3, 3, 0};
    const LayeredFlow::TileKey tY{2, 3, 3, 0};
    const LayeredFlow::TileKey tZ{4, 3, 3, 0};
    flow.addVolume(tX, 15, 15, 0, 120.0); // corner column touching BOTH +Y and +Z seams!
    flow.addVolume(tX, 15, 14, 0, 120.0);
    flow.addVolume(tX, 14, 15, 0, 120.0);
    // Ensure +Y and +Z corner tiles exist before stepping so all 3 edges + cave seams form.
    flow.addVolume(tY, 15, 15, 0, 1.0);
    flow.addVolume(tZ, 15, 15, 0, 1.0);

    flow.advance(20);
    // Exact 0-quanta conservation (would fail if GPU had any same-color layerState race!).
    EXPECT_EQ(flow.storedQuanta() + flow.pendingQuanta() + flow.droppedQuanta(),
              flow.addedQuanta() + u64(flow.exchangedQuanta()));
    EXPECT_GT(flow.seamCount(), 30u);

    auto drops = flow.takeDropEvents();
    EXPECT_GT(drops.size(), 0u);
    // Every seam DropEvent must sit near the (+X, +Z) or (+Y, +Z) seam in the (+,+,+) octant!
    for (const auto& ev : drops) {
      const float r = float(hlslpp::length(ev.pos));
      EXPECT_GT(r, float(kRadius) - 12.0f);
      EXPECT_LT(r, float(kRadius) + 12.0f);
      EXPECT_GT(float(ev.pos.z), 50.0f) << "seam drop landed on wrong cube edge!";
    }
    return flow.dropped();
  };

  const double cpuDrop = run(false);
  const double gpuDrop = run(true);
  std::printf("[H4] Multi-edge cave+drop corner seams: CPU dropped=%.2f m^3, GPU dropped=%.2f m^3\n",
              cpuDrop, gpuDrop);
  EXPECT_GT(cpuDrop, 10.0);
  EXPECT_GT(gpuDrop, 10.0);
  EXPECT_NEAR(cpuDrop, gpuDrop, std::max(5.0, cpuDrop * 0.2));
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, CheckpointSaveAndReloadPreservesExactVolume) {
  test::gValidationErrors = 0;
  // Tank with wall hole emitting live MPM splash particles mid-flight when checkpoint is saved!
  std::vector<Box> solids = {
      {{-1.0f, 0.0f, -1.0f}, {1.0f, 10.0f, 17.0f}},
      {{15.0f, 0.0f, -1.0f}, {17.0f, 10.0f, 17.0f}},
      {{-1.0f, 0.0f, -1.0f}, {17.0f, 10.0f, 1.0f}},
      {{-1.0f, 0.0f, 15.0f}, {17.0f, 10.0f, 17.0f}},
  };
  std::vector<Box> carves = {{{14.0f, 2.0f, 6.0f}, {18.0f, 5.0f, 10.0f}}};
  auto density = terrainWithBlocks(solids, carves);

  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.mpmMaxParticles = 16384;
  s.mpmMaxBricks = 512;
  s.scanMinY = -2.0;
  s.scanMaxY = 14.0;

  HybridWater hw1(density, s, &test::headless().ctx);
  hw1.activateBox(0.0, 0.0, 32.0, 16.0);
  hw1.fillBox({1.0, 0.0, 1.0}, {15.0, 8.0, 15.0});
  hw1.pourSphere(vec3(22.0f, 6.0f, 8.0f), 1.5f); // live splash particles in flight!
  hw1.advance(10);
  checkExactHybridBudget(hw1);

  const u64 savedAddedQ = hw1.addedQuanta();
  const u64 savedStoredQ = hw1.storedQuanta();
  const u64 savedMpmQ = hw1.mpmStoredQuanta();
  EXPECT_GT(savedMpmQ, 0u);

  const auto tmpDir = std::filesystem::temp_directory_path();
  const std::string editsPath = (tmpDir / "lava_h5_edits.tmp").string();
  const std::string waterPath = (tmpDir / "lava_h5_water.tmp").string();
  std::filesystem::remove(editsPath);
  std::filesystem::remove(waterPath);
  {
    std::ofstream f(editsPath, std::ios::binary);
    f << "dummy-terrain-edits-v2";
  }

  WaterPages save;
  hw1.capture(save);
  EXPECT_TRUE(save.hasHybrid());
  const u64 endOffset = save.commit(waterPath, 0, editsPath);
  EXPECT_GT(endOffset, 0u);

  WaterPages loaded = WaterPages::open(waterPath, endOffset, editsPath);
  EXPECT_TRUE(loaded.hasHybrid());
  EXPECT_NO_THROW(loaded.checkHybrid(s.spacing, s.planet));

  HybridWater hw2(density, s, &test::headless().ctx);
  hw2.restore(loaded);
  EXPECT_EQ(hw2.addedQuanta(), savedAddedQ);
  EXPECT_EQ(hw2.storedQuanta(), savedStoredQ);
  EXPECT_EQ(hw2.mpmStoredQuanta(), savedMpmQ);
  checkExactHybridBudget(hw2);

  // Advance reloaded solver 20 more ticks and verify exact conservation continues!
  hw2.advance(20);
  checkExactHybridBudget(hw2);
  EXPECT_EQ(test::gValidationErrors, 0);

  std::filesystem::remove(editsPath);
  std::filesystem::remove(waterPath);
}

// Switching ray tracing makes a new device: the water goes along, a splash
// in the air included, and runs on there.
TEST(CmsHybridWater, MovesToAnotherDeviceExactly) {
  test::gValidationErrors = 0;
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmMaxParticles = 16384;
  s.mpmMaxBricks = 512;
  s.scanMinY = -2.0;
  s.scanMaxY = 14.0;
  HybridWater hw(terrainWithBlocks({}, {}), s, &test::headless().ctx);
  hw.activateBox(0.0, 0.0, 32.0, 16.0);
  hw.fillBox({1.0, 0.0, 1.0}, {15.0, 4.0, 15.0});
  hw.pourSphere(vec3(22.0f, 8.0f, 8.0f), 1.5f);
  hw.advance(5);
  const u64 stored = hw.storedQuanta(), flying = hw.mpmStoredQuanta();
  ASSERT_GT(flying, 0u);

  hw.moveTo(&test::headless().ctx);
  EXPECT_EQ(hw.storedQuanta(), stored);
  EXPECT_EQ(hw.mpmStoredQuanta(), flying);
  hw.advance(10);
  checkExactHybridBudget(hw);

  hw.moveTo(nullptr); // the splash lands in the 2.5D water
  EXPECT_EQ(hw.mpmStoredQuanta(), 0u);
  checkExactHybridBudget(hw);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, QuadtreeTwoToOneAnd10KmRiverBenchmark) {
  test::gValidationErrors = 0;
  // 1) 2:1 cross-level flow test: level 0 (1 m, x in [0, 16]) flowing into level 1 (2 m, x in [16, 48])
  auto flatSlope = [](const vec3& p) {
    if (float(p.z) < 0.0f || float(p.z) > 16.0f) return float(p.y) - 8.0f;
    return float(p.y) + std::max(0.0f, float(p.x) * 0.05f);
  };

  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -8.0;
  s.scanMaxY = 12.0;

  auto run2to1 = [&](bool useGpu) -> double {
    LayeredFlow flow(flatSlope, s);
    std::unique_ptr<GpuLayeredFlow> gpu;
    if (useGpu) {
      gpu = std::make_unique<GpuLayeredFlow>(test::headless().ctx);
      flow.useGpu(gpu.get(), true);
    }
    // Fine tile at level 0: x in [0, 16), z in [0, 16)
    flow.activateTile({0, 0, 0, 0});
    // Coarse neighbor tile at level 1: tx=1 -> x in [32, 64)? Wait: level 1 span is 32 m,
    // so tx=0 covers [0, 32), tx=1 covers [32, 64)! Place fine tiles at tx=0,1 (x in [0, 32))
    // bordering coarse tile {0, 1, 0, 1} (x in [32, 64))!
    flow.activateTile({0, 1, 0, 0});
    flow.activateTile({0, 1, 0, 1});
    EXPECT_GT(flow.seamCount(), 0u);

    for (i32 lz = 2; lz < 14; ++lz)
      for (i32 lx = 8; lx < 16; ++lx)
        flow.addVolume({0, 1, 0, 0}, lx, lz, 0, 3.0);

    flow.advance(30);
    EXPECT_EQ(flow.storedQuanta() + flow.pendingQuanta() + flow.droppedQuanta(),
              flow.addedQuanta() + u64(flow.exchangedQuanta()));
    flow.syncToCpu();
    u64 coarseQ = 0;
    flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
      if (v.key.level != 1) return;
      for (const auto& L : *v.layers)
        if ((L.flags & LayeredFlow::kLayerValid) && !(L.flags & LayeredFlow::kLayerBoundary))
          coarseQ += L.waterQ;
    }, false);
    return double(coarseQ) * LayeredFlow::kQuantum;
  };

  const double cpuCoarse = run2to1(false);
  const double gpuCoarse = run2to1(true);
  std::printf("[H5] 2:1 cross-level flow (L0 -> L1): CPU=%.2f m^3, GPU=%.2f m^3\n", cpuCoarse, gpuCoarse);
  EXPECT_GT(cpuCoarse, 40.0);
  EXPECT_GT(gpuCoarse, 40.0);
  EXPECT_NEAR(cpuCoarse, gpuCoarse, std::max(5.0, cpuCoarse * 0.15));

  // 2) 10 km river benchmark at level 2 (4 m cells, 64 m tiles -> 160 tiles = 10.24 km long!)
  auto riverCol = [](const LayeredFlow::TileKey& tk, i32 lx, i32 lz, LayeredFlow::Interval out[4]) -> u32 {
    const double h = 1.0 * double(1u << tk.level);
    const double x = (double(tk.tx * LayeredFlow::kTileSide + lx) + 0.5) * h;
    const double z = (double(tk.tz * LayeredFlow::kTileSide + lz) + 0.5) * h;
    const float bed = float(50.0 - x * 0.004 + (std::abs(z - 32.0) > 20.0 ? 8.0 : 0.0));
    out[0] = {bed, LayeredFlow::kSkyCeil};
    return 1;
  };
  LayeredFlow::Settings rs;
  rs.spacing = 1.0;
  LayeredFlow river(riverCol, rs);
  GpuLayeredFlow gpu(test::headless().ctx);
  river.useGpu(&gpu, true);

  for (i32 tx = 0; tx < 160; ++tx) {
    river.activateTile({0, tx, 0, 2});
    for (i32 lz = 4; lz < 12; ++lz)
      for (i32 lx = 0; lx < 16; ++lx)
        river.addVolume({0, tx, 0, 2}, lx, lz, 0, 32.0); // 2 m deep across 4x4 m cells
  }
  river.advance(2); // warm-up upload
  const auto t0 = std::chrono::steady_clock::now();
  river.advance(20);
  const float riverMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count() / 20.0f;
  std::printf("[Bench] 10.24 km river (160 level-2 tiles, 4 m cells): %.3f ms/tick (substeps=%u, VRAM=%.1f MiB)\n",
              riverMs, river.stats().substeps, double(gpu.deviceBytes()) / (1024.0 * 1024.0));

  EXPECT_EQ(river.storedQuanta() + river.pendingQuanta() + river.droppedQuanta(),
            river.addedQuanta() + u64(river.exchangedQuanta()));
  EXPECT_LT(riverMs, 5.0f);
  EXPECT_EQ(test::gValidationErrors, 0);
}

namespace {

struct MeshSummary {
  size_t triangles = 0;
  double area = 0.0;
  size_t badIndex = 0;
  size_t downFacing = 0;
  size_t againstNormals = 0; // winding disagrees with the vertex normals
};

MeshSummary summarize(const std::vector<SurfaceVertex>& v, const std::vector<u32>& idx, bool flat) {
  MeshSummary m;
  m.triangles = idx.size() / 3;
  for (size_t i = 0; i + 2 < idx.size(); i += 3) {
    if (idx[i] >= v.size() || idx[i + 1] >= v.size() || idx[i + 2] >= v.size()) {
      ++m.badIndex;
      continue;
    }
    const auto P = [&](u32 k) { return vec3(v[k].position[0], v[k].position[1], v[k].position[2]); };
    const vec3 cr = hlslpp::cross(P(idx[i + 1]) - P(idx[i]), P(idx[i + 2]) - P(idx[i]));
    m.area += 0.5 * double(float(hlslpp::length(cr)));
    if (flat && float(cr.y) <= 0.0f) ++m.downFacing;
    const auto N = [&](u32 k) { return vec3(v[k].normal[0], v[k].normal[1], v[k].normal[2]); };
    if (float(hlslpp::dot(cr, N(idx[i]) + N(idx[i + 1]) + N(idx[i + 2]))) < 0.0f) ++m.againstNormals;
  }
  return m;
}

std::vector<SurfaceVertex> toVertices(const VolumeSurface& s) {
  std::vector<SurfaceVertex> out(s.positions.size());
  for (size_t i = 0; i < out.size(); ++i)
    out[i] = SurfaceVertex{{float(s.positions[i].x), float(s.positions[i].y), float(s.positions[i].z)},
                           {float(s.normals[i].x), float(s.normals[i].y), float(s.normals[i].z)},
                           {0.0f, 0.0f}};
  return out;
}

// water.glsl's floodMapDepth / floodMapInside on the CPU, over a map's bytes:
// what the renderer will read from the publication.
struct MapReader {
  const VolumeGrid& g;
  const float* f;
  MapReader(const VolumeGrid& grid, const std::vector<u8>& bytes)
      : g(grid), f(reinterpret_cast<const float*>(bytes.data())) {}
  float texel(u32 x, u32 y) const { return f[size_t(y) * g.width + x]; }
  bool coord(const vec3& p, double& u, double& v, double& hgt) const {
    u = p.x, v = p.z, hgt = p.y;
    if (texel(0, 0) < 1.5f) return true;
    const vec3 c(texel(1, 0), texel(2, 0), texel(3, 0));
    const vec3 t1(texel(4, 0), texel(5, 0), texel(6, 0));
    const vec3 t2(texel(7, 0), texel(8, 0), texel(9, 0));
    const float w = float(hlslpp::dot(p, c)), len = float(hlslpp::length(p));
    if (!(w > 0.5f * len)) return false;
    u = float(hlslpp::dot(p, t1)) / w, v = float(hlslpp::dot(p, t2)) / w, hgt = len;
    return true;
  }
  double cell(i64 ix, i64 iz, double hgt, double margin, double& sheet) const {
    if (ix < 0 || iz < 0 || ix >= i64(g.cells[0]) || iz >= i64(g.cells[2])) return 0.0;
    const u32 x = u32(4 * ix), y = u32(iz + 1);
    const double f0 = texel(x, y), s0 = texel(x + 1, y), f1 = texel(x + 2, y), s1 = texel(x + 3, y);
    bool in0 = hgt < s0 && hgt >= f0, in1 = hgt < s1 && hgt >= f1;
    if (!in0 && !in1) in0 = hgt < s0 && hgt >= f0 - margin, in1 = hgt < s1 && hgt >= f1 - margin;
    if (in0 || in1) {
      sheet = std::max(sheet, in0 ? s0 - f0 : s1 - f1);
      return (in0 ? s0 : s1) - hgt;
    }
    const double under = std::max(f0 <= s0 ? s0 - hgt : -1e30, f1 <= s1 ? s1 - hgt : -1e30);
    return under > -margin ? std::min(under, 0.0) : 0.0;
  }
  double depth(const vec3& p) const {
    double u, v, hgt;
    if (!coord(p, u, v, hgt)) return 0.0;
    const double h = g.cell;
    const double cu = (u - double(g.origin[0]) * h) / h - 0.5, cv = (v - double(g.origin[2]) * h) / h - 0.5;
    const i64 i = i64(std::floor(cu)), j = i64(std::floor(cv));
    const double fx = cu - double(i), fz = cv - double(j), m = 1.0 + h;
    double sheet = 0.0;
    const double a = cell(i, j, hgt, m, sheet) * (1 - fx) + cell(i + 1, j, hgt, m, sheet) * fx;
    const double b = cell(i, j + 1, hgt, m, sheet) * (1 - fx) + cell(i + 1, j + 1, hgt, m, sheet) * fx;
    return std::clamp(a * (1 - fz) + b * fz, 0.0, sheet);
  }
  size_t wetCells() const {
    size_t n = 0;
    for (u32 z = 0; z < g.cells[2]; ++z)
      for (u32 x = 0; x < g.cells[0]; ++x) n += std::abs(texel(4 * x, z + 1)) < 1e30f; // not empty, nor dry ground
    return n;
  }
};

// Every wet column's depth against the map's at its floor, as the renderer
// samples the ground. The map reads between cells, so where neighbouring
// surfaces differ (planet cells do not line up with columns) its depth may
// stray by that much: each column may be off by its own surface's roughness
// against its eight neighbours, plus 5 cm. Flat cells on columns read exactly.
void checkMapDepths(HybridWater& hw, const VolumeGrid& g, const std::vector<u8>& bytes, const char* name) {
  const MapReader map(g, bytes);
  auto& swe = hw.swe();
  swe.syncWetTiles();
  constexpr i32 kSide = LayeredFlow::kTileSide;
  double errSum = 0.0, roughSum = 0.0;
  size_t n = 0, off = 0;
  swe.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
    if (!v.hasWater) return;
    // The top water layer of each column: floor and surface.
    std::array<float, LayeredFlow::kTileCols> floor{}, surf{};
    surf.fill(-1e30f);
    for (u32 c = 0; c < LayeredFlow::kTileCols; ++c)
      for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
        const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
        if (!(L.flags & LayeredFlow::kLayerValid)) break;
        if (L.flags & LayeredFlow::kLayerBoundary) continue;
        const double depth = double(L.waterQ) * HybridWater::kQuantum / double((*v.area)[c]);
        if (depth <= 0.005 || (L.floorY < floor[c] && surf[c] > -1e30f)) continue;
        floor[c] = L.floorY;
        surf[c] = float(std::min(double(L.floorY) + depth, double(L.ceilY)));
      }
    for (i32 lz = 1; lz < kSide - 1; ++lz)
      for (i32 lx = 1; lx < kSide - 1; ++lx) {
        const u32 c = u32(lz * kSide + lx);
        if (surf[c] - floor[c] < 0.5f) continue; // thin edges blend with dry neighbours
        double rough = 0.0;
        bool inner = true;
        for (i32 dz = -1; dz <= 1; ++dz)
          for (i32 dx = -1; dx <= 1; ++dx) {
            const u32 nc = u32((lz + dz) * kSide + lx + dx);
            inner = inner && surf[nc] > -1e30f;
            rough = std::max(rough, std::abs(double(surf[nc]) - double(surf[c])));
          }
        if (!inner) continue;
        const double got = map.depth(swe.worldPos(v.key, lx + 0.5, lz + 0.5, double(floor[c]) + 0.01));
        const double err = std::abs(got - (double(surf[c]) - double(floor[c]) - 0.01));
        errSum += err;
        roughSum += rough;
        off += err > rough + 0.05;
        ++n;
      }
  }, false);
  ASSERT_GT(n, 0u) << name;
  std::printf("[optical map] %s: %zu columns, mean depth error %.3f m (surface roughness %.3f m), %zu beyond it\n",
              name, n, errSum / double(n), roughSum / double(n), off);
  EXPECT_LE(off, n / 100) << name;
}

// The GPU publication against the CPU mesher and grid on the same state.
void compareDrawWithCpu(HybridWater& hw, const vec3& focus, bool flat, const char* name) {
  auto draw = hw.buildDraw(focus, VK_QUEUE_FAMILY_IGNORED);
  ASSERT_TRUE(draw) << name;
  std::vector<SurfaceVertex> gv;
  std::vector<u32> gi;
  std::vector<u8> grid;
  hw.gpuSwe()->readDraw(*draw, gv, gi, grid);

  const VolumeSurface cpuMesh = hw.buildSurface(&focus); // streaks face the same eye
  const VolumeGrid cpuGrid = hw.buildGrid(focus, 256);
  const auto gpu = summarize(gv, gi, flat);
  const auto cpu = summarize(toVertices(cpuMesh), cpuMesh.indices, flat);
  // The optical map: the same header, and the same four floats per cell.
  ASSERT_EQ(grid.size(), cpuGrid.rgba.size()) << name;
  ASSERT_TRUE(draw->grid.map) << name;
  const MapReader gpuMap(draw->grid, grid), cpuMap(cpuGrid, cpuGrid.rgba);
  for (u32 i = 0; i < 10; ++i) EXPECT_EQ(gpuMap.texel(i, 0), cpuMap.texel(i, 0)) << name;
  size_t gridDiff = 0;
  const size_t gpuWet = gpuMap.wetCells(), cpuWet = cpuMap.wetCells();
  for (u32 z = 1; z < cpuGrid.height; ++z)
    for (u32 x = 0; x < cpuGrid.width; ++x)
      if (std::abs(double(gpuMap.texel(x, z)) - double(cpuMap.texel(x, z))) > 2e-3) {
        ++gridDiff;
        x |= 3; // one per cell
      }
  std::printf("[GPU mesh] %s: GPU %zu tris %.2f m^2 (%zu verts, %zu against normals) | CPU %zu tris %.2f m^2 "
              "(%zu verts, %zu against normals) | map cells %zu vs %zu, %zu differ\n",
              name, gpu.triangles, gpu.area, gv.size(), gpu.againstNormals, cpu.triangles, cpu.area,
              cpuMesh.positions.size(), cpu.againstNormals, gpuWet, cpuWet, gridDiff);
  EXPECT_EQ(gpu.badIndex, 0u) << name;
  EXPECT_EQ(gpu.downFacing, 0u) << name;
  EXPECT_EQ(gpu.triangles, cpu.triangles) << name;
  EXPECT_EQ(gpu.againstNormals, cpu.againstNormals) << name;
  EXPECT_NEAR(gpu.area, cpu.area, std::max(1e-3 * cpu.area, 0.01)) << name;
  EXPECT_LE(gridDiff, cpuWet / 1000) << name;
  EXPECT_NEAR(double(gpuWet), double(cpuWet), double(cpuWet) / 1000.0 + 1.0) << name;
  checkMapDepths(hw, draw->grid, grid, name);
}

} // namespace

TEST(CmsHybridWater, GpuMeshAndGridMatchCpuReference) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // Flat: a walled tank (rock-wall extrapolation on every shore) over a floor.
  {
    auto tank = terrainWithBlocks({{vec3(0, 0, 0), vec3(48, 6, 48)}}, {{vec3(8, 0, 8), vec3(40, 8, 40)}});
    HybridWater::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -4.0;
    s.scanMaxY = 16.0;
    s.meshLodNear = 0.0f; // full detail: compared triangle for triangle
    HybridWater hw(tank, s, &test::headless().ctx);
    hw.fillBox({8, 0, 8}, {40, 3, 40});
    hw.advance(6);
    compareDrawWithCpu(hw, vec3(24, 2, 24), true, "flat tank");
    // A splash still in flight: its CPU-meshed surface goes into the
    // publication first. Too early for any particle to be absorbed, which
    // would land on the CPU tiles after the tick and reach the GPU one step
    // later (a one-tick lag on screen, but not comparable here).
    hw.pourSphere(vec3(24, 7, 24), 1.5f);
    hw.advance(2);
    ASSERT_GT(hw.stats().mpmParticles, 0u);
    compareDrawWithCpu(hw, vec3(24, 2, 24), false, "flat tank + splash");
  }
  // Planet: a sea band poured on face +X.
  {
    constexpr float R = 300.0f;
    auto planet = [](const vec3& p) {
      const float r = float(hlslpp::length(p));
      const vec3 d = p / r;
      return (r - R) - 40.0f * std::abs(float(d.y));
    };
    HybridWater::Settings s;
    s.spacing = 1.0;
    s.planet = true;
    s.planetRadius = R;
    s.scanMinY = -32.0;
    s.scanMaxY = 32.0;
    s.meshLodNear = 0.0f;
    HybridWater hw(planet, s, &test::headless().ctx);
    // Pours this big skip the splash solver and fill the 2.5D water directly,
    // so no absorbed particle lands on the CPU tiles between tick and mesh.
    for (int i = -3; i <= 3; ++i) {
      const float a = 0.04f * float(i);
      hw.pourSphere(vec3(R * std::cos(a), 1.0f, R * std::sin(a)), 12.0f);
    }
    hw.advance(6);
    ASSERT_EQ(hw.stats().mpmParticles, 0u);
    compareDrawWithCpu(hw, vec3(R, 0, 0), false, "planet sea");
    // Settled, the sea reads its depth from the map as the columns hold it.
    hw.advance(80);
    auto draw = hw.buildDraw(vec3(R, 0, 0), VK_QUEUE_FAMILY_IGNORED);
    ASSERT_TRUE(draw);
    std::vector<SurfaceVertex> v;
    std::vector<u32> i;
    std::vector<u8> bytes;
    hw.gpuSwe()->readDraw(*draw, v, i, bytes);
    checkMapDepths(hw, draw->grid, bytes, "planet sea, settled");
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

// The mesh carries the solver's velocity for flood.frag's running water, along
// the optical map's axes: a mound let go runs away from its middle.
TEST(CmsHybridWater, GpuMeshCarriesTheWatersVelocity) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  constexpr float R = 300.0f;
  for (const bool planet : {false, true}) {
    HybridWater::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -4.0;
    s.scanMaxY = 24.0;
    s.meshLodNear = 0.0f;
    s.planet = planet;
    s.planetRadius = R;
    const auto ground = [planet](const vec3& p) {
      return planet ? float(hlslpp::length(p)) - R : float(p.y);
    };
    HybridWater hw(ground, s, &test::headless().ctx);
    const vec3 middle = planet ? vec3(R, 0, 0) : vec3(16, 0, 16);
    if (planet)
      hw.pourSphere(middle, 8.0f);
    else
      hw.fillBox({10, 0, 10}, {22, 3, 22});
    hw.advance(8);
    auto draw = hw.buildDraw(middle, VK_QUEUE_FAMILY_IGNORED);
    ASSERT_TRUE(draw);
    std::vector<SurfaceVertex> verts;
    std::vector<u32> idx;
    std::vector<u8> bytes;
    hw.gpuSwe()->readDraw(*draw, verts, idx, bytes);
    const auto& h = draw->grid.header;
    vec3 t1(1, 0, 0), t2(0, 0, 1);
    if (planet) {
      t1 = hlslpp::normalize(vec3(h[4], h[5], h[6]));
      t2 = hlslpp::normalize(vec3(h[7], h[8], h[9]));
    }
    size_t moving = 0, outward = 0, open = 0, sheets = 0;
    float fastest = 0.0f;
    for (const auto& v : verts) {
      if (v.uv[1] > -50.0f) continue; // a streak or a lip
      ++sheets;
      const bool sky = v.uv[1] < -200.0f;
      open += sky;
      const vec3 flow = t1 * v.uv[0] + t2 * (v.uv[1] + (sky ? 300.0f : 100.0f));
      const float speed = float(hlslpp::length(flow));
      fastest = std::max(fastest, speed);
      const vec3 off = vec3(v.position[0], v.position[1], v.position[2]) - middle;
      const float out = float(hlslpp::dot(off, flow));
      if (speed < 0.5f || std::hypot(float(hlslpp::dot(off, t1)), float(hlslpp::dot(off, t2))) < 3.0f) continue;
      ++moving;
      outward += out > 0.0f;
    }
    std::printf("[velocity] %s: %zu of %zu moving vertices run outward, fastest %.1f m/s\n",
                planet ? "planet" : "flat", outward, moving, fastest);
    ASSERT_GT(moving, 100u);
    EXPECT_GT(outward, moving * 95 / 100);
    EXPECT_EQ(open, sheets); // nothing overhead
    EXPECT_LT(fastest, 12.1f);
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Quads that meet at a corner agree on its height, on both mesh paths. Each
// used to put its own surface in place of a neighbour that was dry or more
// than 2 m away, so steep running water came apart into tilted diamonds. Nor
// does the ground under it look deeper under water than it is.
TEST(CmsHybridWater, SteepWaterIsOneSheet) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // Down a diagonal, steeper than 45 degrees, with bumps that part the water.
  const auto ground = [](const vec3& p) {
    const float x = p.x, z = p.z;
    const float top = 60.0f - 1.25f * (x + z) + 0.4f * std::sin(1.3f * x) * std::cos(1.7f * z);
    return (float(p.y) - std::max(top, 0.0f)) * 0.5f;
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -4.0;
  s.scanMaxY = 80.0;
  s.meshLodNear = 0.0f;
  HybridWater hw(ground, s, &test::headless().ctx);
  for (int i = 0; i < 6; ++i) hw.fillBox({4.0 + i, 20.0, 9.0 - i}, {8.0 + i, 50.0, 13.0 - i});
  hw.advance(12);
  auto draw = hw.buildDraw(vec3(16, 20, 16), VK_QUEUE_FAMILY_IGNORED);
  ASSERT_TRUE(draw);
  std::vector<SurfaceVertex> gv, cv;
  std::vector<u32> gi, ci;
  std::vector<u8> grid;
  hw.gpuSwe()->readDraw(*draw, gv, gi, grid);
  hw.buildSurfaceInto(cv, ci, nullptr);
  {
    // A film alone: a few centimetres laid down a bare slope.
    const auto bare = [](const vec3& p) { return (float(p.y) - std::max(60.0f - 1.25f * (float(p.x) + float(p.z)), 0.0f)) * 0.5f; };
    HybridWater film(bare, s, &test::headless().ctx);
    std::vector<vec3> laid;
    for (float x = 4; x < 20; x += 0.5f)
      for (float z = 4; z < 20; z += 0.5f) laid.push_back(vec3(x, 60.0f - 1.25f * (std::floor(x) + std::floor(z) + 1.0f) + 0.05f, z));
    film.fillTo(laid);
    film.advance(1);
    const VolumeGrid g = film.buildGrid(vec3(12, 30, 12), 256);
    const MapReader map(g, g.rgba);
    double seen = 0, held = film.stored() / 256;
    size_t n = 0;
    for (float x = 6.2f; x < 18; x += 0.6f)
      for (float z = 6.2f; z < 18; z += 0.6f, ++n) seen += map.depth(vec3(x, 60.0f - 1.25f * (x + z) - 0.2f, z)); // drawn 20 cm low
    std::printf("[steep] a film of %.3f m on average reads as %.3f m\n", held, seen / n);
    EXPECT_GT(held, 0.01);
    EXPECT_LT(seen / n, 3 * held);
  }
  const auto torn = [&](const std::vector<SurfaceVertex>& v, const std::vector<u32>& idx, const char* name) {
    std::map<std::pair<int, int>, std::vector<float>> corners;
    for (const u32 i : idx) {
      const auto& p = v[i].position;
      const float x = std::round(p[0]), z = std::round(p[2]);
      if (std::abs(p[0] - x) > 1e-3f || std::abs(p[2] - z) > 1e-3f || std::abs(v[i].normal[1]) < 1e-3f) continue;
      corners[{int(x), int(z)}].push_back(p[1]);
    }
    size_t apart = 0;
    float worst = 0;
    for (auto& [at, y] : corners) {
      std::sort(y.begin(), y.end());
      float gap = 0;
      for (size_t k = 1; k < y.size(); ++k) gap = std::max(gap, y[k] - y[k - 1]);
      apart += gap > 0.01f;
      worst = std::max(worst, gap);
    }
    std::printf("[steep] %s: %zu of %zu corners torn, by up to %.2f m\n", name, apart, corners.size(), worst);
    EXPECT_GT(corners.size(), 100u) << name;
    return double(apart) / double(corners.size());
  };
  EXPECT_LT(torn(gv, gi, "GPU"), 0.05);
  EXPECT_LT(torn(cv, ci, "CPU"), 0.05);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// The surface has no holes where water stands: over every point the ground is
// tinted at as under water there is a surface, up a wave's front, along a shore
// askew to the columns and wherever neighbouring columns differ by more than
// any slope. And none of it stands upright under the water, as the lips of
// falls did all over a pool's steep bed.
TEST(CmsHybridWater, TheSurfaceCoversTheWaterAndNothingStandsInIt) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  struct Case {
    const char* name;
    std::function<float(const vec3&)> ground;
    std::function<void(HybridWater&)> pour;
    int ticks;
  };
  // A steep-sided bowl, and level ground a tall block of water is let go on.
  const auto bowl = [](const vec3& p) {
    const float r = std::hypot(float(p.x) - 24.0f, float(p.z) - 24.0f);
    return (float(p.y) - std::min(1.6f * std::max(r - 4.0f, 0.0f), 24.0f)) * 0.5f;
  };
  const Case cases[] = {
      {"bowl", bowl, [](HybridWater& w) { w.fillBox({12, 0, 12}, {30, 20, 36}); }, 12},
      {"wave", [](const vec3& p) { return float(p.y) - 0.15f * (float(p.x) + 0.6f * float(p.z)) * 0.5f; },
       [](HybridWater& w) {
         for (int i = 0; i < 12; ++i) w.fillBox({14.0 + i, 0, 26.0 - i}, {22.0 + i, 14, 34.0 - i});
       }, 6},
  };
  for (const Case& c : cases) {
    HybridWater::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -4.0;
    s.scanMaxY = 40.0;
    s.meshLodNear = 0.0f;
    HybridWater hw(c.ground, s, &test::headless().ctx);
    c.pour(hw);
    hw.advance(c.ticks);
    auto draw = hw.buildDraw(vec3(24, 10, 24), VK_QUEUE_FAMILY_IGNORED);
    ASSERT_TRUE(draw);
    std::vector<SurfaceVertex> gv, cv;
    std::vector<u32> gi, ci;
    std::vector<u8> grid;
    hw.gpuSwe()->readDraw(*draw, gv, gi, grid);
    hw.buildSurfaceInto(cv, ci, nullptr);
    const MapReader map(draw->grid, grid);
    const auto check = [&](const std::vector<SurfaceVertex>& v, const std::vector<u32>& idx, const char* path) {
      // The surface's heights over a grid of points, from its triangles.
      constexpr int kN = 192; // 0.25 m
      std::vector<float> top(size_t(kN) * kN, -1e30f);
      size_t upright = 0;
      const auto each = [&](const float* a, const float* b, const float* p, auto&& fn) {
        const float det = (b[0] - a[0]) * (p[2] - a[2]) - (p[0] - a[0]) * (b[2] - a[2]);
        if (std::abs(det) < 1e-7f) return;
        const int x0 = std::max(0, int(std::min({a[0], b[0], p[0]}) * 4 - 1)), x1 = std::min(kN - 1, int(std::max({a[0], b[0], p[0]}) * 4 + 1));
        const int z0 = std::max(0, int(std::min({a[2], b[2], p[2]}) * 4 - 1)), z1 = std::min(kN - 1, int(std::max({a[2], b[2], p[2]}) * 4 + 1));
        for (int z = z0; z <= z1; ++z)
          for (int x = x0; x <= x1; ++x) {
            const float px = (float(x) + 0.37f) / 4, pz = (float(z) + 0.41f) / 4;
            const float u = ((px - a[0]) * (p[2] - a[2]) - (p[0] - a[0]) * (pz - a[2])) / det;
            const float w = ((b[0] - a[0]) * (pz - a[2]) - (px - a[0]) * (b[2] - a[2])) / det;
            if (u >= -1e-4f && w >= -1e-4f && u + w <= 1.0002f) fn(size_t(z) * kN + x, a[1] + u * (b[1] - a[1]) + w * (p[1] - a[1]));
          }
      };
      for (size_t t = 0; t + 2 < idx.size(); t += 3)
        each(v[idx[t]].position, v[idx[t + 1]].position, v[idx[t + 2]].position,
             [&](size_t at, float y) { top[at] = std::max(top[at], y); });
      for (size_t t = 0; t + 2 < idx.size(); t += 3) {
        const auto& a = v[idx[t]];
        if (std::abs(a.normal[1]) > 1e-3f || a.uv[1] > 0.5f) continue;
        const float x = (a.position[0] + v[idx[t + 1]].position[0] + v[idx[t + 2]].position[0]) / 3 + 0.05f * a.normal[0];
        const float z = (a.position[2] + v[idx[t + 1]].position[2] + v[idx[t + 2]].position[2]) / 3 + 0.05f * a.normal[2];
        const float y = std::max({a.position[1], v[idx[t + 1]].position[1], v[idx[t + 2]].position[1]});
        const int gx = int(x * 4), gz = int(z * 4);
        if (gx >= 0 && gz >= 0 && gx < kN && gz < kN && top[size_t(gz) * kN + gx] > y + 0.2f) ++upright;
      }
      size_t wet = 0, bare = 0;
      for (int z = 0; z < kN; ++z)
        for (int x = 0; x < kN; ++x) {
          const float px = (float(x) + 0.37f) / 4, pz = (float(z) + 0.41f) / 4;
          float lo = -4, hi = 40; // the ground there
          for (int i = 0; i < 24; ++i) (c.ground(vec3(px, 0.5f * (lo + hi), pz)) < 0 ? lo : hi) = 0.5f * (lo + hi);
          if (map.depth(vec3(px, hi + 0.01f, pz)) < 0.25) continue;
          ++wet;
          bare += top[size_t(z) * kN + x] < hi - 0.25f;
        }
      std::printf("[cover] %s, %s: %zu of %zu points under water have no surface over them; %zu upright triangles in it\n", c.name,
                  path, bare, wet, upright);
      EXPECT_GT(wet, 2000u) << c.name << path;
      EXPECT_LE(bare, wet / 200) << c.name << path;
      EXPECT_EQ(upright, 0u) << c.name << path;
    };
    check(gv, gi, "GPU");
    check(cv, ci, "CPU");
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Water pouring off a 6 m cliff: the fall is the splash particles', each
// drawn as a streak facing the eye, since a stream thinner than the splash
// grid's cells never shows in its surface. The lip keeps only the front of
// the sheet going over it, which used to stand 2 m tall on open cliffs and
// face into the rock.
TEST(CmsHybridWater, WaterGoingOverACliffFallsAsStreaks) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto ledge = terrainWithBlocks({{vec3(8, 0, 8), vec3(24, 6, 24)}}, {});
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.scanMinY = -2.0;
  s.scanMaxY = 24.0;
  s.meshLodNear = 0.0f;
  HybridWater hw(ledge, s, &test::headless().ctx);
  hw.activateBox(0, 0, 32, 32);
  hw.fillBox({8, 6, 8}, {24, 7, 24});
  hw.advance(10);
  ASSERT_GT(hw.stats().mpmParticles, 0u);

  const vec3 eye(16.0f, 3.0f, -20.0f); // in front of the z = 8 face
  std::vector<SurfaceVertex> verts;
  std::vector<u32> idx;
  hw.buildSurfaceInto(verts, idx, &eye);
  size_t streakVerts = 0, facing = 0, falling = 0;
  float lipTop = -1e30f;
  for (const auto& v : verts) {
    const vec3 p(v.position[0], v.position[1], v.position[2]);
    const vec3 n(v.normal[0], v.normal[1], v.normal[2]);
    if (v.uv[1] > 0.5f) {
      ++streakVerts;
      facing += float(hlslpp::dot(n, eye - p)) > 0.0f;
      const bool outside = p.x < 8.0f || p.x > 24.0f || p.z < 8.0f || p.z > 24.0f;
      falling += outside && p.y > 0.0f && p.y < 7.5f;
    } else if (std::abs(float(n.y)) < 0.1f) {
      lipTop = std::max(lipTop, float(p.y)); // a lip
    }
  }
  std::printf("[streaks] %zu particles: %zu streak vertices, %zu facing the eye, %zu over the drop; lips "
              "reach %.2f m\n",
              size_t(hw.stats().mpmParticles), streakVerts, facing, falling, lipTop);
  ASSERT_GT(streakVerts, 0u);
  EXPECT_EQ(streakVerts % 4, 0u);
  EXPECT_EQ(facing, streakVerts);
  EXPECT_GT(falling, streakVerts / 2);
  EXPECT_LT(lipTop, 6.0f + 1.0f); // the sheet over the lip, not 2 m of wall
  EXPECT_EQ(hw.buildSurface().indices.size() + streakVerts / 4 * 6, idx.size()); // none without an eye

  // The GPU draws the same. Only the mesh: particles landing reach the CPU
  // tiles a tick before the GPU's, which the optical map shows.
  auto draw = hw.buildDraw(eye, VK_QUEUE_FAMILY_IGNORED);
  ASSERT_TRUE(draw);
  std::vector<SurfaceVertex> gv;
  std::vector<u32> gi;
  std::vector<u8> grid;
  hw.gpuSwe()->readDraw(*draw, gv, gi, grid);
  size_t gpuStreakVerts = 0;
  for (const auto& v : gv) gpuStreakVerts += v.uv[1] > 0.5f;
  const auto gpu = summarize(gv, gi, false);
  const auto cpu = summarize(verts, idx, false);
  EXPECT_EQ(gpuStreakVerts, streakVerts);
  EXPECT_EQ(gpu.badIndex, 0u);
  EXPECT_EQ(gpu.triangles, cpu.triangles);
  EXPECT_EQ(gpu.againstNormals, 0u);
  EXPECT_EQ(cpu.againstNormals, 0u);
  EXPECT_NEAR(gpu.area, cpu.area, 1e-3 * cpu.area);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// On a 10 km planet every surface is 10 km from the centre, where the
// splash grid's origin used to stay: it reaches about 2 km, so every
// particle sat off the grid, frozen and never absorbed, until they filled
// the pool and every fall went straight into the 2.5D water. The grid now
// moves to where splashes start, and a particle still off it is handed back.
// Water in the air falls as its planet pulls, also when told in flight.
TEST(CmsHybridWater, SplashesFallAsThePlanetPulls) {
  REQUIRE_GPU();
  double fell[3];
  for (int k = 0; k < 3; ++k) {
    HybridWater::Settings hs{};
    hs.scanMinY = -2.0;
    hs.scanMaxY = 80.0;
    hs.gravity = k == 1 ? 1.62 : 9.81;
    HybridWater water([](const vec3& p) { return float(p.y); }, hs, &test::headless().ctx);
    water.pourSphere(vec3(0, 60, 0), 2.0f);
    if (k == 2) water.setGravity(1.62);
    const auto middle = [&] {
      double y = 0;
      const auto parts = water.mpm()->downloadParticles();
      for (const auto& p : parts) y += double(p.pos.y);
      return y / double(std::max<size_t>(parts.size(), 1));
    };
    water.advance(1);
    const double from = middle();
    water.advance(20);
    fell[k] = from - middle();
  }
  EXPECT_GT(fell[0], 3.5);
  EXPECT_NEAR(fell[1] / fell[0], 1.62 / 9.81, 0.04);
  EXPECT_NEAR(fell[2], fell[1], 0.05);
}

TEST(CmsHybridWater, SplashesFallOnABigPlanet) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  constexpr float R = 10000.0f;
  // A 15 m plateau around +X with a sheer edge 18 m out. Samples are
  // counted: the splash solver's terrain cache used to be filled from boxes
  // around every spout, more than it holds, and re-sampled every tick.
  auto samples = std::make_shared<std::atomic<u64>>(0);
  DensityFn planet = [samples](const vec3& p) {
    samples->fetch_add(1, std::memory_order_relaxed);
    const float r = float(hlslpp::length(p));
    const float ang = std::acos(std::clamp(float(p.x) / r, -1.0f, 1.0f));
    return (r - R) - (ang < 18.0f / R ? 15.0f : 0.0f);
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.planet = true;
  s.planetRadius = R;
  s.scanMinY = -32.0;
  s.scanMaxY = 48.0;
  s.meshLodNear = 0.0f;
  HybridWater hw(planet, s, &test::headless().ctx);
  hw.pourSphere(vec3(R + 16.0f, 0.0f, 0.0f), 8.0f);
  const vec3 eye(R + 8.0f, 0.0f, 40.0f);
  float fastest = 0.0f;
  size_t streaks = 0;
  u64 lateSamples = 0;
  for (int i = 0; i < 80; ++i) {
    const u64 before = samples->load();
    hw.advance(1);
    if (i >= 60) lateSamples += samples->load() - before;
    fastest = std::max(fastest, float(hw.mpm()->stats().maxSpeed));
    if (i % 20 == 19) {
      std::vector<SurfaceVertex> v;
      std::vector<u32> idx;
      hw.buildSurfaceInto(v, idx, &eye);
      size_t n = 0;
      for (const auto& x : v) n += x.uv[1] > 0.5f;
      streaks = std::max(streaks, n / 4);
    }
  }
  std::printf("[big planet] %u particles now, fastest %.1f m/s, up to %zu streaks; %.0f terrain samples a tick "
              "once falling, %u terrain bricks cached\n",
              hw.stats().mpmParticles, fastest, streaks, double(lateSamples) / 20.0, hw.mpm()->sdfBrickCount());
  // Steady: only the bricks the fall newly reaches, a few a tick at most
  // (512 nodes each, some with a gradient), not the whole corridor.
  EXPECT_LT(lateSamples / 20, u64(150000)); // ~30k now; ~690k when it thrashed
  EXPECT_GT(fastest, 10.0f); // falling 15 m, not frozen
  EXPECT_GT(streaks, 100u);
  checkExactHybridBudget(hw);

  // A particle that does land off the grid goes back to the 2.5D water.
  const u32 before = hw.stats().mpmParticles;
  GpuMpmSplash::Particle stray;
  stray.pos = vec3(-R - 5.0f, 0.0f, 0.0f); // the far side: 20 km from the grid
  stray.waterQ = 4096;
  hw.mpm()->spawnParticles({stray});
  hw.advance(2);
  std::vector<GpuMpmSplash::Particle> parts = hw.mpm()->downloadParticles();
  size_t farAway = 0;
  for (const auto& p : parts) farAway += (p.flags & 1u) && float(p.pos.x) < 0.0f;
  EXPECT_EQ(farAway, 0u) << before << " particles before";
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A fall into a pool on a 10 km planet: the splash solver has to see the
// pool's surface, to splash on it and be absorbed into it. On planets it
// had no surface map and only absorbed particles resting on rock, so a fall
// sank through the pool to its floor and the splash surface meshed the
// sunken particles as dark blocks inside the water.
TEST(CmsHybridWater, SplashesLandOnAPoolOnABigPlanet) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  constexpr float R = 10000.0f;
  // A 15 m plateau around +X, a sheer edge 18 m out, and a ring of basin
  // 6 m deep from 18 to 60 m out.
  DensityFn planet = [](const vec3& p) {
    const float r = float(hlslpp::length(p));
    const float ang = std::acos(std::clamp(float(p.x) / r, -1.0f, 1.0f)) * R;
    return (r - R) - (ang < 18.0f ? 15.0f : ang < 60.0f ? -6.0f : 0.0f);
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.planet = true;
  s.planetRadius = R;
  s.scanMinY = -32.0;
  s.scanMaxY = 48.0;
  s.meshLodNear = 0.0f;
  HybridWater hw(planet, s, &test::headless().ctx);
  // Fill the basin to 4 m (big pours go straight into the 2.5D water), let
  // it settle, then pour onto the plateau.
  for (int i = 0; i < 12; ++i) {
    const float a = 39.0f / R, b = float(i) * 0.5236f;
    const vec3 d = hlslpp::normalize(vec3(std::cos(a), std::sin(a) * std::sin(b), std::sin(a) * std::cos(b)));
    hw.pourSphere(d * (R - 2.0f), 14.0f);
  }
  hw.advance(400);
  std::printf("[pool] filled: %u particles left from the fill\n", hw.stats().mpmParticles);
  hw.pourSphere(vec3(R + 16.0f, 0.0f, 0.0f), 8.0f);
  // Particles a metre or more under the 2.5D water's surface in their own
  // column, where the pool is deeper than that.
  const auto countSunk = [&](size_t& inWater) {
    std::vector<LayeredFlow::MeshTileView> tiles;
    hw.swe().forEachTile([&](u32, const LayeredFlow::MeshTileView& v) { tiles.push_back(v); });
    size_t sunk = 0;
    inWater = 0;
    for (const auto& p : hw.mpm()->downloadParticles()) {
      if (!(p.flags & 1u)) continue;
      LayeredFlow::TileKey tk;
      i32 lx = 0, lz = 0;
      double elev = 0.0;
      if (!hw.swe().locateWorld(p.pos, tk, lx, lz, elev)) continue;
      for (const auto& v : tiles) {
        if (!(v.key == tk) || !v.hasWater) continue;
        const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
        for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
          const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
          if (!(L.flags & LayeredFlow::kLayerValid)) break;
          const double d = double(L.waterQ) * HybridWater::kQuantum / double((*v.area)[c]);
          if (elev < double(L.floorY) || elev > double(L.ceilY) || d < 1.5) continue;
          const double surface = double(L.floorY) + d;
          inWater += elev < surface;
          sunk += elev < surface - 1.0;
        }
      }
    }
    return sunk;
  };
  size_t most = 0;
  for (int i = 0; i < 100; ++i) {
    hw.advance(1);
    if (i % 25 != 24) continue;
    size_t inWater = 0;
    const size_t sunk = countSunk(inWater);
    if (i >= 49) most = std::max(most, sunk);
    std::printf("[pool] tick %d: %u particles, %zu in the pool, %zu a metre or more under its surface\n", i + 1,
                hw.stats().mpmParticles, inWater, sunk);
  }
  EXPECT_LT(most, 400u); // ~100 now; over 4,000 with no map on planets
  checkExactHybridBudget(hw);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A steady 90 m^3/s off a cliff into a pool on a 10 km planet. The splash
// solver must have the terrain of every brick its particles are in, or they
// pass through walls, and must not pay for more: with the whole ring around
// each brick the cache sat full and ~80 bricks were sampled again each tick.
TEST(CmsHybridWater, HeavyFallKeepsItsTerrainCached) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  constexpr float R = 10000.0f;
  auto samples = std::make_shared<std::atomic<u64>>(0);
  DensityFn planet = [samples](const vec3& p) {
    samples->fetch_add(1, std::memory_order_relaxed);
    const float r = float(hlslpp::length(p));
    const float ang = std::acos(std::clamp(float(p.x) / r, -1.0f, 1.0f)) * R;
    return (r - R) - (ang < 18.0f ? 15.0f : ang < 60.0f ? -6.0f : 0.0f);
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.mpmDx = 0.5f;
  s.planet = true;
  s.planetRadius = R;
  s.scanMinY = -32.0;
  s.scanMaxY = 48.0;
  HybridWater hw(planet, s, &test::headless().ctx);
  const auto quanta = [](double m3) { return u64(m3 / HybridWater::kQuantum); };
  for (int i = 0; i < 12; ++i) {
    const float a = 39.0f / R, b = float(i) * 0.5236f;
    const vec3 d = hlslpp::normalize(vec3(std::cos(a), std::sin(a) * std::sin(b), std::sin(a) * std::cos(b)));
    hw.swe().depositFromMpm3D(d * (R - 2.0f), vec3(0.0f), quanta(700.0));
  }
  hw.advance(200);
  u32 bare = 0, bricks = 0;
  double ms = 0.0;
  constexpr int kFill = 300, kSteady = 200;
  u64 before = 0;
  for (int i = 0; i < kFill + kSteady; ++i) {
    if (i == kFill) before = samples->load();
    const u64 stored = hw.storedQuanta();
    hw.swe().depositFromMpm3D(vec3(R + 15.5f, 0.0f, 12.0f), vec3(0.0f), quanta(4.5));
    hw.advance(1);
    ASSERT_EQ(hw.storedQuanta(), stored + quanta(4.5)) << "tick " << i;
    bare = std::max(bare, hw.mpm()->stats().bricksWithoutTerrain);
    if (i < kFill) continue;
    bricks = std::max(bricks, hw.mpm()->stats().activeBricks);
    ms += hw.stats().totalMs;
  }
  const u64 perTick = (samples->load() - before) / kSteady;
  std::printf("[Bench] 90 m^3/s fall on a big planet: %.2f ms/tick, %u particles in up to %u bricks, %llu terrain "
              "samples a tick, %u of %u bricks cached, at most %u without terrain\n",
              ms / kSteady, hw.stats().mpmParticles, bricks, static_cast<unsigned long long>(perTick),
              hw.mpm()->sdfBrickCount(), s.mpmMaxSdfBricks, bare);
  EXPECT_GT(hw.stats().mpmParticles, 2000u);
  EXPECT_EQ(bare, 0u);
  EXPECT_LT(perTick, u64(25000)); // ~46,000 with the full ring
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A spring on a valley's side of a 10 km planet: it gives its flow to the
// quantum, the water runs down the valley, and a spring under rock or in a
// full, sealed cave gives nothing. Turned off, it stops.
TEST(CmsHybridWater, SpringsFeedAValleyExactly) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  constexpr float R = 10000.0f;
  // A valley along +Y through +X, 4% steep, with a room 3 m high sealed 20 m
  // under it at z = 200.
  const auto ground = [](float y, float z) { return R + 0.06f * std::min(std::abs(z), 60.0f) - 0.04f * y; };
  DensityFn planet = [=](const vec3& p) {
    const float r = float(hlslpp::length(p));
    const float y = float(p.y) * R / r, z = float(p.z) * R / r;
    const float open = r - ground(y, z);
    const float room = sdf::box(vec3(r - (R - 20.0f), y, z - 200.0f), vec3(0.0f), vec3(1.5f, 4.0f, 4.0f));
    return std::max(open, -1e9f) < 0.0f ? std::max(open, -room) : open;
  };
  const auto at = [](float elev, float y, float z) {
    return hlslpp::normalize(vec3(R, y, z)) * (R + elev);
  };
  for (const bool gpu : {true, false}) {
    HybridWater::Settings s;
    s.planet = true;
    s.planetRadius = R;
    s.scanMinY = -64.0;
    s.scanMaxY = 64.0;
    s.localSteps = true;
    HybridWater hw(planet, s, gpu ? &test::headless().ctx : nullptr);
    const double flow = 7.3;
    const std::vector<HybridWater::Spring> valley{{at(2.4f, 0.0f, 30.0f), flow}};
    hw.setSprings(valley);
    const int ticks = gpu ? 400 : 100;
    float ms = 0.0f;
    for (int i = 0; i < ticks; ++i) {
      hw.setSprings(valley); // as the host does, every step: it must keep the carry
      hw.advance(1);
      ms += hw.stats().totalMs / float(ticks);
      checkExactHybridBudget(hw);
    }
    EXPECT_NEAR(hw.added(), flow * 0.05 * ticks, 2 * HybridWater::kQuantum);
    // Downhill along the valley floor.
    float lowest = 1e9f, highest = -1e9f;
    for (const auto& b : hw.wetBoxes()) lowest = std::min(lowest, b[1]), highest = std::max(highest, b[4]);
    std::printf("[spring] %s: %.1f m^3 after %.0f s, wet from y = %.0f to %.0f m, %.2f ms/tick, %u substeps, %zu tiles\n",
                gpu ? "GPU" : "CPU", hw.added(), 0.05 * ticks, lowest, highest, ms, hw.stats().substeps,
                hw.stats().sweTiles);
    if (gpu) EXPECT_GT(highest, 25.0f);
    const u64 before = hw.addedQuanta();
    hw.setSprings({});
    hw.advance(10);
    EXPECT_EQ(hw.addedQuanta(), before) << "turned off";
  }

  HybridWater::Settings s;
  s.planet = true;
  s.planetRadius = R;
  s.scanMinY = -64.0;
  s.scanMaxY = 64.0;
  HybridWater hw(planet, s, &test::headless().ctx);
  hw.setSprings({{at(-20.0f, 0.0f, 200.0f), 20.0}});
  hw.advance(400);
  const double sealed = hw.added();
  hw.advance(100);
  std::printf("[spring] sealed room: %.1f m^3 after 20 s, %.1f after 25 s\n", sealed, hw.added());
  EXPECT_GT(sealed, 180.0) << "8 x 8 x 3 m";
  EXPECT_LT(hw.added(), 230.0) << "a full, sealed room takes no more";
  checkExactHybridBudget(hw);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Water runs off a slope and the last of it soaks in: the ground is dry on
// the GPU, while the CPU's copy is from when the water was poured. Digging
// there brought that water back.
TEST(CmsHybridWater, DiggingWhereWaterDriedUpBringsNoneBack) {
  REQUIRE_GPU();
  const auto slope = [](float dug) -> DensityFn {
    return [dug](const vec3& p) {
      const float ground = float(p.y) + 0.3f * float(p.x);
      return std::max(ground, dug - float(hlslpp::length(p - vec3(8.0f, -2.4f, 8.0f))));
    };
  };
  HybridWater::Settings s;
  s.scanMinY = -64.0;
  s.scanMaxY = 64.0;
  s.filmLifetime = 1.0;
  HybridWater hw(slope(-100.0f), s, &test::headless().ctx);
  hw.setSprings({{vec3(4.5f, -1.0f, 8.5f), 4.0}});
  hw.advance(40);
  hw.setSprings({});
  hw.advance(400);
  ASSERT_EQ(hw.storedQuanta(), 0u) << "dry again";
  checkExactHybridBudget(hw);
  hw.setDensity(slope(3.0f), {4.0, -6.0, 4.0}, {12.0, 2.0, 12.0});
  EXPECT_EQ(hw.storedQuanta(), 0u);
  hw.advance(2);
  checkExactHybridBudget(hw);
}

TEST(CmsHybridWater, BenchmarkGpuDrawVersusCpuMeshing) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto valley = [](const vec3& p) {
    const float bed = 0.01f * std::abs(float(p.z) - 256.0f) + 0.004f * float(p.x);
    return float(p.y) - bed;
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -16.0;
  s.scanMaxY = 48.0;
  HybridWater hw(valley, s, &test::headless().ctx);
  hw.fillBox({0, 0, 0}, {512, 3, 512});
  hw.advance(3);
  constexpr int kTicks = 10;
  double gpuMs = 0.0, cpuMs = 0.0;
  std::vector<SurfaceVertex> verts;
  std::vector<u32> idx;
  for (int t = 0; t < kTicks; ++t) {
    hw.advance(1);
    const auto a = std::chrono::steady_clock::now();
    auto draw = hw.buildDraw(vec3(256, 2, 256), VK_QUEUE_FAMILY_IGNORED);
    const auto b = std::chrono::steady_clock::now();
    ASSERT_TRUE(draw);
    hw.advance(1);
    const auto c = std::chrono::steady_clock::now();
    hw.buildSurfaceInto(verts, idx);
    const auto grid = hw.buildGrid(vec3(256, 2, 256), 256);
    const auto d = std::chrono::steady_clock::now();
    gpuMs += std::chrono::duration<double, std::milli>(b - a).count();
    cpuMs += std::chrono::duration<double, std::milli>(d - c).count();
  }
  std::printf("[Bench] 512 m flood (%zu tiles, %zu wet cols): GPU draw %.2f ms vs CPU mesh+grid %.2f ms per step\n",
              hw.stats().sweTiles, hw.stats().wetColumns, gpuMs / kTicks, cpuMs / kTicks);
  EXPECT_LT(gpuMs, cpuMs);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, GpuSplashSurfaceMapMatchesCpuSampling) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // Water in a walled tank, dry rock around it, and the window reaching past
  // the last tile so some columns have no tile at all.
  auto tank = terrainWithBlocks({{vec3(0, 0, 0), vec3(48, 6, 48)}}, {{vec3(8, 0, 8), vec3(40, 8, 40)}});
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -4.0;
  s.scanMaxY = 16.0;
  HybridWater hw(tank, s, &test::headless().ctx);
  hw.fillBox({8, 0, 8}, {40, 3, 40});
  hw.advance(6);

  constexpr i32 gx0 = -20, gz0 = -12;
  constexpr u32 nx = 96, nz = 88;
  GpuBuffer map;
  createBuffer(test::headless().ctx, map, VkDeviceSize(nx) * nz * 16,
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, GpuMemory::Readback, "test map");
  ASSERT_TRUE(hw.gpuSwe()->fillSurfaceMap(hw.swe(), map.buffer, gx0, gz0, nx, nz));
  const auto* gpu = static_cast<const float*>(map.mapped);

  // The CPU proxy's sampling (HybridWater::updateMpmSurfaceProxy).
  hw.swe().syncToCpu();
  size_t differ = 0, wet = 0, covered = 0;
  for (u32 iz = 0; iz < nz; ++iz)
    for (u32 ix = 0; ix < nx; ++ix) {
      float ref[4] = {-1e9f, -1e9f, -1e9f, -1e9f};
      LayeredFlow::ColumnSample cols[LayeredFlow::kMaxLayers];
      const u32 n = hw.swe().sampleColumnFast(double(gx0 + i32(ix)) + 0.5, double(gz0 + i32(iz)) + 0.5, cols);
      if (n) {
        const LayeredFlow::ColumnSample* best = &cols[0];
        for (u32 k = 0; k < n; ++k)
          if (!cols[k].roofed) best = &cols[k];
        ref[0] = best->floorY;
        ref[1] = std::min(best->floorY + best->depth, best->ceilY);
        ref[2] = best->vx;
        ref[3] = best->vz;
        ++covered;
        wet += best->depth > 0.01f;
      }
      const float* g = gpu + (size_t(iz) * nx + ix) * 4;
      for (int c = 0; c < 4; ++c)
        if (std::abs(g[c] - ref[c]) > 1e-3f * std::max(1.0f, std::abs(ref[c]))) {
          ++differ;
          break;
        }
    }
  destroyBuffer(test::headless().ctx, map);
  std::printf("[GPU proxy] %u x %u window: %zu columns with tiles (%zu wet), %zu differ from the CPU sampling\n", nx,
              nz, covered, wet, differ);
  EXPECT_GT(wet, 500u);
  EXPECT_LT(covered, size_t(nx) * nz); // some columns have no tile
  EXPECT_EQ(differ, 0u);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, GpuMeshLevelOfDetailKeepsTheSurface) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto valley = [](const vec3& p) {
    const float bed = 0.01f * std::abs(float(p.z) - 256.0f) + 0.004f * float(p.x);
    return float(p.y) - bed;
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -16.0;
  s.scanMaxY = 48.0;
  HybridWater hw(valley, s, &test::headless().ctx);
  hw.fillBox({0, 0, 0}, {512, 3, 512});
  hw.advance(20);
  const vec3 eye(256, 30, 256); // a camera 30 m over the middle of the flood

  const auto measure = [&](float lodNear) {
    hw.setMeshLodNear(lodNear);
    auto draw = hw.buildDraw(eye, VK_QUEUE_FAMILY_IGNORED);
    EXPECT_TRUE(draw);
    std::vector<SurfaceVertex> v;
    std::vector<u32> i;
    std::vector<u8> grid;
    if (draw) hw.gpuSwe()->readDraw(*draw, v, i, grid);
    return summarize(v, i, true);
  };
  const MeshSummary full = measure(0.0f);
  const MeshSummary lod = measure(48.0f);
  std::printf("[GPU mesh LOD] 512 m flood from 30 m up: full %zu tris %.0f m^2 | LOD %zu tris %.0f m^2 (%.1fx fewer)\n",
              full.triangles, full.area, lod.triangles, lod.area, double(full.triangles) / double(lod.triangles));
  EXPECT_LT(lod.triangles * 4, full.triangles);
  EXPECT_NEAR(lod.area, full.area, 0.01 * full.area);
  EXPECT_EQ(lod.badIndex, 0u);
  EXPECT_EQ(lod.downFacing, 0u);
  EXPECT_EQ(lod.againstNormals, 0u);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A still flood paged out: capture, evict (tiles and device storage
// freed), restore. The water and the ledger come back exactly.
TEST(CmsHybridWater, PagedOutFloodComesBackExactly) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto bowl = [](const vec3& p) {
    const float dx = float(p.x) - 64.0f, dz = float(p.z) - 64.0f;
    return float(p.y) - 0.002f * (dx * dx + dz * dz);
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -4.0;
  s.scanMaxY = 32.0;
  HybridWater hw(bowl, s, &test::headless().ctx);
  hw.fillBox({0, -4, 0}, {128, 2, 128});
  for (int t = 0; t < 2000 && (t < 2 || hw.stats().activeSweTiles > 0); ++t) hw.advance(1);
  ASSERT_EQ(hw.stats().activeSweTiles, 0u) << "the pool never slept";
  checkExactHybridBudget(hw);
  const u64 stored = hw.storedQuanta(), added = hw.addedQuanta();
  const size_t tiles = hw.swe().tileCount();
  std::vector<LayeredFlow::TileDebug> wetBefore;
  hw.swe().islands(&wetBefore);
  const u64 before = hw.gpuSwe()->deviceBytes();

  WaterPages archive;
  hw.capture(archive);
  archive.park();
  hw.evict();
  const u64 evicted = hw.gpuSwe()->deviceBytes();
  std::printf("[page out] %zu tiles, %.1f MiB on the device, %.1f MiB paged out\n", tiles,
              double(before) / 1048576.0, double(evicted) / 1048576.0);
  EXPECT_EQ(hw.swe().tileCount(), 0u);
  EXPECT_LT(evicted * 4, before);

  hw.restore(archive);
  hw.advance(1);
  EXPECT_EQ(hw.storedQuanta(), stored);
  EXPECT_EQ(hw.addedQuanta(), added);
  checkExactHybridBudget(hw);
  // Wet tiles come back; the dry ones around them return as water reaches them.
  std::vector<LayeredFlow::TileDebug> wetAfter;
  hw.swe().islands(&wetAfter);
  EXPECT_EQ(wetAfter.size(), wetBefore.size());
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, OpticalMapCoversAWideFloodFromAnyEye) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // The renderer tints what lies behind water from this map; water outside
  // it draws clear. A 512 m flood once got a 256 m box around the eye, and a
  // box centred on the eye's height when seen from high up.
  auto valley = [](const vec3& p) {
    const float bed = 0.01f * std::abs(float(p.z) - 256.0f) + 0.004f * float(p.x);
    return float(p.y) - bed;
  };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -16.0;
  s.scanMaxY = 48.0;
  HybridWater hw(valley, s, &test::headless().ctx);
  hw.fillBox({0, 0, 0}, {512, 3, 512});
  hw.advance(10);

  for (const vec3 eye : {vec3(256, 300, 256), vec3(-200, 40, -200)}) {
    auto draw = hw.buildDraw(eye, VK_QUEUE_FAMILY_IGNORED);
    ASSERT_TRUE(draw);
    const VolumeGrid& g = draw->grid;
    ASSERT_TRUE(g.map);
    std::vector<SurfaceVertex> v;
    std::vector<u32> i;
    std::vector<u8> bytes;
    hw.gpuSwe()->readDraw(*draw, v, i, bytes);
    const double h = g.cell;
    const MapReader map(g, bytes);
    const size_t wet = map.wetCells();
    const double expected = double(hw.stats().wetColumns) / (h * h);
    std::printf("[optical map] eye (%.0f, %.0f, %.0f): %u x %u cells of %.0f m, x [%.0f, %.0f] z [%.0f, %.0f], "
                "%zu wet (%.0f expected)\n",
                float(eye.x), float(eye.y), float(eye.z), g.cells[0], g.cells[2], h, double(g.origin[0]) * h,
                double(g.origin[0] + i64(g.cells[0])) * h, double(g.origin[2]) * h,
                double(g.origin[2] + i64(g.cells[2])) * h, wet, expected);
    EXPECT_EQ(g.tiles, 0u);
    EXPECT_EQ(g.cells[1], 0u);
    EXPECT_EQ(g.height, g.cells[2] + 1);
    EXPECT_EQ(h, 1.0); // 512 m of columns fit at full resolution
    EXPECT_LE(double(g.origin[0]) * h, 0.0);
    EXPECT_GE(double(g.origin[0] + i64(g.cells[0])) * h, 512.0);
    EXPECT_LE(double(g.origin[2]) * h, 0.0);
    EXPECT_GE(double(g.origin[2] + i64(g.cells[2])) * h, 512.0);
    EXPECT_GT(double(wet), 0.98 * expected);
    EXPECT_LT(double(wet), 1.02 * expected);
    checkMapDepths(hw, g, bytes, "wide flood");
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsHybridWater, OpticalMapKeepsColumnResolutionOverRelief) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // Pools on four terraces 30 m apart: a box of cells spanning their 90 m
  // of relief went coarse and stepped; the map keeps one cell per column
  // and the depth over each terrace, and leaves the rock under it dry.
  auto terraces = [](const vec3& p) { return float(p.y) - 30.0f * std::floor(float(p.x) / 128.0f); };
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -16.0;
  s.scanMaxY = 120.0;
  HybridWater hw(terraces, s, &test::headless().ctx);
  for (int t = 0; t < 4; ++t)
    hw.fillBox({128.0 * t + 8.0, 30.0 * t - 1.0, 0.0}, {128.0 * t + 120.0, 30.0 * t + 2.0, 512.0});
  hw.advance(2);
  auto draw = hw.buildDraw(vec3(256, 200, 256), VK_QUEUE_FAMILY_IGNORED);
  ASSERT_TRUE(draw);
  std::vector<SurfaceVertex> v;
  std::vector<u32> i;
  std::vector<u8> bytes;
  hw.gpuSwe()->readDraw(*draw, v, i, bytes);
  const VolumeGrid& g = draw->grid;
  ASSERT_TRUE(g.map);
  EXPECT_EQ(g.cell, 1.0);
  const MapReader map(g, bytes);
  for (int t = 0; t < 4; ++t) {
    const float x = 128.0f * float(t) + 64.0f, floor = 30.0f * float(t);
    EXPECT_NEAR(map.depth(vec3(x, floor + 0.01f, 256.0f)), 1.99, 0.05) << "terrace " << t;
    EXPECT_EQ(map.depth(vec3(x, floor + 2.5f, 256.0f)), 0.0) << "above terrace " << t;
    EXPECT_EQ(map.depth(vec3(x, floor - 12.0f, 256.0f)), 0.0) << "under terrace " << t;
  }
  checkMapDepths(hw, g, bytes, "terraces");
  // The CPU fill reads the same, to float rounding.
  const VolumeGrid cpu = hw.buildGrid(vec3(256, 200, 256));
  ASSERT_EQ(cpu.rgba.size(), bytes.size());
  const MapReader cpuMap(cpu, cpu.rgba);
  double worst = 0.0;
  for (u32 y = 0; y < g.height; ++y)
    for (u32 x = 0; x < g.width; ++x)
      worst = std::max(worst, std::abs(double(cpuMap.texel(x, y)) - double(map.texel(x, y))));
  EXPECT_LT(worst, 2e-3);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A pool behind walls thinner than a column: the surface ends at them, on
// both meshers alike, rather than at the edge of its last columns or down
// through the wall to the water beyond.
TEST(CmsHybridWater, TheSurfaceEndsAtAThinWall) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  HybridWater::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -4.0;
  s.scanMaxY = 16.0;
  s.meshLodNear = 0.0f;
  for (const float at : {20.05f, 20.3f, 20.7f, 20.95f}) {
    HybridWater hw(terrainWithBlocks({{vec3(0, 0, 0), vec3(48, 6, 48)}}, {{vec3(8, 0, 8), vec3(40, 8, 40)}}), s,
                   &test::headless().ctx);
    Solids::Box wall;
    wall.centre = {double(at), 2, 24};
    wall.half = {0.125f, 2, 17};
    hw.setSolids(std::make_shared<Solids>(std::vector<Solids::Box>{wall}));
    hw.fillBox({8, 0, 8}, {double(at), 3, 40});
    hw.fillBox({double(at) + 1, 0, 8}, {40, 1, 40});
    hw.advance(40);
    char name[64];
    std::snprintf(name, sizeof name, "wall at %.2f", at);
    compareDrawWithCpu(hw, vec3(20, 3, 24), true, name);
    const VolumeSurface mesh = hw.buildSurface(nullptr);
    float high = 0, low = 1e9f;
    size_t steep = 0;
    for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
      float y0 = 1e9f, y1 = -1e9f;
      for (int k = 0; k < 3; ++k) {
        const auto& p = mesh.positions[mesh.indices[t + k]];
        y0 = std::min(y0, float(p.y));
        y1 = std::max(y1, float(p.y));
        (float(p.y) > 2 ? high = std::max(high, float(p.x)) : low = std::min(low, float(p.x)));
      }
      steep += y1 - y0 > 1;
    }
    EXPECT_NEAR(high, at, 0.13f) << name;
    EXPECT_NEAR(low, at, 0.13f) << name;
    EXPECT_EQ(steep, 0u) << name;
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A pour splashes inside a yard of thin walls and stays there, as particles
// and as the pool they become: a small one on the ground, which is dry all
// around (no water near a splash used to mean no floor to settle on), and a
// heavy one from above, which the splash grid alone let 6% of through.
TEST(CmsHybridWater, SplashesStayBehindThinWalls) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  for (const float height : {0.0f, 5.0f}) {
    HybridWater::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -16.0;
    s.scanMaxY = 32.0;
    s.localSteps = true;
    HybridWater hw([](const vec3& p) { return float(p.y); }, s, &test::headless().ctx);
    const float yaw = 0.5f, c = std::cos(yaw), n = std::sin(yaw);
    const vec3 middle(0.3f, 1.25f, 0.1f), u(c, 0, -n), v(n, 0, c);
    std::vector<Solids::Box> walls;
    for (int k = 0; k < 4; ++k) {
      const vec3 out = k < 2 ? u : v;
      const vec3 at = middle + out * (k % 2 ? 5.125f : -5.125f);
      Solids::Box b;
      b.centre = {double(at.x), double(at.y), double(at.z)};
      b.axes = {out, vec3(0, 1, 0), k < 2 ? v : u};
      b.half = {0.125f, 20, 5.25f}; // nothing gets over
      walls.push_back(b);
    }
    hw.setSolids(std::make_shared<Solids>(walls));
    hw.pourSphere(vec3(-0.1f, height, -0.16f), 3.4f);
    for (int t = 0; t < 10; ++t) {
      hw.advance(20);
      double in = 0, out = 0;
      hw.swe().forEachTile([&](u32, const LayeredFlow::MeshTileView& tile) {
        for (u32 col = 0; col < LayeredFlow::kTileCols; ++col)
          for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
            const vec3 at = vec3(float(tile.tx * 16) + float(col % 16) + 0.5f, 0, float(tile.tz * 16) + float(col / 16) + 0.5f) - middle;
            const double q = double((*tile.layers)[col * LayeredFlow::kMaxLayers + k].waterQ) * LayeredFlow::kQuantum;
            (std::abs(float(hlslpp::dot(at, u))) < 5.3f && std::abs(float(hlslpp::dot(at, v))) < 5.3f ? in : out) += q;
          }
      });
      std::printf("[yard] from %.0f m, %d s: %.2f in, %.2f out, %u particles\n", height, t + 1, in, out, unsigned(hw.stats().mpmParticles));
      if (t == 9) {
        EXPECT_NEAR(in, hw.added(), 1e-3);
        EXPECT_LT(out, 1e-3);
      }
    }
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}
