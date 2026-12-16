// Level 2 tile erosion: the CPU reference on its own, and the GPU passes
// against it on a headless device (skipped without one).

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <numeric>

#include "headless_gpu.hpp"
#include "voxel/cms/erosion_tile.hpp"
#include "voxel/cms/gpu_erosion.hpp"

using namespace cms;
using namespace cms::erosion;

namespace {

// A slope falling toward -x, with seeded bumps, on a uniform 4 m lattice.
TileBatch slope(u32 side, u32 tiles, float grade = 0.15f) {
  TileBatch b;
  b.resize(side, tiles);
  u64 state = 12345;
  const auto rnd = [&] {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return float(state >> 40) / float(1 << 24) - 0.5f;
  };
  for (u32 t = 0; t < tiles; ++t)
    for (u32 y = 0; y < side; ++y)
      for (u32 x = 0; x < side; ++x) {
        const size_t c = (size_t(t) * side + y) * side + x;
        b.terrain[c] = 10.0f + grade * 4.0f * float(x) + 2.0f * std::sin(float(y) * 0.3f + float(t)) + 0.3f * rnd();
        b.metric[c * 4] = 4.0f;
        b.metric[c * 4 + 1] = 4.0f;
        b.metric[c * 4 + 2] = 16.0f;
      }
  return b;
}

double total(const std::vector<float>& v) { return std::accumulate(v.begin(), v.end(), 0.0); }

} // namespace

TEST(ErosionTile, ThermalConservesGround) {
  // A 20 m cliff, far steeper than the talus slope.
  auto b = slope(48, 1, 0.0f);
  for (u32 y = 0; y < 48; ++y)
    for (u32 x = 20; x < 28; ++x) b.terrain[y * 48 + x] += 20.0f;
  TileParams p;
  p.rain = 0;
  p.capacity = 0;
  const double before = total(b.terrain);
  simulate(b, p, 400);
  EXPECT_NEAR(total(b.terrain), before, 1e-6 * std::abs(before));
  float steepest = 0;
  for (u32 x = 1; x < 48; ++x)
    steepest = std::max(steepest, std::abs(b.terrain[24 * 48 + x] - b.terrain[24 * 48 + x - 1]) / 4.0f);
  EXPECT_LT(steepest, 1.2f) << "the cliff should relax toward the talus slope";
}

TEST(ErosionTile, RainCutsChannelsDownTheSlope) {
  auto b = slope(64, 1);
  const auto before = b.terrain;
  TileParams p;
  p.rain = 2e-4f; // a storm, so a short run moves ground
  simulate(b, p, 1500);
  double lowered = 0, raised = 0;
  for (size_t c = 0; c < before.size(); ++c) {
    lowered = std::max(lowered, double(before[c] - b.terrain[c]));
    raised = std::max(raised, double(b.terrain[c] - before[c]));
  }
  EXPECT_GT(lowered, 0.05) << "running water should erode";
  EXPECT_GT(raised, 0.0) << "and deposit somewhere";
  // Water leaves through the low edge instead of pooling there.
  double edge = 0;
  for (u32 y = 0; y < 64; ++y) edge = std::max(edge, double(b.water[y * 64]));
  EXPECT_LT(edge, 1.0);
  // The slope falls toward -x, so the mean discharge points that way.
  double along = 0, across = 0;
  for (size_t c = 0; c < b.cells(); ++c) {
    along += b.discharge[c * 2];
    across += std::abs(b.discharge[c * 2 + 1]);
  }
  EXPECT_LT(along, 0.0);
  EXPECT_GT(-along, across);
}

TEST(ErosionTile, SeaHoldsItsLevel) {
  auto b = slope(32, 1);
  TileParams p;
  p.seaLevel = 14.0f;
  simulate(b, p, 50);
  for (size_t c = 0; c < b.cells(); ++c) {
    if (b.terrain[c] < p.seaLevel) {
      EXPECT_NEAR(b.terrain[c] + b.water[c], p.seaLevel, 1e-3) << c;
    }
  }
}

TEST(ErosionTileGpu, MatchesTheReference) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto cpu = slope(80, 3);
  for (size_t c = 0; c < cpu.cells(); ++c) cpu.inflow[c] = (c % 80 == 79 && (c / 80) % 80 == 40) ? 2.0f : 0.0f;
  auto gpu = cpu;
  TileParams p;
  p.rain = 1e-4f;
  simulate(cpu, p, 120);
  GpuTileEroder eroder(test::headless().ctx);
  eroder.simulate(gpu, p, 120);
  double worst = 0, moved = 0;
  double flowing = 0;
  for (size_t c = 0; c < cpu.cells(); ++c) {
    worst = std::max(worst, double(std::abs(cpu.terrain[c] - gpu.terrain[c])));
    worst = std::max(worst, double(std::abs(cpu.water[c] - gpu.water[c])));
    for (size_t k = 0; k < 2; ++k) {
      worst = std::max(worst, double(std::abs(cpu.discharge[c * 2 + k] - gpu.discharge[c * 2 + k])));
      flowing = std::max(flowing, double(std::abs(cpu.discharge[c * 2 + k])));
    }
  }
  EXPECT_GT(flowing, 1e-3) << "m²/s; the mean discharge must be recorded";
  const auto start = slope(80, 3);
  for (size_t c = 0; c < cpu.cells(); ++c) moved = std::max(moved, double(std::abs(cpu.terrain[c] - start.terrain[c])));
  EXPECT_GT(moved, 1e-3);
  EXPECT_LT(worst, 1e-3) << "moved " << moved;
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST(ErosionTileGpu, RepeatsBitForBit) {
  REQUIRE_GPU();
  auto a = slope(64, 2);
  auto b = a;
  TileParams p;
  p.rain = 1e-4f;
  GpuTileEroder eroder(test::headless().ctx);
  eroder.simulate(a, p, 200);
  eroder.simulate(b, p, 200);
  EXPECT_EQ(std::memcmp(a.terrain.data(), b.terrain.data(), a.terrain.size() * 4), 0);
  EXPECT_EQ(std::memcmp(a.water.data(), b.water.data(), a.water.size() * 4), 0);
}
