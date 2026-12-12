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

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#include <glm/mat3x3.hpp>
#include <glm/mat4x4.hpp>
#include <glm/ext/quaternion_float.hpp>

using glm::vec2;
using glm::vec3;
using glm::vec4;

using glm::mat3;
using glm::mat4;

using glm::quat;

#define GLM_ENABLE_EXPERIMENTAL
#include <glm/gtx/string_cast.hpp>

inline std::ostream& operator<<(std::ostream& out, const vec2& v2) { return out << glm::to_string(v2); }
inline std::ostream& operator<<(std::ostream& out, const vec3& v3) { return out << glm::to_string(v3); }
inline std::ostream& operator<<(std::ostream& out, const vec4& v4) { return out << glm::to_string(v4); }

#include <glm/gtc/type_ptr.hpp>