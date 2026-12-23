// Glass bottle full of clear dyed liquid, operating in linear HDR — the body
// of glass.frag and, with RAY_TRACED, of glass_rt.frag:
// - Computes the refracted ray's chord through the curved bottle (and exact
//   wax-hit depth on RAY_TRACED) so cylindrical lens magnification stays inside
//   the bottle with subtle chromatic dispersion at grazing edges.
// - Applies spectrally rich Beer-Lambert absorption and restrained forward-
//   scattered bulb glow (`liquidGlow`) so the liquid reads as clear dyed fluid
//   rather than milky fog.
// - Adds crisp outer Fresnel reflections (HDRI or vertical studio strips),
//   sharp GGX light highlights, a thin liquid-tinted TIR glass rim, and sparse
//   pinpoint liquid sparkles.

#extension GL_EXT_nonuniform_qualifier : require
#include "hdr_encode.glsl"
#include "material.glsl"

layout(set = 2, binding = 0) uniform sampler2D textures[];
layout(set = 2, binding = 1) uniform samplerCube skyboxCube;

#ifdef RAY_TRACED
#include "rt_shadow.glsl"
#else
const float PI = 3.14159265359;

struct Light {
  vec4 posKind;
  vec4 dirRange;
  vec4 colorInt;
  vec4 spotRadius;
};

// As renderer.cpp's GpuLightsBuffer lays it out — shadowRanges included,
// which this declaration once left out, reading every light a vec4 early.
layout(std430, set = 0, binding = 1) readonly buffer Lights {
  uint lightCount;
  uint frameIndex;
  int envTexIndex;
  float envMaxLod;
  vec4 shadowRanges;
  // The planet ocean (lf_renderer_set_ocean). oceanSphere: centre in this
  // frame's world space, sea radius. oceanParams: the eye's height above
  // the sea (taken in double on the CPU: a float sphere test at 10 km loses
  // metres), seconds, 1 when there is an ocean, clarity. oceanColor: rgb.
  vec4 oceanSphere;
  vec4 oceanParams;
  vec4 oceanColor;
  // The planet's water map (lf_cms_water_atlas): bindless texture, cells
  // per face edge (0: none, everything below sea level is wet), sea level
  // above the datum, world units per planet unit. oceanLocal: rows of the
  // world-to-planet rotation.
  vec4 oceanMap;
  vec4 oceanLocal[3];
  // x: how far the water has changed to the map's settled layer, eased, 0 to
  // 1; below 1 the map has a second layer, where it started. y: the first
  // row of the map's bed layer, 0 for none (water.glsl's waterDepthAt).
  vec4 oceanFlow;
  // The planet's volumetric water (water.glsl's floodAt). floodOrigin: its
  // grid's low corner in planet space, metres per cell (0: none).
  // floodCells: cells along x, y, z, bindless texture. floodEye: the eye in
  // planet space, z slices per texture row.
  vec4 floodOrigin;
  vec4 floodCells;
  vec4 floodEye;
#include "sky_fields.glsl"
  Light lights[];
};
#endif

#include "sky.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
} pc;

layout(set = 1, binding = 0) uniform sampler2D scene;

// Centroid interpolation prevents MSAA silhouette normal/position extrapolation
// without paying for 4x per-sample ray marching.
layout(location = 0) centroid in vec3 vNormal;
layout(location = 1) centroid in vec3 vLocal;
layout(location = 2) centroid in vec3 vWorld;
layout(location = 3) in vec2 vUv;
layout(location = 4) flat in uint vMaterialIndex;
layout(location = 5) flat in uint vFlags;
layout(location = 6) flat in float vScale;
layout(location = 7) flat in vec4 vWaxParams;
layout(location = 0) out vec4 outColor;

vec3 toLinear(vec3 c) {
  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

float hash31(vec3 p) {
  p = fract(p * vec3(0.1031, 0.1030, 0.0973));
  p += dot(p, p.yxz + 33.33);
  return fract((p.x + p.y) * p.z);
}

// Sparse round micro-specks suspended in the liquid (jittered point inside
// each cell, never touching cell walls so there are no square voxel edges).
float liquidSpeck(vec3 p) {
  vec3 cell = floor(p);
  vec3 f = fract(p);
  vec3 rnd = vec3(hash31(cell), hash31(cell + 17.3), hash31(cell + 31.7));
  vec3 center = 0.25 + 0.5 * rnd;
  float keep = step(0.978, hash31(cell + 53.1));
  float d = length(f - center);
  return keep * smoothstep(0.12, 0.02, d);
}

float D_GGX(float NdotH, float alpha) {
  float a2 = alpha * alpha;
  float d = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
  return a2 / max(PI * d * d, 1e-6);
}

// Henyey-Greenstein: how much of the light travelling along one direction
// scatters into another `cosTheta` away. g > 0 favours going on forward,
// as small particles in a liquid do — the glow is brightest looking toward
// the bulb.
float phaseHG(float cosTheta, float g) {
  float g2 = g * g;
  return (1.0 - g2) / (4.0 * PI * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5));
}

