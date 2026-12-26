#include "ship_model.hpp"

#include <algorithm>
#include <numbers>

#include "forge/ship.hpp"

namespace forge {

namespace {

/// Flat faces and round tubes.
struct Shape {
  ShipMesh mesh;

  void face(const std::array<Vec3, 4>& p, const std::array<Vec3, 4>& n, size_t count = 4) {
    constexpr float kUv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    const uint32_t base = uint32_t(mesh.vertices.size());
    for (size_t i = 0; i < count; ++i)
      mesh.vertices.push_back({{p[i].x, p[i].y, p[i].z}, {n[i].x, n[i].y, n[i].z}, {kUv[i][0], kUv[i][1]}});
    for (uint32_t k = 1; k + 1 < count; ++k) mesh.indices.insert(mesh.indices.end(), {base, base + k, base + k + 1});
  }

  /// Eight points: a face's four in turn, then the opposite's.
  void solid(const ship::Hull& p) {
    Vec3 middle;
    for (const Vec3 v : p) middle += v * 0.125f;
    constexpr size_t kFaces[6][4] = {{0, 1, 2, 3}, {4, 5, 6, 7}, {0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}};
    for (const auto& f : kFaces) {
      std::array<Vec3, 4> q{p[f[0]], p[f[1]], p[f[2]], p[f[3]]};
      Vec3 n = cross(q[2] - q[0], q[3] - q[1]);
      if (length(n) < 1e-6f) continue;
      if (dot(n, (q[0] + q[2]) * 0.5f - middle) < 0) std::ranges::reverse(q), n = -n;
      n = normalized(n);
      face(q, {n, n, n, n});
    }
  }
  void box(Vec3 lo, Vec3 hi) { solid(ship::box(lo, hi)); }

