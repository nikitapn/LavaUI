#pragma once

#include <glaze/glaze.hpp>

#include "forge/math.hpp"

// Scenes and strict checkpoints share the original three named coordinates.
template <class T>
struct glz::meta<forge::Vec<T>> {
  using V = forge::Vec<T>;
  static constexpr auto value = glz::object("x", &V::x, "y", &V::y, "z", &V::z);
};
