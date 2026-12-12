#pragma once

#include <cmath>

#include "util/types.hpp"

namespace sdf {

inline float sphere(vec3 pt, vec3 center, float r) {
  return glm::length(pt - center) - r;
}

inline float box(vec3 pt, vec3 center, vec3 halfExtents) {
  vec3 d = glm::abs(pt - center) - halfExtents;
  return glm::length(glm::max(d, vec3(0.0f))) + glm::min(glm::max(d.x, glm::max(d.y, d.z)), 0.0f);
}

inline float torus(vec3 pt, vec3 center, vec2 t) {
  vec3 p = pt - center;
  vec2 q = vec2(glm::length(vec2(p.x, p.z)) - t.x, p.y);
  return glm::length(q) - t.y;
}

inline float plane(vec3 pt, vec3 normal, float d) {
  return glm::dot(pt, normal) + d;
}

inline float sdfUnion(float d1, float d2) {
  return glm::min(d1, d2);
}

inline float sdfSmoothUnion(float d1, float d2, float k) {
  float h = glm::clamp(0.5f + 0.5f * (d2 - d1) / k, 0.0f, 1.0f);
  return glm::mix(d2, d1, h) - k * h * (1.0f - h);
}

inline float sdfIntersection(float d1, float d2) {
  return glm::max(d1, d2);
}

inline float sdfSubtraction(float d1, float d2) {
  return glm::max(d1, -d2);
}

constexpr float SDF_CLAMP_RANGE = 2.0f;

inline i8 packSDF(float sdf) {
  float n = glm::clamp(sdf / SDF_CLAMP_RANGE, -1.0f, 1.0f);
  int val = static_cast<int>(std::round(n * 127.0f));
  return static_cast<i8>(glm::clamp(val, -127, 127));
}

inline float unpackSDF(i8 value) {
  return static_cast<float>(value) / 127.0f * SDF_CLAMP_RANGE;
}

} // namespace sdf
