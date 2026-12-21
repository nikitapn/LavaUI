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
                           [](TileBatch&, const TileParams&, u32) {}).elevation;
  const auto raised = refine(coarse(), p, [](TileBatch& b, const TileParams&, u32) {
    for (float& h : b.terrain) h += 2.0f + 0.01f * h;
  }, &stats).elevation;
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
  const auto a = refine(coarse(), p, cpu, &stats).elevation;
  const auto b = refine(coarse(), p, cpu).elevation;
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
                           [](TileBatch&, const TileParams&, u32) {}).elevation;
  RefineStats stats;
  const auto preview = refine(coarse(), p, [](TileBatch& b, const TileParams&, u32) {
    for (float& h : b.terrain) h += 1.0f;
  }, &stats).elevation;
  EXPECT_EQ(stats.tiles, 1u);
  // Tile 5 is face 0, second row, second column: its core is [16, 32]².
  EXPECT_FLOAT_EQ(preview.at(0, 24, 24), base.at(0, 24, 24) + 1.0f);
  EXPECT_FLOAT_EQ(preview.at(0, 56, 56), base.at(0, 56, 56));
  EXPECT_FLOAT_EQ(preview.at(3, 24, 24), base.at(3, 24, 24));
}

namespace {

// d(direction)/du and /dv on a face, continued past its edge like the tiles.
std::array<double, 3> unprojected(u32 face, double u, double v) {
  std::array<double, 3> d;
  d[face / 2] = face % 2 ? -1 : 1;
  d[(face / 2 + 1) % 3] = u;
  d[(face / 2 + 2) % 3] = v;
  const double l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  for (double& c : d) c /= l;
  return d;
}

// A stored flow direction as a unit vector in space.
std::array<double, 3> inSpace(u32 face, u32 n, u32 i, u32 j, const PlanetAsset::Flow& f) {
  const double u = 2.0 * i / n - 1, v = 2.0 * j / n - 1, h = 1e-4;
  const auto a = unprojected(face, u + h, v), b = unprojected(face, u - h, v);
  const auto c = unprojected(face, u, v + h), e = unprojected(face, u, v - h);
  std::array<double, 3> eu, ev, out;
  for (u32 k = 0; k < 3; ++k) {
    eu[k] = a[k] - b[k];
    ev[k] = c[k] - e[k];
  }
  const double lu = std::sqrt(eu[0] * eu[0] + eu[1] * eu[1] + eu[2] * eu[2]);
  const double lv = std::sqrt(ev[0] * ev[0] + ev[1] * ev[1] + ev[2] * ev[2]);
  for (u32 k = 0; k < 3; ++k) out[k] = f.u * eu[k] / lu + f.v * ev[k] / lv;
  const double l = std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]);
  for (double& x : out) x = l > 0 ? x / l : 0;
  return out;
}

} // namespace

TEST(CmsErosionRefine, FlowRunsDownhillAndAgreesAcrossSeams) {
  auto p = small();
  p.steps = 256; // half of it averaged
  const Simulator cpu = [](TileBatch& b, const TileParams& t, u32 steps) { simulate(b, t, steps); };
  const auto r = refine(coarse(), p, cpu);
  const u32 n = r.elevation.intervals();
  // Downhill wherever water runs: the flow against the ground gradient.
  u32 running = 0, downhill = 0;
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 1; j < n; ++j)
      for (u32 i = 1; i < n; ++i) {
        const auto f = r.flow(face, 0, i, j);
        // Cells here are about 600 m².
        if (f.area < 300 || r.elevation.at(face, i, j) <= 0) continue;
        const double gx = r.elevation.at(face, i + 1, j) - r.elevation.at(face, i - 1, j);
        const double gy = r.elevation.at(face, i, j + 1) - r.elevation.at(face, i, j - 1);
        ++running;
        downhill += f.u * gx + f.v * gy < 0;
      }
  ASSERT_GT(running, 1000u);
  EXPECT_GT(downhill, 0.95 * running) << running;
  // Both faces of a seam store the same direction in space.
  u32 pairs = 0, agree = 0;
  forEachSeamPair(n, [&](u32 f, u32 i, u32 j, u32 g, u32 i2, u32 j2) {
    const auto a = r.flow(f, 0, i, j), b = r.flow(g, 0, i2, j2);
    if (a.area < 300) return;
    ++pairs;
    const auto x = inSpace(f, n, i, j, a), y = inSpace(g, n, i2, j2, b);
    agree += x[0] * y[0] + x[1] * y[1] + x[2] * y[2] > 0.98;
    EXPECT_NEAR(std::log2(a.area), std::log2(b.area), 0.2);
  });
  ASSERT_GT(pairs, 20u);
  EXPECT_EQ(agree, pairs);
}

