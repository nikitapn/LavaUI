#pragma once
// Metres, seconds, radians. Places are doubles, as a planet's surface is ten
// kilometres from the origin; everything near its own middle is float.
#include <cmath>

namespace forge {

template <class T>
struct Vec {
  T x{}, y{}, z{};

  friend constexpr Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
  friend constexpr Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
  friend constexpr Vec operator-(Vec a) { return {-a.x, -a.y, -a.z}; }
  friend constexpr Vec operator*(Vec a, T s) { return {a.x * s, a.y * s, a.z * s}; }
  Vec& operator+=(Vec b) { return *this = *this + b; }
  friend constexpr bool operator==(Vec, Vec) = default;

  template <class U>
  explicit constexpr operator Vec<U>() const { return {U(x), U(y), U(z)}; }
};
using Vec3 = Vec<float>;
using DVec3 = Vec<double>;

template <class T>
constexpr T dot(Vec<T> a, Vec<T> b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
template <class T>
constexpr Vec<T> cross(Vec<T> a, Vec<T> b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
template <class T>
T length(Vec<T> a) { return std::sqrt(dot(a, a)); }
/// `a` itself when it has no direction.
template <class T>
Vec<T> normalized(Vec<T> a) {
  const T l = length(a);
  return l > T(0) ? a * (T(1) / l) : a;
}

/// Unit; `a * b` turns by b first.
struct Quat {
  float x = 0, y = 0, z = 0, w = 1;

  friend constexpr Quat operator*(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
  }
  friend constexpr bool operator==(Quat, Quat) = default;
  constexpr Quat inverse() const { return {-x, -y, -z, w}; }
  constexpr Vec3 turn(Vec3 v) const {
    const Vec3 u{x, y, z}, t = cross(u, v) * 2.0f;
    return v + t * w + cross(u, t);
  }
};

inline Quat normalized(Quat q) {
  const float l = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  return l > 0 ? Quat{q.x / l, q.y / l, q.z / l, q.w / l} : Quat{};
}

/// The rotation that takes X, Y and Z to three unit axes at right angles.
inline Quat fromAxes(Vec3 a, Vec3 b, Vec3 c) {
  const float trace = a.x + b.y + c.z;
  Quat q;
  if (trace > 0) {
    q = {b.z - c.y, c.x - a.z, a.y - b.x, 1 + trace};
  } else if (a.x > b.y && a.x > c.z) {
    q = {1 + a.x - b.y - c.z, a.y + b.x, c.x + a.z, b.z - c.y};
  } else if (b.y > c.z) {
    q = {a.y + b.x, 1 + b.y - a.x - c.z, b.z + c.y, c.x - a.z};
  } else {
    q = {c.x + a.z, b.z + c.y, 1 + c.z - a.x - b.y, a.y - b.x};
  }
  return normalized(q);
}

struct Pose {
  DVec3 at;
  Quat turn;
  friend constexpr bool operator==(const Pose&, const Pose&) = default;
};

}  // namespace forge
