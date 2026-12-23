// Shared Gerstner wave evaluation for tessellated static lakes (lake.tese).
// Pure math (no descriptor bindings or fragment derivatives) so it can be
// included from tessellation stages and mirrored on the CPU if physics ever
// needs exact wave-height agreement.
//
// A handful of fixed plane waves sums to a lattice that drifts without
// changing shape, which the eye reads as tiling. Four things break it up:
// - more trains, at wavelengths that are not multiples of one another, each
//   with its own starting phase;
// - a spectrum: steepness grows with the wavelength, so swell carries the
//   height and chop rides on it;
// - wave groups: each train's height follows slow noise that drifts at the
//   group speed (half the phase speed), so patches build and die away;
// - a shared domain warp, which bends the crests the way refraction would.

#include "wave_noise.glsl"

// Fifteen trains from 51 m down to 3.4 m, longest first, aimed within 25°
// (long swell) to 70° (short chop) of kWaveWind. Shorter ripples stay
// normal-only in lake.frag (waveMicroSlope) so geometry is not jittered by
// sub-triangle waves. Generated with a fixed seed: a cone around the wind,
// wavelengths in a geometric series jittered by ±6%.
const int kLakeWaveCount = 15;
const vec4 kLakeWaves[kLakeWaveCount] = vec4[kLakeWaveCount](
  // xyz: unit 3D propagation direction (seam-free across a sphere), w: wavelength (m)
  vec4( 0.339,  0.519, -0.785, 50.90),
  vec4( 0.654,  0.252, -0.713, 43.16),
  vec4( 0.607,  0.270, -0.747, 33.54),
  vec4( 0.236,  0.535, -0.811, 29.08),
  vec4( 0.905,  0.001, -0.426, 24.62),
  vec4( 0.668,  0.687, -0.286, 21.18),
  vec4( 0.383, -0.247, -0.890, 15.85),
  vec4( 0.633,  0.199, -0.748, 13.16),
  vec4( 0.969, -0.029, -0.245, 11.37),
  vec4( 0.523,  0.178, -0.834,  9.55),
  vec4( 0.529,  0.633, -0.565,  7.68),
  vec4( 0.673,  0.273, -0.687,  6.18),
  vec4( 0.848,  0.321, -0.422,  5.42),
  vec4( 0.108,  0.687, -0.719,  4.31),
  vec4( 0.543, -0.105, -0.833,  3.40)
);
// x: share of the total steepness (∝ sqrt(wavelength), summing to 1),
// y: starting phase.
const vec2 kLakeWaveShape[kLakeWaveCount] = vec2[kLakeWaveCount](
  vec2(0.1189, 0.455), vec2(0.1094, 3.188), vec2(0.0965, 0.570),
  vec2(0.0898, 1.403), vec2(0.0827, 2.492), vec2(0.0767, 1.820),
  vec2(0.0663, 5.128), vec2(0.0604, 2.340), vec2(0.0562, 1.294),
  vec2(0.0515, 3.679), vec2(0.0462, 4.392), vec2(0.0414, 5.499),
  vec2(0.0388, 0.742), vec2(0.0346, 3.072), vec2(0.0307, 3.600)
);

// A wave group's height runs from calm to this factor of the train's mean.
const float kLakeEnvMin = 0.15;
const float kLakeEnvMax = 1.5;
// The crest-bending warp: displacement amplitude and feature size (metres),
// and how fast it drifts downwind (m/s). Its slope, about 2·amp/size·1.9,
// stays near 0.2 so crests bend without bunching up.
const float kLakeWarpAmp = 2.5;
const float kLakeWarpScale = 45.0;
const float kLakeWarpDrift = 0.4;

// The lakes' total steepness (sum of A*k over the trains: the longest swell
// reaches about 0.5 m, up to 0.75 m where its groups build) and Gerstner
// chop. lake.tese displaces by them and lake.frag shades the trains the
// geometry has dropped, so the two must agree.
const float kLakeSteepness = 0.5;
const float kLakeChop = 1.5;

// The tessellated triangle size at `dist` metres from the eye (lake.tesc
// aims for it), which decides which trains the geometry can carry.
float lakeTriSize(float dist) { return max(0.7, dist * 0.014); }

// How much of a train of `lambda` metres the geometry carries at `triSize`
// (Nyquist: at least ~2 triangles per wavelength).
float lakeGeometryFade(float lambda, float triSize) {
  return 1.0 - smoothstep(lambda * 0.22, lambda * 0.55, triSize);
}

