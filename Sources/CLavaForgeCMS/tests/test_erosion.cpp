// Planet baker level 1: uplift and stream-power erosion on the cube sphere.
#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <unistd.h>

#include "voxel/cms/erosion.hpp"

using namespace cms;
using namespace cms::erosion;

namespace {

double angle(const Direction& a, const Direction& b) {
  return std::acos(std::clamp(a[0] * b[0] + a[1] * b[1] + a[2] * b[2], -1.0, 1.0));
}

u32 faceOf(const Direction& d) {
  const double ax = std::abs(d[0]), ay = std::abs(d[1]), az = std::abs(d[2]);
  u32 axis = ay > ax ? 1 : 0;
  if (az > (axis ? ay : ax)) axis = 2;
  return 2 * axis + (d[axis] < 0);
}

// Ocean around +Z, land rising with distance from it.
Terrain cone(const SphereGrid& grid) {
  Terrain t;
  for (u32 v = 0; v < grid.size(); ++v) {
    t.elevation.push_back(400 * angle(grid.direction(v), {0, 0, 1}) - 120);
    t.uplift.push_back(0);
  }
  return t;
}

struct Temp {
  char path[64] = "/tmp/cms-erosion-XXXXXX";
  Temp() { if (const int fd = mkstemp(path); fd >= 0) close(fd); }
  ~Temp() { std::remove(path); }
};

} // namespace

TEST(CmsErosion, SphereLatticeSharesSeamsAndCoversTheSphere) {
  const SphereGrid grid(8, 10000);
  EXPECT_EQ(grid.size(), 6u * 8 * 8 + 2);
  double area = 0;
  u32 corners = 0, ordinary = 0;
  for (u32 v = 0; v < grid.size(); ++v) {
    area += grid.area(v);
    const auto nb = grid.neighbours(v);
    EXPECT_TRUE(nb.size() == 8 || nb.size() == 6) << nb.size();
    corners += nb.size() == 6;
    ordinary += nb.size() == 8;
    for (const u32 w : nb) {
      const auto back = grid.neighbours(w);
      EXPECT_NE(std::find(back.begin(), back.end(), v), back.end()) << "asymmetric";
      EXPECT_LT(grid.distance(v, w), 2.5 * 10000 * 3.14159 / 16);
    }
  }
  EXPECT_EQ(corners, 8u);
  EXPECT_EQ(ordinary, grid.size() - 8);
  EXPECT_NEAR(area, 4 * 3.14159265358979 * 1e8, 4e8 * 3.14159 * 0.01);
  // The same seam vertex from both faces, and exact samples at vertices.
  EXPECT_EQ(grid.vertex(0, 4, 8), grid.vertex(4, 8, 4)); // (1, 0, 1)
  std::vector<double> values(grid.size());
  for (u32 v = 0; v < grid.size(); ++v) values[v] = v;
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= 8; j += 2)
      for (u32 i = 0; i <= 8; i += 3) {
        const u32 v = grid.vertex(face, i, j);
        EXPECT_NEAR(grid.sample(values, grid.direction(v)), double(v), 1e-6);
      }
}

