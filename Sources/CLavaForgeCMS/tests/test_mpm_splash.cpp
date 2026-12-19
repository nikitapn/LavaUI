// Forge Planetary Water v2 (Phase H2): Bounded GPU MLS-MPM fluid splash & jet
// tests and 131k-particle GPU benchmark.

#include "headless_gpu.hpp"

#include "voxel/cms/gpu_mpm_splash.hpp"
#include "voxel/sdf.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

using namespace cms;

TEST(CmsMpmSplash, FallingPourSplashesAndConservesExactMass) {
  REQUIRE_GPU();
  GpuMpmSplash::Settings s;
  s.dx = 0.5f;
  s.maxParticles = 32768;
  s.maxBricks = 1024;
  GpuMpmSplash mpm(test::headless().ctx, s);
  mpm.setBounds(vec3(-12.0f, 0.0f, -12.0f), vec3(12.0f, 20.0f, 12.0f));

  const double added = mpm.spawnBox(vec3(-2.0f, 6.0f, -2.0f), vec3(2.0f, 10.0f, 2.0f));
  ASSERT_GT(added, 60.0);
  // Advance 2.0 simulated seconds (40 ticks): block falls, hits floor, splashes outward.
  mpm.advance(40);

  EXPECT_EQ(mpm.stats().storedQuanta, mpm.addedQuanta());
  EXPECT_EQ(mpm.stats().overflowBricks, 0u);
  EXPECT_GT(mpm.stats().activeBricks, 0u);

  const auto ps = mpm.downloadParticles();
  ASSERT_FALSE(ps.empty());
  float minX = 1e9f, maxX = -1e9f, minY = 1e9f, avgY = 0.0f;
  for (const auto& p : ps) {
    minX = std::min(minX, float(p.pos.x));
    maxX = std::max(maxX, float(p.pos.x));
    minY = std::min(minY, float(p.pos.y));
    avgY += float(p.pos.y);
  }
  avgY /= float(ps.size());
  // Water fell from y in [6,10] (avg 8) down onto y=0 and spread wider than initial 4 m!
  EXPECT_LT(avgY, 4.0f);
  EXPECT_GT(minY, -0.1f);
  EXPECT_GT(maxX - minX, 6.0f) << "impact on floor must splash water outward radially";
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsMpmSplash, WaterOnWaterPourIntoSdfWellCreatesSplash) {
  REQUIRE_GPU();
  // Carved well cavity [-6..6] x [0..16] x [-6..6] in solid rock (negative = rock, positive = open).
  auto wellSdf = [](const vec3& p) {
    return -sdf::box(p, vec3(0.0f, 8.0f, 0.0f), vec3(6.0f, 8.0f, 6.0f));
  };

  GpuMpmSplash::Settings s;
  s.dx = 0.5f;
  s.maxParticles = 65536;
  s.maxBricks = 1024;
  GpuMpmSplash mpm(test::headless().ctx, s);
  mpm.setDensity(wellSdf, vec3(-7.0f, -1.0f, -7.0f), vec3(7.0f, 16.0f, 7.0f));

  // Spawn resting pool snug inside the well floor, then a fast falling pour directly above it.
  const double pool = mpm.spawnBox(vec3(-5.75f, 0.125f, -5.75f), vec3(5.75f, 2.125f, 5.75f));
  const u32 poolCount = u32(mpm.downloadParticles().size());
  const double pour = mpm.spawnBox(vec3(-1.5f, 4.5f, -1.5f), vec3(1.5f, 7.5f, 1.5f), vec3(0.0f, -8.0f, 0.0f));
  ASSERT_GT(pool, 200.0);
  ASSERT_GT(pour, 20.0);

  // Step through impact (0.1..0.8 s) and verify the pour kicks up a real 3D splash crown!
  u32 peakSplashedUp = 0;
  float maxPoolRadial = 0.0f;
  float maxPoolY = 0.0f;
  for (int step = 0; step < 8; ++step) {
    mpm.advance(2);
    const auto ps = mpm.downloadParticles();
    u32 upNow = 0;
    for (u32 i = 0; i < poolCount && i < ps.size(); ++i) {
      if (float(ps[i].vel.y) > 0.5f) ++upNow;
      maxPoolRadial = std::max(maxPoolRadial, std::hypot(float(ps[i].vel.x), float(ps[i].vel.z)));
      maxPoolY = std::max(maxPoolY, float(ps[i].pos.y));
    }
    peakSplashedUp = std::max(peakSplashedUp, upNow);
  }
  EXPECT_EQ(mpm.stats().storedQuanta, mpm.addedQuanta());
  EXPECT_GT(peakSplashedUp, 50u) << "water-on-water pour into well must kick pool particles upward";
  EXPECT_GT(maxPoolRadial, 1.5f) << "impact must drive radial splash waves in the well";
  EXPECT_GT(maxPoolY, 2.4f) << "splash crown must rise above the initial 2.125 m pool surface";
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(CmsMpmSplash, Benchmark131kParticlesDamBreakGpu) {
  REQUIRE_GPU();
  GpuMpmSplash::Settings s;
  s.dx = 0.5f;
  s.maxParticles = 131072;
  s.maxBricks = 1024;
  GpuMpmSplash mpm(test::headless().ctx, s);
  mpm.setBounds(vec3(0.0f, 0.0f, 0.0f), vec3(48.0f, 24.0f, 24.0f));

  // Spawn ~131,072 particles (16 m x 8 m x 16 m at 0.25 m sub-spacing = 64*32*64 = 131,072).
  const double added = mpm.spawnBox(vec3(1.0f, 1.0f, 1.0f), vec3(17.0f, 9.0f, 17.0f));
  ASSERT_GT(added, 1500.0);

  mpm.advance(2); // warmup
  const auto t0 = std::chrono::steady_clock::now();
  mpm.advance(20);
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 20.0;

  EXPECT_EQ(mpm.stats().storedQuanta, mpm.addedQuanta());
  EXPECT_EQ(mpm.stats().overflowBricks, 0u);
  std::printf("[Bench] MLS-MPM %u particles (%u bricks, %u substeps/tick): %.3f ms/tick (VRAM=%.1f MiB)\n",
              mpm.stats().activeParticles, mpm.stats().activeBricks, mpm.stats().substeps / 20u, ms,
              double(mpm.deviceBytes()) / (1024.0 * 1024.0));
  EXPECT_LT(ms, 25.0);
  EXPECT_EQ(test::gValidationErrors, 0);
}
