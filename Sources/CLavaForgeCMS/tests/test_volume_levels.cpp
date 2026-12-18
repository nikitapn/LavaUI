// Adaptive volumetric grid, phase A1: coarse bricks and the regrid
// between levels (docs/forge-water.md#adaptive-volumetric-grid).
#include <gtest/gtest.h>

#include "headless_gpu.hpp"
#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/volume_flow.hpp"

#include <chrono>
#include <cmath>

namespace cms {

struct VolumeFlowProbe {
  static double& water(VolumeFlow& f, size_t brick, u32 cell) { return f.bricks_[brick].water[cell]; }
  static double& u(VolumeFlow& f, size_t brick, int axis, u32 cell) { return f.bricks_[brick].u[axis][cell]; }
  static VolumeFlow::Settings& settings(VolumeFlow& f) { return f.set_; }
};

} // namespace cms

using namespace cms;
using d3 = VolumeFlow::d3;

namespace {

constexpr u32 cell(i32 x, i32 y, i32 z) { return u32(x + 8 * (y + 8 * z)); }

// Open air everywhere and a 16 m cube of water at the origin: eight full
// bricks at 1 m, and their dry halo.
VolumeFlow fullCube() {
  VolumeFlow::Settings set;
  set.spacing = 1;
  set.quantum = GpuVolumeFlow::kQuantum;
  VolumeFlow flow([](const vec3&) { return 100.0f; }, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {16, 16, 16});
  return flow;
}

size_t at(const VolumeFlow& flow, u8 level, std::array<i32, 3> key) {
  for (size_t b = 0; b < flow.brickCount(); ++b)
    if (flow.brickLevel(b) == level && flow.brickKey(b) == key) return b;
  return ~size_t(0);
}

size_t count(const VolumeFlow& flow, u8 level) {
  size_t n = 0;
  for (size_t b = 0; b < flow.brickCount(); ++b) n += flow.brickLevel(b) == level;
  return n;
}

} // namespace

TEST(CmsVolumeLevels, CoarsenAndRefineKeepEveryCellsWater) {
  VolumeFlow flow = fullCube();
  const size_t before = flow.brickCount();
  const double stored = flow.stored();
  ASSERT_DOUBLE_EQ(stored, 16.0 * 16 * 16);
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  EXPECT_EQ(count(flow, 1), 1u);
  EXPECT_EQ(flow.brickCount(), before - 7);
  EXPECT_EQ(flow.stored(), stored) << "summed exactly";
  const size_t coarse = at(flow, 1, {0, 0, 0});
  ASSERT_NE(coarse, ~size_t(0));
  // A coarse cell holds its eight children: 8 m³ when full.
  EXPECT_EQ(VolumeFlowProbe::water(flow, coarse, cell(3, 4, 5)), 8.0);

  flow.refine(coarse);
  EXPECT_EQ(count(flow, 1), 0u);
  EXPECT_EQ(flow.brickCount(), before);
  EXPECT_EQ(flow.stored(), stored);
  for (u32 k = 0; k < 8; ++k) {
    const size_t b = at(flow, 0, {i32(k & 1), i32(k >> 1 & 1), i32(k >> 2 & 1)});
    ASSERT_NE(b, ~size_t(0)) << k;
    for (u32 c = 0; c < VolumeFlow::cells; ++c) ASSERT_EQ(VolumeFlowProbe::water(flow, b, c), 1.0);
  }
}

TEST(CmsVolumeLevels, SharesAreWholeQuanta) {
  VolumeFlow flow = fullCube();
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  const size_t coarse = at(flow, 1, {0, 0, 0});
  // Over full by three quanta: those go to the first three children.
  const double q = GpuVolumeFlow::kQuantum;
  VolumeFlowProbe::water(flow, coarse, cell(0, 0, 0)) += 3 * q;
  const double stored = flow.stored();
  flow.refine(coarse);
  EXPECT_EQ(flow.stored(), stored);
  const size_t first = at(flow, 0, {0, 0, 0});
  EXPECT_EQ(VolumeFlowProbe::water(flow, first, cell(0, 0, 0)), 1.0 + q);
  EXPECT_EQ(VolumeFlowProbe::water(flow, first, cell(1, 0, 0)), 1.0 + q);
  EXPECT_EQ(VolumeFlowProbe::water(flow, first, cell(0, 1, 0)), 1.0 + q);
  EXPECT_EQ(VolumeFlowProbe::water(flow, first, cell(1, 1, 0)), 1.0);
}

