#pragma once

// Gradient (Perlin) noise and an fBm heightfield.
//
// The bound matters more than the noise here. BrickField::buildNode collapses
// a subtree the moment the centre value exceeds the node's half diagonal,
// which is only sound for a field that is 1-Lipschitz. `y - height(x, z)` is
// not: its gradient is sqrt(1 + |grad h|^2). So terrainField divides by a
// bound on that, trading value magnitude -- which only feeds quantisation and
// the homogeneity test -- for a field the octree can reason about. The zero
// set is untouched, so crossings and normals are unaffected.

#include <cmath>

#include "util/types.hpp"

namespace noise {

inline float fade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }

inline u32 hash2(i32 x, i32 y) {
  u32 h = static_cast<u32>(x) * 0x8da6b343u ^ static_cast<u32>(y) * 0xd8163841u;
  h ^= h >> 15;
  h *= 0x2c1b3c6du;
  h ^= h >> 12;
  return h;
}

// Unit gradient from one of 8 directions; keeps |grad| of the lattice basis
// bounded and avoids the axis-aligned artefacts of a 4-direction set.
inline vec2 gradient(i32 x, i32 y) {
  const float a = static_cast<float>(hash2(x, y) & 7u) * 0.78539816f; // pi/4
  return vec2(std::cos(a), std::sin(a));
}

// Classic 2D Perlin in roughly [-1, 1]. |grad| <= ~2.2 for unit gradients.
inline float perlin(vec2 p) {
  const float fx = std::floor(p.x), fy = std::floor(p.y);
  const i32 ix = static_cast<i32>(fx), iy = static_cast<i32>(fy);
  const float tx = p.x - fx, ty = p.y - fy;
  const float u = fade(tx), v = fade(ty);

  const float n00 = hlslpp::dot(gradient(ix,     iy),     vec2(tx,        ty));
  const float n10 = hlslpp::dot(gradient(ix + 1, iy),     vec2(tx - 1.0f, ty));
  const float n01 = hlslpp::dot(gradient(ix,     iy + 1), vec2(tx,        ty - 1.0f));
  const float n11 = hlslpp::dot(gradient(ix + 1, iy + 1), vec2(tx - 1.0f, ty - 1.0f));

  return std::lerp(std::lerp(n00, n10, u), std::lerp(n01, n11, u), v);
}

constexpr int   kTerrainOctaves   = 4;
constexpr float kTerrainFeature   = 80.0f; // world units of the base octave
constexpr float kTerrainAmplitude = 24.0f;
// sum of 0.5^i * 2^i over the octaves == octaves, times Perlin's gradient bound.
constexpr float kTerrainMaxSlope =
  kTerrainAmplitude / kTerrainFeature * static_cast<float>(kTerrainOctaves) * 2.2f;
// Rounded up from sqrt(1 + kTerrainMaxSlope^2).
constexpr float kTerrainLipschitz = 4.0f;

inline float terrainHeight(float x, float z) {
  float h = 0.0f, amp = 1.0f, freq = 1.0f / kTerrainFeature;
  for (int i = 0; i < kTerrainOctaves; ++i) {
    h += amp * perlin(vec2(x * freq, z * freq));
    amp *= 0.5f;
    freq *= 2.0f;
  }
  return kTerrainAmplitude * h;
}

// Negative below the ground. Divided by the gradient bound so the result is
// conservatively 1-Lipschitz; see the note at the top.
inline float terrainField(const vec3& p) {
  return (p.y - terrainHeight(p.x, p.z)) / kTerrainLipschitz;
}

// Sharp ridged multifractal alpine peaks (`1 - |perlin|`)^2 for testing CMS
// sharp-feature QEF reconstruction along knife-edge ridges and spires.
constexpr int   kPeakOctaves   = 4;
constexpr float kPeakFeature   = 36.0f;
constexpr float kPeakAmplitude = 26.0f;
// Each octave has |d(r^2)/dn| <= 2 and |grad(perlin)| <= 2.2, so max slope
// is (amp / feature) * octaves * 4.4 ~= 12.7; 14.0 keeps the field 1-Lipschitz.
constexpr float kPeakLipschitz = 14.0f;

inline float ridgedMountainHeight(float x, float z) {
  float h = 0.0f, amp = 1.0f, freq = 1.0f / kPeakFeature;
  // Slightly warp each octave so ridges fork and intersect like real arêtes.
  float ox = 0.0f, oz = 0.0f;
  for (int i = 0; i < kPeakOctaves; ++i) {
    const float n = perlin(vec2(x * freq + ox, z * freq + oz));
    const float r = 1.0f - std::abs(n);
    h += amp * (r * r);
    amp *= 0.5f;
    freq *= 2.0f;
    ox += 13.7f;
    oz += 29.3f;
  }
  // Centre valleys below 0 and peaks high above so snow caps the sharp crests.
  return kPeakAmplitude * (h - 0.85f);
}

inline float ridgedMountainField(const vec3& p) {
  return (p.y - ridgedMountainHeight(p.x, p.z)) / kPeakLipschitz;
}

} // namespace noise
