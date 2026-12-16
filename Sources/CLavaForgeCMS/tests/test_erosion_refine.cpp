// Planet baker level 2: tiles, seams and the blend on a small planet. The
// tile passes themselves are tested in test_erosion_tile.cpp.
#include <gtest/gtest.h>

#include <cmath>
#include <cstring>

#include "voxel/cms/erosion_refine.hpp"

using namespace cms;
using namespace cms::erosion;

namespace {

// Level 1 on a 32-interval lattice of a 1 km planet, eroded briefly.
const Checkpoint& coarse() {
  static const Checkpoint c = [] {
    const SphereGrid grid(32, 1000);
    Params p;
    p.steps = 5;
    p.relief = 150;
    p.uplift = 2e-3;
    return snapshot(grid, p, erode(grid, synthetic(grid, p), p));
  }();
  return c;
}

// Level 0 (64 intervals) in 16-interval tiles: 96 tiles, so every seam and
// corner has tiles from each face that meets there.
RefineParams small() {
  RefineParams p;
  p.level = 0;
  p.core = 16;
  p.halo = 8;
  p.steps = 30;
  p.batch = 40;
  p.detail = 0.5;
  return p;
}

// The same lattice point on every face that holds it.
template <class Fn> void forEachSeamPair(u32 n, Fn fn) {
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= n; ++j)
      for (u32 i = 0; i <= n; ++i) {
        if (i != 0 && i != n && j != 0 && j != n) continue;
        const auto d = PlanetAsset::direction(face, 2.0 * i / n - 1, 2.0 * j / n - 1);
        for (u32 other = 0; other < 6; ++other) {
          if (other == face) continue;
          const u32 axis = other / 2;
          const double major = other % 2 ? -d[axis] : d[axis];
          if (major <= 0) continue;
          const double u = d[(axis + 1) % 3] / major, v = d[(axis + 2) % 3] / major;
          if (std::abs(u) > 1 + 1e-9 || std::abs(v) > 1 + 1e-9) continue;
          fn(face, i, j, other, u32(std::lround((u + 1) / 2 * n)), u32(std::lround((v + 1) / 2 * n)));
        }
      }
}

} // namespace

// A simulator that raises every vertex by a known smooth function of its own
// height: every tile then agrees on the change wherever they overlap, so the
// blend must reproduce it exactly at core vertices and to interpolation
// error across seams. A tile registered at the wrong place, or a vertex no
// weight reaches, shows up as a large error.
TEST(CmsErosionRefine, BlendReproducesAnAgreedChangeAcrossSeamsAndCorners) {
  auto p = small();
  RefineStats stats;
  const auto base = refine(coarse(), [&] { auto q = p; q.steps = 0; return q; }(),
                           [](TileBatch&, const TileParams&, u32) {});
  const auto raised = refine(coarse(), p, [](TileBatch& b, const TileParams&, u32) {
    for (float& h : b.terrain) h += 2.0f + 0.01f * h;
  }, &stats);
  EXPECT_EQ(stats.tiles, 96u);
  const u32 n = base.intervals();
  double worst = 0;
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= n; ++j)
      for (u32 i = 0; i <= n; ++i) {
        const double b = base.at(face, i, j);
        worst = std::max(worst, std::abs(raised.at(face, i, j) - (b + 2.0 + 0.01 * b)));
      }
  EXPECT_LT(worst, 0.05) << "metres; relief is about 150 m";
}

TEST(CmsErosionRefine, SeamsAgreeAndTheRunRepeats) {
  const auto p = small();
  const Simulator cpu = [](TileBatch& b, const TileParams& t, u32 steps) { simulate(b, t, steps); };
  RefineStats stats;
  const auto a = refine(coarse(), p, cpu, &stats);
  const auto b = refine(coarse(), p, cpu);
  const u32 n = a.intervals();
  EXPECT_GT(stats.inflowSites, 0) << "rivers from level 1 enter some tiles";
  EXPECT_GT(stats.maxLowered, 0.0);
  bool same = true;
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= n; ++j)
      for (u32 i = 0; i <= n; ++i) {
        ASSERT_TRUE(std::isfinite(a.at(face, i, j)));
        const float x = a.at(face, i, j), y = b.at(face, i, j);
        same &= std::memcmp(&x, &y, sizeof(float)) == 0;
      }
  EXPECT_TRUE(same) << "threads must not change the result";
  u32 pairs = 0;
  forEachSeamPair(n, [&](u32 f, u32 i, u32 j, u32 g, u32 i2, u32 j2) {
    ++pairs;
    EXPECT_NEAR(a.at(f, i, j), a.at(g, i2, j2), 1e-3) << f << " " << i << "," << j << " vs " << g;
  });
  EXPECT_GT(pairs, 0u);
}

TEST(CmsErosionRefine, PreviewTilesLeaveTheRestAtTheBase) {
  auto p = small();
  p.only = {5};
  const auto base = refine(coarse(), [&] { auto q = p; q.steps = 0; q.only = {}; return q; }(),
                           [](TileBatch&, const TileParams&, u32) {});
  RefineStats stats;
  const auto preview = refine(coarse(), p, [](TileBatch& b, const TileParams&, u32) {
    for (float& h : b.terrain) h += 1.0f;
  }, &stats);
  EXPECT_EQ(stats.tiles, 1u);
  // Tile 5 is face 0, second row, second column: its core is [16, 32]².
  EXPECT_FLOAT_EQ(preview.at(0, 24, 24), base.at(0, 24, 24) + 1.0f);
  EXPECT_FLOAT_EQ(preview.at(0, 56, 56), base.at(0, 56, 56));
  EXPECT_FLOAT_EQ(preview.at(3, 24, 24), base.at(3, 24, 24));
}
