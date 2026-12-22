#include <gtest/gtest.h>

#include <cmath>
#include <map>

#include "voxel/cms/collision_mesh.hpp"

using namespace cms;

// Eight blocks round a ball: closed, facing out, on the surface.
TEST(CmsCollisionMesh, BlocksMakeOneClosedSurface) {
  const float cell = 0.5f, block = CollisionMesh::kCells * cell;
  const auto ball = [](const vec3& p) { return float(hlslpp::length(p)) - 5.3f; };
  using Point = std::array<int, 3>;
  std::map<std::pair<Point, Point>, int> edges;
  double volume = 0;
  size_t triangles = 0;
  for (int b = 0; b < 8; ++b) {
    const vec3 corner(b & 1 ? 0 : -block, b & 2 ? 0 : -block, b & 4 ? 0 : -block);
    const CollisionMesh m = collisionMesh(ball, corner, cell);
    triangles += m.indices.size() / 3;
    for (size_t t = 0; t < m.indices.size(); t += 3) {
      std::array<std::array<double, 3>, 3> p;
      std::array<Point, 3> key;
      for (int c = 0; c < 3; ++c) {
        const float* v = &m.xyz[m.indices[t + c] * 3];
        p[c] = {double(corner.x) + v[0], double(corner.y) + v[1], double(corner.z) + v[2]};
        EXPECT_NEAR(std::hypot(p[c][0], p[c][1], p[c][2]), 5.3, 0.04);
        for (int a = 0; a < 3; ++a) key[c][a] = int(std::lround(p[c][a] * 1000));
      }
      volume += (p[0][0] * (p[1][1] * p[2][2] - p[1][2] * p[2][1]) - p[0][1] * (p[1][0] * p[2][2] - p[1][2] * p[2][0]) +
                 p[0][2] * (p[1][0] * p[2][1] - p[1][1] * p[2][0])) / 6;
      for (int c = 0; c < 3; ++c) ++edges[{key[c], key[(c + 1) % 3]}];
    }
  }
  EXPECT_GT(triangles, 1000u);
  EXPECT_NEAR(volume, 4.0 / 3 * M_PI * 5.3 * 5.3 * 5.3, 10) << "and not inside out";
  for (const auto& [e, n] : edges) {
    const auto back = edges.find({e.second, e.first});
    ASSERT_TRUE(back != edges.end() && back->second == n) << "a hole between blocks";
  }
}

TEST(CmsCollisionMesh, NothingToStandOnMakesNothing) {
  EXPECT_TRUE(collisionMesh([](const vec3&) { return 1.0f; }, vec3(0, 0, 0), 0.5f).indices.empty());
  EXPECT_TRUE(collisionMesh([](const vec3&) { return -1.0f; }, vec3(0, 0, 0), 0.5f).indices.empty());
}
