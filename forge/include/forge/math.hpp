#pragma once
// Metres, seconds, radians. Places are doubles, as a planet's surface is ten
// kilometres from the origin; everything near its own middle is float.
#include <algorithm>
#include <bit>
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

namespace detail {
// C++23's std::sqrt isn't constexpr on Clang. For squared lengths, Newton
// iteration from an upper bound stops once rounding prevents a decrease.
template <class T>
consteval T sqrtLengthSquared(T n) {
  if (n == 0) return 0;
  T x = std::max(n, T(1));
  for (;;) {
    const T next = (x + n / x) * T(0.5);
    if (next >= x) return x;
    x = next;
  }
}

template <class T>
using Simd3 = std::conditional_t<std::is_same_v<T, float>, hlslpp::float3, hlslpp::double3>;

// Without AVX, hlsl++ holds a double3 in two consecutive registers.
template <class Simd>
struct RegisterPair {
  decltype(Simd::vec0) lo, hi;
};
}  // namespace detail

template <class T>
struct alignas(detail::Simd3<T>) Vec {
  static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
  // A real fourth lane makes the entire register safe to read. Its value
  // after arithmetic is unspecified and never part of the vector's identity.
  T x{}, y{}, z{}, spare{};

  using Simd = detail::Simd3<T>;
  using Scalar = std::conditional_t<std::is_same_v<T, float>, hlslpp::float1, hlslpp::double1>;
  // Only the registers are trivially copyable, not the hlsl++ wrappers.
  Simd simd() const {
    if constexpr (requires { Simd::vec; }) {
      return Simd(std::bit_cast<decltype(Simd::vec)>(*this));
    } else {
      const auto pair = std::bit_cast<detail::RegisterPair<Simd>>(*this);
      return Simd(pair.lo, pair.hi);
    }
  }
  static Vec fromSimd(const Simd& v) {
    if constexpr (requires { Simd::vec; }) {
      return std::bit_cast<Vec>(v.vec);
    } else {
      return std::bit_cast<Vec>(detail::RegisterPair<Simd>{v.vec0, v.vec1});
    }
  }

  friend constexpr Vec operator+(Vec a, Vec b) {
    if consteval { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    return fromSimd(a.simd() + b.simd());
  }
  friend constexpr Vec operator-(Vec a, Vec b) {
    if consteval { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    return fromSimd(a.simd() - b.simd());
  }
  friend constexpr Vec operator-(Vec a) {
    if consteval { return {-a.x, -a.y, -a.z}; }
    return fromSimd(-a.simd());
  }
  friend constexpr Vec operator*(Vec a, T s) {
    if consteval { return {a.x * s, a.y * s, a.z * s}; }
    return fromSimd(a.simd() * Scalar(s));
  }
  friend constexpr Vec operator*(T s, Vec a) { return a * s; }
  friend constexpr Vec operator/(Vec a, T s) {
    if consteval { return {a.x / s, a.y / s, a.z / s}; }
    // Broadcast the divisor to all lanes, including the unused fourth lane.
    return fromSimd(a.simd() / Scalar(s));
  }
  constexpr Vec& operator+=(Vec b) { return *this = *this + b; }
  constexpr Vec& operator-=(Vec b) { return *this = *this - b; }
  friend constexpr bool operator==(Vec a, Vec b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

  template <class U>
  explicit constexpr operator Vec<U>() const { return {U(x), U(y), U(z)}; }
};
using Vec3 = Vec<float>;
using DVec3 = Vec<double>;

// Mesh buffers, convex hulls and CMS stamps share a tightly packed xyz stride.
struct PackedVec3 {
  float x{}, y{}, z{};
  constexpr operator Vec3() const { return {x, y, z}; }
  friend constexpr bool operator==(PackedVec3, PackedVec3) = default;
};
static_assert(sizeof(PackedVec3) == 3 * sizeof(float));
constexpr PackedVec3 packed(Vec3 v) { return {v.x, v.y, v.z}; }

template <class T>
constexpr T dot(Vec<T> a, Vec<T> b) {
  if consteval { return a.x * b.x + a.y * b.y + a.z * b.z; }
  return hlslpp::dot(a.simd(), b.simd());
}
template <class T>
constexpr Vec<T> cross(Vec<T> a, Vec<T> b) {
  if consteval {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
  }
  return Vec<T>::fromSimd(hlslpp::cross(a.simd(), b.simd()));
}
template <class T>
constexpr T length(Vec<T> a) {
  if consteval { return detail::sqrtLengthSquared(dot(a, a)); }
  return hlslpp::length(a.simd());
}
/// `a` itself when it has no direction.
template <class T>
constexpr Vec<T> normalized(Vec<T> a) {
  const T l = length(a);
  return l > T(0) ? a * (T(1) / l) : a;
}

/// Unit quaternion. `a * b` turns by b first.
struct Quat {
  float x = 0, y = 0, z = 0, w = 1;

  hlslpp::quaternion simd() const { return {x, y, z, w}; }
  static Quat fromSimd(const hlslpp::quaternion& q) { return {q.x, q.y, q.z, q.w}; }

  friend constexpr Quat operator*(Quat a, Quat b) {
    if consteval {
      const Vec3 u{a.x, a.y, a.z}, v{b.x, b.y, b.z};
      const Vec3 xyz = a.w * v + b.w * u + cross(u, v);
      return {xyz.x, xyz.y, xyz.z, a.w * b.w - dot(u, v)};
    }
    return fromSimd(hlslpp::mul(a.simd(), b.simd()));
  }
  friend constexpr bool operator==(Quat, Quat) = default;
  constexpr Quat inverse() const {
    if consteval { return {-x, -y, -z, w}; }
    return fromSimd(hlslpp::conjugate(simd()));
  }
  constexpr Vec3 turn(Vec3 v) const {
    if consteval {
      const Vec3 u{x, y, z}, t = 2 * cross(u, v);
      return v + w * t + cross(u, t);
    }
    return Vec3::fromSimd(hlslpp::mul(v.simd(), simd()));
  }
};

constexpr Quat normalized(Quat q) {
  if consteval {
    const float l = detail::sqrtLengthSquared(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return l > 0 ? Quat{q.x / l, q.y / l, q.z / l, q.w / l} : Quat{};
  }
  const float l = hlslpp::length(q.simd());
  return l > 0 ? Quat::fromSimd(q.simd() / l) : Quat{};
}

/// The rotation that takes X, Y and Z to three unit axes at right angles.
constexpr Quat fromAxes(Vec3 a, Vec3 b, Vec3 c) {
  if consteval {
    // Choose a large component so half turns never divide by a vanishing w.
    const float trace = a.x + b.y + c.z;
    if (trace > 0) return normalized(Quat{b.z - c.y, c.x - a.z, a.y - b.x, 1 + trace});
    if (a.x > b.y && a.x > c.z) return normalized(Quat{1 + a.x - b.y - c.z, a.y + b.x, c.x + a.z, b.z - c.y});
    if (b.y > c.z) return normalized(Quat{a.y + b.x, 1 + b.y - a.x - c.z, b.z + c.y, c.x - a.z});
    return normalized(Quat{c.x + a.z, b.z + c.y, 1 + c.z - a.x - b.y, a.y - b.x});
  }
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

  constexpr DVec3 at(double t) const { return origin + direction * t; }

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