TEST(CmsVolumeLevels, OnlyFullOpenWaterCoarsens) {
  VolumeFlow flow = fullCube();
  const size_t b = at(flow, 0, {1, 1, 1});
  VolumeFlowProbe::water(flow, b, cell(7, 7, 7)) = 0.5;
  const size_t before = flow.brickCount();
  EXPECT_FALSE(flow.coarsen(1, {0, 0, 0})) << "a part-full cell";
  EXPECT_EQ(flow.brickCount(), before);
  EXPECT_FALSE(flow.coarsen(1, {16, 0, 0})) << "children missing";
  EXPECT_FALSE(flow.coarsen(1, {1, 0, 0})) << "key off the level's lattice";
}

void setVelocities(VolumeFlow& flow, double (*field)(int, i32, i32, i32)) {
  for (u32 k = 0; k < 8; ++k) {
    const size_t b = at(flow, 0, {i32(k & 1), i32(k >> 1 & 1), i32(k >> 2 & 1)});
    for (i32 z = 0; z < 8; ++z)
      for (i32 y = 0; y < 8; ++y)
        for (i32 x = 0; x < 8; ++x)
          for (int axis = 0; axis < 3; ++axis)
            VolumeFlowProbe::u(flow, b, axis, cell(x, y, z)) =
              field(axis, x + 8 * i32(k & 1), y + 8 * i32(k >> 1 & 1), z + 8 * i32(k >> 2 & 1));
  }
}

// Fine faces on a parent face take its velocity, and those inside a parent
// cell interpolate: a velocity linear along each face's normal survives.
TEST(CmsVolumeLevels, VelocityLinearAlongItsAxisSurvivesTheRoundTrip) {
  VolumeFlow flow = fullCube();
  constexpr auto field = +[](int axis, i32 x, i32 y, i32 z) {
    return axis == 0 ? 0.5 + 0.25 * x : axis == 1 ? 1 - 0.125 * y : 0.03125 * z;
  };
  setVelocities(flow, field);
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  const size_t coarse = at(flow, 1, {0, 0, 0});
  EXPECT_DOUBLE_EQ(VolumeFlowProbe::u(flow, coarse, 0, cell(1, 2, 3)), 1.0) << "the faces at x = 2";
  flow.refine(coarse);
  for (u32 k = 0; k < 8; ++k) {
    const size_t b = at(flow, 0, {i32(k & 1), i32(k >> 1 & 1), i32(k >> 2 & 1)});
    for (i32 z = 0; z < 8; ++z)
      for (i32 y = 0; y < 8; ++y)
        for (i32 x = 0; x < 8; ++x) {
          const i32 g[3] = {x + 8 * i32(k & 1), y + 8 * i32(k >> 1 & 1), z + 8 * i32(k >> 2 & 1)};
          for (int axis = 0; axis < 3; ++axis) {
            // Halfway through the last parent cell the interpolation needs
            // a coarse neighbour beyond the brick, and there is none.
            if (g[axis] == 15) continue;
            ASSERT_NEAR(VolumeFlowProbe::u(flow, b, axis, cell(x, y, z)), field(axis, g[0], g[1], g[2]), 1e-12)
              << axis << " " << g[0] << " " << g[1] << " " << g[2];
          }
        }
  }
}

// Velocity varying along a face comes back as its mean: one flux per
// coarse face, the sum of its four fine ones.
TEST(CmsVolumeLevels, EachCoarseFaceCarriesItsFineFlux) {
  VolumeFlow flow = fullCube();
  constexpr auto field = +[](int axis, i32 x, i32 y, i32 z) {
    return 0.1 * axis + 0.01 * x - 0.02 * y + 0.005 * z * x;
  };
  setVelocities(flow, field);
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  const size_t coarse = at(flow, 1, {0, 0, 0});
  for (i32 z = 0; z < 8; ++z)
    for (i32 y = 0; y < 8; ++y)
      for (i32 x = 0; x < 8; ++x)
        for (int axis = 0; axis < 3; ++axis) {
          const int s = (axis + 1) % 3, t = (axis + 2) % 3;
          const i32 c[3] = {x, y, z};
          double fine = 0;
          for (u32 k = 0; k < 4; ++k) {
            i32 f[3];
            f[axis] = 2 * c[axis];
            f[s] = 2 * c[s] + i32(k & 1);
            f[t] = 2 * c[t] + i32(k >> 1);
            fine += field(axis, f[0], f[1], f[2]); // 1 m² each
          }
          ASSERT_NEAR(VolumeFlowProbe::u(flow, coarse, axis, cell(x, y, z)) * 4, fine, 1e-12);
        }
}

