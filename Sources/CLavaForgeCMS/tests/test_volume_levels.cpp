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

TEST(CmsVolumeLevels, AdvanceRefinesFirstAndKeepsTheBalance) {
  VolumeFlow flow = fullCube();
  ASSERT_TRUE(flow.coarsen(1, {0, 0, 0}));
  flow.advance(1);
  EXPECT_EQ(count(flow, 1), 0u);
  EXPECT_NEAR(flow.stored() + flow.pending() + flow.dispersed(), flow.added() + flow.exchanged(), 1e-9);
}
