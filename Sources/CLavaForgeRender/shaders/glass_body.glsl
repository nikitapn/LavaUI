// Glass bottle full of liquid, operating in linear HDR — the body of
// glass.frag and, with RAY_TRACED, of glass_rt.frag:
// - Refracts the HDR opaque scene (wax blobs), seen through the liquid
// - Lights the liquid itself: the bulb's light scattered toward the eye
//   along the refracted ray (`liquidGlow`), which is most of what a lava
//   lamp looks like — a column glowing from the bottom up. With RAY_TRACED
//   the wax shadows that glow and the march stops at the first wax it meets.
// - Adds soft internal back-wall reflection of the glowing blobs
// - Pipes warm bulb light up the grazing glass walls (internal reflection rim)
// - Adds sparse liquid micro-sparkles and crisp GGX highlights from all lights

#extension GL_EXT_nonuniform_qualifier : require
#include "hdr_encode.glsl"
#include "material.glsl"

layout(set = 2, binding = 0) uniform sampler2D textures[];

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
  Light lights[];
};
#endif

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
} pc;

layout(set = 1, binding = 0) uniform sampler2D scene;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
layout(location = 2) in vec3 vWorld;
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

const int kGlowSteps = 14;

// The liquid between this point of the glass and whatever is behind it:
// returns the light it scatters toward the eye, and in `transmittance` how
// much of what is behind still gets through.
//
// The bottle is a lathe about its local Y, so at this height it is a circle
// of the radius this point is at; the path is that circle's chord along the
// refracted ray. `glow` (the bottle's emissive) is how cloudy the liquid is,
// and `tint` its colour — what it scatters, and the light it lets through.
vec3 liquidGlow(vec3 entry, vec3 dir, vec3 n, vec3 tint, float glow,
                out vec3 transmittance) {
  transmittance = vec3(1.0);
  vec3 radial = vec3(n.x, 0.0, n.z);
  // The flat top and bottom of the bottle: no wall to cross from here.
  if (dot(radial, radial) < 0.04 || glow <= 0.0) return vec3(0.0);
  radial = normalize(radial);
  // World units per local unit, for a lamp scaled as a whole.
  float scale = (length(dFdx(vWorld)) + length(dFdy(vWorld))) /
                max(length(dFdx(vLocal)) + length(dFdy(vLocal)), 1e-6);
  float r = length(vLocal.xz) * scale;
  vec3 axis = entry - radial * r;
  vec2 o = (entry - axis).xz;
  vec2 dh = dir.xz;
  float a = dot(dh, dh);
  float b = 2.0 * dot(o, dh);
  float c = dot(o, o) - r * r;
  float disc = b * b - 4.0 * a * c;
  float pathLength = a > 1e-5 && disc > 0.0 ? (-b + sqrt(disc)) / (2.0 * a) : r;
  pathLength = clamp(pathLength, 0.0, 2.2 * r);

#ifdef RAY_TRACED
  // Stop at the first wax on the way: the glow behind a blob is hidden by it.
  {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsNoneEXT, kMaskWax,
                          entry, 0.002, dir, max(pathLength, 0.003));
    while (rayQueryProceedEXT(rq)) {
      if (rayQueryGetIntersectionTypeEXT(rq, false) ==
          gl_RayQueryCandidateIntersectionTriangleEXT) {
        rayQueryConfirmIntersectionEXT(rq);
      }
    }
    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
      pathLength = min(pathLength, rayQueryGetIntersectionTEXT(rq, true));
    }
  }
#endif

  // Per world unit: scattering follows the cloudiness, and what is not the
  // liquid's colour is absorbed a little faster than its colour is.
  vec3 sigmaS = tint * (1.2 * glow);
  vec3 sigmaT = sigmaS + (vec3(1.0) - tint) * (6.0 * glow) + 0.05;
  float dt = pathLength / float(kGlowSteps);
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
      // Light travels from the bulb along -L; the eye looks back along -dir.
      float phase = phaseHG(dot(-L, -dir), 0.35);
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
  transmittance = exp(-sigmaT * pathLength);
  return glowSum;
}