// The shared domain warp at `q`, and the gradients of its three components.
vec3 lakeWarp(vec3 q, float time, out vec3 gw0, out vec3 gw1, out vec3 gw2) {
  vec3 wx, wy, wz;
  vec3 wn = waveNoise3((q - kWaveWind * (kLakeWarpDrift * time)) / kLakeWarpScale +
                       vec3(17.1, 3.7, 41.3), wx, wy, wz);
  float warpGrad = 2.0 * kLakeWarpAmp / kLakeWarpScale;
  gw0 = vec3(wx.x, wy.x, wz.x) * warpGrad;
  gw1 = vec3(wx.y, wy.y, wz.y) * warpGrad;
  gw2 = vec3(wx.z, wy.z, wz.z) * warpGrad;
  return (wn * 2.0 - 1.0) * kLakeWarpAmp;
}

// The group noise for triple `g` at `q` (three fields, one per train), with
// its derivatives, and the groups' feature size in `groupScale`.
vec3 lakeGroupNoise(int g, vec3 q, float time, out vec3 ex, out vec3 ey, out vec3 ez,
                    out float groupScale) {
  float lamMid = kLakeWaves[3 * g + 1].w;
  groupScale = clamp(5.0 * lamMid, 25.0, 160.0);
  float groupSpeed = 0.5 * sqrt(oceanFlow.w * lamMid / 6.2831853);
  return waveNoise3((q - kWaveWind * (groupSpeed * time)) / groupScale +
                    vec3(13.7, 5.3, 29.1) * float(g + 1), ex, ey, ez);
}

// A train's group envelope from its noise field `n`, and d(envelope)/dn.
float lakeEnvelope(float n, out float dEnv) {
  float t = clamp((n - 0.25) * 2.0, 0.0, 1.0);
  dEnv = (kLakeEnvMax - kLakeEnvMin) * 12.0 * t * (1.0 - t);
  return mix(kLakeEnvMin, kLakeEnvMax, t * t * (3.0 - 2.0 * t));
}

