#pragma once

// Seeded 3D gradient noise shared by the erosion levels. Hashing the lattice
// cell with the seed keeps every evaluation independent, so results do not
// depend on threads or evaluation order.

#include "util/types.hpp"

#include <array>
#include <cmath>

namespace cms::erosion::noise {

inline u64 mix(u64 x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

inline double gradient(i64 x, i64 y, i64 z, u64 seed, double dx, double dy, double dz) {
  const u64 h = mix(seed ^ mix(u64(x) * 0x9e3779b97f4a7c15ull ^ mix(u64(y) + 0x632be59bd9b4e019ull) ^
                               mix(u64(z) + 0x85157af5ull)));
  static constexpr double g[12][3] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1},
                                      {1, 0, -1}, {-1, 0, -1}, {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}};
  const auto& v = g[h % 12];
  return v[0] * dx + v[1] * dy + v[2] * dz;
}

inline double gradientNoise(double x, double y, double z, u64 seed) {
  const double fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
  const i64 ix = i64(fx), iy = i64(fy), iz = i64(fz);
  const double dx = x - fx, dy = y - fy, dz = z - fz;
  const auto fade = [](double t) { return t * t * t * (t * (t * 6 - 15) + 10); };
  const double u = fade(dx), v = fade(dy), w = fade(dz);
  double r[2][2][2];
  for (int k = 0; k < 8; ++k) {
    const int a = k & 1, b = (k >> 1) & 1, c = k >> 2;
    r[c][b][a] = gradient(ix + a, iy + b, iz + c, seed, dx - a, dy - b, dz - c);
  }
  const auto lerp = [](double a, double b, double t) { return a + (b - a) * t; };
  return lerp(lerp(lerp(r[0][0][0], r[0][0][1], u), lerp(r[0][1][0], r[0][1][1], u), v),
              lerp(lerp(r[1][0][0], r[1][0][1], u), lerp(r[1][1][0], r[1][1][1], u), v), w);
}

// Octaves of noise on the unit sphere, normalised to about [-1, 1].
inline double fbm(const std::array<double, 3>& d, double frequency, int octaves, u64 seed) {
  double sum = 0, amplitude = 1, norm = 0;
  for (int o = 0; o < octaves; ++o) {
    sum += amplitude * gradientNoise(d[0] * frequency, d[1] * frequency, d[2] * frequency, mix(seed + u64(o)));
    norm += amplitude;
    amplitude *= 0.5;
    frequency *= 2;
  }
  return sum / norm;
}

} // namespace cms::erosion::noise
