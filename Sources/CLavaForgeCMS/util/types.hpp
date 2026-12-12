#pragma once

#include <cstdint>
#include <ostream>

using i8  = std::int8_t;
using u8  = std::uint8_t;
using i16 = std::int16_t;
using u16 = std::uint16_t;
using i32 = std::int32_t;
using u32 = std::uint32_t;
using i64 = std::int64_t;
using u64 = std::uint64_t;
using f32 = float;
using f64 = double;

#ifndef HLSLPP_FEATURE_TRANSFORM
#define HLSLPP_FEATURE_TRANSFORM
#endif
#ifndef HLSLPP_LOGICAL_LAYOUT
#define HLSLPP_LOGICAL_LAYOUT 0  // HLSLPP_LOGICAL_LAYOUT_ROW_MAJOR
#endif
#ifndef HLSLPP_COORDINATES
#define HLSLPP_COORDINATES 1     // HLSLPP_COORDINATES_RIGHT_HANDED
#endif

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif
#include <hlsl++.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

using vec2  = hlslpp::float2;
using vec3  = hlslpp::float3;
using vec4  = hlslpp::float4;
using ivec3 = hlslpp::int3;
using ivec4 = hlslpp::int4;
using uvec4 = hlslpp::uint4;

using mat3 = hlslpp::float3x3;
using mat4 = hlslpp::float4x4;

using quat = hlslpp::quaternion;

inline std::ostream& operator<<(std::ostream& out, const vec2& v) {
  return out << '(' << float(v.x) << ", " << float(v.y) << ')';
}
inline std::ostream& operator<<(std::ostream& out, const vec3& v) {
  return out << '(' << float(v.x) << ", " << float(v.y) << ", " << float(v.z) << ')';
}
inline std::ostream& operator<<(std::ostream& out, const vec4& v) {
  return out << '(' << float(v.x) << ", " << float(v.y) << ", " << float(v.z) << ", " << float(v.w) << ')';
}