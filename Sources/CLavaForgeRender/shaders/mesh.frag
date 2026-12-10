#version 450
#extension GL_GOOGLE_include_directive : require
#include "hdr_encode.glsl"
// Forward PBR (Cook-Torrance GGX) surface shader writing linear HDR.
// Tonemapping (AgX), bloom, and sRGB encoding run in the final composite pass.

const float PI = 3.14159265359;

struct Light {
  vec4 posKind;    // xyz = world position, w = float(kind: 0 dir, 1 point, 2 spot)
  vec4 dirRange;   // xyz = normalized direction, w = range (0 = infinite)
  vec4 colorInt;   // rgb = linear color, w = intensity
  vec4 spotRadius; // x = innerCos, y = outerCos, z = source radius
};

layout(std430, set = 0, binding = 1) readonly buffer Lights {
  uint lightCount;
  uint _pad0;
  uint _pad1;
  uint _pad2;
  vec4 shadowRanges;
  Light lights[];
};

layout(set = 0, binding = 2) uniform samplerCubeArray shadowCubes;

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  // x: LF_DEBUG_* flags (1 normals, 2 wireframe); y: 1 while drawing edges.
  vec4 debug;
} pc;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
layout(location = 2) in vec3 vWorld;
layout(location = 3) flat in vec4 vColor;
layout(location = 4) flat in vec4 vParams;
layout(location = 5) flat in vec4 vMaterial;
layout(location = 6) in vec2 vUv;
layout(location = 7) flat in vec4 vPbr;
layout(location = 0) out vec4 outColor;

vec3 toLinear(vec3 c) {
  return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
}

float hash31(vec3 p) {
  p = fract(p * vec3(0.1031, 0.1030, 0.0973));
  p += dot(p, p.yxz + 33.33);
  return fract((p.x + p.y) * p.z);
}

vec3 hash33(vec3 p) {
  p = fract(p * vec3(0.1031, 0.1030, 0.0973));
  p += dot(p, p.yxz + 33.33);
  return fract((p.xxy + p.yxx) * p.zyx);
}

float noise3D(vec3 p) {
  vec3 i = floor(p);
  vec3 f = fract(p);
  vec3 u = f * f * (3.0 - 2.0 * f);
  return mix(
    mix(mix(hash31(i + vec3(0, 0, 0)), hash31(i + vec3(1, 0, 0)), u.x),
        mix(hash31(i + vec3(0, 1, 0)), hash31(i + vec3(1, 1, 0)), u.x), u.y),
    mix(mix(hash31(i + vec3(0, 0, 1)), hash31(i + vec3(1, 0, 1)), u.x),
        mix(hash31(i + vec3(0, 1, 1)), hash31(i + vec3(1, 1, 1)), u.x), u.y),
    u.z
  );
}

// Sparse 3D trapped micro-bubbles inside molten wax (Worley-style pinpoints).
float microBubbles(vec3 p) {
  vec3 i = floor(p);
  vec3 f = fract(p);
  float minD = 1.0;
  float seed = 0.0;
  for (int z = -1; z <= 1; ++z) {
    for (int y = -1; y <= 1; ++y) {
      for (int x = -1; x <= 1; ++x) {
        vec3 cell = i + vec3(x, y, z);
        vec3 rnd = hash33(cell);
        vec3 diff = vec3(x, y, z) + rnd - f;
        float d = length(diff);
        if (d < minD) {
          minD = d;
          seed = rnd.x;
        }
      }
    }
  }
  // Only ~30% of cells contain a visible micro-bubble.
  float keep = step(0.70, seed);
  return keep * smoothstep(0.18, 0.04, minD);
}

