// Adaptive volumetric grid, phase A1: coarse bricks and the regrid
// between levels (docs/forge-water.md#adaptive-volumetric-grid).
#include <gtest/gtest.h>

#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/volume_flow.hpp"

#include <cmath>

namespace cms {

struct VolumeFlowProbe {
  static double& water(VolumeFlow& f, size_t brick, u32 cell) { return f.bricks_[brick].water[cell]; }
  static double& u(VolumeFlow& f, size_t brick, int axis, u32 cell) { return f.bricks_[brick].u[axis][cell]; }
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
