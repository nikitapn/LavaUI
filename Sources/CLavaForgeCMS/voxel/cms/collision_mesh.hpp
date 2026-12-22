#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "types.hpp"

namespace cms {

// The terrain's surface as triangles for something to stand on, a block of
// 16 of the field's finest cells at a time, whatever level the mesher draws
// there: what is near the player is drawn from the same cells, and what is
// solid must not change with the camera.
//
// Surface nets: a vertex in every cell the surface crosses, a quad round
// every edge it crosses. A block owns the edges that start in its cells, so
// neighbours fit without a gap or an overlap, and every vertex they share is
// worked out from the same samples.
struct CollisionMesh {
  static constexpr int kCells = 16;
  std::vector<float> xyz;      // from the block's least corner
  std::vector<uint32_t> indices; // counter-clockwise from outside
};

// `density` is negative inside; `at(i, j, k)` below is the corner that many
// cells from the block's least one.
template <class Density>
CollisionMesh collisionMesh(const Density& density, const vec3& corner, float cell) {
  constexpr int n = CollisionMesh::kCells, side = n + 2; // corners -1...n
  CollisionMesh out;
  std::vector<float> d(size_t(side) * side * side);
  auto at = [&](int i, int j, int k) -> float& { return d[size_t((k + 1) * side + j + 1) * side + i + 1]; };
  bool in = false, open = false;
  for (int k = -1; k <= n; ++k)
    for (int j = -1; j <= n; ++j)
      for (int i = -1; i <= n; ++i) {
        const float v = density(vec3(float(corner.x) + i * cell, float(corner.y) + j * cell, float(corner.z) + k * cell));
        at(i, j, k) = v;
        (v < 0 ? in : open) = true;
      }
  if (!in || !open) return out;

  // Cells -1...n-1.
  std::vector<uint32_t> vertex(size_t(n + 1) * (n + 1) * (n + 1), ~0u);
  auto cellAt = [&](int i, int j, int k) -> uint32_t& {
    return vertex[size_t((k + 1) * (n + 1) + j + 1) * (n + 1) + i + 1];
  };
  auto vertexOf = [&](int i, int j, int k) {
    uint32_t& id = cellAt(i, j, k);
    if (id != ~0u) return id;
    std::array<float, 3> sum{};
    int crossings = 0;
    for (int axis = 0; axis < 3; ++axis)
      for (int e = 0; e < 4; ++e) {
        std::array<int, 3> a{i, j, k};
        a[(axis + 1) % 3] += e & 1;
        a[(axis + 2) % 3] += e >> 1;
        std::array<int, 3> b = a;
        b[axis] += 1;
        const float u = at(a[0], a[1], a[2]), v = at(b[0], b[1], b[2]);
        if ((u < 0) == (v < 0)) continue;
        for (int c = 0; c < 3; ++c) sum[c] += float(a[c]) + (c == axis ? u / (u - v) : 0.0f);
        ++crossings;
      }
    id = uint32_t(out.xyz.size() / 3);
    for (const float s : sum) out.xyz.push_back(s / float(std::max(crossings, 1)) * cell);
    return id;
  };
  for (int k = 0; k < n; ++k)
    for (int j = 0; j < n; ++j)
      for (int i = 0; i < n; ++i)
        for (int axis = 0; axis < 3; ++axis) {
          const std::array<int, 3> a{i, j, k};
          std::array<int, 3> b = a;
          b[axis] += 1;
          const bool from = at(i, j, k) < 0, to = at(b[0], b[1], b[2]) < 0;
          if (from == to) continue;
          uint32_t q[4]; // round the edge, counter-clockwise looking against it
          constexpr int ring[4][2] = {{-1, -1}, {0, -1}, {0, 0}, {-1, 0}};
          for (int c = 0; c < 4; ++c) {
            std::array<int, 3> at3 = a;
            at3[(axis + 1) % 3] += ring[c][0];
            at3[(axis + 2) % 3] += ring[c][1];
            q[c] = vertexOf(at3[0], at3[1], at3[2]);
          }
          if (from) out.indices.insert(out.indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
          else out.indices.insert(out.indices.end(), {q[0], q[2], q[1], q[0], q[3], q[2]});
        }
  return out;
}

} // namespace cms
