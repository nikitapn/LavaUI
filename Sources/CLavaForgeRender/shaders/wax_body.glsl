// Molten wax surface shader (body of wax.frag and, with RAY_TRACED, wax_rt.frag).
// Shares PBR lighting and shadows with the standard mesh shader via lighting.glsl.

#include "lighting.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  // x: LF_DEBUG_* flags (1 normals, 2 wireframe); y: 1 while drawing edges.
  vec4 debug;
} pc;

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vLocal;
layout(location = 2) in vec3 vWorld;
layout(location = 3) in vec2 vUv;
layout(location = 4) flat in uint vMaterialIndex;
layout(location = 5) flat in uint vFlags;
layout(location = 6) flat in float vScale;
layout(location = 7) flat in vec4 vWaxParams;
layout(location = 0) out vec4 outColor;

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

void main() {
  gSkyAt = vWorld;
  if (handleDebugViews(vNormal, pc.debug, outColor)) return;

  Material mat = materials[vMaterialIndex];
  vec3 albedo = toLinear(mat.color.rgb);
  vec3 N = normalize(vNormal);
  vec3 V = normalize(pc.eye.xyz - vWorld);

#ifndef RAY_TRACED
  N = waxBumpNormal(N, vLocal);
  float roughness = 0.13;
  float envSpecScale = 0.25;
  float directSpecScale = 1.0;
#else
  float roughness = 0.18;
  float envSpecScale = 0.04;
  float directSpecScale = 0.45;
  float shadowSeed = bayer4(gl_FragCoord.xy);
#endif

  float NdotV = max(dot(N, V), 1e-4);
  float alpha = roughness * roughness;
  vec3 F0 = vec3(0.04);

  float ambientScale = max(pc.eye.w, 0.0);
  vec3 lit = evalAmbientIBL(albedo, N, V, NdotV, 0.0, roughness, F0,
                            ambientScale, 1.0, envSpecScale);

  vec3 waxSubsurface = vec3(0.0);
  vec3 waxCaustic = vec3(0.0);
  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    Light light = lights[i];
    int kind;
    vec3 L;
    float dist;
    vec3 radiance;
    if (!evalLightVectors(light, vWorld, kind, L, dist, radiance)) continue;

#ifdef RAY_TRACED
    radiance *= lightFilter(vWorld + N * 0.0025, L,
                            kind == 0 ? 80.0 : max(dist - 0.01, 0.005));
#endif

    float NdotL = max(dot(N, L), 0.0);
    float shadow = 1.0;
#ifdef RAY_TRACED
    if (NdotL > 0.0 || kind == 1) {
      shadow = traceSoftShadow(vWorld, N, L, dist, max(light.spotRadius.z, 0.05),
                               kind == 0, fract(shadowSeed + float(i) * 0.37), 28,
                               kMaskSolid);
    }
#else
    int shadowSlot = int(floor(light.spotRadius.w + 0.5));
    if (kind == 1 && shadowSlot >= 0 && shadowSlot < 4) {
      shadow = samplePointShadow(vWorld, N, light.posKind.xyz,
                                 shadowRanges[shadowSlot], light.spotRadius.z,
                                 float(shadowSlot));
    }
#endif

    lit += evalDirectPBR(albedo, N, V, L, dist, light.spotRadius.z,
                         NdotV, NdotL, 0.0, roughness, alpha, F0,
                         radiance, shadow, directSpecScale);

    // Molten wax optical transmission + glossy underside bulb caustic ring:
    // wax is translucent, so occlusion by lower blobs softens rather than
    // completely extinguishing the bulb glow.
    if (kind == 1) {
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

  float yNorm = clamp((vLocal.y - vWaxParams.x) /
                      max(vWaxParams.y - vWaxParams.x, 1e-3), 0.0, 1.0);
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
  float bulbPool = exp(-yNorm * 6.8);

#ifdef RAY_TRACED
  // Thick wax is deep red; only thin wax lets the bulb's orange through.
  vec3 absorbedCol = mix(deepRed, midOrange * beerLambert * 1.6,
                         clamp(0.15 + 0.55 * thinness, 0.0, 1.0));
  vec3 bodyCol = mix(absorbedCol, midOrange, clamp(heat * 0.55 + rim * 0.35, 0.0, 1.0));
  bodyCol = mix(bodyCol, hotYellow, smoothstep(0.60, 0.96, heat) * (0.2 + 0.2 * thinness));
  bodyCol *= mottle;

  vec3 baseGlow = mix(midOrange, hotYellow, smoothstep(0.35, 0.85, bulbPool)) *
                  (3.2 * bulbPool);
  // Saturated, not bright: AgX turns a bright orange into peach.
  vec3 selfGlow = bodyCol * (0.30 + 0.80 * heat + 0.45 * thinness)
                + mix(deepRed, midOrange, heat) * rim * (0.30 + 0.50 * heat)
                + baseGlow;
#else
  vec3 absorbedCol = mix(deepRed, hotYellow * beerLambert * 2.4,
                         clamp(0.35 + 0.65 * thinness, 0.0, 1.0));
  vec3 bodyCol = mix(absorbedCol, midOrange, clamp(heat * 0.55 + rim * 0.35, 0.0, 1.0));
  bodyCol = mix(bodyCol, hotYellow, smoothstep(0.60, 0.96, heat) * (0.55 + 0.35 * thinness));
  bodyCol *= mottle;

  vec3 baseGlow = mix(hotYellow, bulbWhite, smoothstep(0.35, 0.85, bulbPool)) *
                  (4.8 * bulbPool);
  vec3 selfGlow = bodyCol * (0.42 + 1.15 * heat + 0.65 * thinness)
                + mix(midOrange, hotYellow, clamp(heat + 0.35 * thinness, 0.0, 1.0)) * rim * (0.40 + 0.85 * heat)
                + baseGlow;
#endif

  vec3 sss = mix(bodyCol, hotYellow, 0.45) * beerLambert * waxSubsurface * (0.65 + 0.85 * heat);
  vec3 causticCol = mix(hotYellow, bulbWhite, 0.55) * waxCaustic * (0.55 + 0.75 * heightHeat);
  vec3 bubbleCol = mix(hotYellow, bulbWhite, bulbPool) * bubbles *
                   (0.30 + 1.3 * heightHeat) * (0.45 + 0.55 * thinness);

  // The wax glows because its bulb lights it: a dimmer bulb, dimmer wax
  // (vWaxParams.z, the bulb relative to the one this was tuned under).
  float bulbScale = max(vWaxParams.z, 0.0);
  lit = mix(lit, selfGlow * bulbScale, mat.pbr.z) + sss + causticCol + bubbleCol * bulbScale;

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

  outColor = vec4(hdrEncode(lit), mat.color.a);
}