// A 32 m square tank filled to 28 m, its lowest 16 m cube coarse: a
// fine brick of water stays over the coarse one, and fine bricks beside
// it. The seams between levels must hold the water still.
TEST(CmsVolumeLevels, ATankWithACoarseCoreRests) {
  VolumeFlow::Settings set;
  set.spacing = 1;
  set.quantum = GpuVolumeFlow::kQuantum;
  const auto tank = [](const vec3& p) {
    const float out = std::max({-p.x, p.x - 32, -p.y, p.y - 40, -p.z, p.z - 32});
    return -out;
  };
  VolumeFlow flow(tank, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {32, 28, 32});
  flow.advance(1);
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  const double before = flow.stored();
  flow.advance(20);
  EXPECT_EQ(count(flow, 1), 1u);
  EXPECT_NEAR(flow.stored(), before, 1e-6);
  EXPECT_LT(flow.maxSpeed(), 2e-3) << "rms " << flow.rmsSpeed();
  // The surface stays at 28 m: all the water lies below it.
  EXPECT_NEAR(flow.volume({0, 28, 0}, {32, 40, 32}), 0, 1e-3);
}

// A 16 m cube of water falling in open air, coarse or not: the same
// water falls the same way, and none is lost.
TEST(CmsVolumeLevels, ACoarseCubeFallsLikeAFineOne) {
  VolumeFlow fine = fullCube(), coarse = fullCube();
  ASSERT_TRUE(coarse.coarsen(1, {0, 0, 0}));
  fine.advance(4);
  coarse.advance(4);
  // Of the water's centre. Fine centres lie at half metres, coarse ones at
  // whole metres: half-metre slabs centred on each count every centre at
  // its own height, once.
  const auto height = [](const VolumeFlow& f) {
    double sum = 0;
    for (int k = -80; k < 40; ++k)
      sum += 0.5 * k * f.volume({-50, 0.5 * k - 0.2, -50}, {50, 0.5 * k + 0.2, 50});
    return sum / f.stored();
  };
  EXPECT_NEAR(coarse.stored() + coarse.pending() + coarse.dispersed(), coarse.added() + coarse.exchanged(), 1e-6);
  EXPECT_NEAR(height(coarse), height(fine), 0.1 * (8 - height(fine)) + 0.05)
    << "fine " << height(fine) << " coarse " << height(coarse);
}

namespace {

// A 32 m square tank, 56 m tall, filled to 48 m, regridding up to level 1.
VolumeFlow deepTank() {
  VolumeFlow::Settings set;
  set.spacing = 1;
  set.quantum = GpuVolumeFlow::kQuantum;
  set.maxLevel = 1;
  set.coarsenAfter = 3;
  const auto tank = [](const vec3& p) { return -std::max({-p.x, p.x - 32, -p.y, p.y - 56, -p.z, p.z - 32}); };
  VolumeFlow flow(tank, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {32, 48, 32});
  return flow;
}

} // namespace

// Groups of eight bricks coarsen once they and a brick around them are
// full: those of the lowest 32 m. The top 16 m holds the surface's shell.
TEST(CmsVolumeLevels, ADeepTankCoarsensByItselfAndRests) {
  VolumeFlow flow = deepTank();
  const double before = flow.stored();
  flow.advance(8);
  EXPECT_EQ(count(flow, 1), 8u) << "x, z in two groups each, y in 0-16 and 16-32";
  EXPECT_EQ(flow.stats().coarse, 8u);
  EXPECT_NEAR(flow.stored(), before, 1e-6);
  EXPECT_LT(flow.maxSpeed(), 2e-3);
  EXPECT_NEAR(flow.volume({0, 48.25, 0}, {32, 56, 32}), 0, 1e-3) << "the surface stays at 48 m";
}

