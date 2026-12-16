// Planet pipeline level 3: the gullies recipe operation on a terrain with
// known flow. A sphere of 1 km with water running along +X everywhere it
// is not flat, so every property can be checked against the geometry.
#include <gtest/gtest.h>

#include <cmath>
#include <random>

#include "voxel/cms/field.hpp"
#include "voxel/cms/procedural.hpp"

using namespace cms;

namespace {

constexpr double R = 1000;

ProceduralRecipe gullies(double depth = 2, double spacing = 4, u32 seed = 0) {
  return ProceduralRecipe::parse(R"({"version": 1, "evaluator": 1, "base": "terrain", "seed": )" +
                                 std::to_string(seed) + R"(, "operations": [{"op": "gullies", "depth": )" +
                                 std::to_string(depth) + R"(, "spacing": )" + std::to_string(spacing) + "}]}");
}

// Flow along the local east (+X projected onto the tangent plane).
TerrainFlow eastward(const vec3& p, float) {
  const vec3 n = hlslpp::normalize(p);
  TerrainFlow f;
  f.direction = hlslpp::normalize(vec3(1, 0, 0) - n * float(hlslpp::dot(n, vec3(1, 0, 0))));
  f.slope = 0.5f;
  f.area = 2000;
  return f;
}

double sphere(const vec3& p) { return double(hlslpp::length(p)) - R; }

struct Field {
  TerrainModifier modifier;
  FlowFn flow;
  double operator()(const vec3& p, float tolerance = -1) const {
    return modifier.flowDensity(p, R, sphere(p), tolerance, flow);
  }
  // Depth of the cut below the sphere along the radius through `dir`.
  double cut(const vec3& dir) const {
    double lo = R - 20, hi = R; // solid at lo, the sphere's surface at hi
    for (int i = 0; i < 60; ++i) {
      const double mid = 0.5 * (lo + hi);
      ((*this)(dir * float(mid)) < 0 ? lo : hi) = mid;
    }
    return R - hi;
  }
};

Field field(const ProceduralRecipe& recipe, FlowFn flow = eastward) {
  return {std::get<TerrainModifier>(recipe.source(16384).operation), std::move(flow)};
}

// Directions near (0, 0, 1): x runs downstream, y across.
vec3 at(double x, double y) { return hlslpp::normalize(vec3(float(x / R), float(y / R), 1)); }

} // namespace

TEST(CmsGullies, CutRunnelsNoDeeperThanAskedAlongTheFlow) {
  const auto f = field(gullies(2, 4));
  ASSERT_TRUE(f.modifier.flowDensity);
  EXPECT_FALSE(f.modifier.density);
  // A 64 m square at 0.5 m.
  u32 carved = 0, deep = 0, samples = 0;
  double deepest = 0;
  for (int j = 0; j < 128; ++j)
    for (int i = 0; i < 128; ++i) {
      const double c = f.cut(at(i * 0.5, j * 0.5));
      deepest = std::max(deepest, c);
      carved += c > 0.05;
      deep += c > 1;
      ++samples;
    }
  // Positions are floats: 0.06 mm steps at 1 km.
  EXPECT_LE(deepest, 2.0 + 1e-3);
  EXPECT_GT(deep, samples / 50) << "runnels reach a good part of the depth";
  EXPECT_GT(carved, samples / 10);
  EXPECT_LT(carved, samples * 7 / 10) << "ridges between runnels stay";
  // Runnels run with the water: the cut changes far less often along it.
  const auto changes = [&](double dx, double dy) {
    int n = 0;
    bool last = f.cut(at(0, 7)) > 0.5;
    for (int k = 1; k <= 256; ++k) {
      const bool now = f.cut(at(dx * k, 7 + dy * k)) > 0.5;
      n += now != last;
      last = now;
    }
    return n;
  };
  const int along = changes(0.25, 0), across = changes(0, 0.25);
  EXPECT_GT(across, 2 * along) << along << " along, " << across << " across";
}

TEST(CmsGullies, AirKeepsTheTerrainAndFlatsStayUncut) {
  const auto f = field(gullies());
  std::mt19937 rng(7);
  std::uniform_real_distribution<float> u(-50, 50);
  for (int k = 0; k < 200; ++k) {
    const vec3 p = at(u(rng), u(rng)) * float(R + std::abs(u(rng)) / 10 + 1e-3);
    EXPECT_EQ(f(p), sphere(p));
  }
  for (const auto& flat : {TerrainFlow{}, TerrainFlow{vec3(1, 0, 0), 0.5f, 2000, 3.0f, 1}}) {
    // No slope, and a fan where level 2 deposited 3 m.
    const auto g = field(gullies(), [flat](const vec3&, float) { return flat; });
    for (int k = 0; k < 50; ++k) EXPECT_LT(g.cut(at(u(rng), u(rng))), 1e-3);
  }
}

