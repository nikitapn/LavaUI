// Math utilities built on hlsl++ (SIMD-backed, right-handed Vulkan [0, 1] depth,
// logical row-major row-vector convention: `mul(v, world)`, `mul(mul(world, view), proj)`).
// Because `(P * V * W)^T == W^T * V^T * P^T`, the 16 floats in memory match
// Swift and GLSL column-major matrices (`mvp * vec4(pos, 1.0)`) with zero transposes.

#pragma once

#define HLSLPP_FEATURE_TRANSFORM
#define HLSLPP_LOGICAL_LAYOUT 0     // HLSLPP_LOGICAL_LAYOUT_ROW_MAJOR
#define HLSLPP_COORDINATES 1        // HLSLPP_COORDINATES_RIGHT_HANDED

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif
#include <hlsl++.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace lf {

using hlslpp::float2;
using hlslpp::float3;
using hlslpp::float4;
using hlslpp::float3x3;
using hlslpp::float4x4;

inline float4x4 loadMat4(const float m[16]) {
  float4x4 out;
  hlslpp::load(out, m);
  return out;
}

inline void storeMat4(const float4x4 &m, float out[16]) {
  hlslpp::store(out, m);
}

/// Axis-aligned bounding box in 3D (local or world space).
struct AABB {
  float3 min{std::numeric_limits<float>::infinity()};
  float3 max{-std::numeric_limits<float>::infinity()};

  bool valid() const {
    return hlslpp::all(min <= max);
  }

  void expand(const float3 &p) {
    min = hlslpp::min(min, p);
    max = hlslpp::max(max, p);
  }

  void expand(const AABB &other) {
    if (!other.valid()) return;
    min = hlslpp::min(min, other.min);
    max = hlslpp::max(max, other.max);
  }

  float3 center() const { return 0.5f * (min + max); }
  float3 extents() const { return 0.5f * (max - min); }
  float radius() const { return valid() ? float(hlslpp::length(extents())) : 0.0f; }

  /// Tight world-space AABB enclosing this box after an affine row-vector
  /// transform `m` (`mul(float4(p, 1), m)`): Arvo's center + abs-basis method.
  AABB transformed(const float4x4 &m) const {
    if (!valid()) return *this;
    const float3 c = center();
    const float3 e = extents();
    const float3 worldCenter = hlslpp::mul(float4(c, 1.0f), m).xyz;
    const float3x3 absBasis(
      hlslpp::abs(m[0].xyz),
      hlslpp::abs(m[1].xyz),
      hlslpp::abs(m[2].xyz)
    );
    const float3 worldExtents = hlslpp::mul(e, absBasis);
    return {worldCenter - worldExtents, worldCenter + worldExtents};
  }

  bool intersects(const AABB &other) const {
    if (!valid() || !other.valid()) return false;
    return hlslpp::all(min <= other.max) && hlslpp::all(max >= other.min);
  }
};

/// 2D screen-space NDC rectangle (`[-1, 1]`), used for glass overlap batching.
struct ScreenRect {
  float minX = 1e9f;
  float minY = 1e9f;
  float maxX = -1e9f;
  float maxY = -1e9f;

  bool overlaps(const ScreenRect &other) const {
    return !(maxX < other.minX || minX > other.maxX ||
             maxY < other.minY || minY > other.maxY);
  }
};