TEST(CmsVolumeLevels, AnEditRefinesTheCoarseBricksItTouches) {
  VolumeFlow flow = deepTank();
  flow.advance(8);
  ASSERT_EQ(count(flow, 1), 8u);
  const auto tank = [](const vec3& p) { return -std::max({-p.x, p.x - 32, -p.y, p.y - 56, -p.z, p.z - 32}); };
  // Within a brick of the corner group only.
  flow.setDensity(tank, {1, 1, 1}, {2, 2, 2});
  EXPECT_EQ(count(flow, 1), 7u);
}

TEST(CmsVolumeLevels, AReservoirOverCoarseWaterRefinesIt) {
  VolumeFlow flow = deepTank();
  flow.advance(8);
  ASSERT_EQ(count(flow, 1), 8u);
  // A lake standing over the whole tank, its surface at 60 m.
  flow.setReservoir([](const d3& p) -> std::optional<VolumeFlow::Standing> {
    return VolumeFlow::Standing{1, 60 - p[1], p[1]};
  });
  flow.advance(1);
  EXPECT_EQ(count(flow, 1), 0u);
}

// A2: the adaptive solver against the uniform one.
namespace {

VolumeFlow::Settings adaptive(u8 maxLevel) {
  VolumeFlow::Settings set;
  set.spacing = 1;
  set.quantum = GpuVolumeFlow::kQuantum;
  set.maxLevel = maxLevel;
  set.coarsenAfter = 1;
  set.drag = 0.5;
  return set;
}

void expectBudget(const VolumeFlow& f) {
  EXPECT_NEAR(f.stored() + f.pending() + f.dispersed(), f.added() + f.exchanged(), 1e-6);
}

// A U-pipe on its side: an 80 m channel, 16 m square, and 8 m arms at
// each end rising to 48 m. The channel's middle stays coarse while water
// flows through it.
float uPipe(const vec3& p) {
  const float channel = std::max({-p.x, p.x - 80, -p.y, p.y - 16, -p.z, p.z - 16});
  const float left = std::max({-p.x, p.x - 8, -p.y, p.y - 48, -p.z, p.z - 16});
  const float right = std::max({p.x - 80, 72 - p.x, -p.y, p.y - 48, -p.z, p.z - 16});
  return -std::min({channel, left, right});
}

} // namespace

TEST(CmsVolumeLevelsA2, AUPipeWithACoarseChannelEqualisesLikeAFineOne) {
  VolumeFlow fine(uPipe, VolumeFlow::uniform({0, -9.81, 0}), adaptive(0));
  VolumeFlow coarse(uPipe, VolumeFlow::uniform({0, -9.81, 0}), adaptive(1));
  for (VolumeFlow* f : {&fine, &coarse}) {
    f->fill({0, 0, 0}, {80, 16, 16});
    f->fill({0, 16, 0}, {8, 40, 16});
  }
  size_t most = 0;
  for (int t = 0; t < 120; ++t) { // 6 s: the far arm fills
    fine.advance(1);
    coarse.advance(1);
    most = std::max(most, coarse.stats().coarse);
  }
  EXPECT_GE(most, 2u) << "the channel's middle went coarse";
  expectBudget(fine);
  expectBudget(coarse);
  const auto arm = [](const VolumeFlow& f, double x0) { return f.volume({x0, 16.25, 0}, {x0 + 8, 48, 16}); };
  const double fl = arm(fine, 0), fr = arm(fine, 72), cl = arm(coarse, 0), cr = arm(coarse, 72);
  ASSERT_GT(fr, 500) << "the far arm rose";
  // One cell layer of an arm holds 8 × 16 = 128 m³: within one of the
  // uniform solver's level in each arm, and moving as fast.
  EXPECT_NEAR(cl, fl, 128) << "left " << cl << " / " << fl;
  EXPECT_NEAR(cr, fr, 128) << "right " << cr << " / " << fr;
  EXPECT_NEAR(coarse.rmsSpeed(), fine.rmsSpeed(), 0.2 * fine.rmsSpeed() + 1e-3);
}

// A sealed chamber, full, under gravity tilted 25° off the grid: seams
// between levels in every direction must still balance the pressure.
TEST(CmsVolumeLevelsA2, AFullChamberRestsUnderTiltedGravity) {
  const double a = 25 * M_PI / 180;
  const auto gravity = VolumeFlow::uniform({9.81 * std::sin(a), -9.81 * std::cos(a), 0});
  const auto box = [](const vec3& p) { return -std::max({-p.x, p.x - 48, -p.y, p.y - 48, -p.z, p.z - 48}); };
  VolumeFlow flow(box, gravity, adaptive(1));
  flow.fill({0, 0, 0}, {48, 48, 48});
  const double before = flow.stored();
  flow.advance(10);
  EXPECT_GE(flow.stats().coarse, 1u);
  EXPECT_NEAR(flow.stored(), before, 1e-6);
  EXPECT_LT(flow.maxSpeed(), 2e-3) << "rms " << flow.rmsSpeed();
}