vec3 environment(vec3 r) {
  if (envTexIndex >= 0) {
    vec3 n = normalize(r);
    vec2 uv = vec2(atan(n.z, n.x) / (2.0 * PI) + 0.5,
                   acos(clamp(n.y, -1.0, 1.0)) / PI);
    return textureLod(textures[nonuniformEXT(envTexIndex)], uv, 0.0).rgb;
  }
  vec3 room = mix(vec3(0.012, 0.012, 0.016), vec3(0.10, 0.11, 0.14), 0.5 + 0.5 * r.y);
  // Subtle vertical studio specular reflection along the curved glass bottle.
  float strip = pow(max(r.y, 0.0), 28.0);
  return room + vec3(0.45, 0.48, 0.54) * strip;
}

void main() {
  Material mat = materials[vMaterialIndex];
  vec3 n = normalize(vNormal);
  vec3 toEye = normalize(pc.eye.xyz - vWorld);
  vec3 incoming = -toEye;
  float cosine = max(dot(n, toEye), 0.0);

  // Screen-space refraction of the linear HDR opaque scene (wax blobs inside).
  float ior = max(mat.params.y, 1.0);
  float thicknessWorld = mat.params.z * vScale;
  vec3 bent = refract(incoming, n, 1.0 / ior);
  if (dot(bent, bent) < 1e-6) bent = incoming;
  vec4 clip = pc.viewProj * vec4(vWorld + bent * thicknessWorld, 1.0);
  vec2 uv = clamp(clip.xy / clip.w * 0.5 + 0.5, vec2(0.001), vec2(0.999));
  vec3 behind = hdrSample(scene, uv);

  // Soft internal reflection of the glowing wax off the back curved glass wall:
  // sample along a reflected offset inside the bottle for that subtle ghost halo.
  vec3 innerReflDir = normalize(reflect(incoming, -n));
  vec4 ghostClip = pc.viewProj * vec4(vWorld + innerReflDir * (thicknessWorld * 0.85), 1.0);
  vec2 ghostUv = clamp(ghostClip.xy / ghostClip.w * 0.5 + 0.5, vec2(0.001), vec2(0.999));
  vec3 ghost = hdrSample(scene, ghostUv);

  // What is behind, through the liquid, and the light the liquid itself
  // scatters on the way.
  vec3 tint = toLinear(mat.color.rgb);
  vec3 throughLiquid;
  vec3 glowing = liquidGlow(vWorld, bent, n, tint, mat.pbr.z, throughLiquid);
  vec3 transmitted = behind * throughLiquid + glowing + ghost * tint * 0.14;

  // Schlick Fresnel (glass F0 ~= 0.04). Scale room reflection by pc.eye.w
  // (1.0 in Studio mode, ~0.04 in dark Scene mode).
  float fresnel = 0.04 + 0.96 * pow(1.0 - cosine, 5.0);
  vec3 reflected = environment(reflect(incoming, n)) * max(pc.eye.w, 0.0);
  vec3 color = mix(transmitted, reflected, fresnel);

  // Crisp glowing rim where bulb light pipes up the glass wall by total
  // internal reflection (the bright orange-gold left/right glass edges).
  float wallRim = pow(1.0 - cosine, 3.6);
  // Sparse round micro-specks suspended in the liquid.
  float speck = liquidSpeck(vLocal * 42.0);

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

    // Crisp GGX specular reflection on the glass surface.
    vec3 H = normalize(toEye + L);
    float NdotH = max(dot(n, H), 0.0);
    float NdotL = max(dot(n, L), 0.0);
    if (NdotL > 0.0) {
      float alpha = clamp(0.045 * 0.045 + light.spotRadius.z / max(2.0 * dist, 0.1),
                          0.0016, 0.4);
      float spec = D_GGX(NdotH, alpha) * (0.04 + 0.96 * pow(1.0 - max(dot(H, toEye), 0.0), 5.0));
      color += radiance * spec * 0.22 * NdotL;
    }

    if (kind == 1) {
      // Warm glass-wall light piping and lit specks; the liquid's own
      // scatter is `liquidGlow`.
      vec3 warmWall = mix(radiance, radiance * vec3(1.15, 0.48, 0.16), 0.55);
      color += warmWall * wallRim * 0.42;
      color += radiance * speck * 0.16;
    }
  }

  if ((vFlags & kInstanceSelected) != 0u) {
    float rim = pow(1.0 - cosine, 2.5);
    color += toLinear(vec3(1.0, 0.62, 0.18)) * rim * 1.2;
  }

  outColor = vec4(hdrEncode(color), 1.0);
}
