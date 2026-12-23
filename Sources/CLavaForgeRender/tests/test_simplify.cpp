// What a part drawn far away must keep: its outline, and enough surface not
// to fade out.

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <numbers>

#include "../simplify.hpp"

namespace {

struct Model {
  std::vector<LFVertex> vertices;
  std::vector<uint32_t> indices;

  uint32_t corner(std::array<float, 3> p, std::array<float, 3> n) {
    vertices.push_back({{p[0], p[1], p[2]}, {n[0], n[1], n[2]}, {0, 0}});
    return uint32_t(vertices.size() - 1);
  }
  void quad(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { indices.insert(indices.end(), {a, b, c, a, c, d}); }

  /// With a vertex for every side of every edge, as models come.
  void box(std::array<float, 3> lo, std::array<float, 3> hi) {
    for (int axis = 0; axis < 3; ++axis) {
      for (const float side : {-1.0f, 1.0f}) {
        std::array<float, 3> n{};
        n[axis] = side;
        uint32_t at[4];
        for (int k = 0; k < 4; ++k) {
          std::array<float, 3> p;
          p[axis] = side > 0 ? hi[axis] : lo[axis];
          const int u = (axis + 1) % 3, v = (axis + 2) % 3;
          p[u] = (k == 1 || k == 2) == (side > 0) ? hi[u] : lo[u];
          p[v] = k >= 2 ? hi[v] : lo[v];
          at[k] = corner(p, n);
        }
        quad(at[0], at[1], at[2], at[3]);
      }
    }
  }
  void tube(float radius, float length, int sides, int rings) {
    const uint32_t first = uint32_t(vertices.size());
    for (int r = 0; r <= rings; ++r) {
      for (int s = 0; s < sides; ++s) {
        const float a = 2 * std::numbers::pi_v<float> * float(s) / float(sides);
        corner({radius * std::cos(a), length * float(r) / float(rings), radius * std::sin(a)},
               {std::cos(a), 0, std::sin(a)});
      }
    }
    const auto at = [&](int r, int s) { return first + uint32_t(r * sides + s % sides); };
    for (int r = 0; r < rings; ++r)
      for (int s = 0; s < sides; ++s) quad(at(r, s), at(r + 1, s), at(r + 1, s + 1), at(r, s + 1));
  }
  std::vector<lf::SimplerMesh> simpler(uint32_t most = 4) const {
    return lf::simplerMeshes(vertices.data(), uint32_t(vertices.size()), indices.data(), uint32_t(indices.size()), most);
  }
};

float area(const std::vector<LFVertex> &v, const std::vector<uint32_t> &t) {
  float sum = 0;
  for (size_t i = 0; i < t.size(); i += 3) {
    const float *a = v[t[i]].position, *b = v[t[i + 1]].position, *c = v[t[i + 2]].position;
    const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, w[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    sum += 0.5f * std::hypot(u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]);
  }
  return sum;
}

float top(const std::vector<LFVertex> &v) {
  float y = -1e30f;
  for (const LFVertex &p : v) y = std::max(y, p.position[1]);
  return y;
}

TEST(ForgeSimplify, EachStepIsSimplerFartherOffAndWhole) {
  Model m;
  m.tube(0.5f, 4, 24, 12);
  const auto steps = m.simpler();
  ASSERT_GE(steps.size(), 2u);
  size_t before = m.indices.size();
  float error = 0;
  for (const auto &s : steps) {
    EXPECT_LT(s.indices.size(), before);
    EXPECT_GT(s.error, error);
    before = s.indices.size();
    error = s.error;
    ASSERT_EQ(s.indices.size() % 3, 0u);
    for (const uint32_t i : s.indices) ASSERT_LT(i, s.vertices.size());
    // Its ends stay where they are, give or take what it says.
    EXPECT_NEAR(top(s.vertices), 4, s.error);
    for (const LFVertex &v : s.vertices) EXPECT_LE(std::hypot(v.position[0], v.position[2]), 0.5f + s.error);
  }
  EXPECT_LT(steps.back().indices.size() * 5, m.indices.size());
  EXPECT_LE(m.simpler(1).size(), 1u);
}

// A pylon seen from afar went away with its beams, each thinner than the
// error allowed for the whole of it.
TEST(ForgeSimplify, ThinBeamsAreNotLeftOut) {
  Model m;
  for (int i = 0; i < 40; ++i) {
    const float x = float(i % 8) * 0.7f, z = float(i / 8) * 0.7f;
    m.box({x, 0, z}, {x + 0.06f, 16, z + 0.06f});
  }
  m.tube(0.4f, 16, 24, 12);
  const float whole = area(m.vertices, m.indices);
  const auto steps = m.simpler();
  ASSERT_FALSE(steps.empty());
  for (const auto &s : steps) {
    EXPECT_GT(area(s.vertices, s.indices), 0.7f * whole) << "off by " << s.error;
    EXPECT_NEAR(top(s.vertices), 16, 1e-3f);
  }
}

TEST(ForgeSimplify, NothingToGainNothingMade) {
  Model m;
  EXPECT_TRUE(m.simpler().empty());
  m.box({0, 0, 0}, {1, 1, 1});
  for (const auto &s : m.simpler()) EXPECT_LT(s.indices.size(), m.indices.size());
}

}  // namespace
