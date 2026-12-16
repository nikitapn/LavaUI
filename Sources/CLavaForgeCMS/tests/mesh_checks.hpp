#pragma once

// Shape checks on a flat triangle soup, shared by the CPU and Vulkan tests.
//
// The meshers emit unindexed triangles, so topology is recovered by welding
// positions on a fixed grid. Positions shared by two triangles come from the
// same computation and weld exactly; the grid only absorbs float noise.

#include <cmath>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "voxel/cms/loops.hpp"

namespace cms::test {

struct MeshCheck {
  u32 tris = 0;
  // Welded edges whose two sides do not cancel: a hole, a T-junction or a
  // duplicated face. Zero for a closed mesh.
  u32 unpaired = 0;
  // Triangles whose normal opposes (dot < -0.5) at least two neighbours
  // across its edges. The renderer culls such a triangle as a back face, so
  // a fold reads as a slit even in a closed mesh; see
  // docs/forge-dual-contouring.md. Two, not all: both triangles of a flipped
  // quad agree with each other across their diagonal. Two, not one: a
  // triangle beside a genuine crease has one opposing neighbour.
  u32 folded = 0;

  double foldedFraction() const { return tris ? double(folded) / double(tris) : 0.0; }
};

// `weld` is the inverse of the grid spacing in field units.
inline MeshCheck checkMesh(const ShadedMesh& mesh, double weld = 1024.0) {
  struct Key {
    int64_t x, y, z;
    auto operator<=>(const Key&) const = default;
  };
  struct Side {
    int balance = 0;           // +1 per a->b use, -1 per b->a use
    std::vector<u32> tris;     // every triangle on this edge
  };

  MeshCheck out;
  const size_t nTris = mesh.indices.size() / 3;
  out.tris = u32(nTris);
  std::vector<vec3> normal(nTris, vec3(0.0f));
  std::map<std::pair<Key, Key>, Side> edges;
  const auto quant = [weld](float v) { return int64_t(std::llround(double(v) * weld)); };

  for (size_t t = 0; t < nTris; ++t) {
    vec3 p[3];
    Key k[3];
    for (int j = 0; j < 3; ++j) {
      p[j] = mesh.positions[mesh.indices[t * 3 + size_t(j)]];
      k[j] = {quant(p[j].x), quant(p[j].y), quant(p[j].z)};
    }
    const vec3 n = hlslpp::cross(p[1] - p[0], p[2] - p[0]);
    const float len = float(hlslpp::length(n));
    if (len > 0.0f) normal[t] = n / len;
    for (int j = 0; j < 3; ++j) {
      const Key a = k[j], b = k[(j + 1) % 3];
      if (a == b) continue;
      Side& s = a < b ? edges[{a, b}] : edges[{b, a}];
      s.balance += a < b ? 1 : -1;
      s.tris.push_back(u32(t));
    }
  }

  // Only manifold edges (exactly two triangles) say anything about a fold.
  std::vector<u8> opposed(nTris, 0);
  for (const auto& [_, s] : edges) {
    if (s.balance != 0) ++out.unpaired;
    if (s.tris.size() != 2) continue;
    const bool opposite = float(hlslpp::dot(normal[s.tris[0]], normal[s.tris[1]])) < -0.5f;
    if (opposite)
      for (u32 t : s.tris) ++opposed[t];
  }
  for (size_t t = 0; t < nTris; ++t)
    if (opposed[t] >= 2) ++out.folded;
  return out;
}

} // namespace cms::test
