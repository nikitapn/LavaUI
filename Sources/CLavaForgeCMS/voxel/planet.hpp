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

// A world without air, `x, y, z` a direction: craters over craters. Each size
// of them has a lattice of its own with at most one to a cell, kept clear of
// the cell's walls, so a point asks for one crater a size and no more. A
// share of the radius, within kMoonLow and kMoonHigh.
constexpr double kMoonLow = -0.105, kMoonHigh = 0.045;
inline double moonHeight(double x, double y, double z) {
  double height = 0.012 * noise(x * 1.6 + 3.1, y * 1.6 - 5.2, z * 1.6 + 0.7, 77) +
                  0.003 * noise(x * 6.1, y * 6.1 + 1.3, z * 6.1, 78);
  double f = 1.7;
  for (u32 size = 0; size < 7; ++size, f *= 2.13) {
    const double p[3] = {x * f + 11.3 + size * 5.7, y * f - 4.9, z * f + 2.2 * size};
    u32 h = 0x9e3779b9u * (size + 1);
    double at[3];
    for (int a = 0; a < 3; ++a) {
      const double cell = std::floor(p[a]);
      at[a] = p[a] - cell;
      h = (h ^ u32(int(cell))) * 0x8da6b343u;
      h ^= h >> 15;
    }
    const auto draw = [&h] {
      h = h * 0x7feb352du + 0x2545f491u;
      const u32 v = (h ^ (h >> 16)) * 0x846ca68bu;
      return double(v ^ (v >> 15)) / 4294967296.0;
    };
    if (draw() > 0.85) continue;
    const double wide = 0.14 + 0.19 * draw(), reach = 1.5 * wide;
    double far = 0;
    for (double v : at) {
      const double off = v - (reach + (1 - 2 * reach) * draw());
      far += off * off;
    }
    if (far >= reach * reach) continue;
    // Old ones have been worn down by those that came after.
    const double t = std::sqrt(far) / wide, age = 0.35 + 0.65 * draw(), outside = (1.5 - t) * 2;
    const double bowl = t < 1 ? std::max(-0.28 + 0.33 * t * t, size < 2 ? -0.18 : -1.0)
                              : 0.05 * outside * outside;
    height += age * bowl * wide / f;
  }
  return height;
}

inline float moon(const vec3& p, float extent) {
  const double r = radius(extent);
  const double x = double(p.x) / r, y = double(p.y) / r, z = double(p.z) / r;
  const double radial = std::sqrt(x*x + y*y + z*z);
  // A bowl's side falls by two thirds and seven may overlap, and a direction turns
  // faster than its point nearer the middle than 1. Away from all relief the
  // sphere itself is the better bound.
  constexpr double kSteep = 6.3;
  const double over = radial - 1 - kMoonHigh, under = radial - 1 - kMoonLow;
  if (over > 0 && over * kSteep > radial - 1 - kMoonLow) return float(r * over);
  if (under < 0 && under * kSteep < radial - 1 - kMoonHigh) return float(r * under);
  const double d = (radial - 1 - moonHeight(x / radial, y / radial, z / radial)) / kSteep;
  return float(r * (over > 0 ? std::max(d, over) : under < 0 ? std::min(d, under) : d));
}

} // namespace planet