// The +X face drains into an ocean on +Z, so its rivers must cross the
// seam. Paths descend monotonically and carry their area across it.
TEST(CmsErosion, RiversCrossCubeFaceSeams) {
  const SphereGrid grid(32, 10000);
  const auto terrain = cone(grid);
  const auto d = drain(grid, terrain.elevation, 0);
  u32 v = grid.vertex(0, 16, 16); // centre of +X
  ASSERT_EQ(faceOf(grid.direction(v)), 0u);
  bool crossed = false;
  int steps = 0;
  while (terrain.elevation[v] > 0) {
    const u32 next = d.receiver[v];
    ASSERT_NE(next, v) << "a land vertex without an outlet";
    EXPECT_LT(d.water[next], d.water[v]);
    EXPECT_GE(d.area[next], d.area[v] + grid.area(next) * 0.999);
    crossed |= faceOf(grid.direction(next)) == 4 && faceOf(grid.direction(v)) == 0;
    v = next;
    ASSERT_LT(++steps, 200);
  }
  EXPECT_TRUE(crossed);
  // The path is close to the great circle: about 34 steps of ~490 m.
  EXPECT_LT(steps, 45);

  // Erosion keeps every river descending across the seam: no dam forms.
  Params p;
  p.steps = 20;
  auto uplifted = terrain;
  for (auto& u : uplifted.uplift) u = 2e-4;
  const auto r = erode(grid, uplifted, p);
  for (u32 w = 0; w < grid.size(); ++w) {
    const u32 to = r.drainage.receiver[w];
    if (to != w && !r.drainage.lake(w, r.elevation, 0)) EXPECT_GT(r.drainage.water[w], r.drainage.water[to]);
  }
}

// A crater on land becomes a lake that spills to the sea through its rim,
// and nothing under the lake is eroded.
TEST(CmsErosion, ClosedBasinBecomesALakeThatDrains) {
  const SphereGrid grid(32, 10000);
  auto terrain = cone(grid);
  const Direction centre = PlanetAsset::direction(0, 0, 0);
  for (u32 v = 0; v < grid.size(); ++v) {
    const double a = angle(grid.direction(v), centre);
    terrain.elevation[v] -= 300 * std::exp(-a * a / (0.12 * 0.12));
  }
  const u32 bottom = grid.vertex(0, 16, 16);
  const auto d = drain(grid, terrain.elevation, 0);
  ASSERT_TRUE(d.lake(bottom, terrain.elevation, 0));
  EXPECT_GT(d.water[bottom] - terrain.elevation[bottom], 100);
  u32 lakes = 0;
  for (u32 v = 0; v < grid.size(); ++v) lakes += d.lake(v, terrain.elevation, 0);
  EXPECT_GT(lakes, 10u);
  // Every vertex reaches the sea: the stack holds whole basins rooted offshore.
  for (u32 v = 0; v < grid.size(); ++v) {
    u32 w = v;
    for (int k = 0; k < 10000 && d.receiver[w] != w; ++k) w = d.receiver[w];
    ASSERT_LE(terrain.elevation[w], 0) << "basin without an outlet";
  }
  // Rivers end at the lake surface. Soil creep may still round the bed.
  Params p;
  p.steps = 10;
  p.diffusion = 0;
  const auto before = terrain.elevation[bottom];
  const auto r = erode(grid, terrain, p);
  EXPECT_EQ(r.elevation[bottom], before);
}

TEST(CmsErosion, SyntheticRunsAreDeterministicAndCarveValleys) {
  const SphereGrid grid(48, 10000);
  Params p;
  p.steps = 30;
  const auto a = erode(grid, synthetic(grid, p), p);
  const auto b = erode(grid, synthetic(grid, p), p);
  ASSERT_EQ(a.elevation.size(), b.elevation.size());
  EXPECT_EQ(0, std::memcmp(a.elevation.data(), b.elevation.data(), a.elevation.size() * sizeof(double)));
  EXPECT_EQ(a.drainage.receiver, b.drainage.receiver);
  p.seed = 2;
  const auto c = erode(grid, synthetic(grid, p), p);
  EXPECT_NE(0, std::memcmp(a.elevation.data(), c.elevation.data(), a.elevation.size() * sizeof(double)));

  // Rivers sit lower than the hillslopes around them: among land vertices,
  // the most drained tenth averages below the least drained half.
  std::vector<std::pair<double, double>> land;
  for (u32 v = 0; v < grid.size(); ++v)
    if (a.elevation[v] > 0 && !a.drainage.lake(v, a.elevation, 0)) land.emplace_back(a.drainage.area[v], a.elevation[v]);
  ASSERT_GT(land.size(), grid.size() / 5);
  std::sort(land.begin(), land.end());
  const auto mean = [&](size_t from, size_t to) {
    double s = 0;
    for (size_t i = from; i < to; ++i) s += land[i].second;
    return s / double(to - from);
  };
  EXPECT_LT(mean(land.size() * 9 / 10, land.size()), mean(0, land.size() / 2));
  double biggest = 0;
  for (double x : a.drainage.area) biggest = std::max(biggest, x);
  EXPECT_GT(biggest, 300 * grid.area(0)) << "no drainage network formed";
}