// A free surface tilted against gravity sloshes back towards level: the
// water's distribution follows the uniform solver's.
TEST(CmsVolumeLevelsA2, ATiltedSurfaceSettlesLikeAFineOne) {
  const double a = 15 * M_PI / 180;
  const auto gravity = VolumeFlow::uniform({9.81 * std::sin(a), -9.81 * std::cos(a), 0});
  const auto tank = [](const vec3& p) { return -std::max({-p.x, p.x - 48, -p.y, p.y - 48, -p.z, p.z - 16}); };
  VolumeFlow fine(tank, gravity, adaptive(0)), coarse(tank, gravity, adaptive(1));
  for (VolumeFlow* f : {&fine, &coarse}) f->fill({0, 0, 0}, {48, 36, 16});
  size_t most = 0;
  for (int t = 0; t < 60; ++t) {
    fine.advance(1);
    coarse.advance(1);
    most = std::max(most, coarse.stats().coarse);
  }
  EXPECT_GE(most, 1u);
  expectBudget(coarse);
  // Gravity leans towards +x: the water piles up there. Compare thirds.
  for (double x0 : {0.0, 16.0, 32.0}) {
    const double f = fine.volume({x0, 0, 0}, {x0 + 16, 48, 16});
    const double c = coarse.volume({x0, 0, 0}, {x0 + 16, 48, 16});
    EXPECT_NEAR(c, f, 0.03 * f) << "x " << x0;
  }
}

// A3: the same on the GPU.
namespace {

// One solver for the suite, released before the test device is.
class CmsVolumeLevelsGpu : public ::testing::Test {
protected:
  static inline std::unique_ptr<GpuVolumeFlow> solver;
  static GpuVolumeFlow& gpu() {
    if (!solver) solver = std::make_unique<GpuVolumeFlow>(test::headless().ctx);
    return *solver;
  }
  static void TearDownTestSuite() { solver.reset(); }
};

void expectExact(const VolumeFlow& f) {
  EXPECT_EQ(f.stored() + f.pending() + f.dispersed(), f.added() + f.exchanged());
}

float tank40(const vec3& p) { return -std::max({-p.x, p.x - 32, -p.y, p.y - 40, -p.z, p.z - 32}); }

} // namespace

// A margin of eight bricks keeps the 48 m tank fine throughout. Over
// its brick budget it coarsens with a one-brick shell after one tick, and
// turning levels off refines it again, water and all.
TEST(CmsVolumeLevels, OverItsBrickBudgetATankCoarsensAnyway) {
  VolumeFlow flow = deepTank();
  flow.setLevels(1, 0);
  VolumeFlow::Settings& set = VolumeFlowProbe::settings(flow);
  set.margin = 8;
  flow.advance(3);
  EXPECT_EQ(flow.stats().coarse, 0u);
  flow.setLevels(1, 1);
  flow.advance(2);
  EXPECT_EQ(flow.stats().coarse, 8u);
  EXPECT_EQ(flow.stats().levels[1], 8u);
  EXPECT_EQ(flow.stats().levels[0] + 8u, flow.stats().bricks);
  const double before = flow.stored();
  flow.setLevels(0, 0);
  EXPECT_EQ(flow.stats().coarse, 0u);
  EXPECT_NEAR(flow.stored(), before, 1e-9 * before); // summed in another order
  EXPECT_GT(flow.hostBytes(), 0u);
}

TEST_F(CmsVolumeLevelsGpu, ATankWithACoarseCoreRests) {
  REQUIRE_GPU();
  VolumeFlow::Settings set = adaptive(0);
  VolumeFlow flow(tank40, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {32, 28, 32});
  flow.advance(1);
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  flow.useGpu(&gpu());
  flow.advance(80);
  flow.useGpu(nullptr);
  EXPECT_EQ(count(flow, 1), 1u);
  expectExact(flow);
  EXPECT_LT(flow.maxSpeed(), 0.005) << "rms " << flow.rmsSpeed();
  // One cell layer of the tank holds 1024 m³.
  EXPECT_NEAR(flow.volume({0, 28.25, 0}, {32, 40, 32}), 0, 50) << "the surface holds within a twentieth of a layer";
}

