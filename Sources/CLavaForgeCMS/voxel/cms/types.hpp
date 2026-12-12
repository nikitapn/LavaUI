#pragma once

// Shared vocabulary of the CMS brick meshers: constants, the analytic seed
// scenes, lattice keys, and the face-sample records loops are built from.

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <utility>

#include <ankerl/unordered_dense.h>

#include "util/types.hpp"
#include "voxel/noise.hpp"
#include "voxel/sdf.hpp"

#include <glm/vec3.hpp>

namespace cms {

using glm::ivec3;

// Open addressing with the values in a flat vector: fewer cache misses per
// probe than std::unordered_map's node-per-entry. Values move on insert, so
// hold indices across an insert, never references.
template <class K, class V, class H = ankerl::unordered_dense::hash<K>>
using HashMap = ankerl::unordered_dense::map<K, V, H>;

constexpr float kNormalEps = 1e-4f;
constexpr float kFeatureMinAngleDeg = 10.0f;
constexpr float kQefRcond = 0.1f;
constexpr float kNormalAngleThresholdDeg = 25.0f;
constexpr float kMeshCreaseAngleDeg = 30.0f;

enum class Scene : u32 {
  Box = 0,
  Sphere,
  Torus,
  Combo,
  SmoothUnion,
  Saddle,
  Hyperbola,
  Terrain,
  RidgedMountains,
  Count
};

using DensityFn = std::function<float(const vec3&)>;

// Corner order matches cms_uniform_grid._CORNER_OFFSETS / Morton 3-bit.
constexpr std::array<ivec3, 8> kCornerOffsets = {{
  {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0},
  {0, 0, 1}, {1, 0, 1}, {0, 1, 1}, {1, 1, 1},
}};

inline ivec3 cornerOffset(int i) { return kCornerOffsets[static_cast<size_t>(i)]; }

inline std::pair<int, int> otherAxes(int axis) {
  if (axis == 0) return {1, 2};
  if (axis == 1) return {0, 2};
  return {0, 1};
}

// Packed (axis:2, depth:6, x:18, y:18, z:18). Unique for every lattice face/edge/point.
inline u64 packKey(u32 axis, u32 depth, u32 x, u32 y, u32 z) {
  return (u64(axis) & 3ull)
       | ((u64(depth) & 63ull) << 2)
       | ((u64(x) & 0x3ffffull) << 8)
       | ((u64(y) & 0x3ffffull) << 26)
       | ((u64(z) & 0x3ffffull) << 44);
}

inline float lattice(float lo, float hi, int depth, int i) {
  const int d = depth < 0 ? 0 : (depth > 30 ? 30 : depth);
  const int n = 1 << d;
  if (i == 0) return lo;
  if (i == n) return hi;
  return lo + (hi - lo) * (static_cast<float>(i) / static_cast<float>(n));
}

inline vec3 latticePoint(float lo, float hi, int depth, ivec3 idx) {
  return vec3(
    lattice(lo, hi, depth, idx.x),
    lattice(lo, hi, depth, idx.y),
    lattice(lo, hi, depth, idx.z));
}

inline float evalScene(Scene scene, const vec3& p) {
  switch (scene) {
    case Scene::Box:
      return sdf::box(p, vec3(0.0f), vec3(2.5f));
    case Scene::Sphere:
      return sdf::sphere(p, vec3(0.0f), 2.0f);
    case Scene::Torus:
      return sdf::torus(p, vec3(0.0f), vec2(2.0f, 0.7f));
    case Scene::Combo:
      return sdf::sdfSubtraction(
        sdf::box(p, vec3(0.0f), vec3(2.5f)),
        sdf::sphere(p, vec3(0.0f, 0.0f, 2.5f), 2.3f));
    case Scene::SmoothUnion:
      return sdf::sdfSmoothUnion(
        sdf::sphere(p, vec3(-1.5f, 0.0f, 0.0f), 1.5f),
        sdf::sphere(p, vec3( 1.5f, 0.0f, 0.0f), 1.5f),
        0.8f);
    case Scene::Saddle:
      return sdf::sdfUnion(
        sdf::box(p, vec3(1.5f, 0.0f, 0.0f), vec3(1.5f)),
        sdf::sphere(p, vec3(-1.64f, 0.0f, 0.0f), 1.1f));
    case Scene::Hyperbola:
      return p.x * p.z - 0.3f;
    case Scene::Terrain:
      return noise::terrainField(p);
    case Scene::RidgedMountains:
      return noise::ridgedMountainField(p);
    default:
      return sdf::box(p, vec3(0.0f), vec3(2.5f));
  }
}

inline DensityFn sceneFunction(Scene scene) {
  return [scene](const vec3& p) { return evalScene(scene, p); };
}

inline const char* sceneName(Scene scene) {
  switch (scene) {
    case Scene::Box:         return "box";
    case Scene::Sphere:      return "sphere";
    case Scene::Torus:       return "torus";
    case Scene::Combo:       return "combo";
    case Scene::SmoothUnion: return "smooth_union";
    case Scene::Saddle:      return "saddle";
    case Scene::Hyperbola:   return "hyperbola";
    case Scene::Terrain:         return "terrain";
    case Scene::RidgedMountains: return "ridged_mountains";
    default:                 return "box";
  }
}

inline vec3 sdfGradient(const vec3& p, const DensityFn& sdf) {
  const float h = kNormalEps;
  vec3 g{
    (sdf(p + vec3(h, 0, 0)) - sdf(p - vec3(h, 0, 0))) / (2.0f * h),
    (sdf(p + vec3(0, h, 0)) - sdf(p - vec3(0, h, 0))) / (2.0f * h),
    (sdf(p + vec3(0, 0, h)) - sdf(p - vec3(0, 0, h))) / (2.0f * h),
  };
  const float m = glm::length(g);
  return m > 1e-12f ? g / m : g;
}

inline bool reverses(int axis, int side) {
  // Faces are walked CCW in (b,c) with b<c, so w = +x, -y, +z.
  // A cell takes the listed segment when it sits on the +w side.
  return (axis != 1) ? (side == 0) : (side == 1);
}

struct Hermite {
  vec3 p{0.0f};
  vec3 n{0.0f};
  u64  edge = 0;
};

struct FaceSample {
  u64     faceKey = 0;
  Hermite p1;
  Hermite p2;
  vec3    featP{0.0f};
  vec3    featN{0.0f};
  bool    isMiddle = false;
  bool    isAmbiguous = false;
};

struct LineSeg {
  vec3 a{0.0f};
  vec3 b{0.0f};
  vec4 color{1.0f};
};

struct Triangle {
  vec3 v0, v1, v2;
};

} // namespace cms