TEST(CmsErosion, CheckpointAndBakeReproduceTheResult) {
  const SphereGrid grid(PlanetAsset::cells, 10000); // level 0 of a planet
  Params p;
  p.steps = 8;
  const auto r = erode(grid, synthetic(grid, p), p);
  Temp checkpoint, planet;
  saveCheckpoint(checkpoint.path, grid, p, r);
  const auto c = loadCheckpoint(checkpoint.path);
  EXPECT_EQ(c.intervals, grid.intervals());
  EXPECT_EQ(c.params.steps, 8u);
  ASSERT_EQ(c.elevation.size(), grid.size());
  for (u32 v = 0; v < grid.size(); v += 97) {
    EXPECT_EQ(c.elevation[v], float(r.elevation[v]));
    EXPECT_EQ(c.receiver[v], r.drainage.receiver[v]);
  }
  PlanetAsset::bake(planet.path, 10000, 0, [&](Direction d) { return grid.sample(r.elevation, d); });
  const PlanetAsset asset(planet.path);
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= 64; j += 8)
      for (u32 i = 0; i <= 64; i += 8) {
        const double u = 2.0 * i / 64 - 1, v = 2.0 * j / 64 - 1;
        EXPECT_NEAR(asset.elevation(face, u, v, 0), r.elevation[grid.vertex(face, i, j)], 1e-3);
      }
  std::FILE* f = std::fopen(checkpoint.path, "r+b");
  ASSERT_TRUE(f);
  std::fseek(f, 100, SEEK_SET);
  std::fputc(0x55, f);
  std::fclose(f);
  EXPECT_THROW(loadCheckpoint(checkpoint.path), std::runtime_error);
}

// Without a channel threshold, soil creep and a slope limit every vertex that collects any
// water cuts its own one-cell gully, which reads as parallel rills on every
// slope. Measure the cell-scale roughness: each land vertex's distance from
// the mean of its neighbours.
TEST(CmsErosion, HillslopesStaySmoothBetweenChannels) {
  // A 1 km planet gives the 25 m spacing of a real bake on a small grid.
  const SphereGrid grid(64, 1000);
  auto terrain = cone(grid);
  for (u32 v = 0; v < grid.size(); ++v) terrain.uplift[v] = terrain.elevation[v] > 0 ? 3e-4 : 0;
  const auto roughness = [&](const Params& p) {
    const auto r = erode(grid, terrain, p);
    double sum = 0;
    u32 count = 0;
    for (u32 v = 0; v < grid.size(); ++v) {
      if (r.elevation[v] <= 0 || r.drainage.lake(v, r.elevation, 0)) continue;
      double mean = 0;
      for (u32 w : grid.neighbours(v)) mean += r.elevation[w];
      sum += std::abs(r.elevation[v] - mean / double(grid.neighbours(v).size()));
      ++count;
    }
    return sum / count;
  };
  Params rills;
  rills.steps = 40;
  rills.channelArea = 0;
  rills.diffusion = 0;
  rills.criticalSlope = 0;
  Params smooth;
  smooth.steps = rills.steps;
  const double before = roughness(rills), after = roughness(smooth);
  std::printf("cell-scale roughness: %.2f m without hillslope terms, %.2f m with\n", before, after);
  EXPECT_LT(after, 0.5 * before);
}
