// Shared Gerstner wave evaluation for tessellated static lakes (lake.tese).
// Pure math (no descriptor bindings or fragment derivatives) so it can be
// included from tessellation stages and mirrored on the CPU if physics ever
// needs exact wave-height agreement.

// Six macro wave trains (wavelengths 26m down to 3.8m). Shorter ripples
// (< 3.5m) stay normal-only in lake.frag via waveMicroSlope() so buoyancy
// and geometry are not jittered by sub-triangle micro-waves.
const int kLakeWaveCount = 6;
const vec4 kLakeWaves[kLakeWaveCount] = vec4[kLakeWaveCount](
  // xyz: unit 3D propagation direction (seam-free across a sphere), w: wavelength (m)
  vec4(-0.420, -0.833,  0.360, 26.00),
  vec4(-0.951,  0.080, -0.299, 18.50),
  vec4( 0.156, -0.209,  0.965, 13.00),
  vec4( 0.692, -0.699,  0.179,  9.20),
  vec4( 0.671, -0.269, -0.691,  6.20),
  vec4( 0.384, -0.210, -0.899,  3.80)
);

// Evaluate 3D Gerstner displacement and analytical surface normal in world
// space at rest offset `q` from the planet centre, with unit outward `up`,
// simulation clock `time`, global `steepness` (A*k per train), Gerstner chop
// `chop` (Q), shoreline attenuation `shoreDamp` in [0, 1], and local
// tessellated triangle size `triSize` (world metres) for alias-free LOD fade.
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
    for (int i = 0; i < kLakeWaveCount; ++i) {
      float lambda = kLakeWaves[i].w;
      // Fade each wave out smoothly before triangles grow too coarse to
      // sample it (Nyquist: need at least ~2 triangles per wavelength).
      float lodFade = 1.0 - smoothstep(lambda * 0.22, lambda * 0.55, triSize);
      if (lodFade <= 0.0) continue;

      vec3 dir = kLakeWaves[i].xyz;
      // Project 3D direction onto the local tangent plane; fade out near
      // poles where `dir` is parallel to `up` so there is no singularity.
      vec3 tang = dir - up * dot(dir, up);
      float tLen = length(tang);
      float poleFade = smoothstep(0.05, 0.25, tLen);
      if (poleFade <= 0.0) continue;
      vec3 kHat = tang / tLen;

      float k = 6.2831853 / lambda;
      float speed = sqrt(9.81 / k); // deep-water dispersion
      float phase = k * (dot(dir, q) - speed * time);
      float s = sin(phase);
      float c = cos(phase);

      float weight = shoreDamp * lodFade * poleFade;
      float ak = steepness * weight;
      float amp = ak / k;

      // Gerstner trochoid: pull points toward crests (sin = +1) via +cos.
      disp += up * (amp * s) + kHat * (chop * amp * c);

      // Exact partial derivatives along T0 and B0 for the displaced normal.
      vec3 kVec = tang * k;
      float kT = dot(kVec, T0);
      float kB = dot(kVec, B0);
      float hScale = -chop * amp * s;
      float vScale = amp * c;
      dT += kHat * (hScale * kT) + up * (vScale * kT);
      dB += kHat * (hScale * kB) + up * (vScale * kB);
    }
  }

  dispWorld = disp;
  vec3 n = cross(dB, dT);
  if (dot(n, up) < 0.0) n = -n;
  float nLen = length(n);
  normalWorld = nLen > 1e-6 ? (n / nLen) : up;
}
