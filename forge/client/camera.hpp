#pragma once
// Where a picture is taken from. Places are doubles all the way: what is drawn
// is worked out from the eye, and only then made float.
#include <array>
#include <numbers>

#include "forge/math.hpp"
#include "forge/model.hpp"

namespace forge {

/// By columns, for the renderer.
using Mat4 = std::array<float, 16>;

inline Mat4 operator*(const Mat4& a, const Mat4& b) {
  Mat4 out{};
  for (size_t c = 0; c < 4; ++c)
    for (size_t r = 0; r < 4; ++r)
      for (size_t k = 0; k < 4; ++k) out[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
  return out;
}

/// Something's own space, `scale` first, seen from `eye`.
inline Mat4 placed(const Pose& pose, Vec3 scale, DVec3 eye) {
  const Vec3 x = pose.turn.turn({scale.x, 0, 0}), y = pose.turn.turn({0, scale.y, 0}), z = pose.turn.turn({0, 0, scale.z});
  const Vec3 at(pose.at - eye);
  return {x.x, x.y, x.z, 0, y.x, y.y, y.z, 0, z.x, z.y, z.z, 0, at.x, at.y, at.z, 1};
}

/// It looks along its own -Z at `target`, from `distance` before it.
struct Camera {
  DVec3 target;
  /// Which world that is in.
  WorldId on = 0;
  Quat turn;
  float distance = 9;
  float fovY = 50 * std::numbers::pi_v<float> / 180;

  Vec3 forward() const { return turn.turn({0, 0, -1}); }
  Vec3 right() const { return turn.turn({1, 0, 0}); }
  Vec3 up() const { return turn.turn({0, 1, 0}); }
  DVec3 eye() const { return target - DVec3(forward()) * double(distance); }

  static Quat about(Vec3 axis, float angle) {
    const Vec3 v = axis * std::sin(angle / 2);
    return {v.x, v.y, v.z, std::cos(angle / 2)};
  }
  /// As scenes give them: round the world's Y, then over the target.
  void setAngles(float yaw, float pitch, float roll = 0) {
    turn = normalized(about({0, 1, 0}, yaw) * about({1, 0, 0}, -pitch) * about({0, 0, 1}, roll));
  }

  /// The picture from the eye, with the eye at 0: y down, and depth from 0 to 1.
  Mat4 viewProjection(float aspect, float far, float near = 0.1f) const {
    const float f = 1 / std::tan(fovY / 2);
    const Mat4 lens{f / aspect, 0, 0, 0, 0, -f, 0, 0, 0, 0, far / (near - far), -1, 0, 0, near * far / (near - far), 0};
    return lens * placed({{}, turn.inverse()}, {1, 1, 1}, {});
  }

  /// Round the target, with the horizon of somebody whose up is `up` level.
  void orbit(float dx, float dy, Vec3 up) { turn = normalized(about(up, -dx * 0.008f) * turn * about({1, 0, 0}, -dy * 0.008f)); }
  void pan(float dx, float dy) { target += DVec3((right() * -dx + this->up() * dy) * (distance * 0.0022f)); }
  /// Round the eye.
  void look(float dx, float dy) { inPlace(about({1, 0, 0}, dy * 0.0055f) * about({0, 1, 0}, -dx * 0.0055f)); }
  void roll(float angle) { inPlace(about({0, 0, 1}, angle)); }
  void zoom(float notches, float most) { distance = std::clamp(distance * std::pow(0.88f, notches), 1.5f, most); }
  /// Looks along `way` past `at`, with the horizon level.
  void follow(DVec3 at, Vec3 way, Vec3 up, float far) {
    // Straight up or down there is no horizon: about as it was turned before.
    Vec3 aside = cross(way, up);
    if (length(aside) < 1e-3f) aside = right() - way * dot(right(), way);
    if (length(aside) < 1e-3f) aside = this->up() - way * dot(this->up(), way);
    const Vec3 right = normalized(aside);
    turn = fromAxes(right, cross(right, way), -way);
    target = at, distance = far;
  }
  /// Through a point of the picture, 0 to 1 and y down: its way is a unit.
  Vec3 ray(float x, float y, float aspect) const {
    const float half = std::tan(fovY / 2);
    return normalized(forward() + right() * ((2 * x - 1) * half * aspect) + up() * ((1 - 2 * y) * half));
  }

 private:
  void inPlace(Quat by) {
    const DVec3 from = eye();
    turn = normalized(turn * by);
    target = from + DVec3(forward()) * double(distance);
  }
};

}  // namespace forge