// Light from point light `light` reaching `p`, before any occluder.
vec3 pointRadiance(Light light, vec3 p, out vec3 L, out float dist) {
  vec3 toLight = light.posKind.xyz - p;
  float d2 = dot(toLight, toLight);
  dist = sqrt(max(d2, 1e-6));
  L = toLight / dist;
  float radius = max(light.spotRadius.z, 0.05);
  float attenuation = 1.0 / (d2 + radius * radius);
  float range = light.dirRange.w;
  if (range > 0.0) {
    float ratio = clamp(dist / range, 0.0, 1.0);
    float window = 1.0 - ratio * ratio * ratio * ratio;
    attenuation *= max(window * window, 0.0);
  }
  return light.colorInt.rgb * light.colorInt.w * attenuation;
}

const int kGlowSteps = 7;

// Chord length of ray `dir` starting at bottle wall `entry` (normal `n`)
// through the horizontal cross-section circle of this lathe at `entry.y`.
// Returns false on flat top/bottom caps where there is no curved wall to cross.
bool bottleChord(vec3 entry, vec3 dir, vec3 n, out float radius, out float pathLength) {
  radius = 0.0;
  pathLength = 0.0;
  vec3 radial = vec3(n.x, 0.0, n.z);
  if (dot(radial, radial) < 0.04) return false;
  radial = normalize(radial);
  // Use the instance's exact uniform scale instead of dFdx/dFdy ratios, which
  // become noisy on 2x2 helper quads straddling the bottle silhouette.
  radius = length(vLocal.xz) * max(vScale, 1e-4);
  vec3 axis = entry - radial * radius;
  vec2 o = (entry - axis).xz;
  vec2 dh = dir.xz;
  float a = dot(dh, dh);
  float b = 2.0 * dot(o, dh);
  float c = dot(o, o) - radius * radius;
  float disc = b * b - 4.0 * a * c;
  pathLength = a > 1e-5 && disc > 0.0 ? (-b + sqrt(disc)) / (2.0 * a) : radius;
  pathLength = clamp(pathLength, 0.0, 2.2 * radius);
  return true;
}

// The liquid between this point of the glass and whatever is behind it:
// returns the light it scatters toward the eye, and in `transmittance` how
// much of what is behind still gets through.
vec3 liquidGlow(vec3 entry, vec3 dir, float r, float marchDist, bool hasWall,
                vec3 tint, float glow, out vec3 transmittance) {
  transmittance = vec3(1.0);
  if (!hasWall) return vec3(0.0);

  // Clear dyed liquid: strong spectral Beer-Lambert absorption of the
  // complementary channels gives deep jewel-toned glass/fluid colour even when
  // `glow` (cloudiness) is low, while keeping scattering restrained so the
  // liquid stays crystal-clear rather than milky.
  float absorptionScale = max(glow, 0.35);
  vec3 sigmaS = tint * (0.42 * max(glow, 0.0));
  vec3 sigmaA = (vec3(1.0) - tint) * (4.8 * absorptionScale) + vec3(0.05);
  vec3 sigmaT = sigmaS + sigmaA;
  transmittance = exp(-sigmaT * marchDist);
  if (glow <= 0.0 || marchDist <= 1e-4) return vec3(0.0);

  float dt = marchDist / float(kGlowSteps);
  // A per-pixel offset along the ray, so the steps do not band.
  ivec2 q = ivec2(gl_FragCoord.xy) & 3;
  const float kOrder[16] = float[16](0., 8., 2., 10., 12., 4., 14., 6., 3., 11., 1., 9., 15., 7., 13., 5.);
  float jitter = (kOrder[q.y * 4 + q.x] + 0.5) / 16.0;

  // Which light is the bulb: the one brightest here. Only it is traced.
  uint count = min(lightCount, 8u);
  uint bulb = 0u;
  float brightest = -1.0;
  for (uint i = 0u; i < count; ++i) {
    if (int(lights[i].posKind.w + 0.5) == 0) continue;
    vec3 L;
    float d;
    vec3 rad = pointRadiance(lights[i], entry, L, d);
    float lum = dot(rad, vec3(0.2126, 0.7152, 0.0722));
    if (lum > brightest) {
      brightest = lum;
      bulb = i;
    }
  }

  vec3 glowSum = vec3(0.0);
  for (int s = 0; s < kGlowSteps; ++s) {
    float t = (float(s) + jitter) * dt;
    vec3 p = entry + dir * t;
    vec3 viewT = exp(-sigmaT * t);
    for (uint i = 0u; i < count; ++i) {
      if (int(lights[i].posKind.w + 0.5) == 0) continue;
      vec3 L;
      float d;
      vec3 rad = pointRadiance(lights[i], p, L, d);
      // Forward-peaked scattering (g = 0.55) concentrates the glow near the
      // bulb at the base while keeping the upper liquid clear and high-contrast.
      float phase = phaseHG(dot(-L, -dir), 0.55);
      vec3 toHere = exp(-sigmaT * min(d, 2.0 * r));
      float visible = 1.0;
#ifdef RAY_TRACED
      if (i == bulb) {
        visible = traceShadowRay(p, L, max(d - 0.01, 0.003),
                                 kMaskOccluders);
      }
#endif
      glowSum += viewT * sigmaS * phase * rad * toHere * visible * dt;
    }
  }
  return glowSum;
}

