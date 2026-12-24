// The light a planet's air sends down, worked out once per air rather than
// per pixel (shaders/sky.glsl, whose airAlong this is).

#include "renderer_internal.hpp"

#include <algorithm>
#include <cmath>

namespace lf {
namespace {

struct V {
  double x, y, z;
};
V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V operator*(V a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

constexpr double kRayleigh[3] = {0.055, 0.130, 0.318};
constexpr double kHaze = 0.020;
constexpr double kOzone[3] = {0.030, 0.075, 0.006};
constexpr double kGain = 3.0;
constexpr float kSunStrength = 5.0f;

struct Air {
  double R, H;

  double depth(double r, double mu) const {
    const double x = r / H, c = std::sqrt(1.57079633 * x);
    const double here = std::exp(std::clamp((R - r) / H, -80.0, 4.0));
    if (mu >= 0) return here * c / ((c - 1) * mu + 1);
    const double s = std::sqrt(std::max(1 - mu * mu, 0.0));
    const double low = std::exp(std::clamp((R - r * s) / H, -80.0, 4.0));
    return 2 * low * std::sqrt(1.57079633 * x * s) - here * c / ((c - 1) * -mu + 1);
  }
  static double left(double depth, int c) { return std::exp(-(kRayleigh[c] + kHaze) * std::max(depth, 0.0)); }
  static double sunlight(double depth, double mu, int c) {
    const double t = std::clamp(mu / 0.35, 0.0, 1.0), slant = 1 + 1.6 * (1 - t * t * (3 - 2 * t));
    return std::exp(-(kRayleigh[c] + kHaze + kOzone[c]) * std::max(depth, 0.0) * slant);
  }
  double shown(double r, double mu) const {
    const double e = std::asin(std::clamp(mu, -1.0, 1.0)) + std::acos(std::min(R / r, 1.0));
    const double t = std::clamp((e + 0.02) / 0.04, 0.0, 1.0);
    return t * t * (3 - 2 * t);
  }

  void along(V p, V d, V sun, double out[3]) const {
    out[0] = out[1] = out[2] = 0;
    const double top = R + 9 * H, b = dot(p, d);
    const double to = -b + std::sqrt(std::max(top * top - (dot(p, p) - b * b), 0.0));
    const double c = dot(d, sun), g = 0.78;
    const double rayleigh = 0.0596831 * (1 + c * c);
    const double haze = 0.0795775 * (1 - g * g) / std::pow(std::max(1 + g * g - 2 * g * c, 1e-3), 1.5);
    constexpr int steps = 40;
    double depthSoFar = 0, last = 0;
    for (int i = 1; i <= steps; ++i) {
      const double u = double(i) / steps, next = to * u * u, dt = next - last;
      const V q = p + d * (0.5 * (last + next));
      last = next;
      const double r = std::sqrt(dot(q, q)), mu = dot(q, sun) / r;
      const double thick = std::exp(std::clamp((R - r) / H, -80.0, 1.0)) * dt / H;
      const double e = std::clamp((mu + 0.30) / 0.55, 0.0, 1.0), again = 0.035 * e * e * (3 - 2 * e);
      const double sunDepth = depth(r, mu), seen = shown(r, mu);
      for (int k = 0; k < 3; ++k)
        out[k] += left(depthSoFar + 0.5 * thick, k) * thick *
                  (sunlight(sunDepth, mu, k) * seen * (kRayleigh[k] * rayleigh + kHaze * haze) +
                   again * left(2, k) * (kRayleigh[k] + kHaze));
      depthSoFar += thick;
    }
  }
};

}  // namespace

void fillSky(GpuSky &out, const LFSky &sky) {
  out = GpuSky{};
  if (!(sky.radius > 0)) return;
  const float height = 0.025f * sky.radius;
  for (int i = 0; i < 3; ++i) {
    out.frame[i] = sky.center[i];
    out.sun[i] = sky.sun_direction[i];
    out.color[i] = sky.sun_color[i];
    for (int k = 0; k < 3; ++k) out.system[4 * i + k] = sky.to_system[3 * i + k];
  }
  out.frame[3] = sky.radius;
  out.air[0] = height;
  out.air[1] = kSunStrength;
  out.air[3] = sky.airless ? 0.0f : 1.0f;
  out.sun[3] = std::max(sky.sun_angular_radius, 1e-4f);
  out.color[3] = std::clamp(sky.sun_shown, 0.0f, 1.0f);
  const uint32_t count = std::min<uint32_t>(sky.body_count, LF_MAX_SKY_BODIES);
  out.air[2] = sky.only_air ? -1.0f : float(count);
  for (uint32_t i = 0; i < count; ++i) {
    const LFSkyBody &b = sky.bodies[i];
    float *at = out.bodies + 16 * i;
    for (int k = 0; k < 3; ++k) {
      at[12 + k] = b.right[k];
      at[k] = b.direction[k];
      at[4 + k] = b.color[k];
      at[8 + k] = b.towards_sun[k];
    }
    at[3] = b.angular_radius;
    at[7] = b.sunlight;
    at[11] = b.picture ? 1.0f + float(b.picture) : b.living ? 1.0f : 0.0f;
    at[15] = b.picture_half;
  }
  // The tables only depend on the air, whose height is a share of the radius,
  // and the sun's colour.
  static const struct Tables {
    float at[3][16][3];
    Tables() {
      const Air air{1.0, 0.025};
      for (int row = 0; row < 16; ++row) {
        // skyRow, backwards.
        const double t = row < 5 ? (5.0 - row) / 5 : (row - 5.0) / 10;
        const double mu = row < 5 ? -0.35 * t * t : t * t;
        const V sun{std::sqrt(1 - mu * mu), mu, 0}, eye{0, 1.0002, 0};
        const double low = 0.06, flat = std::sqrt(1 - low * low);
        const V look[3] = {{0, 1, 0}, {flat, low, 0}, {-flat, low, 0}};
        for (int k = 0; k < 3; ++k) {
          double light[3];
          // A little off the sun itself, which is a light of its own.
          V d = look[k];
          if (k == 1) d = {flat * std::cos(0.4), low, flat * std::sin(0.4)};
          if (k == 0) d = {std::sin(0.35), std::cos(0.35), 0};
          if (k == 0) d.x = -d.x;
          air.along(eye, d, sun, light);
          for (int c = 0; c < 3; ++c) at[k][row][c] = float(light[c] * kGain);
        }
      }
    }
  } tables;
  float *to[3] = {out.zenith, out.toward, out.away};
  for (int k = 0; k < 3; ++k)
    for (int row = 0; row < 16; ++row)
      for (int c = 0; c < 3; ++c) to[k][4 * row + c] = tables.at[k][row][c] * out.air[3] * kSunStrength * sky.sun_color[c];
}

}  // namespace lf

void lf_renderer_set_sky(LFRenderer *r, const LFSky *sky) {
  if (!r) return;
  if (sky) lf::fillSky(r->sky, *sky);
  else r->sky = lf::GpuSky{};
}

float lf_sky_sun_strength(void) { return lf::kSunStrength; }
