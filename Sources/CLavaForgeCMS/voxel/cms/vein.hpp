#pragma once

// A vein of ore: a bent sheet in the rock, from a few numbers alone. Whoever
// digs, draws or drills works it out for themselves, and gets the same.

#include "lava_forge_cms.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cms {

struct Vein {
  LFCmsVein is{};
  double cross[3]{}; // along x across: down the sheet
  double reach = 0;

  explicit Vein(const LFCmsVein& v) : is(v) {
    for (int a = 0; a < 3; ++a) {
      const int b = (a + 1) % 3, c = (a + 2) % 3;
      cross[a] = double(v.along[b]) * v.across[c] - double(v.along[c]) * v.across[b];
    }
    reach = std::hypot(double(v.half_length), double(v.half_height)) + v.half_thick * 1.5 + kBend + 1;
  }

  // How much of the soil over it is worn off there, where nobody has dug.
  double worn(double x, double y, double z) const {
    const double d[3] = {x - is.middle[0], y - is.middle[1], z - is.middle[2]};
    double u = 0, v = 0;
    for (int a = 0; a < 3; ++a) u += d[a] * is.along[a], v += d[a] * cross[a];
    const double t = std::clamp((hills(u / 6.5, v / 6.5, 4) + 0.45 * hills(u / 1.7, v / 1.7, 5) - 0.12) / 0.3, 0.0, 1.0);
    return t * t * (3 - 2 * t);
  }

  double share(double x, double y, double z) const {
    const double d[3] = {x - is.middle[0], y - is.middle[1], z - is.middle[2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > reach * reach) return 0;
    double u = 0, w = 0, v = 0;
    for (int a = 0; a < 3; ++a) u += d[a] * is.along[a], w += d[a] * is.across[a], v += d[a] * cross[a];
    const double over = 1 - u * u / (double(is.half_length) * is.half_length) - v * v / (double(is.half_height) * is.half_height);
    if (over <= 0) return 0;
    const double bent = kBend * hills(u / 17, v / 17, 1) + 0.25 * hills(u / 3.1, v / 3.1, 2);
    const double thick = is.half_thick * std::sqrt(std::min(1.0, over * 2)) * (1 + 0.5 * hills(u / 8, v / 8, 3));
    const double t = std::clamp((thick - std::abs(w - bent)) / kEdge + 0.5, 0.0, 1.0);
    return t * t * (3 - 2 * t);
  }

private:
  static constexpr double kBend = 1.6, kEdge = 0.4; // m

  double dice(int64_t x, int64_t y, uint32_t which) const {
    uint64_t h = (uint64_t(is.seed) << 32 | which) * 0x9e3779b97f4a7c15ull;
    for (const int64_t n : {x, y}) {
      h ^= uint64_t(n) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
      h = (h ^ h >> 30) * 0xbf58476d1ce4e5b9ull, h = (h ^ h >> 27) * 0x94d049bb133111ebull, h ^= h >> 31;
    }
    return double(h >> 11) * 0x1p-52 - 1;
  }
  // -1 to 1.
  double hills(double x, double y, uint32_t which) const {
    const double fx = std::floor(x), fy = std::floor(y);
    const auto smooth = [](double t) { return t * t * t * (t * (t * 6 - 15) + 10); };
    const double sx = smooth(x - fx), sy = smooth(y - fy);
    const int64_t ix = int64_t(fx), iy = int64_t(fy);
    return (dice(ix, iy, which) * (1 - sx) + dice(ix + 1, iy, which) * sx) * (1 - sy) +
           (dice(ix, iy + 1, which) * (1 - sx) + dice(ix + 1, iy + 1, which) * sx) * sy;
  }
};

} // namespace cms