vec3 environment(vec3 r) {
  if (skyOn()) return skyEnvironment(pc.eye.xyz - skyFrame.xyz, normalize(r), 0.1);
  if (envTexIndex == -2) {
    return textureLod(skyboxCube, normalize(r), 0.0).rgb;
  }
  if (envTexIndex >= 0) {
    vec3 n = normalize(r);
    vec2 uv = vec2(atan(n.z, n.x) / (2.0 * PI) + 0.5,
                   acos(clamp(n.y, -1.0, 1.0)) / PI);
    return textureLod(textures[nonuniformEXT(envTexIndex)], uv, 0.0).rgb;
  }
  // Procedural dark-room reflection with two crisp vertical softbox strips so
  // curved glass bottles show sharp specular streaks even without an HDRI.
  vec3 room = mix(vec3(0.010, 0.012, 0.018), vec3(0.07, 0.08, 0.11), 0.5 + 0.5 * r.y);
  float az = atan(r.z, r.x);
  // Narrow vertical reflection streaks along the curved bottle wall.
  float strip1 = exp(-pow((az - 0.85) * 8.5, 2.0)) * smoothstep(-0.55, 0.25, r.y);
  float strip2 = exp(-pow((az + 2.15) * 6.5, 2.0)) * smoothstep(-0.45, 0.35, r.y);
  float overhead = pow(max(r.y, 0.0), 36.0);
  return room
       + vec3(0.85, 0.90, 0.98) * strip1 * 0.85
       + vec3(0.55, 0.60, 0.72) * strip2 * 0.40
       + vec3(0.50, 0.54, 0.62) * overhead * 0.45;
}

vec2 projectUv(vec3 worldPos) {
  vec4 clip = pc.viewProj * vec4(worldPos, 1.0);
  return clamp(clip.xy / max(clip.w, 1e-4) * 0.5 + 0.5, vec2(0.001), vec2(0.999));
}

void main() {
  Material mat = materials[vMaterialIndex];
  vec3 n = normalize(vNormal);
  vec3 toEye = normalize(pc.eye.xyz - vWorld);
  vec3 incoming = -toEye;
  float cosine = max(dot(n, toEye), 0.0);

  // Refract the view ray into the liquid-filled glass bottle.
  float ior = max(mat.params.y, 1.0);
  float thicknessWorld = mat.params.z * vScale;
  vec3 bent = refract(incoming, n, 1.0 / ior);
  if (dot(bent, bent) < 1e-6) bent = incoming;

  // Bottle chord along the refracted ray; on RAY_TRACED we also find the exact
  // distance to the first wax surface so refraction magnifies blobs cleanly
  // without overshooting the far bottle wall into the background.
  float bottleR = 0.0;
  float chordLen = 0.0;
  bool hasWall = bottleChord(vWorld, bent, n, bottleR, chordLen);
  float marchDist = chordLen;
  bool hitWax = false;
#ifdef RAY_TRACED
  if (hasWall && chordLen > 0.003) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsNoneEXT, kMaskWax,
                          vWorld, 0.002, bent, chordLen);
    while (rayQueryProceedEXT(rq)) {
      if (rayQueryGetIntersectionTypeEXT(rq, false) ==
          gl_RayQueryCandidateIntersectionTriangleEXT) {
        rayQueryConfirmIntersectionEXT(rq);
      }
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
      marchDist = min(marchDist, rayQueryGetIntersectionTEXT(rq, true));
      hitWax = true;
    }
  }