  /// From `a` to `b`, with its ends closed; `open` is a mouth at `b` to look into.
  void tube(Vec3 a, float ra, Vec3 b, float rb, bool open = false) {
    constexpr int kSides = 20;
    const Vec3 way = normalized(b - a), u = normalized(cross(way, std::abs(way.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0})), v = cross(way, u);
    const float slope = (ra - rb) / std::max(length(b - a), 1e-4f);
    const auto out = [&](int k) {
      const float t = 2 * std::numbers::pi_v<float> * float(k) / kSides;
      return u * std::cos(t) + v * std::sin(t);
    };
    for (int k = 0; k < kSides; ++k) {
      const Vec3 p = out(k), q = out(k + 1), np = normalized(p + way * slope), nq = normalized(q + way * slope);
      face({a + p * ra, a + q * ra, b + q * rb, b + p * rb}, {np, nq, nq, np});
      face({a, a + q * ra, a + p * ra}, {-way, -way, -way}, 3);
      if (open) {
        // Its inside, down to a floor.
        const float inner = rb * 0.86f;
        const Vec3 deep = b - way * (length(b - a) * 0.7f);
        face({b + p * rb, b + q * rb, b + q * inner, b + p * inner}, {way, way, way, way});
        face({b + p * inner, b + q * inner, deep + q * inner, deep + p * inner}, {-p, -q, -q, -p});
        face({deep, deep + p * inner, deep + q * inner}, {way, way, way}, 3);
      } else {
        face({b, b + p * rb, b + q * rb}, {way, way, way}, 3);
      }
    }
  }
};

void paint(Shape& m) {
  for (const float s : {-1.0f, 1.0f}) {
    // The walls lean in to the roof outside, and are upright inside.
    m.solid({PackedVec3{1.5f * s, -1.2f, -3.4f}, {1.72f * s, -1.05f, -3.4f}, {1.72f * s, 1, -3.4f}, {1.5f * s, 1.3f, -3.4f},
             {1.5f * s, -1.2f, 3}, {1.72f * s, -1.05f, 3}, {1.72f * s, 1, 3}, {1.5f * s, 1.3f, 3}});
    m.solid({PackedVec3{1.5f * s, 1.3f, -3.4f}, {1.5f * s, 1.31f, -3.4f}, {1.35f * s, 1.52f, -3.4f}, {1.35f * s, 1.3f, -3.4f},
             {1.5f * s, 1.3f, 3}, {1.5f * s, 1.31f, 3}, {1.35f * s, 1.52f, 3}, {1.35f * s, 1.3f, 3}});
    // An arm to each engine, and the fin on it.
    m.box({std::min(1.7f * s, 2 * s), -0.35f, 0.2f}, {std::max(1.7f * s, 2 * s), 0, 2.2f});
    m.solid({PackedVec3{2.2f * s, 0.25f, 1.6f}, {2.3f * s, 0.25f, 1.6f}, {2.62f * s, 1.35f, 2.75f}, {2.54f * s, 1.35f, 2.75f},
             {2.2f * s, 0.25f, 3}, {2.3f * s, 0.25f, 3}, {2.62f * s, 1.35f, 3.25f}, {2.54f * s, 1.35f, 3.25f}});
    const float x = 2.25f * s, y = -0.16f;
    m.tube({x, y, -1.35f}, 0.24f, {x, y, -0.7f}, 0.47f);
    m.tube({x, y, -0.7f}, 0.47f, {x, y, 2.5f}, 0.47f);
    m.tube({x, y, 2.5f}, 0.47f, {x, y, 3}, 0.36f);
  }
  m.box({-1.35f, 1.3f, -3.4f}, {1.35f, 1.52f, 3});
  m.solid(ship::kNose);
  // Over the window, and what holds it.
  m.solid({PackedVec3{-1.5f, 1.12f, -3.4f}, {1.5f, 1.12f, -3.4f}, {1.35f, 1.52f, -3.4f}, {-1.35f, 1.52f, -3.4f},
           {-1.45f, 1.12f, -3.75f}, {1.45f, 1.12f, -3.75f}, {1.25f, 1.36f, -3.75f}, {-1.25f, 1.36f, -3.75f}});
  m.box({-1.5f, ship::kFloor, -3.4f}, {1.5f, -0.1f, -3.25f});
}

void dark(Shape& m) {
  using namespace ship;
  m.box({-1.5f, -1.2f, -3.35f}, {1.5f, kFloor, 2.97f});
  m.solid(kRamp);
  for (int k = 0; k < 5; ++k) {  // treads
    const float z = 3.2f + 0.3f * float(k), y = kFloor - 0.04f - (z - 2.95f) * 0.32f;
    m.box({-1.2f, y, z}, {1.2f, y + 0.035f, z + 0.05f});
  }
  // The helm: a stand, its desk leaning to the pilot, a yoke.
  m.box({-0.35f, kFloor, -2.66f}, {0.35f, -0.2f, -2.45f});
  m.solid({PackedVec3{-0.55f, -0.2f, -2.72f}, {0.55f, -0.2f, -2.72f}, {0.55f, 0.02f, -2.72f}, {-0.55f, 0.02f, -2.72f},
           {-0.55f, -0.24f, -2.36f}, {0.55f, -0.24f, -2.36f}, {0.55f, -0.14f, -2.36f}, {-0.55f, -0.14f, -2.36f}});
  m.tube({0, -0.08f, -2.5f}, 0.03f, {0, 0.1f, -2.3f}, 0.03f);
  m.tube({-0.22f, 0.1f, -2.3f}, 0.025f, {0.22f, 0.1f, -2.3f}, 0.025f);
  for (const float s : {-1.0f, 1.0f}) {
    m.box({2.25f * s - 0.15f, kFeet, -2.6f}, {2.25f * s + 0.15f, -1.45f, 2.8f});
    for (const float z : {-1.0f, 2.1f}) m.tube({2.25f * s, -1.47f, z}, 0.06f, {2.25f * s, -0.5f, z}, 0.08f);
    m.tube({2.25f * s, -1.47f, -1.6f}, 0.05f, {1.65f * s, -1, -1.6f}, 0.05f);
    // Nozzles, open to the back.
    m.tube({2.25f * s, -0.16f, 2.98f}, 0.33f, {2.25f * s, -0.16f, 3.3f}, 0.4f, true);
    m.tube({2.25f * s, -0.16f, -1.42f}, 0.16f, {2.25f * s, -0.16f, -1.33f}, 0.23f);
    // The window's side posts.
    m.box({std::min(1.5f * s, 1.42f * s), -0.1f, -3.4f}, {std::max(1.5f * s, 1.42f * s), 1.3f, -3.25f});
  }
  for (const Vec3 at : kLifters) m.tube(at + Vec3{0, 0.06f, 0}, 0.2f, at - Vec3{0, 0.08f, 0}, 0.24f, true);
}

void glow(Shape& m) {
  m.box({-0.12f, 1.27f, -2.2f}, {0.12f, 1.3f, 2.4f});
  m.solid({PackedVec3{-0.45f, -0.005f, -2.69f}, {0.45f, -0.005f, -2.69f}, {0.45f, 0.025f, -2.69f}, {-0.45f, 0.025f, -2.69f},
           {-0.45f, -0.115f, -2.45f}, {0.45f, -0.115f, -2.45f}, {0.45f, -0.10f, -2.45f}, {-0.45f, -0.10f, -2.45f}});
  for (const float s : {-1.0f, 1.0f}) m.box({0.6f * s - 0.09f, -0.86f, -4.93f}, {0.6f * s + 0.09f, -0.74f, -4.88f});
}

}  // namespace

ShipMesh shipMesh(ShipPiece piece) {
  Shape m;
  switch (piece) {
    case ShipPiece::Paint: paint(m); break;
    case ShipPiece::Dark: dark(m); break;
    case ShipPiece::Glass: m.box({-1.42f, -0.1f, -3.345f}, {1.42f, 1.3f, -3.325f}); break;
    case ShipPiece::Glow: glow(m); break;
    case ShipPiece::Flame:
      m.tube({0, 0, 0}, 0.3f, {0, 0, 0.18f}, 0.34f);
      m.tube({0, 0, 0.18f}, 0.34f, {0, 0, 1}, 0.02f);
      break;
  }
  return std::move(m.mesh);
}

}  // namespace forge