// Evaluate 3D Gerstner displacement and analytical surface normal in world
// space at rest offset `q` from the planet centre, with unit outward `up`,
// simulation clock `time`, total `steepness` (sum of A*k over the trains),
// Gerstner chop `chop` (Q), shoreline attenuation `shoreDamp` in [0, 1], and
// local tessellated triangle size `triSize` (world metres) for alias-free
// LOD fade.
void evalLakeGerstner(vec3 q, vec3 up, float time, float steepness, float chop,
                      float shoreDamp, float triSize,
                      out vec3 dispWorld, out vec3 normalWorld) {
  // Orthonormal tangent basis perpendicular to `up`.
  vec3 ref = abs(up.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
  vec3 T0 = normalize(cross(ref, up));
  vec3 B0 = cross(up, T0);

  vec3 disp = vec3(0.0);
  vec3 dT = T0;
  vec3 dB = B0;

  if (shoreDamp > 1e-4) {
    // The surface folds over itself once the trains' horizontal pull,
    // chop times steepness summed, passes 1 where crests meet. Groups can
    // raise a train to kLakeEnvMax and the warp tightens crests by about a
    // fifth, so the chop is capped to keep the worst case near 0.85.
    float chopEff = min(chop, 0.7 / max(steepness * kLakeEnvMax, 1e-4));

    // Shared domain warp: phase is read at q + warp(q). Its Jacobian
    // enters every train's phase gradient (below).
    vec3 gw0, gw1, gw2;
    vec3 warp = lakeWarp(q, time, gw0, gw1, gw2);

    // Trains go in threes, which share one noise lookup for their groups.
    for (int g = 0; g < kLakeWaveCount / 3; ++g) {
      // Longest first: once a triple's longest train is too fine for the
      // triangles, every later one is too.
      if (triSize >= kLakeWaves[3 * g].w * 0.55) break;

      vec3 ex, ey, ez;
      float groupScale;
      vec3 en = lakeGroupNoise(g, q, time, ex, ey, ez, groupScale);

      for (int m = 0; m < 3; ++m) {
        int i = 3 * g + m;
        float lambda = kLakeWaves[i].w;
        // Fade each wave out smoothly before triangles grow too coarse to
        // sample it; lake.frag shades what is faded here (lakeWaveSlope).
        float lodFade = lakeGeometryFade(lambda, triSize);
        if (lodFade <= 0.0) continue;

        vec3 dir = kLakeWaves[i].xyz;
        // Project 3D direction onto the local tangent plane; fade out near
        // poles where `dir` is parallel to `up` so there is no singularity.
        vec3 tang = dir - up * dot(dir, up);
        float tLen = length(tang);
        float poleFade = smoothstep(0.05, 0.25, tLen);
        if (poleFade <= 0.0) continue;
        vec3 kHat = tang / tLen;

        // The group envelope and its gradient.
        float dEnv;
        float env = lakeEnvelope(en[m], dEnv);
        vec3 envGrad = vec3(ex[m], ey[m], ez[m]) * (dEnv / groupScale);

        float k = 6.2831853 / lambda;
        float speed = sqrt(oceanFlow.w / k); // deep-water dispersion
        float phase = k * (dot(dir, q + warp) - speed * time) + kLakeWaveShape[i].y;
        float s = sin(phase);
        float c = cos(phase);
        vec3 phaseGrad = k * (dir + gw0 * dir.x + gw1 * dir.y + gw2 * dir.z);

        float base = steepness * kLakeWaveShape[i].x * shoreDamp * lodFade * poleFade / k;
        float amp = base * env;
        vec3 ampGrad = base * envGrad;

        // Gerstner trochoid: pull points toward crests (sin = +1) via +cos.
        vec3 shape = up * s + kHat * (chopEff * c);
        disp += amp * shape;

        // Partial derivatives along T0 and B0 for the displaced normal: the
        // envelope's slope scales the shape, the phase's moves along it.
        // The envelope varies over tens of metres and the shore and LOD
        // fades over a triangle or more, so only the envelope is kept.
        vec3 along = (up * c - kHat * (chopEff * s)) * amp;
        dT += shape * dot(ampGrad, T0) + along * dot(phaseGrad, T0);
        dB += shape * dot(ampGrad, B0) + along * dot(phaseGrad, B0);
      }
    }
  }

  dispWorld = disp;
  vec3 n = cross(dB, dT);
  if (dot(n, up) < 0.0) n = -n;
  float nLen = length(n);
  normalWorld = nLen > 1e-6 ? (n / nLen) : up;
}

// The slope (gradient of height, world space) of the trains the geometry
// has faded out at `triSize`, for lake.frag to shade as normals: without it
// a lake past a few hundred metres lost its swell and read as glass. Each
// train fades in here as lakeGeometryFade lets it go, and out again as the
// pixel `footprint` grows too coarse for it, as waveSlope's trains do. Same
// groups, warp and phases as evalLakeGerstner, so the shading continues the
// geometry; the chop's sideways pull is left out, as normal-only waves
// cannot move the surface.
vec3 lakeWaveSlope(vec3 q, vec3 up, float time, float shoreDamp, float triSize,
                   float footprint) {
  vec3 slope = vec3(0.0);
  if (shoreDamp <= 1e-4) return slope;
  bool warped = false;
  vec3 warp = vec3(0.0), gw0 = vec3(0.0), gw1 = vec3(0.0), gw2 = vec3(0.0);
  for (int g = 0; g < kLakeWaveCount / 3; ++g) {
    // Up close the geometry carries the whole triple, and far enough away
    // every train of it is finer than a pixel: no noise to look up.
    if (lakeGeometryFade(kLakeWaves[3 * g + 2].w, triSize) >= 1.0) continue;
    if (footprint >= kLakeWaves[3 * g].w * 0.3) continue;
    if (!warped) {
      warp = lakeWarp(q, time, gw0, gw1, gw2);
      warped = true;
    }
    vec3 ex, ey, ez;
    float groupScale;
    vec3 en = lakeGroupNoise(g, q, time, ex, ey, ez, groupScale);

    for (int m = 0; m < 3; ++m) {
      int i = 3 * g + m;
      float lambda = kLakeWaves[i].w;
      float rest = (1.0 - lakeGeometryFade(lambda, triSize)) *
                   (1.0 - smoothstep(lambda * 0.08, lambda * 0.3, footprint));
      if (rest <= 0.0) continue;

      vec3 dir = kLakeWaves[i].xyz;
      vec3 tang = dir - up * dot(dir, up);
      float poleFade = smoothstep(0.05, 0.25, length(tang));
      if (poleFade <= 0.0) continue;

      float dEnv;
      float env = lakeEnvelope(en[m], dEnv);
      vec3 envGrad = vec3(ex[m], ey[m], ez[m]) * (dEnv / groupScale);

      float k = 6.2831853 / lambda;
      float speed = sqrt(oceanFlow.w / k);
      float phase = k * (dot(dir, q + warp) - speed * time) + kLakeWaveShape[i].y;
      vec3 phaseGrad = k * (dir + gw0 * dir.x + gw1 * dir.y + gw2 * dir.z);

      // Height base·env·sin(phase): its gradient.
      float base = kLakeSteepness * kLakeWaveShape[i].x * shoreDamp * rest * poleFade / k;
      slope += base * (env * cos(phase) * phaseGrad + sin(phase) * envGrad);
    }
  }
  return slope - up * dot(slope, up);
}