#endif

  // Cylindrical lens refraction distance: stop at the wax surface when hit, or
  // stay safely inside the bottle chord so grazing rays never pull background
  // pixels across the silhouette.
  float refractDist = hasWall
    ? (hitWax ? min(marchDist, chordLen * 0.85)
              : min(thicknessWorld, chordLen * 0.65))
    : thicknessWorld;

  // Subtle chromatic dispersion near grazing glass curvature (glass Abbe ~55).
  float disp = 0.018 * (1.0 - cosine);
  vec3 bentR = refract(incoming, n, 1.0 / max(ior - disp, 1.01));
  vec3 bentB = refract(incoming, n, 1.0 / (ior + disp));
  if (dot(bentR, bentR) < 1e-6) bentR = bent;
  if (dot(bentB, bentB) < 1e-6) bentB = bent;

  vec2 uvR = projectUv(vWorld + bentR * refractDist);
  vec2 uvG = projectUv(vWorld + bent  * refractDist);
  vec2 uvB = projectUv(vWorld + bentB * refractDist);
  vec3 behind = vec3(
    hdrSample(scene, uvR).r,
    hdrSample(scene, uvG).g,
    hdrSample(scene, uvB).b
  );

  // What is behind, through the clear dyed liquid, and the light the liquid
  // itself scatters near the bulb.
  vec3 tint = toLinear(mat.color.rgb);
  vec3 throughLiquid;
  vec3 glowing = liquidGlow(vWorld, bent, bottleR, marchDist, hasWall,
                            tint, mat.pbr.z, throughLiquid);
  vec3 transmitted = behind * throughLiquid + glowing;

  // Schlick Fresnel (glass F0 ~= 0.04). Keep a minimum reflection floor even in
  // dark Scene mode so smooth outer glass always catches crisp room/strip
  // reflections, which is what makes the eye read the surface as glass.
  float fresnel = 0.04 + 0.96 * pow(1.0 - cosine, 5.0);
  float envFloor = envTexIndex >= 0 ? 0.22 : 0.30;
  vec3 reflected = environment(reflect(incoming, n)) * max(pc.eye.w, envFloor);
  vec3 color = mix(transmitted, reflected, fresnel);

  // Geometric normal curvature across this pixel for specular / rim AA.
  float normalCurv = clamp(length(fwidth(n)), 0.0, 1.0);

  // Thin, sharp glass-wall total-internal-reflection edge tinted by the liquid,
  // slightly softened where normal curvature per pixel is high so the grazing
  // rim stays smooth instead of breaking into stair-stepped dots.
  float edgeExp = mix(9.0, 5.5, clamp(normalCurv * 2.5, 0.0, 1.0));
  float glassEdge = pow(1.0 - cosine, edgeExp) * smoothstep(0.0, 0.035, cosine);
  vec3 edgeTint = mix(tint, vec3(1.0), 0.30);
  // Sparse pinpoint micro-specks suspended in the liquid.
  float speck = liquidSpeck(vLocal * 46.0);

  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    Light light = lights[i];
    int kind = int(light.posKind.w + 0.5);
    vec3 L;
    float attenuation = 1.0;
    float dist = 1e6;
    if (kind == 0) {
      L = normalize(-light.dirRange.xyz);
    } else {
      vec3 toLight = light.posKind.xyz - vWorld;
      float d2 = dot(toLight, toLight);
      dist = sqrt(max(d2, 1e-6));
      L = toLight / dist;
      float radius = max(light.spotRadius.z, 0.05);
      attenuation = 1.0 / (d2 + radius * radius);
      float range = light.dirRange.w;
      if (range > 0.0) {
        float ratio = clamp(dist / range, 0.0, 1.0);
        float window = 1.0 - ratio * ratio * ratio * ratio;
        attenuation *= max(window * window, 0.0);
      }
    }
    vec3 radiance = light.colorInt.rgb * light.colorInt.w * attenuation;
    if (dot(radiance, radiance) < 1e-8) continue;

    // Sharp GGX specular highlight on the smooth outer glass surface (picks up
    // room lights and neighboring lava lamps cleanly).
    vec3 H = normalize(toEye + L);
    float NdotH = max(dot(n, H), 0.0);
    float NdotL = max(dot(n, L), 0.0);
    if (NdotL > 0.0) {
      float geomAlpha = normalCurv * 0.35;
      float alpha = clamp(0.025 * 0.025 + geomAlpha * geomAlpha +
                            light.spotRadius.z / max(2.8 * dist, 0.12),
                          0.0006, 0.30);
      float spec = D_GGX(NdotH, alpha) * (0.04 + 0.96 * pow(1.0 - max(dot(H, toEye), 0.0), 5.0));
      color += radiance * spec * 0.45 * NdotL;
    }

    if (kind == 1) {
      // Crisp thin TIR light-piping along the glass wall edge + pinpoint specks.
      color += radiance * edgeTint * glassEdge * 0.15;
      color += radiance * speck * 0.14;
    }
  }

  if ((vFlags & kInstanceSelected) != 0u) {
    float rim = pow(1.0 - cosine, 2.5);
    color += toLinear(vec3(1.0, 0.62, 0.18)) * rim * 1.2;
  }

  outColor = vec4(hdrEncode(color), 1.0);
}
