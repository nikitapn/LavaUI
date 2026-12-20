// W4: the volumetric water's surface mesh and liquid grid, and the engine's
// C API around the solver. Lengths in metres.
#include <gtest/gtest.h>

#include "lava_forge_cms.h"
#include "voxel/cms/volume_surface.hpp"
#include "voxel/sdf.hpp"

#include <cmath>
#include <cstring>
#include <chrono>
#include <map>
#include <thread>
#include <utility>

using namespace cms;
using d3 = VolumeFlow::d3;
namespace {

// Open inside the box from `lo` to `hi`, rock outside.
DensityFn openBox(vec3 lo, vec3 hi) {
  return [lo, hi](const vec3& p) { return -sdf::box(p, 0.5f * (lo + hi), 0.5f * (hi - lo)); };
}

// Open everywhere: water hangs in the air until it is advanced.
float air(const vec3&) { return 100.0f; }

VolumeFlow::Settings spaced(double h) {
  VolumeFlow::Settings s;
  s.spacing = h;
  return s;
}

vec3 triangleNormal(const VolumeSurface& s, size_t t) {
  const vec3 a = s.positions[s.indices[t]], b = s.positions[s.indices[t + 1]],
             c = s.positions[s.indices[t + 2]];
  return hlslpp::cross(b - a, c - a);
}

} // namespace

TEST(CmsVolumeSurface, APoolHasOnlyItsFlatTop) {
  // A tank 2 m across, filled to 1.5 m: six rows of quarter-metre cells
  // full, the seventh empty, so the half-full level is at 1.5 m exactly.
  VolumeFlow flow(openBox(vec3(0.0f), vec3(2.0f, 3.0f, 2.0f)), VolumeFlow::uniform({0, -9.81, 0}),
                  spaced(0.25));
  flow.fill({0, 0, 0}, {2, 1.5, 2});
  const VolumeSurface s = volumeSurface(flow);
  ASSERT_FALSE(s.indices.empty());
  ASSERT_EQ(s.indices.size() % 3, 0u);
  // No surface against the floor or the walls: only the top.
  for (size_t v = 0; v < s.positions.size(); ++v) {
    EXPECT_NEAR(s.positions[v].y, 1.5f, 1e-4f) << v;
    EXPECT_NEAR(s.normals[v].y, 1.0f, 1e-4f) << v;
  }
  double area = 0;
  for (size_t t = 0; t < s.indices.size(); t += 3) {
    const vec3 n = triangleNormal(s, t);
    EXPECT_GT(n.y, 0.0f) << "counter-clockwise seen from the air";
    area += 0.5 * double(hlslpp::length(n));
  }
  // At least the tank's cross-section: the surface runs on into the walls.
  EXPECT_GE(area, 4.0 - 1e-6);
  EXPECT_LE(area, 3.0 * 3.0);
}

TEST(CmsVolumeSurface, AHangingBlockIsClosedAndFacesOut) {
  VolumeFlow flow(air, VolumeFlow::uniform({0, -9.81, 0}), spaced(0.25));
  flow.fill({0, 0, 0}, {1, 1, 1});
  const VolumeSurface s = volumeSurface(flow);
  ASSERT_FALSE(s.indices.empty());
  // Every edge is shared by two triangles, once each way: a closed surface.
  std::map<std::pair<u32, u32>, int> edges;
  for (size_t t = 0; t < s.indices.size(); t += 3)
    for (int k = 0; k < 3; ++k) ++edges[{s.indices[t + k], s.indices[t + (k + 1) % 3]}];
  for (const auto& [e, n] : edges) {
    EXPECT_EQ(n, 1) << e.first << "-" << e.second;
    EXPECT_EQ(edges.count({e.second, e.first}), 1u) << e.first << "-" << e.second;
  }
  const vec3 centre(0.5f);
  for (size_t t = 0; t < s.indices.size(); t += 3) {
    const vec3 mid = (s.positions[s.indices[t]] + s.positions[s.indices[t + 1]] + s.positions[s.indices[t + 2]]) / 3.0f;
    EXPECT_GT(float(hlslpp::dot(triangleNormal(s, t), mid - centre)), 0.0f) << "faces out";
  }
  for (size_t v = 0; v < s.positions.size(); ++v)
    EXPECT_GT(float(hlslpp::dot(s.normals[v], s.positions[v] - centre)), 0.0f);
}

