#version 460
#extension GL_EXT_ray_query : require
#extension GL_GOOGLE_include_directive : require
// Hardware ray-traced Forward PBR (Cook-Torrance GGX) surface shader writing linear HDR.
// Uses VK_KHR_ray_query on RT-capable GPUs (e.g. RTX 3060) for:
// - Physically soft area-light shadows for ALL Point, Spot, and Directional lights
// - 4-ray hardware Ray-Traced Ambient Occlusion (RTAO)


#include "rt_shadow.glsl"
#include "hdr_encode.glsl"

// The first kDenoisedLights lights' shadows, traced by shadow_rt.frag and
// accumulated over frames, for the surface `shadowPos` says was there.
layout(set = 0, binding = 4) uniform sampler2D denoisedShadow;
// xyz: world position the shadow pass saw at this pixel; w: its distance
// from the eye, 0 where it saw nothing it denoises.
layout(set = 0, binding = 5) uniform sampler2D shadowPos;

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

// Interleaved gradient noise (Jimenez) for low-discrepancy per-pixel ray jitter.
float ign(vec2 pixel) {
  return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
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
  float keep = step(0.70, seed);
  return keep * smoothstep(0.18, 0.04, minD);
}

vec3 waxBumpNormal(vec3 N, vec3 p) {
  float e = 0.025;
  float n0 = noise3D(p * 11.0) * 0.65 + noise3D(p * 26.0) * 0.35;
  float nx = noise3D((p + vec3(e, 0, 0)) * 11.0) * 0.65 + noise3D((p + vec3(e, 0, 0)) * 26.0) * 0.35;
  float ny = noise3D((p + vec3(0, e, 0)) * 11.0) * 0.65 + noise3D((p + vec3(0, e, 0)) * 26.0) * 0.35;
  float nz = noise3D((p + vec3(0, 0, e)) * 11.0) * 0.65 + noise3D((p + vec3(0, 0, e)) * 26.0) * 0.35;
  vec3 grad = (vec3(nx, ny, nz) - vec3(n0)) / e;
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
    //N = waxBumpNormal(N, vLocal);
  }
  float NdotV = max(dot(N, V), 1e-4);

  float metallic = isWax ? 0.0 : clamp(vPbr.x, 0.0, 1.0);
  // Wax in the liquid is glossy, as a lamp's balls are seen to be.
  float roughness = isWax ? 0.18 : clamp(vPbr.y, 0.04, 1.0);
  float alpha = roughness * roughness;
  vec3 F0 = mix(vec3(0.04), albedo, metallic);

  float pixelSeed = ign(gl_FragCoord.xy);
  float shadowSeed = bayer4(gl_FragCoord.xy);

  // The denoised shadows are this fragment's only if the shadow pass saw this
  // surface here: not the wax (redrawn every frame, so its history would never
  // last), not see-through geometry drawn over it, and not the other side of
  // a silhouette that an MSAA edge sample landed on. Those trace inline.
  vec4 seen = texelFetch(shadowPos, ivec2(gl_FragCoord.xy), 0);
  bool useDenoised = !isWax && seen.w > 0.0 &&
                     distance(seen.xyz, vWorld) < 0.01 * seen.w + 0.002;
  vec4 denoised = useDenoised ? texelFetch(denoisedShadow, ivec2(gl_FragCoord.xy), 0)
                              : vec4(1.0);
  float ao = isWax ? 1.0 : traceAO(vWorld, N, pixelSeed);

  // Ambient IBL scaled by pc.eye.w (1.0 Studio, ~0.04 Scene) and hardware RTAO.
  float ambientScale = max(pc.eye.w, 0.0);
  vec3 Fenv = F0 + (max(vec3(1.0 - roughness), F0) - F0) *
                   pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
  vec3 kD_env = (1.0 - Fenv) * (1.0 - metallic);
  vec3 irradiance = evalEnvironment(N, 1.0) * ambientScale * ao;
  vec3 prefiltered = evalEnvironment(reflect(-V, N), roughness) * ambientScale * mix(0.4, 1.0, ao);
  vec3 lit = kD_env * albedo * irradiance + Fenv * prefiltered * (isWax ? 0.04 : 0.65);

  // Direct lighting with hardware ray-traced soft shadows for ALL lights.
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
    // Through any bottle between here and the light: a lava lamp's bulb
    // lights the room in its liquid's colour.
    radiance *= lightFilter(vWorld + N * 0.0025, L,
                            kind == 0 ? 80.0 : max(dist - 0.01, 0.005));

    float NdotL = max(dot(N, L), 0.0);
    float shadow = 1.0;
    if (useDenoised && i < kDenoisedLights) {
      shadow = denoised[i];
    } else if (NdotL > 0.0 || (isWax && kind == 1)) {
      // Nothing averages these, so they take more rays in a penumbra.
      shadow = traceSoftShadow(vWorld, N, L, dist, max(light.spotRadius.z, 0.05),
                               kind == 0, fract(shadowSeed + float(i) * 0.37), 28,
                               isWax ? kMaskSolid : kMaskOccluders);
    }

    float specAlpha = clamp(alpha + light.spotRadius.z / max(2.0 * dist, 0.1),
                            0.0016, 1.0);
    vec3 H = normalize(V + L);
    float NdotH = max(dot(N, H), 0.0);
    float HdotV = max(dot(H, V), 0.0);

    if (NdotL > 0.0 && shadow > 0.0) {
      float D = D_GGX(NdotH, specAlpha);
      float G = G_Smith(NdotV, NdotL, roughness);
      vec3 F = F_Schlick(HdotV, F0);
      vec3 spec = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-5);
      vec3 kD = (1.0 - F) * (1.0 - metallic);
      lit += (kD * albedo / PI + spec * (isWax ? 0.45 : 1.0)) * radiance * NdotL * shadow;
    }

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
    float opticalDepth = max(vUv.y, 0.0);

    vec3 sigma = vec3(1.15, 3.9, 10.5);
    vec3 beerLambert = exp(-sigma * opticalDepth);
    float thinness = exp(-opticalDepth * 2.6);

    float mottle = 0.90 + 0.20 * noise3D(vLocal * 7.5);
    float bubbles = microBubbles(vLocal * 22.0);

    vec3 deepRed = albedo * vec3(1.05, 0.26, 0.05);
    vec3 midOrange = mix(albedo, toLinear(vec3(1.0, 0.42, 0.04)), 0.55);
    vec3 hotYellow = toLinear(vec3(1.0, 0.94, 0.62));
    vec3 bulbWhite = toLinear(vec3(1.0, 0.99, 0.86));

    float rim = pow(1.0 - NdotV, 2.2);
    // Thick wax is deep red; only thin wax lets the bulb's orange through.
    vec3 absorbedCol = mix(deepRed, midOrange * beerLambert * 1.6, clamp(0.15 + 0.55 * thinness, 0.0, 1.0));
    vec3 bodyCol = mix(absorbedCol, midOrange, clamp(heat * 0.55 + rim * 0.35, 0.0, 1.0));
    bodyCol = mix(bodyCol, hotYellow, smoothstep(0.60, 0.96, heat) * (0.2 + 0.2 * thinness));
    bodyCol *= mottle;

    float bulbPool = exp(-yNorm * 6.8);
    vec3 baseGlow = mix(midOrange, hotYellow, smoothstep(0.35, 0.85, bulbPool)) *
                    (3.2 * bulbPool);

    // Saturated, not bright: AgX turns a bright orange into peach.
    vec3 selfGlow = bodyCol * (0.30 + 0.80 * heat + 0.45 * thinness)
                  + mix(deepRed, midOrange, heat) * rim * (0.30 + 0.50 * heat)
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