// The storm is far too short to fill a trunk river, so its discharge stored
// one a fifth of its size. Every river must keep its size down to the sea.
TEST(CmsErosionRefine, RiversKeepTheirSizeDownToTheSea) {
  auto p = small();
  p.steps = 64;
  const Checkpoint level1 = coarse();
  const auto r = refine(level1, p, [](TileBatch& b, const TileParams& t, u32 steps) { simulate(b, t, steps); });
  const u32 n = r.elevation.intervals();
  const SphereGrid grid(n, level1.radius);
  std::vector<float> area(grid.size()), height(grid.size());
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= n; ++j)
      for (u32 i = 0; i <= n; ++i) {
        const u32 v = grid.vertex(face, i, j);
        area[v] = r.flow(face, 0, i, j).area;
        height[v] = r.elevation.at(face, i, j);
      }
  u32 rivers = 0;
  float largest = 0, largest1 = 0;
  for (u32 v = 0; v < grid.size(); ++v) {
    if (height[v] <= 0) continue;
    largest = std::max(largest, area[v]);
    if (area[v] < 2e4f) continue;
    ++rivers;
    bool goesOn = false;
    for (u32 w : grid.neighbours(v)) goesOn |= height[w] <= 0 || area[w] >= area[v];
    EXPECT_TRUE(goesOn) << "a river ends at vertex " << v;
  }
  for (u32 v = 0; v < level1.area.size(); ++v)
    if (level1.elevation[v] > 0) largest1 = std::max(largest1, level1.area[v]);
  EXPECT_GT(rivers, 100u);
  EXPECT_GT(largest, 0.5f * largest1);
}

TEST(CmsErosionRefine, CoarseFlowKeepsTheLargestRiver) {
  FlowGrid g(2); // 256 intervals per face edge
  g.at(3, 101, 57) = PlanetAsset::FlowSample::encode({0, -1, 1e8, 2, 0.9f});
  g.at(3, 100, 57) = PlanetAsset::FlowSample::encode({1, 0, 1e3, 0, 0.9f});
  g.summarise();
  // Level 1 vertex (50, 28) covers fine vertices 99..101 by 55..57.
  const auto f = g(3, 1, 50, 28);
  EXPECT_NEAR(std::log2(f.area), std::log2(1e8), 0.1);
  EXPECT_NEAR(f.v, -1, 0.02) << "the larger river decides the direction";
  EXPECT_NEAR(f.deposit, 2.0 / 9, 0.02);
  EXPECT_NEAR(f.slope, 0.2, 0.01) << "mean of 0.9, 0.9 and seven flat vertices";
  EXPECT_NEAR(std::log2(g(3, 0, 25, 14).area), std::log2(1e8), 0.1);
  EXPECT_EQ(g(3, 0, 40, 40).area, 0);
}

TEST(CmsErosionRefine, LevelOneFlowPointsAtReceivers) {
  // Planet level 0 is 64 intervals per face edge.
  const SphereGrid grid(64, 1000);
  Params p;
  p.steps = 5;
  p.relief = 150;
  p.uplift = 2e-3;
  const auto level1 = snapshot(grid, p, erode(grid, synthetic(grid, p), p));
  const auto flow = flowOf(grid, level1, 0);
  u32 checked = 0;
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 1; j < 64; ++j)
      for (u32 i = 1; i < 64; ++i) {
        const u32 v = grid.vertex(face, i, j), r = level1.receiver[v];
        const auto f = flow(face, 0, i, j);
        if (r == v) {
          EXPECT_EQ(f.u, 0);
          continue;
        }
        // Lake beds route across the water surface and may rise: no slope.
        const double drop = std::max(0.0, double(level1.elevation[v] - level1.elevation[r]));
        EXPECT_NEAR(f.slope, std::min(1.0, drop / grid.distance(v, r)), 0.01);
        // Direction is stored scaled by slope; below one step it is lost.
        if (f.slope == 0) continue;
        // The receiver is one of the eight lattice neighbours on this face.
        for (int dj = -1; dj <= 1; ++dj)
          for (int di = -1; di <= 1; ++di)
            if (grid.vertex(face, i + di, j + dj) == r) {
              EXPECT_GT(f.u * di + f.v * dj, 0.7 * std::hypot(di, dj));
              ++checked;
            }
        EXPECT_NEAR(std::log2(f.area), std::log2(level1.area[v]), 0.1);
      }
  EXPECT_GT(checked, 1000u);
}
