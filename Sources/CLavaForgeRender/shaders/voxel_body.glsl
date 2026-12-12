// Triplanar voxel terrain shader (body of terrain.frag and terrain_rt.frag).
// Blends snow, alpine dirt, and stratified cliff rock using slope (N.y),
// noise-perturbed elevation, and crevice height-blending — with triplanar
// procedural micro-normals so vertical cliffs, overhangs, and CSG caves never
// stretch UVs.

#include "lighting.glsl"

#ifdef RAY_TRACED
layout(set = 0, binding = 4) uniform sampler2D denoisedShadow;
layout(set = 0, binding = 5) uniform sampler2D shadowPos;
#endif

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

vec2 hash22(vec2 p) {
  vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
  p3 += dot(p3, p3.yzx + 33.33);
  vec2 h = fract((p3.xx + p3.yz) * p3.zy);
  float a = h.x * 6.2831853;
  return vec2(cos(a), sin(a));
}

// 2D Gradient (Perlin) noise with quintic C2 fade, remapped to [0, 1].
// Unlike value noise, its derivative is non-zero and C2-continuous across
// lattice boundaries, so bump-mapped flat faces show zero grid creases.
float noise2(vec2 p) {
  vec2 i = floor(p);
  vec2 f = fract(p);
  vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);

  float a = dot(hash22(i + vec2(0.0, 0.0)), f - vec2(0.0, 0.0));
  float b = dot(hash22(i + vec2(1.0, 0.0)), f - vec2(1.0, 0.0));
  float c = dot(hash22(i + vec2(0.0, 1.0)), f - vec2(0.0, 1.0));
  float d = dot(hash22(i + vec2(1.0, 1.0)), f - vec2(1.0, 1.0));

  float v = mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
  return clamp(v * 0.72 + 0.5, 0.0, 1.0);
}

float fbm2(vec2 p) {
  float v = 0.0;
  float a = 0.5;
  mat2 rot = mat2(0.80, -0.60, 0.60, 0.80);
  for (int i = 0; i < 4; ++i) {
    v += a * noise2(p);
    p = rot * p * 2.03 + vec2(17.1, 31.7);
    a *= 0.5;
  }
  return v;
}

float triFbm(vec3 p, vec3 w) {
  return fbm2(p.yz) * w.x + fbm2(p.xz) * w.y + fbm2(p.xy) * w.z;
}

float triNoise(vec3 p, vec3 w) {
  return noise2(p.yz) * w.x + noise2(p.xz) * w.y + noise2(p.xy) * w.z;
}

float hash11(float n) {
  return fract(sin(n * 12.9898) * 43758.5453);
}

// Rock strata in [0, 1]: horizontal layers, each with its own random tone,
// thickness that wanders, and a slow dip across the terrain. This used to be
// one sine of height, which on a mountain hundreds of units tall repeated
// the same light/dark pair every 4.7 units, top to bottom, on every cliff.
// Neighbouring layers meet through a smoothstep, so the value stays C1 and
// the bump normals built from it show no seams at layer edges. `warp` is the
// caller's local noise, which roughens the layer lines.
float strataAt(vec3 p, float warp) {
  float dip = (fbm2(p.xz * 0.011 + vec2(3.7, 9.1)) - 0.5) * 26.0;
  float y = (p.y + dip) * 0.30 + warp;
  y += 0.45 * sin(y * 0.31) + 0.25 * sin(y * 0.137 + 1.7);
  float id = floor(y);
  float t = smoothstep(0.82, 1.0, fract(y));
  // Pushed toward the ends, so layers read as light and dark beds rather
  // than averaging into one grey from any distance.
  return smoothstep(0.1, 0.9, mix(hash11(id), hash11(id + 1.0), t));
}

// Micro-height function for triplanar bump mapping (different character per layer).
// Uses smooth sqrt(x^2 + k) instead of abs(x) so bump normals have no C0 kinks.
float terrainHeightDetail(vec3 p, vec3 w, float wRock, float wDirt, float wSnow, float wIce) {
  float rockH = triFbm(p * 0.45, w) * 0.70 + strataAt(p, (triFbm(p * 0.22, w) - 0.5) * 0.7) * 0.30;
  float dirtH = triFbm(p * 0.85, w) * 0.65 + triNoise(p * 3.4, w) * 0.35;
  float snowH = triFbm(p * 0.35, w) * 0.80 + triNoise(p * 1.8, w) * 0.20;
  float ic = triNoise(p * 2.2, w) - 0.5;
  float iceH  = triFbm(p * 0.60, w) * 0.55 + sqrt(ic * ic + 0.02) * 0.45;
  return rockH * wRock + dirtH * wDirt + snowH * wSnow + iceH * wIce;
}

