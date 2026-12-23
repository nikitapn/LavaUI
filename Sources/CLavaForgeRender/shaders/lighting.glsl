// Shared PBR lighting, environment IBL, shadows and debug-view helpers
// included by the standard mesh shaders (mesh.frag / mesh_rt.frag) and
// the wax shaders (wax.frag / wax_rt.frag).
//
// Define RAY_TRACED before including on RT GPUs (VK_KHR_ray_query).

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
  vec4 posKind;    // xyz = world position, w = float(kind: 0 dir, 1 point, 2 spot)
  vec4 dirRange;   // xyz = normalized direction, w = range (0 = infinite)
  vec4 colorInt;   // rgb = linear color, w = intensity
  vec4 spotRadius; // x = innerCos, y = outerCos, z = source radius, w = shadow slot
};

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
  // z: 1 for a flat volume's frame, up along its +y (water.glsl's oceanFlat).
  // w: the planet's gravity, m/s2, for the waves' speed.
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

layout(set = 0, binding = 2) uniform samplerCubeArray shadowCubes;
#endif

#include "sky.glsl"

// Whether a light is the sun or a moon of the sky (LFLight's position is 1
// along x): it sets, and the air colours it.
bool skyLit(Light light) { return skyOn() && light.posKind.w < 0.5 && light.posKind.x > 0.5; }

