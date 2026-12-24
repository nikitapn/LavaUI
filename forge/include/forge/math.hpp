#pragma once
// Metres, seconds, radians. Places are doubles, as a planet's surface is ten
// kilometres from the origin; everything near its own middle is float.
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <type_traits>

// Match the renderer and CMS: row vectors in a right-handed world.
#ifndef HLSLPP_FEATURE_TRANSFORM
#define HLSLPP_FEATURE_TRANSFORM
#endif
#ifndef HLSLPP_LOGICAL_LAYOUT
#define HLSLPP_LOGICAL_LAYOUT 0
#endif
#ifndef HLSLPP_COORDINATES
#define HLSLPP_COORDINATES 1
#endif
// GCC rejects the anonymous unions for float4x4 swizzles in hlsl++'s AVX layout.
#if defined(__GNUC__) && !defined(__clang__) && defined(__AVX__) && !defined(HLSLPP_ENABLE_MATRIX_SWIZZLE_M00)
#define HLSLPP_ENABLE_MATRIX_SWIZZLE_M00 0
#endif
#include <hlsl++.h>

namespace forge {

// Meshes pass packed xyz triples to physics and checkpoints reflect the named
// fields. Keep hlsl++'s spare SIMD lane out of both representations.
template <class T>
struct Vec {
  T x{}, y{}, z{};

  static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
  using Simd = std::conditional_t<std::is_same_v<T, float>, hlslpp::float3, hlslpp::double3>;
  using Scalar = std::conditional_t<std::is_same_v<T, float>, hlslpp::float1, hlslpp::double1>;
  Simd simd() const { return {x, y, z}; }
  static Vec fromSimd(const Simd& v) { return {T(v.x), T(v.y), T(v.z)}; }

  friend Vec operator+(Vec a, Vec b) { return fromSimd(a.simd() + b.simd()); }
  friend Vec operator-(Vec a, Vec b) { return fromSimd(a.simd() - b.simd()); }
  friend Vec operator-(Vec a) { return fromSimd(-a.simd()); }
  friend Vec operator*(Vec a, T s) { return fromSimd(a.simd() * s); }
  friend Vec operator*(T s, Vec a) { return a * s; }
  // Broadcast the divisor to all lanes, including the unused fourth lane.
  friend Vec operator/(Vec a, T s) { return fromSimd(a.simd() / Scalar(s)); }
  Vec& operator+=(Vec b) { return *this = *this + b; }
  Vec& operator-=(Vec b) { return *this = *this - b; }
  friend constexpr bool operator==(Vec, Vec) = default;

  template <class U>
  explicit constexpr operator Vec<U>() const { return {U(x), U(y), U(z)}; }
};
using Vec3 = Vec<float>;
using DVec3 = Vec<double>;

template <class T>
T dot(Vec<T> a, Vec<T> b) { return hlslpp::dot(a.simd(), b.simd()); }
template <class T>
Vec<T> cross(Vec<T> a, Vec<T> b) { return Vec<T>::fromSimd(hlslpp::cross(a.simd(), b.simd())); }
template <class T>
T length(Vec<T> a) { return hlslpp::length(a.simd()); }
/// `a` itself when it has no direction.
template <class T>
Vec<T> normalized(Vec<T> a) {
  const T l = length(a);
  return l > T(0) ? a * (T(1) / l) : a;
}

/// Unit quaternion. `a * b` turns by b first.
struct Quat {
  float x = 0, y = 0, z = 0, w = 1;

  hlslpp::quaternion simd() const { return {x, y, z, w}; }
  static Quat fromSimd(const hlslpp::quaternion& q) { return {q.x, q.y, q.z, q.w}; }

  friend Quat operator*(Quat a, Quat b) { return fromSimd(hlslpp::mul(a.simd(), b.simd())); }
  friend constexpr bool operator==(Quat, Quat) = default;
  Quat inverse() const { return fromSimd(hlslpp::conjugate(simd())); }
  Vec3 turn(Vec3 v) const { return Vec3::fromSimd(hlslpp::mul(v.simd(), simd())); }
};

inline Quat normalized(Quat q) {
  const float l = hlslpp::length(q.simd());
  return l > 0 ? Quat::fromSimd(q.simd() / l) : Quat{};
}

/// The rotation that takes X, Y and Z to three unit axes at right angles.
inline Quat fromAxes(Vec3 a, Vec3 b, Vec3 c) {
  const hlslpp::float3x3 rows(a.simd(), b.simd(), c.simd());
  return normalized(Quat::fromSimd(hlslpp::quaternion(rows)));
}

struct Pose {
  DVec3 at;
  Quat turn;
  friend constexpr bool operator==(const Pose&, const Pose&) = default;
};

struct Aabb {
  DVec3 lo, hi;
};

/// Parameter t is metres for a unit direction, or a fraction of the segment
/// for a direction of end - origin. Keep the same t when changing frames.
struct Ray {
  DVec3 origin, direction;

  DVec3 at(double t) const { return origin + direction * t; }

  /// First contact in [0, limit], including zero if we start inside.
  std::optional<double> hit(const Aabb& box, double limit = std::numeric_limits<double>::infinity()) const {
    double near = 0, far = limit;
    const auto slab = [&](double o, double d, double lo, double hi) {
      if (!(lo <= hi) || !std::isfinite(o) || !std::isfinite(d)) return false;
      // Parallel rays on a face would otherwise divide zero by zero.
      if (d == 0) return lo <= o && o <= hi;
      double first = (lo - o) / d, last = (hi - o) / d;
      if (d < 0) std::swap(first, last);
      near = std::max(near, first);
      far = std::min(far, last);
      return near <= far;
    };
    if (!(limit >= 0) || !slab(origin.x, direction.x, box.lo.x, box.hi.x) ||
        !slab(origin.y, direction.y, box.lo.y, box.hi.y) ||
        !slab(origin.z, direction.z, box.lo.z, box.hi.z)) return std::nullopt;
    if (!std::isfinite(near)) return std::nullopt;
    return near;
  }

  std::optional<double> hitUnitCube() const {
    return hit({{-0.5, -0.5, -0.5}, {0.5, 0.5, 0.5}});
  }
};

}  // namespace forge
