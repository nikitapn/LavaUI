#pragma once
#include "forge/math.hpp"

namespace forge {

/// What something is made of, to look at.
struct Surface {
  Vec3 color{0.8f, 0.8f, 0.8f};  ///< sRGB
  float opacity = 1;
  /// The share of the colour that is there whatever the light.
  float emissive = 0;
  float metallic = 0, roughness = 0.45f;
  /// Squares per side on its top.
  float checker = 0;
  /// It is glass when it bends light, and how far that goes through it, m.
  float bends = 0, thickness = 0;
  friend bool operator==(const Surface&, const Surface&) = default;
};

/// A ship nobody has painted.
inline Surface shipPaint() {
  Surface s;
  s.color = {0.86f, 0.87f, 0.88f}, s.metallic = 0.2f, s.roughness = 0.35f;
  return s;
}

}  // namespace forge