vec3 toLinear(vec3 c) {
  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

// Tangent-space normal perturbation from screen-space derivatives (Schüler),
// so any glTF mesh with UVs gets normal mapping even without vertex tangents.
vec3 applyNormalMap(vec3 N, vec3 worldPos, vec2 uv, int normalTex, float strength) {
  if (normalTex < 0 || strength <= 0.0) return N;
  vec3 dp1 = dFdx(worldPos);
  vec3 dp2 = dFdy(worldPos);
  vec2 duv1 = dFdx(uv);
  vec2 duv2 = dFdy(uv);
  vec3 dp2perp = cross(dp2, N);
  vec3 dp1perp = cross(N, dp1);
  vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
  vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
  float invmax = max(dot(T, T), dot(B, B));
  if (invmax <= 1e-12) return N;
  mat3 TBN = mat3(T * inversesqrt(invmax), B * inversesqrt(invmax), N);
  vec3 mapN = texture(textures[nonuniformEXT(normalTex)], uv).xyz * 2.0 - 1.0;
  mapN.xy *= strength;
  return normalize(TBN * mapN);
}

float D_GGX(float NdotH, float alpha) {
  float a2 = alpha * alpha;
  float d = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
  return a2 / max(PI * d * d, 1e-6);
}

float G_SchlickGGX(float NdotV, float k) {
  return NdotV / max(NdotV * (1.0 - k) + k, 1e-6);
}

float G_Smith(float NdotV, float NdotL, float roughness) {
  float r = roughness + 1.0;
  float k = (r * r) * 0.125;
  return G_SchlickGGX(NdotV, k) * G_SchlickGGX(NdotL, k);
}

vec3 F_Schlick(float cosTheta, vec3 F0) {
  return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec2 dirToEquirectUV(vec3 d) {
  vec3 n = normalize(d);
  return vec2(atan(n.z, n.x) / (2.0 * PI) + 0.5,
              acos(clamp(n.y, -1.0, 1.0)) / PI);
}

// Where the thing being lit is, in the world, for a sky whose light depends on
// it: every main sets it before it asks for light.
vec3 gSkyAt = vec3(0.0);

vec3 evalEnvironment(vec3 dir, float roughness) {
  if (skyOn()) return skyEnvironment(gSkyAt - skyFrame.xyz, normalize(dir), clamp(roughness, 0.0, 1.0));
  if (envTexIndex == -2) {
    float lod = clamp(roughness, 0.0, 1.0) * envMaxLod;
    return textureLod(skyboxCube, normalize(dir), lod).rgb;
  }
  if (envTexIndex >= 0) {
    float lod = clamp(roughness, 0.0, 1.0) * envMaxLod;
    return textureLod(textures[nonuniformEXT(envTexIndex)],
                      dirToEquirectUV(dir), lod).rgb;
  }
  vec3 floorCol = vec3(0.02, 0.02, 0.026);
  vec3 horizonCol = vec3(0.06, 0.065, 0.08);
  vec3 skyCol = vec3(0.15, 0.17, 0.21);
  float t = dir.y * 0.5 + 0.5;
  vec3 env = t < 0.5 ? mix(floorCol, horizonCol, t * 2.0)
                     : mix(horizonCol, skyCol, (t - 0.5) * 2.0);
  float strip = pow(max(dir.y, 0.0), mix(18.0, 2.0, roughness));
  return env + vec3(0.24, 0.26, 0.30) * strip * (1.0 - 0.5 * roughness);
}

// Ambient IBL scaled by ambientScale (pc.eye.w: 1.0 Studio, ~0.04 Scene) and AO.
vec3 evalAmbientIBL(vec3 albedo, vec3 N, vec3 V, float NdotV, float metallic,
                    float roughness, vec3 F0, float ambientScale, float ao,
                    float specScale) {
  vec3 Fenv = F0 + (max(vec3(1.0 - roughness), F0) - F0) *
                   pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
  vec3 kD_env = (1.0 - Fenv) * (1.0 - metallic);
  vec3 irradiance = evalEnvironment(N, 1.0) * ambientScale * ao;
  vec3 prefiltered = evalEnvironment(reflect(-V, N), roughness) * ambientScale *
                     mix(0.4, 1.0, ao);
  return kD_env * albedo * irradiance + Fenv * prefiltered * specScale;
}

// Evaluates direction, distance and attenuated radiance for one scene light.
// Returns false when the light's radiance at `worldPos` is negligible.
bool evalLightVectors(Light light, vec3 worldPos, out int kind, out vec3 L,
                      out float dist, out vec3 radiance) {
  kind = int(light.posKind.w + 0.5);
  float attenuation = 1.0;
  dist = 1e6;
  if (kind == 0) {
    L = normalize(-light.dirRange.xyz);
  } else {
    vec3 toLight = light.posKind.xyz - worldPos;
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
    if (kind == 2) {
      float cosTheta = dot(-L, normalize(light.dirRange.xyz));
      float denom = max(light.spotRadius.x - light.spotRadius.y, 1e-4);
      attenuation *= clamp((cosTheta - light.spotRadius.y) / denom, 0.0, 1.0);
    }
  }
  radiance = light.colorInt.rgb * light.colorInt.w * attenuation;
  if (skyLit(light)) radiance *= skySunlight(worldPos - skyFrame.xyz, L);
  return dot(radiance, radiance) >= 1e-8;
}

// Cook-Torrance GGX direct lighting contribution for one light.
vec3 evalDirectPBR(vec3 albedo, vec3 N, vec3 V, vec3 L, float dist,
                   float lightRadius, float NdotV, float NdotL,
                   float metallic, float roughness, float alpha, vec3 F0,
                   vec3 radiance, float shadow, float specScale) {
  if (NdotL <= 0.0 || shadow <= 0.0) return vec3(0.0);
  float specAlpha = clamp(alpha + lightRadius / max(2.0 * dist, 0.1), 0.0016, 1.0);
  vec3 H = normalize(V + L);
  float NdotH = max(dot(N, H), 0.0);
  float HdotV = max(dot(H, V), 0.0);
  float D = D_GGX(NdotH, specAlpha);
  float G = G_Smith(NdotV, NdotL, roughness);
  vec3 F = F_Schlick(HdotV, F0);
  vec3 spec = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-5);
  vec3 kD = (1.0 - F) * (1.0 - metallic);
  return (kD * albedo / PI + spec * specScale) * radiance * NdotL * shadow;
}

// Debug views shared by mesh and wax shaders. Edges are dark over normals and
// light over the lit scene; normals are the geometry's own, before bump noise.
bool handleDebugViews(vec3 rawNormal, vec4 debug, out vec4 result) {
  bool debugNormals = (uint(debug.x) & 1u) != 0u;
  if (debug.y > 0.5) {
    result = debugNormals ? vec4(0.0, 0.0, 0.0, 0.55)
                          : vec4(hdrEncode(vec3(0.9, 0.95, 1.0)), 0.45);
    return true;
  }
  if (debugNormals) {
    vec3 n = normalize(rawNormal);
    if (!gl_FrontFacing) n = -n;
    result = vec4(hdrEncode(toLinear(n * 0.5 + 0.5)), 1.0);
    return true;
  }
  result = vec4(0.0);
  return false;
}

#ifdef RAY_TRACED

// Interleaved gradient noise (Jimenez) for low-discrepancy per-pixel ray jitter.
float ign(vec2 pixel) {
  return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

// 8-ray short-range hardware Ray-Traced Ambient Occlusion (RTAO).
float traceAO(vec3 worldPos, vec3 N, float seed) {
  vec3 origin = worldPos + N * 0.003;
  vec3 T, B;
  makeBasis(N, T, B);
  const float kGoldenAngle = 2.39996323;
  float rot = seed * 6.2831853;
  float occ = 0.0;
  const int kSamples = 8;
  const float kRadius = 0.75;
  for (int s = 0; s < kSamples; ++s) {
    float u = (float(s) + 0.5) / float(kSamples);
    float phi = float(s) * kGoldenAngle + rot;
    float cosTheta = sqrt(1.0 - u * 0.85);
    float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));
    vec3 dir = normalize(T * (cos(phi) * sinTheta) + B * (sin(phi) * sinTheta) + N * cosTheta);
    occ += 1.0 - traceShadowRay(origin, dir, kRadius, kMaskOccluders);
  }
  return 1.0 - (occ / float(kSamples)) * 0.45;
}

