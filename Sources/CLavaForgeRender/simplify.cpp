// See simplify.hpp.

#include "simplify.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <numeric>
#include <tuple>

#include <meshoptimizer.h>

namespace lf {
namespace {

/// How far a step may be from the surface, as a share of the mesh's largest
/// side.
constexpr float kErrors[] = {0.003f, 0.01f, 0.03f, 0.08f, 0.2f};
/// Of its surface, what a piece must keep. A tube with four sides instead of
/// twelve keeps 0.9; a beam squeezed flat about half, and is hard to see.
constexpr float kLeastArea = 0.7f;
/// What a full turn of the normal counts for, in the same share as the
/// errors: enough to choose the collapse that shades better.
constexpr float kNormalWeight = 0.02f;

float areaOf(const LFVertex *v, const uint32_t *t, size_t n) {
  float area = 0;
  for (size_t i = 0; i + 2 < n; i += 3) {
    const float *a = v[t[i]].position, *b = v[t[i + 1]].position, *c = v[t[i + 2]].position;
    const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, w[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    area += 0.5f * std::hypot(u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]);
  }
  return area;
}

/// Triangles that hang together, by where their corners are: the vertices
/// along a hard edge are there once for each side of it.
struct Piece {
  std::vector<uint32_t> indices;
  float area = 0;
  float size = 0;  // its box's diagonal
};

std::vector<Piece> piecesOf(const LFVertex *vertices, uint32_t vertexCount, const uint32_t *indices,
                            uint32_t indexCount) {
  std::vector<uint32_t> parent(vertexCount);
  std::iota(parent.begin(), parent.end(), 0u);
  const auto root = [&](uint32_t i) {
    while (parent[i] != i) i = parent[i] = parent[parent[i]];
    return i;
  };
  std::map<std::tuple<float, float, float>, uint32_t> at;
  for (uint32_t i = 0; i < vertexCount; ++i) {
    const float *p = vertices[i].position;
    parent[i] = root(at.try_emplace({p[0], p[1], p[2]}, i).first->second);
  }
  for (uint32_t i = 0; i < indexCount; i += 3) {
    parent[root(indices[i + 1])] = root(indices[i]);
    parent[root(indices[i + 2])] = root(indices[i]);
  }
  std::map<uint32_t, uint32_t> which;
  std::vector<Piece> pieces;
  for (uint32_t i = 0; i < indexCount; i += 3) {
    const auto [it, fresh] = which.try_emplace(root(indices[i]), uint32_t(pieces.size()));
    if (fresh) pieces.emplace_back();
    std::vector<uint32_t> &own = pieces[it->second].indices;
    own.insert(own.end(), indices + i, indices + i + 3);
  }
  for (Piece &piece : pieces) {
    float lo[3], hi[3];
    std::copy_n(vertices[piece.indices[0]].position, 3, lo);
    std::copy_n(lo, 3, hi);
    for (const uint32_t i : piece.indices) {
      for (int c = 0; c < 3; ++c) {
        lo[c] = std::min(lo[c], vertices[i].position[c]);
        hi[c] = std::max(hi[c], vertices[i].position[c]);
      }
    }
    piece.size = std::hypot(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]);
    piece.area = areaOf(vertices, piece.indices.data(), piece.indices.size());
  }
  return pieces;
}

}  // namespace

std::vector<SimplerMesh> simplerMeshes(const LFVertex *vertices, uint32_t vertexCount,
                                       const uint32_t *indices, uint32_t indexCount, uint32_t most) {
  std::vector<SimplerMesh> out;
  if (vertexCount == 0 || indexCount < 3) return out;
  const float side = meshopt_simplifyScale(vertices[0].position, vertexCount, sizeof(LFVertex));
  if (!(side > 0)) return out;
  std::vector<Piece> pieces = piecesOf(vertices, vertexCount, indices, indexCount);
  const float weight = kNormalWeight * side;
  const float weights[3] = {weight, weight, weight};

  std::vector<uint32_t> scratch(indexCount), all;
  size_t before = indexCount;
  for (const float share : kErrors) {
    if (out.size() == most) break;
    const float error = share * side;
    all.clear();
    for (Piece &piece : pieces) {
      // Under a pixel where this is drawn, all of it.
      if (piece.size < error) continue;
      // From what the last step left: errors add up to less than the next.
      const size_t n = meshopt_simplifyWithAttributes(
          scratch.data(), piece.indices.data(), piece.indices.size(), vertices[0].position, vertexCount,
          sizeof(LFVertex), vertices[0].normal, sizeof(LFVertex), weights, 3, nullptr, 0, error * 0.7f,
          meshopt_SimplifyPermissive | meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute);
      if (n > 0 && n < piece.indices.size() && areaOf(vertices, scratch.data(), n) >= kLeastArea * piece.area) {
        piece.indices.assign(scratch.begin(), scratch.begin() + ptrdiff_t(n));
      }
      all.insert(all.end(), piece.indices.begin(), piece.indices.end());
    }
    if (all.empty()) break;
    if (all.size() * 4 > before * 3) continue;
    SimplerMesh made;
    made.error = error;
    made.indices = all;
    made.vertices.resize(vertexCount);
    made.vertices.resize(meshopt_optimizeVertexFetch(made.vertices.data(), made.indices.data(), all.size(),
                                                     vertices, vertexCount, sizeof(LFVertex)));
    out.push_back(std::move(made));
    before = all.size();
  }
  return out;
}

}  // namespace lf