TEST_F(CmsVolumeLevelsGpu, ACoarseCubeFallsAsOnTheCpu) {
  REQUIRE_GPU();
  VolumeFlow cpu = fullCube(), dev = fullCube();
  ASSERT_TRUE(cpu.coarsen(1, {0, 0, 0}));
  ASSERT_TRUE(dev.coarsen(1, {0, 0, 0}));
  dev.useGpu(&gpu());
  cpu.advance(4);
  dev.advance(4);
  dev.useGpu(nullptr);
  expectExact(dev);
  const auto height = [](const VolumeFlow& f) {
    double sum = 0;
    for (int k = -80; k < 40; ++k)
      sum += 0.5 * k * f.volume({-50, 0.5 * k - 0.2, -50}, {50, 0.5 * k + 0.2, 50});
    return sum / f.stored();
  };
  EXPECT_NEAR(height(dev), height(cpu), 0.05) << "gpu " << height(dev) << " cpu " << height(cpu);
}

TEST_F(CmsVolumeLevelsGpu, ADeepTankCoarsensByItselfAndRests) {
  REQUIRE_GPU();
  VolumeFlow::Settings set = adaptive(1);
  const auto tank = [](const vec3& p) { return -std::max({-p.x, p.x - 32, -p.y, p.y - 56, -p.z, p.z - 32}); };
  VolumeFlow flow(tank, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {32, 48, 32});
  flow.useGpu(&gpu(), true);
  // Regrids every 20 ticks. Starting at rest, it takes two (it took six
  // while the cold start still moved the water).
  flow.advance(40);
  EXPECT_EQ(flow.stats().coarse, 8u);
  flow.useGpu(nullptr);
  expectExact(flow);
  EXPECT_LT(flow.maxSpeed(), 0.05) << "rms " << flow.rmsSpeed();
}

// A 36 m column is deeper than the anchor passes of the first substep
// used to reach, one cell each, and its pressure starts from zero: it fell
// at a metre a second for the first second. Nothing may move from the start.
TEST_F(CmsVolumeLevelsGpu, ADeepTankStartsAtRest) {
  REQUIRE_GPU();
  VolumeFlow flow(tank40, VolumeFlow::uniform({0, -9.81, 0}), adaptive(0));
  flow.fill({0, 0, 0}, {32, 36, 32});
  flow.useGpu(&gpu(), true);
  for (int t = 0; t < 20; ++t) {
    flow.advance(1);
    ASSERT_LT(flow.maxSpeed(), 0.01) << "tick " << t << " rms " << flow.rmsSpeed();
  }
  flow.useGpu(nullptr);
  expectExact(flow);
}

// A cold start over a coarse core leans on the multigrid's coarse level
// across the level change. Without those couplings the solves stalled at
// a residual of 4e-3 and the water moved at 7 mm/s for a second.
TEST_F(CmsVolumeLevelsGpu, AColdCoarseCoreConvergesAcrossLevels) {
  REQUIRE_GPU();
  VolumeFlow flow(tank40, VolumeFlow::uniform({0, -9.81, 0}), adaptive(0));
  flow.fill({0, 0, 0}, {32, 28, 32});
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  flow.useGpu(&gpu(), true);
  for (int t = 0; t < 20; ++t) {
    flow.advance(1);
    ASSERT_LT(flow.stats().residual, 1e-3) << "tick " << t;
    ASSERT_LT(flow.maxSpeed(), 0.003) << "tick " << t << " rms " << flow.rmsSpeed();
  }
  flow.useGpu(nullptr);
  EXPECT_EQ(count(flow, 1), 1u);
  expectExact(flow);
}