// Subtle procedural 3D bump for molten wax normal perturbation.
vec3 waxBumpNormal(vec3 N, vec3 p) {
  float e = 0.025;
  float n0 = noise3D(p * 11.0) * 0.65 + noise3D(p * 26.0) * 0.35;
  float nx = noise3D((p + vec3(e, 0, 0)) * 11.0) * 0.65 + noise3D((p + vec3(e, 0, 0)) * 26.0) * 0.35;
  float ny = noise3D((p + vec3(0, e, 0)) * 11.0) * 0.65 + noise3D((p + vec3(0, e, 0)) * 26.0) * 0.35;
  float nz = noise3D((p + vec3(0, 0, e)) * 11.0) * 0.65 + noise3D((p + vec3(0, 0, e)) * 26.0) * 0.35;
  vec3 grad = (vec3(nx, ny, nz) - vec3(n0)) / e;
  // Project gradient onto tangent plane so it only tilts the normal.
  grad -= N * dot(grad, N);
  return normalize(N - grad * 0.014);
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

vec3 evalEnvironment(vec3 dir, float roughness) {
  vec3 floorCol = vec3(0.02, 0.02, 0.026);
  vec3 horizonCol = vec3(0.06, 0.065, 0.08);
  vec3 skyCol = vec3(0.15, 0.17, 0.21);
  float t = dir.y * 0.5 + 0.5;
  vec3 env = t < 0.5 ? mix(floorCol, horizonCol, t * 2.0)
                     : mix(horizonCol, skyCol, (t - 0.5) * 2.0);
  float strip = pow(max(dir.y, 0.0), mix(18.0, 2.0, roughness));
  return env + vec3(0.24, 0.26, 0.30) * strip * (1.0 - 0.5 * roughness);
}

void main() {
  // Debug views. Edges are dark over normals and light over the lit scene;
  // normals are the geometry's own, before the wax's bump noise.
  bool debugNormals = (uint(pc.debug.x) & 1u) != 0u;
  if (pc.debug.y > 0.5) {
    outColor = debugNormals ? vec4(0.0, 0.0, 0.0, 0.55) : vec4(hdrEncode(vec3(0.9, 0.95, 1.0)), 0.45);
    return;
  }
  if (debugNormals) {
    vec3 n = normalize(vNormal);
    if (!gl_FrontFacing) n = -n;
    outColor = vec4(hdrEncode(toLinear(n * 0.5 + 0.5)), 1.0);
    return;
  }
  vec3 albedo = toLinear(vColor.rgb);

  float checker = vParams.x;
  if (checker > 0.0) {
    vec2 cell = floor((vLocal.xz + 0.5) * checker);
    albedo *= mod(cell.x + cell.y, 2.0) < 0.5 ? 1.0 : 0.80;
  }

  vec3 N = normalize(vNormal);
  vec3 V = normalize(pc.eye.xyz - vWorld);
  bool isWax = vMaterial.x > 1.5;

  if (isWax) {
    N = waxBumpNormal(N, vLocal);
  }
  float NdotV = max(dot(N, V), 1e-4);

  float metallic = isWax ? 0.0 : clamp(vPbr.x, 0.0, 1.0);
  // Molten wax in liquid has a smooth, glossy interface (~0.13 roughness)
  // that catches sharp specular/refraction rings from the bulb underneath.
  float roughness = isWax ? 0.13 : clamp(vPbr.y, 0.04, 1.0);
  float alpha = roughness * roughness;
  vec3 F0 = mix(vec3(0.04), albedo, metallic);

  // Ambient IBL (scaled by pc.eye.w: 1.0 in Studio mode, ~0.04 in Scene mode).
  float ambientScale = max(pc.eye.w, 0.0);
  vec3 Fenv = F0 + (max(vec3(1.0 - roughness), F0) - F0) *
                   pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
  vec3 kD_env = (1.0 - Fenv) * (1.0 - metallic);
  vec3 irradiance = evalEnvironment(N, 1.0) * ambientScale;
  vec3 prefiltered = evalEnvironment(reflect(-V, N), roughness) * ambientScale;
  vec3 lit = kD_env * albedo * irradiance + Fenv * prefiltered * (isWax ? 0.25 : 0.65);

  // Direct lighting from all scene lights (directional, point, spot).
  vec3 waxSubsurface = vec3(0.0);
  vec3 waxCaustic = vec3(0.0);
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
      if (kind == 2) {
        float cosTheta = dot(-L, normalize(light.dirRange.xyz));
        float denom = max(light.spotRadius.x - light.spotRadius.y, 1e-4);
        attenuation *= clamp((cosTheta - light.spotRadius.y) / denom, 0.0, 1.0);
      }
    }

    vec3 radiance = light.colorInt.rgb * light.colorInt.w * attenuation;
    if (dot(radiance, radiance) < 1e-8) continue;

    float shadow = 1.0;
    int shadowSlot = int(floor(light.spotRadius.w + 0.5));
    if (kind == 1 && shadowSlot >= 0 && shadowSlot < 4) {
      shadow = samplePointShadow(vWorld, N, light.posKind.xyz,
                                 shadowRanges[shadowSlot], light.spotRadius.z,
                                 float(shadowSlot));
    }

    float specAlpha = clamp(alpha + light.spotRadius.z / max(2.0 * dist, 0.1),
                            0.0016, 1.0);
    vec3 H = normalize(V + L);
    float NdotL = max(dot(N, L), 0.0);
    float NdotH = max(dot(N, H), 0.0);
    float HdotV = max(dot(H, V), 0.0);

    if (NdotL > 0.0 && shadow > 0.0) {
      float D = D_GGX(NdotH, specAlpha);
      float G = G_Smith(NdotV, NdotL, roughness);
      vec3 F = F_Schlick(HdotV, F0);
      vec3 spec = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-5);
      vec3 kD = (1.0 - F) * (1.0 - metallic);
      lit += (kD * albedo / PI + spec) * radiance * NdotL * shadow;
    }

    // Molten wax optical transmission + glossy underside bulb caustic ring:
    // wax is translucent, so occlusion by lower blobs softens rather than
    // completely extinguishing the bulb glow.
    if (isWax && kind == 1) {
      float waxShadow = mix(0.28, 1.0, shadow);
      float facingBulb = clamp(dot(N, L), 0.0, 1.0);
      float wrap = clamp((dot(N, L) + 0.65) / 1.65, 0.0, 1.0);
      vec3 refr = refract(-V, N, 1.0 / 1.32);
      float refrAlign = max(dot(normalize(refr), L), 0.0);
      float causticCore = pow(refrAlign, 10.0) * smoothstep(0.15, 0.65, facingBulb);
      float causticRing = smoothstep(0.50, 0.78, facingBulb) *
                          (1.0 - smoothstep(0.82, 0.98, facingBulb)) *
                          pow(1.0 - NdotV, 0.65);
      waxCaustic += radiance * (causticCore * 0.95 + causticRing * 1.15) * waxShadow;

      float backLit = pow(clamp(dot(V, -L + N * 0.35), 0.0, 1.0), 2.5);
      waxSubsurface += radiance * (0.42 * wrap + 0.55 * backLit) * waxShadow;
    }
  }

  // Emissive contribution (HDR-capable so bright emissives bloom).
  if (!isWax) {
    lit = mix(lit, albedo * 1.4, vParams.w);
  } else {
    float yNorm = clamp((vLocal.y - vMaterial.y) /
                        max(vMaterial.z - vMaterial.y, 1e-3), 0.0, 1.0);
    float heightHeat = 1.0 - yNorm;
    // How hot the wax is: its bones' glow (0 cold, 1 just off the plume;
    // LavaLampModel.glow), so a ball is yellow-orange when it lets go and
    // goes dark red as it hangs and cools. Height only a little: wax over
    // the bulb is lit by it, whatever its age.
    float heat = clamp(mix(heightHeat, vUv.x, 0.85), 0.0, 1.0);
    // True ray-marched optical thickness through the 3D wax field (from volume_cells.comp).
    float opticalDepth = max(vUv.y, 0.0);

    // Spectral Beer-Lambert transmittance through molten wax:
    // blue absorbs fastest, green moderately, red penetrates deepest.
    // Thin pinching necks (low opticalDepth) glow bright yellow-orange;
    // thick blob cores & blobs shadowed by lower wax deepen to rich ruby-red.
    vec3 sigma = vec3(1.15, 3.9, 10.5);
    vec3 beerLambert = exp(-sigma * opticalDepth);
    float thinness = exp(-opticalDepth * 2.6);

    // Subtle organic internal mottling & trapped micro-bubbles.
    float mottle = 0.90 + 0.20 * noise3D(vLocal * 7.5);
    float bubbles = microBubbles(vLocal * 22.0);

    vec3 deepRed = albedo * vec3(1.05, 0.26, 0.05);
    vec3 midOrange = mix(albedo, toLinear(vec3(1.0, 0.42, 0.04)), 0.55);
    vec3 hotYellow = toLinear(vec3(1.0, 0.94, 0.62));
    vec3 bulbWhite = toLinear(vec3(1.0, 0.99, 0.86));

    float rim = pow(1.0 - NdotV, 2.2);
    // Combine Beer-Lambert spectral absorption with thermal body colour.
    vec3 absorbedCol = mix(deepRed, hotYellow * beerLambert * 2.4, clamp(0.35 + 0.65 * thinness, 0.0, 1.0));
    vec3 bodyCol = mix(absorbedCol, midOrange, clamp(heat * 0.55 + rim * 0.35, 0.0, 1.0));
    bodyCol = mix(bodyCol, hotYellow, smoothstep(0.60, 0.96, heat) * (0.55 + 0.35 * thinness));
    bodyCol *= mottle;

    // Blinding incandescent bulb pool right at the bottom of the bottle.
    float bulbPool = exp(-yNorm * 6.8);
    vec3 baseGlow = mix(hotYellow, bulbWhite, smoothstep(0.35, 0.85, bulbPool)) *
                    (4.8 * bulbPool);

    // Translucent outer glow + Beer-Lambert volumetric SSS + underside caustic + micro-bubbles.
    vec3 selfGlow = bodyCol * (0.42 + 1.15 * heat + 0.65 * thinness)
                  + mix(midOrange, hotYellow, clamp(heat + 0.35 * thinness, 0.0, 1.0)) * rim * (0.40 + 0.85 * heat)
                  + baseGlow;
    vec3 sss = mix(bodyCol, hotYellow, 0.45) * beerLambert * waxSubsurface * (0.65 + 0.85 * heat);
    vec3 causticCol = mix(hotYellow, bulbWhite, 0.55) * waxCaustic * (0.55 + 0.75 * heightHeat);
    vec3 bubbleCol = mix(hotYellow, bulbWhite, bulbPool) * bubbles * (0.30 + 1.3 * heightHeat) * (0.45 + 0.55 * thinness);

    // The wax glows because its bulb lights it: a dimmer bulb, dimmer wax
    // (vMaterial.w, the bulb relative to the one this was tuned under).
    float bulbScale = max(vMaterial.w, 0.0);
    lit = mix(lit, selfGlow * bulbScale, vParams.w) + sss + causticCol + bubbleCol * bulbScale;

    // Wax is glossy, and what it mirrors inside the lamp is mostly the
    // glowing pool under it and the dark liquid everywhere else: a bright
    // band along a ball's underside, where the surface turns down and its
    // Fresnel is strongest, as a real lamp's balls show. The room's
    // environment map is outside the bottle, so it is not what they see.
    vec3 R = reflect(-V, N);
    float seesPool = smoothstep(-0.2, -0.8, R.y);
    vec3 interior = mix(toLinear(vec3(0.22, 0.06, 0.03)) * 0.25,
                        mix(midOrange, hotYellow, 0.6) * 2.4, seesPool) * bulbScale;
    float waxFresnel = 0.04 + 0.96 * pow(1.0 - NdotV, 5.0);
    lit += interior * waxFresnel;
  }

  bool selected = vParams.y > 0.5;
  vec3 orange = toLinear(vec3(1.0, 0.62, 0.18));

  if (vParams.z > 0.5) {
    vec3 d = 0.5 - abs(vLocal);
    vec3 w = fwidth(vLocal) * 1.5;
    vec3 near = 1.0 - smoothstep(vec3(0.0), w, d);
    float edge = clamp(near.x * near.y + near.y * near.z + near.x * near.z, 0.0, 1.0);
    lit = mix(lit, selected ? orange : lit * 0.55, edge);
  }
  if (selected && !isWax) {
    float rim = pow(1.0 - NdotV, 2.5);
    lit += orange * rim * 1.2 + toLinear(vec3(0.10, 0.06, 0.0));
  }

  outColor = vec4(hdrEncode(lit), vColor.a);
}
