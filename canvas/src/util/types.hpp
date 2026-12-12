#pragma once

#include <cstdint>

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

// Tightly packed 2D float vector (8 bytes) matching Vulkan vertex/instance
// layouts (`QuadRenderer::Vertex` and `QuadRenderer::Instance`).
struct vec2 {
  float x = 0.0f;
  float y = 0.0f;

  constexpr vec2() = default;
  constexpr explicit vec2(float s) : x(s), y(s) {}
  constexpr vec2(float x_, float y_) : x(x_), y(y_) {}

  constexpr vec2 operator+(vec2 o) const { return {x + o.x, y + o.y}; }
  constexpr vec2 operator-(vec2 o) const { return {x - o.x, y - o.y}; }
  constexpr vec2 operator*(float s) const { return {x * s, y * s}; }
  constexpr vec2 operator/(float s) const { return {x / s, y / s}; }
  constexpr bool operator==(vec2 o) const { return x == o.x && y == o.y; }
  constexpr bool operator!=(vec2 o) const { return !(*this == o); }
};
static_assert(sizeof(vec2) == 8, "vec2 must stay tightly packed for GPU vertex ABIs");