TEST(CmsVolumeSurface, GridPacksFractionsFourToATexel) {
  VolumeFlow flow(air, VolumeFlow::uniform({0, -9.81, 0}), spaced(0.5));
  // Cells (-3..-1, 2, 5): one brick below zero along x, and a half cell.
  flow.fill({-1.5, 1, 2.5}, {-0.01, 1.49, 2.99});
  const VolumeGrid g = volumeGrid(flow);
  ASSERT_FALSE(g.empty());
  EXPECT_EQ(g.origin, (std::array<i64, 3>{-8, 0, 0}));
  EXPECT_EQ(g.cells, (std::array<u32, 3>{8, 8, 8}));
  ASSERT_GE(g.tiles, 1u);
  EXPECT_EQ(g.width, g.tiles * 2);
  EXPECT_EQ(g.height, (8 + g.tiles - 1) / g.tiles * 8);
  ASSERT_EQ(g.rgba.size(), size_t(g.width) * g.height * 4);
  const auto at = [&](u32 x, u32 y, u32 z) {
    return g.rgba[(size_t(z / g.tiles * 8 + y) * g.width + (z % g.tiles) * 2 + x / 4) * 4 + x % 4];
  };
  size_t full = 0;
  for (u32 z = 0; z < 8; ++z)
    for (u32 y = 0; y < 8; ++y)
      for (u32 x = 0; x < 8; ++x) full += at(x, y, z) == 255;
  EXPECT_EQ(full, 3u);
  for (u32 x = 5; x < 8; ++x) EXPECT_EQ(at(x, 2, 5), 255) << x;
  EXPECT_EQ(at(4, 2, 5), 0);

  VolumeFlow dry(air, VolumeFlow::uniform({0, -9.81, 0}), spaced(0.5));
  EXPECT_TRUE(volumeGrid(dry).empty());
  // Wider than the limit: nothing to send, or the bricks around a focus.
  flow.fill({20, 1, 2.5}, {21, 1.5, 3});
  EXPECT_TRUE(volumeGrid(flow, 16).empty());
  const VolumeGrid near = volumeGrid(flow, 16, vec3(20.5f, 1.2f, 2.7f));
  ASSERT_FALSE(near.empty());
  EXPECT_EQ(near.origin, (std::array<i64, 3>{32, 0, 0}));
  EXPECT_EQ(near.cells, (std::array<u32, 3>{16, 8, 8}));
}

TEST(CmsFlood, PouredWaterSettlesInAPitAndFollowsEdits) {
  LFCmsVolume* vol = lf_cms_create();
  lf_cms_bake(vol, LF_CMS_SCENE_SPHERE, 3.0f, 3);
  float top[3];
  ASSERT_EQ(lf_cms_raycast(vol, 0, 3, 0, 0, -1, 0, 10, top), 1);
  // A pit into the top of the sphere, then water poured above it.
  lf_cms_apply_sphere(vol, 0, top[1], 0, 0.6f, 0, 0, 0);
  LFCmsFlood* flood = lf_cms_flood_create(vol, 0.1, 0);
  ASSERT_NE(flood, nullptr);
  EXPECT_EQ(lf_cms_flood_step(flood, 1, 0, 0, 0), 0) << "dry: nothing to do";
  lf_cms_flood_pour(flood, 0, top[1] + 0.1f, 0, 0.25f);

  char error[256] = {};
  const auto run = [&](u32 ticks) {
    ASSERT_EQ(lf_cms_flood_step(flood, ticks, 0, top[1], 0), 1);
    EXPECT_EQ(lf_cms_flood_step(flood, ticks, 0, top[1], 0), -1) << "one step at a time";
    // An edit waits for the step; nothing here edits, so wait by polling.
    int32_t done = 0;
    for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_EQ(done, 1) << error;
  };
  run(1);
  LFCmsFloodStats st = lf_cms_flood_stats(flood);
  const double poured = st.added;
  EXPECT_GT(poured, 0.03); // most of a 0.065 m³ ball
  EXPECT_NEAR(st.error, 0, 1e-9);
  for (int i = 0; i < 20; ++i) run(10);
  st = lf_cms_flood_stats(flood);
  EXPECT_NEAR(st.stored + st.pending, poured, 1e-9);
  EXPECT_LT(st.max_speed, 0.2) << "settled in the pit";
  EXPECT_EQ(st.limited, 0u);

  const LFCmsVertex* vertices = nullptr;
  const u32* indices = nullptr;
  u32 vertexCount = 0, indexCount = 0;
  lf_cms_flood_mesh(flood, &vertices, &vertexCount, &indices, &indexCount);
  ASSERT_GT(indexCount, 0u);
  // The pool's surface lies inside the pit, below its rim, facing up.
  double up = 0;
  for (u32 v = 0; v < vertexCount; ++v) {
    EXPECT_LT(vertices[v].position[1], top[1] + 0.05f);
    EXPECT_GT(vertices[v].position[1], top[1] - 0.65f);
    up += vertices[v].normal[1];
  }
  EXPECT_GT(up / vertexCount, 0.8);
  LFCmsFloodGrid grid;
  ASSERT_NE(lf_cms_flood_grid(flood, &grid), nullptr);
  EXPECT_FLOAT_EQ(grid.spacing, 0.1f);
  EXPECT_EQ(grid.width, grid.tiles * grid.cells[0] / 4);

  // Release both the solver and its device storage. Editing waits for
  // eviction, then the next step must recover the quiet pool.
  ASSERT_EQ(lf_cms_flood_sleep(flood,error,sizeof error),1) << error;
  // Filling the pit back in displaces the water; none is lost.
  lf_cms_apply_sphere(vol, 0, top[1], 0, 0.6f, 1, 0, 0);
  run(4);
  st = lf_cms_flood_stats(flood);
  EXPECT_NEAR(st.stored + st.pending, poured, 1e-9);
  lf_cms_flood_destroy(flood);
  lf_cms_destroy(vol);
}

