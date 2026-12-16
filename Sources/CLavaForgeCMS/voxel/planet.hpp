#pragma once

#include "util/types.hpp"

#include <algorithm>
#include <cmath>

namespace planet {

// The editor preset fits a 10 km mean radius inside a power-of-two domain.
// All lengths scale with the volume, including the cave cross sections.
inline double radius(float extent) { return double(extent) * (10000.0 / 16384.0); }

// Interpolate in Cartesian space. Longitude seams and polar singularities
// would give adjacent bricks different samples at the same physical point.
inline double noise(double x, double y, double z, u32 seed) {
  const int i = int(std::floor(x)), j = int(std::floor(y)), k = int(std::floor(z));
  const auto smooth = [](double t) { return t * t * (3 - 2 * t); };
  const double u = smooth(x - i), v = smooth(y - j), w = smooth(z - k);
  const auto sample = [seed](int a, int b, int c) {
    u32 h = seed ^ u32(a) * 0x8da6b343u ^ u32(b) * 0xd8163841u ^ u32(c) * 0xcb1ab31fu;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return double(h) * (2.0 / 4294967295.0) - 1.0;
  };
  const auto row = [&](int b, int c) {
    const double l = sample(i, b, c);
    return l + u * (sample(i + 1, b, c) - l);
  };
  const auto plane = [&](int c) {
    const double l = row(j, c);
    return l + v * (row(j + 1, c) - l);
  };
  const double l = plane(k);
  return l + w * (plane(k + 1) - l);
}

inline double rock(const vec3& p, double r, u32 seed = 0) {
  const double x = double(p.x) / r, y = double(p.y) / r, z = double(p.z) / r;
  const double radial = std::sqrt(x*x + y*y + z*z);
  // Value noise has partials bounded by 2 * max(smoothstep') = 3.
  // Sum the six slope bounds (amplitude * frequency grows by 0.64)
  // and add 1 for the sphere. Divide by a conservative Lipschitz bound
  // so subtree pruning and ray marching cannot skip a surface.
  double height = 0;
  double amplitude = 0.045, frequency = 1.75;
  for (int octave = 0; octave < 6; ++octave) {
    height += amplitude * noise(x * frequency + 7.3, y * frequency - 2.7, z * frequency + 4.1, seed);
    amplitude *= 0.32;
    frequency *= 2;
  }
  return r * ((radial - 1 - height) / 2.2);
}

// Both inputs are distances in volume units. Keep double precision through
// the subtraction so a shared corner rounds only once at the field boundary.
inline double galleries(const vec3& p, double r, double base, double orbit, double width, double phase) {
  const double x = double(p.x) / r, y = double(p.y) / r, z = double(p.z) / r;

  // Two winding galleries. Vary both burial depth and latitude so the
  // roof breaks through only in scattered valleys. The extra slope is
  // at most 0.015*7 + 0.005*5 + 0.052*5 + 0.025*4 < 0.5.
  const auto tunnel = [=](double a, double b, double c) {
    const double h = std::sqrt(a*a + b*b) - orbit - 0.015 * std::cos(7*a + phase) - 0.005 * std::sin(5*b);
    const double v = c - 0.052 * std::sin(5*a + phase) - 0.025 * std::sin(4*(b-1));
    return (width - std::sqrt(h*h + v*v)) / 1.5;
  };
  return std::max({base, r * tunnel(x, z, y), r * tunnel(y, x, z)});
}

inline double carveCaves(const vec3& p, double r, double base) {
  return galleries(p, r, base, 0.972, 0.012, 0);
}

inline float density(const vec3& p, float extent) {
  const double r = radius(extent);
  return float(carveCaves(p, r, rock(p, r)));
}

} // namespace planet