void main() {
  if (handleDebugViews(vNormal, pc.debug, outColor)) return;

  Material mat = materials[vMaterialIndex];
  vec3 Ngeom = normalize(vNormal);
  vec3 p = vLocal;

  // Sharp triplanar blend weights from geometric normal.
  vec3 triW = pow(max(abs(Ngeom), vec3(1e-4)), vec3(6.0));
  triW /= (triW.x + triW.y + triW.z);

  // Macro & micro noise for organic splatting and surface detail.
  float macroN = fbm2(p.xz * 0.045);
  float midN = triFbm(p * 0.28, triW);
  float fineN = triNoise(p * 2.6, triW);
  // A third of a layer: more and the beds break up into blotches.
  float strata = strataAt(p, (midN - 0.5) * 0.7);
  // Whole-slope tone drift, tens of units across, so a cliff does not repeat
  // the next one's brightness either.
  float macroTone = fbm2(p.xz * 0.017 + vec2(5.3, 1.9));

  // Per-material linear albedos and micro-heights (for crevice-aware blending).
  // Wide enough apart that random beds still read as beds; the old regular
  // sine was visible at half this spread only because it repeated.
  vec3 rockDark = vec3(0.045, 0.048, 0.054);
  vec3 rockLight = vec3(0.205, 0.198, 0.190);
  vec3 rockCol = mix(rockDark, rockLight, clamp(strata * 0.70 + midN * 0.30, 0.0, 1.0));
  rockCol *= mix(0.84, 1.12, fineN) * mix(0.80, 1.15, macroTone);
  float rockH = clamp(strata * 0.45 + midN * 0.55, 0.0, 1.0);

  vec3 dirtDark = vec3(0.075, 0.052, 0.034);
  vec3 dirtLight = vec3(0.185, 0.135, 0.088);
  vec3 mossTint = vec3(0.085, 0.115, 0.055);
  vec3 dirtCol = mix(dirtDark, dirtLight, clamp(midN * 0.7 + fineN * 0.3, 0.0, 1.0));
  // Subtle alpine moss/grass tint in flatter low valleys.
  float mossMask = smoothstep(0.45, 0.78, macroN) * smoothstep(3.0, -4.0, p.y);
  dirtCol = mix(dirtCol, mossTint, mossMask * 0.42);
  float dirtH = clamp(midN * 0.65 + fineN * 0.35, 0.0, 1.0);

  vec3 snowBase = vec3(0.76, 0.80, 0.86);
  vec3 snowShade = vec3(0.54, 0.61, 0.72);
  vec3 snowCol = mix(snowShade, snowBase, clamp(0.45 + midN * 0.55, 0.0, 1.0));
  float snowH = clamp(0.55 + midN * 0.45, 0.0, 1.0);

  vec3 iceDeep = vec3(0.16, 0.38, 0.56);
  vec3 iceRim  = vec3(0.62, 0.84, 0.96);
  float iceCrack = smoothstep(0.42, 0.52, abs(midN - 0.5) * 2.0);
  vec3 iceCol = mix(iceDeep, iceRim, clamp(0.35 + iceCrack * 0.45 + fineN * 0.20, 0.0, 1.0));
  float iceH = clamp(0.50 + iceCrack * 0.35 + midN * 0.15, 0.0, 1.0);

  // Per-voxel material weights encoded into vUv by CLavaForgeCMS:
  //   vUv.x = wDirt - wIce ([-1, +1]), vUv.y = wSnow ([0, 1]),
  //   wRock = max(0, 1 - wDirt - wIce - wSnow).
  float rawDirt = clamp(vUv.x, 0.0, 1.0);
  float rawIce  = clamp(-vUv.x, 0.0, 1.0);
  float rawSnow = clamp(vUv.y, 0.0, 1.0);
  float rawRock = clamp(1.0 - rawDirt - rawIce - rawSnow, 0.0, 1.0);

  // Crevice height-blend (sharpens transitions around rock cracks & hollows
  // instead of a soft linear vertex fade).
  const float kDepth = 0.20;
  float sRock = rawRock + rockH * 0.35 * rawRock;
  float sDirt = rawDirt + dirtH * 0.30 * rawDirt;
  float sSnow = rawSnow + (1.0 - rockH * 0.40 + snowH * 0.25) * 0.35 * rawSnow;
  float sIce  = rawIce  + iceH  * 0.32 * rawIce;
  float ma = max(max(sRock, sDirt), max(sSnow, sIce)) - kDepth;
  float bRock = max(sRock - ma, 0.0);
  float bDirt = max(sDirt - ma, 0.0);
  float bSnow = max(sSnow - ma, 0.0);
  float bIce  = max(sIce  - ma, 0.0);
  float bSum = max(bRock + bDirt + bSnow + bIce, 1e-4);
  float wRock = bRock / bSum;
  float wDirt = bDirt / bSum;
  float wSnow = bSnow / bSum;
  float wIce  = bIce  / bSum;

  vec3 albedo = rockCol * wRock + dirtCol * wDirt + snowCol * wSnow + iceCol * wIce;
  // Optional Inspector colour tint (neutral white 1,1,1 preserves natural palette).
  albedo *= toLinear(mat.color.rgb);

  // Optional triplanar albedo texture if assigned to the material.
  if (mat.textures.x >= 0) {
    vec3 tx = texture(textures[nonuniformEXT(mat.textures.x)], p.yz * 0.25).rgb;
    vec3 ty = texture(textures[nonuniformEXT(mat.textures.x)], p.xz * 0.25).rgb;
    vec3 tz = texture(textures[nonuniformEXT(mat.textures.x)], p.xy * 0.25).rgb;
    albedo *= (tx * triW.x + ty * triW.y + tz * triW.z);
  }

  // Triplanar central-difference bump perturbation in local space.
  const float eps = 0.06;
  float hx = terrainHeightDetail(p + vec3(eps, 0.0, 0.0), triW, wRock, wDirt, wSnow, wIce) -
             terrainHeightDetail(p - vec3(eps, 0.0, 0.0), triW, wRock, wDirt, wSnow, wIce);
  float hy = terrainHeightDetail(p + vec3(0.0, eps, 0.0), triW, wRock, wDirt, wSnow, wIce) -
             terrainHeightDetail(p - vec3(0.0, eps, 0.0), triW, wRock, wDirt, wSnow, wIce);
  float hz = terrainHeightDetail(p + vec3(0.0, 0.0, eps), triW, wRock, wDirt, wSnow, wIce) -
             terrainHeightDetail(p - vec3(0.0, 0.0, eps), triW, wRock, wDirt, wSnow, wIce);
  vec3 grad = vec3(hx, hy, hz) / (2.0 * eps);
  // Project gradient onto the surface tangent plane so it only tilts N.
  vec3 surfGrad = grad - Ngeom * dot(grad, Ngeom);
  float bumpStrength = 0.28 * wRock + 0.18 * wDirt + 0.08 * wSnow + 0.10 * wIce;
  vec3 N = normalize(Ngeom - surfGrad * bumpStrength);

  // Per-layer PBR roughness (ice is glossy, snow has subtle micro-glint).
  float glint = pow(triNoise(p * 14.0, triW), 6.0) * wSnow;
  float baseRough = 0.88 * wRock + 0.92 * wDirt +
                    mix(0.44, 0.20, glint) * wSnow + 0.14 * wIce;
  float roughness = clamp(baseRough * clamp(mat.pbr.y / 0.88, 0.35, 1.4), 0.08, 0.98);
  float metallic = clamp(mat.pbr.x, 0.0, 1.0);
  float alpha = roughness * roughness;
  vec3 F0 = mix(vec3(0.04), albedo, metallic);

  vec3 V = normalize(pc.eye.xyz - vWorld);
  float NdotV = max(dot(N, V), 1e-4);

#ifdef RAY_TRACED
  float pixelSeed = ign(gl_FragCoord.xy);
  float shadowSeed = bayer4(gl_FragCoord.xy);
  vec4 seen = texelFetch(shadowPos, ivec2(gl_FragCoord.xy), 0);
  bool useDenoised = seen.w > 0.0 &&
                     distance(seen.xyz, vWorld) < 0.01 * seen.w + 0.002;
  vec4 denoised = useDenoised ? texelFetch(denoisedShadow, ivec2(gl_FragCoord.xy), 0)
                              : vec4(1.0);
  float ao = traceAO(vWorld, Ngeom, pixelSeed);
#else
  float ao = 1.0;
#endif

  float ambientScale = max(pc.eye.w, 0.0);
  vec3 lit = evalAmbientIBL(albedo, N, V, NdotV, metallic, roughness, F0,
                            ambientScale, ao, 0.55);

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
    if (useDenoised && i < kDenoisedLights) {
      shadow = denoised[i];
    } else if (NdotL > 0.0) {
      shadow = traceSoftShadow(vWorld, N, L, dist, max(light.spotRadius.z, 0.05),
                               kind == 0, fract(shadowSeed + float(i) * 0.37), 28,
                               kMaskOccluders);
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
                         NdotV, NdotL, metallic, roughness, alpha, F0,
                         radiance, shadow, 1.0);
  }

  outColor = vec4(hdrEncode(lit), 1.0);
}
