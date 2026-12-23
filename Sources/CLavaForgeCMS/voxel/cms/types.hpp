#pragma once

// Shared vocabulary of the CMS brick meshers: constants, the analytic seed
// scenes, lattice keys, and the face-sample records loops are built from.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <utility>

#include <ankerl/unordered_dense.h>

#include "util/types.hpp"
#include "voxel/noise.hpp"
#include "voxel/planet.hpp"
#include "voxel/sdf.hpp"

namespace cms {

using ::ivec3;

// Open addressing with the values in a flat vector: fewer cache misses per
// probe than std::unordered_map's node-per-entry. Values move on insert, so
// hold indices across an insert, never references.
template <class K, class V, class H = ankerl::unordered_dense::hash<K>>
using HashMap = ankerl::unordered_dense::map<K, V, H>;

constexpr float kNormalEps = 1e-4f;
constexpr float kFeatureMinAngleDeg = 10.0f;
// At large scales use an integer slope test for the quantised normals.
// Send the same threshold to the shader so trigonometric rounding cannot
// change whether both cells sharing a face emit an extra triangle.
inline int featureSlope(float extent) {
  if (extent <= 1024) return 0;  // preserve the original small-volume meshes
  return int(std::lround(1e7 * std::tan(kFeatureMinAngleDeg * (3.141592653589793 / 180))));
}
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
  Planet,
  Moon,
  Count
};

using DensityFn = std::function<float(const vec3&)>;

// Corner order matches cms_uniform_grid._CORNER_OFFSETS / Morton 3-bit.
inline const std::array<ivec3, 8> kCornerOffsets = {{
  {0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0},
  {0, 0, 1}, {1, 0, 1}, {0, 1, 1}, {1, 1, 1},
}};

inline ivec3 cornerOffset(int i) { return kCornerOffsets[static_cast<size_t>(i)]; }

inline std::pair<int, int> otherAxes(int axis) {
  if (axis == 0) return {1, 2};
  if (axis == 1) return {0, 2};
  return {0, 1};
}

// Only brick-local offsets fit in hlslpp's int3. Keep global arithmetic
// signed (neighbour probes can be negative), including the far wall 2^depth.
constexpr int kMaxCellDepth = 62;

struct LatticeIndex {
  i64 x, y, z;

  constexpr explicit LatticeIndex(i64 v = 0) : x(v), y(v), z(v) {}
  constexpr LatticeIndex(i64 x, i64 y, i64 z) : x(x), y(y), z(z) {}
  LatticeIndex(ivec3 v) : x(v.x), y(v.y), z(v.z) {}

  i64& operator[](int i) { return i == 0 ? x : i == 1 ? y : z; }
  i64 operator[](int i) const { return i == 0 ? x : i == 1 ? y : z; }
  bool operator==(const LatticeIndex&) const = default;
  LatticeIndex operator+(LatticeIndex b) const { return {x + b.x, y + b.y, z + b.z}; }
  LatticeIndex operator-(LatticeIndex b) const { return {x - b.x, y - b.y, z - b.z}; }
  LatticeIndex operator*(i64 s) const { return {x * s, y * s, z * s}; }
  LatticeIndex operator/(i64 s) const { return {x / s, y / s, z / s}; }
  bool inside(i64 side) const {
    return x >= 0 && y >= 0 && z >= 0 && x < side && y < side && z < side;
  }
  LatticeIndex clamped(i64 last) const {
    return {std::clamp<i64>(x, 0, last), std::clamp<i64>(y, 0, last), std::clamp<i64>(z, 0, last)};
  }
  u32 octant(int bit) const {
    return u32(((x >> bit) & 1) | (((y >> bit) & 1) << 1) | (((z >> bit) & 1) << 2));
  }
  vec3 asFloat() const { return vec3(float(x), float(y), float(z)); }
  static LatticeIndex floorClamped(vec3 p, i64 last) {
    const auto cell = [last](float f) { return f <= 0 ? i64(0) : f >= float(last) ? last : i64(f); };
    return {cell(p.x), cell(p.y), cell(p.z)};
  }
};

struct LatticeKey {
  u32 level = 0, axis = 0;
  LatticeIndex index{};
  bool operator==(const LatticeKey&) const = default;
};

inline float lattice(float lo, float hi, int depth, i64 i) {
  const i64 n = i64(1) << depth;
  if (i == 0) return lo;
  if (i == n) return hi;
  return lo + (hi - lo) * (static_cast<float>(i) / static_cast<float>(n));
}

inline vec3 latticePoint(float lo, float hi, int depth, LatticeIndex idx) {
  return vec3(
    lattice(lo, hi, depth, idx.x),
    lattice(lo, hi, depth, idx.y),
    lattice(lo, hi, depth, idx.z));
}

inline float evalScene(Scene scene, const vec3& p, float extent = 3.0f) {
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
    case Scene::Planet:
      return planet::density(p, extent);
    case Scene::Moon:
      return planet::moon(p, extent);
    default:
      return sdf::box(p, vec3(0.0f), vec3(2.5f));
  }
}

inline DensityFn sceneFunction(Scene scene, float extent = 3.0f) {
  return [scene, extent](const vec3& p) { return evalScene(scene, p, extent); };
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
    case Scene::Planet:          return "planet";
    case Scene::Moon:            return "moon";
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
  const float m = hlslpp::length(g);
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
  LatticeKey edge{};
};

struct FaceSample {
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
