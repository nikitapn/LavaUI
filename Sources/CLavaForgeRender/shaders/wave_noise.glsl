#ifndef WAVE_NOISE_GLSL
#define WAVE_NOISE_GLSL

// Smooth value noise for the water's waves (lake_waves.glsl, water.glsl).
// Three independent fields come out of one lookup, because the hash already
// gives three numbers per lattice corner, and the analytic gradients let
// lake.tese fold the noise into its exact wave normals. Hashed on integer
// lattice coordinates, so it holds up at planet-sized offsets where a
// sin()-based hash would band.

uvec3 waveHash3(ivec3 c) {
  // pcg3d (Jarzynski & Olano, "Hash Functions for GPU Rendering").
  uvec3 v = uvec3(c) * 1664525u + 1013904223u;
  v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
  v ^= v >> 16u;
  v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
  return v;
}

vec3 waveCorner(ivec3 c) {
  return vec3(waveHash3(c) >> 8u) * (1.0 / 16777216.0);
}

// Three value-noise fields in [0, 1] at `x`, with quintic interpolation so
// the gradient is continuous. `dx`, `dy` and `dz` hold each field's
// derivative along x, y and z.
vec3 waveNoise3(vec3 x, out vec3 dx, out vec3 dy, out vec3 dz) {
  vec3 fl = floor(x);
  ivec3 i = ivec3(fl);
  vec3 f = x - fl;
  vec3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
  vec3 du = 30.0 * f * f * (f * (f - 2.0) + 1.0);

  vec3 a = waveCorner(i);
  vec3 b = waveCorner(i + ivec3(1, 0, 0));
  vec3 c = waveCorner(i + ivec3(0, 1, 0));
  vec3 d = waveCorner(i + ivec3(1, 1, 0));
  vec3 e = waveCorner(i + ivec3(0, 0, 1));
  vec3 g = waveCorner(i + ivec3(1, 0, 1));
  vec3 h = waveCorner(i + ivec3(0, 1, 1));
  vec3 k = waveCorner(i + ivec3(1, 1, 1));

  vec3 k1 = b - a;
  vec3 k2 = c - a;
  vec3 k3 = e - a;
  vec3 k4 = a - b - c + d;
  vec3 k5 = a - c - e + h;
  vec3 k6 = a - b - e + g;
  vec3 k7 = -a + b + c - d + e - g - h + k;

  dx = du.x * (k1 + k4 * u.y + k6 * u.z + k7 * u.y * u.z);
  dy = du.y * (k2 + k5 * u.z + k4 * u.x + k7 * u.z * u.x);
  dz = du.z * (k3 + k6 * u.x + k5 * u.y + k7 * u.x * u.y);
  return a + k1 * u.x + k2 * u.y + k3 * u.z + k4 * u.x * u.y + k5 * u.y * u.z +
         k6 * u.z * u.x + k7 * u.x * u.y * u.z;
}

// The direction the lakes' wind blows, as a fixed 3D direction so the waves
// stay seam-free across the cube-sphere; each surface takes its tangent part.
const vec3 kWaveWind = vec3(0.5498, 0.2999, -0.7796);

#endif