// The hybrid solver through the same API: once every tile sleeps, a step
// leaves the surface as it was (no meshing), until the focus moves away.
TEST(CmsFlood, StillHybridFloodIsNotMeshedAgain) {
  setenv("LAVA_FORGE_HYBRID_WATER", "1", 1);
  LFCmsVolume* vol = lf_cms_create();
  lf_cms_bake(vol, LF_CMS_SCENE_SPHERE, 3.0f, 3);
  float top[3];
  ASSERT_EQ(lf_cms_raycast(vol, 0, 3, 0, 0, -1, 0, 10, top), 1);
  lf_cms_apply_sphere(vol, 0, top[1], 0, 0.6f, 0, 0, 0);
  LFCmsFlood* flood = lf_cms_flood_create(vol, 0.1, 0);
  unsetenv("LAVA_FORGE_HYBRID_WATER");
  ASSERT_NE(flood, nullptr);
  lf_cms_flood_pour(flood, 0, top[1] - 0.2f, 0, 0.25f);
  char error[256] = {};
  const auto run = [&](float fx) {
    ASSERT_EQ(lf_cms_flood_step(flood, 1, fx, top[1], 0), 1);
    int32_t done = 0;
    for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_EQ(done, 1) << error;
  };
  run(0);
  EXPECT_EQ(lf_cms_flood_republished(flood), 1);
  int still = -1;
  for (int t = 1; t < 2000 && still < 0; ++t) {
    run(0);
    if (lf_cms_flood_stats(flood).sleeping_bricks > 0 && !lf_cms_flood_republished(flood)) still = t;
  }
  ASSERT_GE(still, 0) << "the pool never slept";
  const LFCmsVertex* vertices = nullptr;
  const u32* indices = nullptr;
  u32 vertexCount = 0, indexCount = 0;
  lf_cms_flood_mesh(flood, &vertices, &vertexCount, &indices, &indexCount);
  EXPECT_GT(indexCount, 0u) << "the last surface is kept";
  const LFCmsWaterIsland* islands = nullptr;
  ASSERT_EQ(lf_cms_flood_islands(flood, &islands), 1u);
  EXPECT_EQ(islands[0].awake, 0u);
  run(0);
  EXPECT_EQ(lf_cms_flood_republished(flood), 0);
  run(20.0f); // the eye moved: the map and level of detail follow it
  EXPECT_EQ(lf_cms_flood_republished(flood), 1);

  // Still again, it pages out (v1's lf_cms_flood_sleep) and the next step
  // brings back exactly the same water.
  for (int t = 0; t < 100 && lf_cms_flood_republished(flood); ++t) run(20.0f);
  const LFCmsFloodStats before = lf_cms_flood_stats(flood);
  ASSERT_EQ(lf_cms_flood_sleep(flood, error, sizeof error), 1) << error;
  int32_t started = -1;
  for (int i = 0; i < 6000 && (started = lf_cms_flood_step(flood, 1, 20.0f, top[1], 0)) == -1; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  ASSERT_EQ(started, 1);
  int32_t done = 0;
  for (int i = 0; i < 6000 && !(done = lf_cms_flood_poll(flood, error, sizeof error)); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  ASSERT_EQ(done, 1) << error;
  const LFCmsFloodStats after = lf_cms_flood_stats(flood);
  EXPECT_DOUBLE_EQ(after.stored, before.stored);
  EXPECT_DOUBLE_EQ(after.added, before.added);
  EXPECT_NEAR(after.error, 0.0, 1e-9);
  lf_cms_flood_mesh(flood, &vertices, &vertexCount, &indices, &indexCount);
  EXPECT_GT(indexCount, 0u) << "restored and meshed";
  lf_cms_flood_destroy(flood);
  lf_cms_destroy(vol);
}