// Regrid judges bricks the GPU holds by its per-tick summary: once the
// grid stops changing, regridding downloads nothing. It downloaded every
// brick every 20 ticks.
TEST_F(CmsVolumeLevelsGpu, RegridAtRestDownloadsNothing) {
  REQUIRE_GPU();
  VolumeFlow::Settings set = adaptive(1);
  const auto tank = [](const vec3& p) { return -std::max({-p.x, p.x - 32, -p.y, p.y - 56, -p.z, p.z - 32}); };
  VolumeFlow flow(tank, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {32, 48, 32});
  flow.useGpu(&gpu(), true);
  flow.advance(40);
  ASSERT_EQ(flow.stats().coarse, 8u);
  const size_t before = gpu().downloadedBricks();
  flow.advance(40); // two regrids
  EXPECT_EQ(gpu().downloadedBricks(), before);
  EXPECT_EQ(flow.stats().coarse, 8u);
  flow.useGpu(nullptr);
  expectExact(flow);
  EXPECT_LT(flow.maxSpeed(), 0.005) << "rms " << flow.rmsSpeed();
}

// A splash leaves deficits deep in open water. They used to refill only
// under rock, so a poured ball kept 5 % of its volume as bubbles for good
// and no brick was full enough to coarsen. Under liquid a bubble now
// closes, and the surface drops by its volume, on both solvers.
TEST_F(CmsVolumeLevelsGpu, DeepBubblesCloseAndTheSurfaceDrops) {
  REQUIRE_GPU();
  for (bool onGpu : {false, true}) {
    VolumeFlow flow(tank40, VolumeFlow::uniform({0, -9.81, 0}), adaptive(0));
    flow.fill({0, 0, 0}, {32, 20, 32});
    flow.advance(1);
    // Take 0.3 m³ from each of 4 × 4 × 4 cells at 6 m to 10 m deep.
    double taken = 0;
    for (size_t b = 0; b < flow.brickCount(); ++b) {
      const auto& k = flow.brickKey(b);
      for (u32 c = 0; c < VolumeFlow::cells; ++c) {
        const int x = k[0] * 8 + int(c % 8), y = k[1] * 8 + int(c / 8 % 8), z = k[2] * 8 + int(c / 64);
        if (x < 12 || x >= 16 || y < 10 || y >= 14 || z < 12 || z >= 16) continue;
        VolumeFlowProbe::water(flow, b, c) -= 0.3;
        taken += 0.3;
      }
    }
    ASSERT_NEAR(taken, 19.2, 1e-9);
    if (onGpu) flow.useGpu(&gpu(), true);
    flow.advance(60);
    flow.useGpu(nullptr);
    // Refilled past VolumeFlow::kSettled: full enough to coarsen.
    EXPECT_GT(flow.volume({12, 10, 12}, {16, 14, 16}), 64 * 0.98) << (onGpu ? "gpu" : "cpu");
    // One layer of the tank is 1024 m³: the top layer gave the 19.2.
    EXPECT_NEAR(flow.volume({0, 19, 0}, {32, 20, 32}), 1024 - 19.2, 2) << (onGpu ? "gpu" : "cpu");
    EXPECT_LT(flow.maxSpeed(), 0.05) << (onGpu ? "gpu" : "cpu");
  }
}

// Water falling fast in a shaft beside a resting tank widens the shell a
// new coarse group needs, but must not refine the tank's: it once did,
// whenever anything anywhere passed 4 m/s, and the refine and coarsen
// after it jolted the water again. A live pour churned and never slept.
TEST_F(CmsVolumeLevelsGpu, FastWaterElsewhereKeepsCoarseWaterCoarse) {
  REQUIRE_GPU();
  VolumeFlow::Settings set = adaptive(1);
  const auto open = [](const vec3& p) {
    const float x = p.x, y = p.y, z = p.z;
    const float tank = -std::max({-x, x - 32, -y, y - 56, -z, z - 32});
    const float shaft = -std::max({-(x - 64), x - 80, -y, y - 140, -z, z - 16});
    return std::max(tank, shaft);
  };
  VolumeFlow flow(open, VolumeFlow::uniform({0, -9.81, 0}), set);
  flow.fill({0, 0, 0}, {32, 48, 32});
  flow.useGpu(&gpu(), true);
  flow.advance(40);
  ASSERT_EQ(flow.stats().coarse, 8u);
  flow.fill({64, 120, 0}, {80, 136, 16});
  double peak = 0;
  for (int t = 0; t < 4; ++t) {
    flow.advance(20);
    peak = std::max(peak, flow.maxSpeed());
    EXPECT_EQ(flow.stats().coarse, 8u) << "after " << (t + 1) * 20 << " ticks, peak " << peak;
  }
  EXPECT_GT(peak, 20) << "the block fell";
  flow.useGpu(nullptr);
  expectExact(flow);
}