TEST(CmsGullies, CoarseEdgeProbesFadeOut) {
  const auto f = field(gullies(2, 4));
  std::mt19937 rng(3);
  std::uniform_real_distribution<float> u(-50, 50);
  for (int k = 0; k < 200; ++k) {
    const vec3 p = at(u(rng), u(rng)) * float(R - std::abs(u(rng)) / 20);
    // At half the spacing the cells cannot show a runnel.
    EXPECT_EQ(f(p, 2.0f), sphere(p));
  }
}

TEST(CmsGullies, DensityNeverExceedsTheDistanceToTheSurface) {
  // The surface of a 6 m patch at 5 cm, then points around it: subtree
  // rejection and ray steps trust |density| as room to move.
  const auto f = field(gullies(2, 4));
  std::vector<vec3> surface;
  for (int j = 0; j <= 120; ++j)
    for (int i = 0; i <= 120; ++i) {
      const vec3 dir = at(-3 + 0.05 * i, -3 + 0.05 * j);
      surface.push_back(dir * float(R - f.cut(dir)));
    }
  std::mt19937 rng(11);
  std::uniform_real_distribution<float> u(-1.5f, 1.5f), h(-3, 1);
  u32 checked = 0;
  for (int k = 0; k < 2000; ++k) {
    const vec3 p = at(u(rng), u(rng)) * float(R + h(rng));
    double nearest = 1e9;
    for (const auto& s : surface) nearest = std::min(nearest, double(hlslpp::length(p - s)));
    if (nearest > 1.4) continue; // the patch might not hold the nearest point
    ++checked;
    // The sampled surface is up to half a 5 cm cell off along a 1:1 wall.
    EXPECT_LE(std::abs(f(p)), nearest + 0.04) << "at height " << double(hlslpp::length(p)) - R;
  }
  EXPECT_GT(checked, 500u);
}

TEST(CmsGullies, NeedATerrainWithFlowAndValidParameters) {
  const auto bad = [](const char* json) { return ProceduralRecipe::parse(json); };
  EXPECT_THROW(bad(R"({"version":1,"evaluator":1,"base":"planet","seed":0,
                       "operations":[{"op":"gullies","depth":2,"spacing":4}]})"), std::invalid_argument);
  EXPECT_THROW(bad(R"({"version":1,"evaluator":1,"base":"terrain","seed":0,
                       "operations":[{"op":"gullies","depth":2}]})"), std::invalid_argument);
  EXPECT_THROW(bad(R"({"version":1,"evaluator":1,"base":"terrain","seed":0,
                       "operations":[{"op":"gullies","depth":20,"spacing":4}]})"), std::invalid_argument);
  EXPECT_THROW(bad(R"({"version":1,"evaluator":1,"base":"terrain","seed":0,
                       "operations":[{"op":"gullies","depth":2,"spacing":4,"radius":1}]})"), std::invalid_argument);
  EXPECT_THROW(bad(R"({"version":1,"evaluator":1,"base":"terrain","seed":0,
                       "operations":[{"op":"carve","center":[0,0,0],"radius":1,"depth":2}]})"), std::invalid_argument);

  FieldSources sources;
  sources.terrain = TerrainSource{contentId("sphere"), R, sphere};
  sources.procedural = gullies().source(16384);
  EXPECT_THROW(sources.validate(), std::invalid_argument) << "no flow channels";
  sources.terrain->flow = eastward;
  EXPECT_NO_THROW(sources.validate());
  EXPECT_NE(gullies(2, 4).source(16384).id, gullies(2, 5).source(16384).id);
  EXPECT_NE(gullies(2, 4, 0).source(16384).id, gullies(2, 4, 1).source(16384).id);
}

TEST(CmsGullies, ComposedFieldCarvesTheTerrain) {
  // Through FieldSources, as a scene loads it: a 1 km sphere in a 2 km
  // volume at 4 m cells, which the runnels must reach on some edge.
  FieldSources sources;
  sources.terrain = TerrainSource{contentId("sphere"), R, sphere, {}, [](const vec3& p, float) { return sphere(p); },
                                  eastward};
  sources.procedural = gullies(3, 16).source(16384);
  BrickField field;
  field.generate(sources, 2048, 6);
  ASSERT_FALSE(field.empty());
  u32 below = 0, samples = 0;
  for (int j = 0; j < 64; ++j)
    for (int i = 0; i < 64; ++i) {
      const vec3 p = at(i, j) * float(R - 0.5);
      below += field.sample(p) > 0; // air half a metre under the sphere
      ++samples;
    }
  EXPECT_GT(below, samples / 20);
  EXPECT_LT(below, samples / 2);
}