/// Projects a local-space AABB through `mul(model, viewProj)` into NDC space,
/// expanded by `margin`. Returns full-screen `[-1, 1]` if any corner is on or
/// behind the camera near plane or if the box is empty.
inline ScreenRect projectAabbToNdc(const AABB &localBox, const float4x4 &model,
                                   const float4x4 &viewProj,
                                   float margin = 0.04f) {
  if (!localBox.valid()) return {-1.0f, -1.0f, 1.0f, 1.0f};
  const float4x4 mvp = hlslpp::mul(model, viewProj);
  float bmin[3], bmax[3];
  hlslpp::store(bmin, localBox.min);
  hlslpp::store(bmax, localBox.max);
  ScreenRect r;
  for (int cx = 0; cx < 2; ++cx) {
    const float x = cx ? bmax[0] : bmin[0];
    for (int cy = 0; cy < 2; ++cy) {
      const float y = cy ? bmax[1] : bmin[1];
      for (int cz = 0; cz < 2; ++cz) {
        const float z = cz ? bmax[2] : bmin[2];
        const float4 clip = hlslpp::mul(float4(x, y, z, 1.0f), mvp);
        const float cw = clip.w;
        if (cw <= 1e-4f) return {-1.0f, -1.0f, 1.0f, 1.0f};
        const float nx = float(clip.x) / cw;
        const float ny = float(clip.y) / cw;
        r.minX = std::min(r.minX, nx);
        r.minY = std::min(r.minY, ny);
        r.maxX = std::max(r.maxX, nx);
        r.maxY = std::max(r.maxY, ny);
      }
    }
  }
  r.minX -= margin;
  r.minY -= margin;
  r.maxX += margin;
  r.maxY += margin;
  return r;
}

/// Six inward-facing clip planes (`dot(p.xyz, x) + p.w >= 0` inside) extracted
/// from a row-vector Vulkan `[0, 1]` depth `viewProj` matrix (Gribb-Hartmann).
struct Frustum {
  float4 planes[6];

  static Frustum fromViewProj(const float4x4 &vp) {
    // In row-vector form (`clip = mul(world, vp)`), clip coordinates are dot
    // products with the columns of `vp` (= rows of `transpose(vp)`).
    const float4x4 t = hlslpp::transpose(vp);
    Frustum f;
    f.planes[0] = t[3] + t[0];  // left
    f.planes[1] = t[3] - t[0];  // right
    f.planes[2] = t[3] + t[1];  // bottom
    f.planes[3] = t[3] - t[1];  // top
    f.planes[4] = t[2];         // near (Vulkan z >= 0)
    f.planes[5] = t[3] - t[2];  // far  (Vulkan z <= w)
    for (float4 &p : f.planes) {
      const float len = hlslpp::length(p.xyz);
      if (len > 1e-6f) p = p / len;
    }
    return f;
  }

  bool intersects(const AABB &worldBox) const {
    if (!worldBox.valid()) return true;
    const float3 c = worldBox.center();
    const float3 e = worldBox.extents();
    for (const float4 &p : planes) {
      const float3 n = p.xyz;
      const float r = hlslpp::dot(e, hlslpp::abs(n));
      if (float(hlslpp::dot(n, c)) + float(p.w) < -r) return false;
    }
    return true;
  }
};

/// Builds a 90-degree cubemap face view-projection matrix matching Vulkan's
/// cube face selection (+s right, +t down: no Y flip in projection).
inline void shadowFaceViewProj(uint32_t face, const float pos[3], float nearZ,
                               float farZ, float out[16]) {
  static const float3 kTargets[6] = {
    { 1,  0,  0}, {-1,  0,  0},
    { 0,  1,  0}, { 0, -1,  0},
    { 0,  0,  1}, { 0,  0, -1},
  };
  static const float3 kUps[6] = {
    { 0, -1,  0}, { 0, -1,  0},
    { 0,  0,  1}, { 0,  0, -1},
    { 0, -1,  0}, { 0, -1,  0},
  };
  constexpr float kHalfPi = 1.5707963267948966f;
  const float3 eye(pos[0], pos[1], pos[2]);
  const float4x4 view = float4x4::look_at(eye, eye + kTargets[face], kUps[face]);
  const hlslpp::projection projSpec(
    hlslpp::frustum::field_of_view_y(kHalfPi, 1.0f, nearZ, farZ),
    hlslpp::zclip::zero,
    hlslpp::zdirection::forward,
    hlslpp::zplane::finite
  );
  const float4x4 proj = float4x4::perspective(projSpec);
  storeMat4(hlslpp::mul(view, proj), out);
}

}  // namespace lf