#else

// 20-offset 3D PCF kernel for soft omnidirectional point-light shadows.
const vec3 kShadowOffsets[20] = vec3[](
  vec3( 1,  1,  1), vec3( 1, -1,  1), vec3(-1, -1,  1), vec3(-1,  1,  1),
  vec3( 1,  1, -1), vec3( 1, -1, -1), vec3(-1, -1, -1), vec3(-1,  1, -1),
  vec3( 1,  1,  0), vec3( 1, -1,  0), vec3(-1, -1,  0), vec3(-1,  1,  0),
  vec3( 1,  0,  1), vec3(-1,  0,  1), vec3( 1,  0, -1), vec3(-1,  0, -1),
  vec3( 0,  1,  1), vec3( 0, -1,  1), vec3( 0, -1, -1), vec3( 0,  1, -1)
);

float samplePointShadow(vec3 worldPos, vec3 N, vec3 lightPos, float range,
                        float lightRadius, float cubeSlot) {
  if (range <= 0.01) return 1.0;
  // Normal offset reduces self-shadowing acne on curved wax & metal surfaces.
  vec3 samplePos = worldPos + N * 0.025;
  vec3 toFrag = samplePos - lightPos;
  float dist = length(toFrag);
  if (dist >= range) return 1.0;
  float current = dist / range;
  float bias = 0.0055 + 0.007 * (1.0 - max(dot(N, -toFrag / max(dist, 1e-4)), 0.0));
  float diskRadius = clamp((0.015 + lightRadius * 0.12) * (dist / max(range, 1.0)) * 3.5,
                           0.008, 0.09);
  float litSum = 0.0;
  for (int s = 0; s < 20; ++s) {
    float closest = texture(shadowCubes, vec4(toFrag + kShadowOffsets[s] * diskRadius, cubeSlot)).r;
    litSum += (current - bias <= closest) ? 1.0 : 0.0;
  }
  return litSum / 20.0;
}

#endif
