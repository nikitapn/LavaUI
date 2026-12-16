#version 450
#extension GL_GOOGLE_include_directive : require

// The ocean's surface: each pixel's view ray meets the sea sphere, which
// writes its own depth so the opaque terrain in front still hides it. The
// colour under the surface is the voxel terrain's, already tinted by the
// water (water.glsl), so the surface only adds what it reflects: sky by
// Fresnel and the sun's glint, blended premultiplied over the scene.

#include "lighting.glsl"
#include "water.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vDir;
layout(location = 0) out vec4 outColor;

// Travelling waves on the sphere's surface, each with a fixed 3D direction:
// their summed slope, which the caller projects onto the tangent plane.
// Each fades as a pixel grows to a third of its wavelength, as the
// terrain's noise does, so distant sea neither shimmers nor aliases.
vec3 waveSlope(vec3 q, float time, float footprint) {
  // Twelve trains from 42 down to 1 unit, each a little shorter than the
  // last and in its own direction: with fewer, the two or three a pixel
  // resolves read as parallel stripes over shallow ground.
  const vec4 waves[12] = vec4[12](
    // xyz direction (unit), w wavelength
    vec4(-0.420, -0.833,  0.360, 42.00),
    vec4(-0.951,  0.080, -0.299, 30.24),
    vec4( 0.156, -0.209,  0.965, 21.77),
    vec4( 0.692, -0.699,  0.179, 15.68),
    vec4( 0.714, -0.656,  0.245, 11.29),
    vec4( 0.671, -0.269, -0.691,  8.13),
    vec4( 0.384, -0.210, -0.899,  5.85),
    vec4( 0.672,  0.454, -0.584,  4.21),
    vec4( 0.194,  0.066,  0.979,  3.03),
    vec4(-0.817, -0.175,  0.550,  2.18),
    vec4( 0.523,  0.822,  0.227,  1.57),
    vec4( 0.812, -0.403,  0.422,  1.13)
  );

  vec3 g = vec3(0.0);
  for (int i = 0; i < 12; ++i) {
    float lambda = waves[i].w;
    float fade = 1.0 - smoothstep(lambda * 0.08, lambda * 0.3, footprint);
    if (fade <= 0.0) continue;
    vec3 dir = waves[i].xyz;
    float wavenumber = 6.2831853 / lambda;
    float speed = sqrt(9.81 / wavenumber); // deep water
    float phase = wavenumber * (dot(dir, q) - speed * time);
    // Steepness 0.045 each (amplitude times wavenumber), so long and short
    // waves tilt the surface alike: the slope of A sin(phase) is A k cos(phase).
    g += dir * (0.045 * cos(phase) * fade);
  }
  return g;
}

void main() {
  if (!oceanOn()) discard;
  vec3 d = normalize(vDir);
  vec3 center = oceanSphere.xyz;
  float radius = oceanSphere.w;
  float height = oceanParams.x;  // the eye's height above the sea, exact
  vec3 oc = pc.eye.xyz - center;
  float b = dot(oc, d);
  // |oc|^2 - r^2, without subtracting two numbers of 10^8.
  float c = height * (height + 2.0 * radius);
  float disc = b * b - c;
  if (disc < 0.0) discard;
  float s = sqrt(disc);
  bool below = height < 0.0;
  float t;
  if (below) {
    t = -b + s;
  } else {
    if (b >= 0.0) discard;
    t = c / (-b + s); // the near root, stable for a small `c`
  }
  vec3 hit = pc.eye.xyz + d * t;
  vec4 clip = pc.viewProj * vec4(hit, 1.0);
  float depth = clip.z / clip.w;
  if (clip.w <= 0.0 || depth < 0.0 || depth > 1.0) discard;
  // Three steps of the 32-bit depth buffer toward the eye (2^-24 each near
  // 1.0). Ground a few decimetres under the sea quantizes to the same depth
  // as the surface (0.2 m per step at 600 m, as near = 0.1 leaves it) and
  // would z-fight it; the steps grow with distance as that error does.
  gl_FragDepth = max(depth - 3.0 / 16777216.0, 0.0);

  vec3 q = hit - center;
  // The sea sphere only over the sea's cells of the water map: a hole in a
  // mountain crosses sea level in open air, and lakes stand at their own
  // levels (not drawn here yet).
  if (abs(waterLevelAt(oceanLocalDir(q)) - oceanMap.z) > 1e-3) discard;
  vec3 up = normalize(q);
  float footprint = max(length(dFdx(hit)), length(dFdy(hit)));
  vec3 slope = waveSlope(q, oceanParams.y, footprint);
  slope -= up * dot(slope, up);
  vec3 N = normalize(up - slope);
  vec3 V = -d;
  if (below) N = -N;

  float ambientScale = max(pc.eye.w, 0.0);
  float NdotV = max(dot(N, V), 1e-4);
  if (below) {
    // From under the surface: past the critical angle the water mirrors
    // itself, so most of what is seen is its own colour.
    float tir = smoothstep(0.62, 0.70, 1.0 - NdotV);
    vec3 col = oceanInscatter(-up, ambientScale) * (0.6 + 0.4 * tir);
    outColor = vec4(hdrEncode(col) * 0.85, 0.85);
    return;
  }

  float fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);
  vec3 R = reflect(d, N);
  // A wave can tilt the reflection under the horizon; the sky is what a
  // real sea mirrors there.
  if (dot(R, up) < 0.0) R = reflect(R, up);
  vec3 col = evalEnvironment(R, 0.05) * ambientScale * fresnel;

  const float roughness = 0.08;
  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    int kind;
    vec3 L;
    float dist;
    vec3 radiance;
    if (!evalLightVectors(lights[i], hit, kind, L, dist, radiance)) continue;
    float NdotL = max(dot(N, L), 0.0);
    col += evalDirectPBR(vec3(0.0), N, V, L, dist, lights[i].spotRadius.z, NdotV, NdotL,
                         0.0, roughness, roughness * roughness, vec3(0.02), radiance, 1.0, 1.0);
  }

  // Premultiplied: the water's own light adds, the scene shows through
  // what the surface does not reflect.
  outColor = vec4(hdrEncode(col), fresnel);
}
