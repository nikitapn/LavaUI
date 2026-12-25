// Triplanar voxel terrain shader (body of terrain.frag and terrain_rt.frag).
// Blends snow, grass, alpine dirt, ice and stratified cliff rock using slope (N.y),
// noise-perturbed elevation, and crevice height-blending — with triplanar
// procedural micro-normals so vertical cliffs, overhangs, and CSG caves never
// stretch UVs.

#include "lighting.glsl"
#include "water.glsl"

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

// The instance's planet radius (vWaxParams.x), 0 for a flat volume. Set
// first thing in main, read by strataAtD.
float gPlanetRadius = 0.0;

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

// noise2 with its gradient: (value, d/du, d/dv), from the same quintic
// interpolation (Inigo Quilez's form). The bump detail needs the height's
// gradient; taking it by central differences meant six full evaluations of
// the whole layered height per pixel, ~88% of the opaque pass on terrain.
vec3 noise2d(vec2 p) {
  vec2 i = floor(p);
  vec2 f = fract(p);
  vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
  vec2 du = 30.0 * f * f * (f * (f - 2.0) + 1.0);
  vec2 ga = hash22(i + vec2(0.0, 0.0));
  vec2 gb = hash22(i + vec2(1.0, 0.0));
  vec2 gc = hash22(i + vec2(0.0, 1.0));
  vec2 gd = hash22(i + vec2(1.0, 1.0));
  float va = dot(ga, f - vec2(0.0, 0.0));
  float vb = dot(gb, f - vec2(1.0, 0.0));
  float vc = dot(gc, f - vec2(0.0, 1.0));
  float vd = dot(gd, f - vec2(1.0, 1.0));
  float k = va - vb - vc + vd;
  float v = va + u.x * (vb - va) + u.y * (vc - va) + u.x * u.y * k;
  vec2 g = ga + u.x * (gb - ga) + u.y * (gc - ga) + u.x * u.y * (ga - gb - gc + gd)
         + du * (u.yx * k + vec2(vb, vc) - va);
  // noise2's remap and clamp: flat where it saturates.
  float r = v * 0.72 + 0.5;
  if (r <= 0.0 || r >= 1.0) return vec3(clamp(r, 0.0, 1.0), 0.0, 0.0);
  return vec3(r, g * 0.72);
}

// fbm2 with its gradient with respect to the original p: each octave's
// noise gradient goes back through that octave's rotation and scale.
vec3 fbm2d(vec2 p) {
  float v = 0.0;
  vec2 g = vec2(0.0);
  float a = 0.5;
  mat2 rot = mat2(0.80, -0.60, 0.60, 0.80);
  mat2 J = mat2(1.0);
  for (int i = 0; i < 4; ++i) {
    vec3 n = noise2d(p);
    v += a * n.x;
    g += a * (transpose(J) * n.yz);
    p = rot * p * 2.03 + vec2(17.1, 31.7);
    J = rot * J * 2.03;
    a *= 0.5;
  }
  return vec3(v, g);
}

// triFbm(p * s, w) and triNoise(p * s, w) with gradients with respect to p:
// each plane's 2D gradient lands on the two axes it projects.
vec4 triFbmD(vec3 p, vec3 w, float s) {
  vec3 q = p * s;
  vec3 a = fbm2d(q.yz), b = fbm2d(q.xz), c = fbm2d(q.xy);
  vec3 g = vec3(0.0, a.y, a.z) * w.x + vec3(b.y, 0.0, b.z) * w.y + vec3(c.y, c.z, 0.0) * w.z;
  return vec4(a.x * w.x + b.x * w.y + c.x * w.z, g * s);
}

vec4 triNoiseD(vec3 p, vec3 w, float s) {
  vec3 q = p * s;
  vec3 a = noise2d(q.yz), b = noise2d(q.xz), c = noise2d(q.xy);
  vec3 g = vec3(0.0, a.y, a.z) * w.x + vec3(b.y, 0.0, b.z) * w.y + vec3(c.y, c.z, 0.0) * w.z;
  return vec4(a.x * w.x + b.x * w.y + c.x * w.z, g * s);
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
vec4 strataAtD(vec3 p, float warp, vec3 warpGrad) {
  vec3 dipN = fbm2d(p.xz * 0.011 + vec2(3.7, 9.1));
  float dip = (dipN.x - 0.5) * 26.0;
  vec3 dipGrad = vec3(dipN.y, 0.0, dipN.z) * (0.011 * 26.0);
  // Beds lie level: along y in a flat volume, and on a planet at constant
  // height above its datum radius, so they wrap the sphere instead of
  // standing on edge away from the poles.
  float level = p.y;
  vec3 up = vec3(0.0, 1.0, 0.0);
  if (gPlanetRadius > 0.0) {
    float r = length(p);
    level = r - gPlanetRadius;
    up = p / max(r, 1e-6);
  }
  float y = (level + dip) * 0.30 + warp;
  vec3 gy = (up + dipGrad) * 0.30 + warpGrad;
  float dy = 1.0 + 0.45 * 0.31 * cos(y * 0.31) + 0.25 * 0.137 * cos(y * 0.137 + 1.7);
  y += 0.45 * sin(y * 0.31) + 0.25 * sin(y * 0.137 + 1.7);
  float id = floor(y);
  float f = fract(y);
  float ft = clamp((f - 0.82) / 0.18, 0.0, 1.0);
  float t = ft * ft * (3.0 - 2.0 * ft);
  float dt = 6.0 * ft * (1.0 - ft) / 0.18;
  float h0 = hash11(id), h1 = hash11(id + 1.0);
  // Pushed toward the ends, so layers read as light and dark beds rather
  // than averaging into one grey from any distance.
  float m = mix(h0, h1, t);
  float sm = clamp((m - 0.1) / 0.8, 0.0, 1.0);
  float v = sm * sm * (3.0 - 2.0 * sm);
  float dv = 6.0 * sm * (1.0 - sm) / 0.8;
  return vec4(v, gy * (dv * (h1 - h0) * dt * dy));
}

float strataAt(vec3 p, float warp) {
  return strataAtD(p, warp, vec3(0.0)).x;
}

// Gradient of the micro-height for triplanar bump mapping (a different
// character per layer), weighted by the layers' blend. Layers with no weight
// here are not evaluated: most pixels are mostly one material. Ice's
// sqrt(x^2 + k) keeps its ridges smooth (no C0 kink) for the normals.
vec3 terrainHeightGrad(vec3 p, vec3 w, float wRock, float wDirt, float wSnow, float wIce,
                       float wGrass) {
  vec3 g = vec3(0.0);
  if (wRock > 1e-3) {
    vec4 body = triFbmD(p, w, 0.45);
    vec4 warp = triFbmD(p, w, 0.22);
    vec4 beds = strataAtD(p, (warp.x - 0.5) * 0.7, warp.yzw * 0.7);
    g += wRock * (body.yzw * 0.70 + beds.yzw * 0.30);
  }
  if (wDirt > 1e-3) {
    g += wDirt * (triFbmD(p, w, 0.85).yzw * 0.65 + triNoiseD(p, w, 3.4).yzw * 0.35);
  }
  if (wSnow > 1e-3) {
    g += wSnow * (triFbmD(p, w, 0.35).yzw * 0.80 + triNoiseD(p, w, 1.8).yzw * 0.20);
  }
  if (wGrass > 1e-3) {
    // Tussocks: a soft lumpy body with fine blades on top.
    g += wGrass * (triFbmD(p, w, 1.1).yzw * 0.55 + triNoiseD(p, w, 6.5).yzw * 0.45);
  }
  if (wIce > 1e-3) {
    vec4 crack = triNoiseD(p, w, 2.2);
    float ic = crack.x - 0.5;
    g += wIce * (triFbmD(p, w, 0.60).yzw * 0.55 + crack.yzw * (0.45 * ic * inversesqrt(ic * ic + 0.02)));
  }
  return g;
}

void main() {
  gSkyAt = vWorld;
  if (handleDebugViews(vNormal, pc.debug, outColor)) return;
  gPlanetRadius = vWaxParams.x;

  Material mat = materials[vMaterialIndex];
  vec3 Ngeom = normalize(vNormal);
  vec3 p = vLocal;

  // Sharp triplanar blend weights from geometric normal.
  vec3 triW = pow(max(abs(Ngeom), vec3(1e-4)), vec3(6.0));
  triW /= (triW.x + triW.y + triW.z);

  // Fade procedural bands to their mean as the projected pixel covers
  // their wavelength. At orbital distances a pixel spans tens of metres.
  float footprint = max(length(dFdx(p)), length(dFdy(p)));
  float macroDetail = 1.0 - smoothstep(3.0, 12.0, footprint);
  float midDetail = 1.0 - smoothstep(0.4, 1.8, footprint);
  float fineDetail = 1.0 - smoothstep(0.05, 0.2, footprint);
  float macroN = mix(0.5, fbm2(p.xz * 0.045), macroDetail);
  float midN = mix(0.5, triFbm(p * 0.28, triW), midDetail);
  float fineN = mix(0.5, triNoise(p * 2.6, triW), fineDetail);
  // A third of a layer: more and the beds break up into blotches.
  float strata = mix(0.5, strataAt(p, (midN - 0.5) * 0.7), midDetail);
  // Whole-slope tone drift, tens of units across, so a cliff does not repeat
  // the next one's brightness either.
  float macroTone = mix(0.5, fbm2(p.xz * 0.017 + vec2(5.3, 1.9)), macroDetail);

  // Per-material linear albedos and micro-heights (for crevice-aware blending).
  // Wide enough apart that random beds still read as beds; the old regular
  // sine was visible at half this spread only because it repeated.
  vec3 rockDark = vec3(0.032, 0.034, 0.039);
  vec3 rockLight = vec3(0.245, 0.236, 0.222);
  // The beds and mid noise fade to their mean once a pixel covers them, which
  // left distant cliffs one flat grey. Two coarser octaves (wavelengths of
  // about 11 and 29 units) take over as they fade, like a second texture
  // scale blended by distance. Each fades by its own wavelength, as midN
  // does (about a ninth to a half of it per pixel): sampled any coarser, an
  // octave aliases into speckle, which the contrast curve below amplifies.
  // Gentle, and gone by a few pixels per wavelength: any stronger and mid
  // range rock read as wormy grey noise rather than stone.
  float farDetailA = 1.0 - smoothstep(0.6, 2.5, footprint);
  float farDetailB = 1.0 - smoothstep(1.6, 7.0, footprint);
  float farN = 0.5 + (triNoise(p * 0.09, triW) - 0.5) * 0.20 * farDetailA
                   + (triNoise(p * 0.035, triW) - 0.5) * 0.35 * farDetailB;
  float bedTone = mix(farN, clamp(strata * 0.70 + midN * 0.30, 0.0, 1.0), midDetail);
  // Push the beds toward light and dark instead of a mid grey, but only
  // where the beds themselves show: at range the curve would only sharpen
  // the coarse octaves into blotches.
  bedTone = mix(bedTone, smoothstep(0.12, 0.88, bedTone), midDetail);
  vec3 rockCol = mix(rockDark, rockLight, bedTone);
  rockCol *= mix(0.70, 1.22, fineN) * mix(0.72, 1.20, macroTone);
  float rockH = clamp(strata * 0.45 + midN * 0.55, 0.0, 1.0);
  // Crevices: the low parts of the rock's own micro-height go darker, a cheap
  // stand-in for occlusion. At range only a little of farN carries it.
  rockCol *= mix(0.55, 1.10, mix(0.5 + (farN - 0.5) * 0.5, rockH, midDetail));

  vec3 dirtDark = vec3(0.075, 0.052, 0.034);
  vec3 dirtLight = vec3(0.185, 0.135, 0.088);
  if (vWaxParams.w > 0.5) {
    // Dust, darker where lava once filled the lowlands of one side.
    vec3 q = normalize(p), qw = q * q;
    float mare = triNoise(q * 1.9 + 4.7, qw) * 0.7 + triNoise(q * 6.3 + 1.1, qw) * 0.3;
    float tone = mix(1.12, 0.52, smoothstep(0.46, 0.60, mare));
    dirtDark = vec3(0.110, 0.108, 0.103) * tone;
    dirtLight = vec3(0.205, 0.200, 0.191) * tone;
  }
  vec3 mossTint = vec3(0.085, 0.115, 0.055);
  vec3 dirtCol = mix(dirtDark, dirtLight, clamp(midN * 0.7 + fineN * 0.3, 0.0, 1.0));
  // Subtle alpine moss/grass tint in flatter low valleys.
  // Flat volumes only: on a planet, y is no height, and the grass layer
  // already greens the valleys.
  float mossMask = gPlanetRadius > 0.0 ? 0.0
                 : smoothstep(0.45, 0.78, macroN) * smoothstep(3.0, -4.0, p.y);
  dirtCol = mix(dirtCol, mossTint, mossMask * 0.42);
  float dirtH = clamp(midN * 0.65 + fineN * 0.35, 0.0, 1.0);

  // Grass: green where the clumps are thick, drying to straw between them,
  // with the slope-wide tone drift so a meadow is not one flat colour.
  vec3 grassLush = vec3(0.045, 0.085, 0.022);
  vec3 grassDry = vec3(0.115, 0.110, 0.045);
  vec3 grassCol = mix(grassDry, grassLush, clamp(midN * 0.6 + macroTone * 0.4, 0.0, 1.0));
  grassCol *= mix(0.80, 1.12, fineN);
  float grassH = clamp(0.45 + midN * 0.30 + fineN * 0.25, 0.0, 1.0);

  vec3 snowBase = vec3(0.76, 0.80, 0.86);
  vec3 snowShade = vec3(0.54, 0.61, 0.72);
  vec3 snowCol = mix(snowShade, snowBase, clamp(0.45 + midN * 0.55, 0.0, 1.0));
  float snowH = clamp(0.55 + midN * 0.45, 0.0, 1.0);

  vec3 iceDeep = vec3(0.16, 0.38, 0.56);
  vec3 iceRim  = vec3(0.62, 0.84, 0.96);
  float iceCrack = smoothstep(0.42, 0.52, abs(midN - 0.5) * 2.0);
  vec3 iceCol = mix(iceDeep, iceRim, clamp(0.35 + iceCrack * 0.45 + fineN * 0.20, 0.0, 1.0));
  float iceH = clamp(0.50 + iceCrack * 0.35 + midN * 0.15, 0.0, 1.0);

  // Per-voxel material weights encoded into vUv by CLavaForgeCMS, two pairs
  // that never share a vertex (cms::packLayers):
  //   vUv.x = wDirt - wIce, vUv.y = wSnow - wGrass, each in [-1, +1],
  // and vUv.x beyond 1 is oil in the ground, 3 all of it.
  //   wRock = max(0, 1 - wDirt - wIce - wSnow - wGrass).
  float rawDirt  = clamp(vUv.x, 0.0, 1.0);
  float rawIce   = clamp(-vUv.x, 0.0, 1.0);
  float rawSnow  = clamp(vUv.y, 0.0, 1.0);
  float rawGrass = clamp(-vUv.y, 0.0, 1.0);
  float rawRock  = clamp(1.0 - rawDirt - rawIce - rawSnow - rawGrass, 0.0, 1.0);

  // Crevice height-blend (sharpens transitions around rock cracks & hollows
  // instead of a soft linear vertex fade).
  const float kDepth = 0.20;
  float sRock = rawRock + rockH * 0.35 * rawRock;
  float sDirt = rawDirt + dirtH * 0.30 * rawDirt;
  float sSnow = rawSnow + (1.0 - rockH * 0.40 + snowH * 0.25) * 0.35 * rawSnow;
  float sIce  = rawIce  + iceH  * 0.32 * rawIce;
  float sGrass = rawGrass + grassH * 0.30 * rawGrass;
  float ma = max(max(max(sRock, sDirt), max(sSnow, sIce)), sGrass) - kDepth;
  float bRock = max(sRock - ma, 0.0);
  float bDirt = max(sDirt - ma, 0.0);
  float bSnow = max(sSnow - ma, 0.0);
  float bIce  = max(sIce  - ma, 0.0);
  float bGrass = max(sGrass - ma, 0.0);
  float bSum = max(bRock + bDirt + bSnow + bIce + bGrass, 1e-4);
  float wRock = bRock / bSum;
  float wDirt = bDirt / bSum;
  float wSnow = bSnow / bSum;
  float wIce  = bIce  / bSum;
  float wGrass = bGrass / bSum;

  vec3 albedo = rockCol * wRock + dirtCol * wDirt + snowCol * wSnow + iceCol * wIce
              + grassCol * wGrass;
  // Optional Inspector colour tint (neutral white 1,1,1 preserves natural palette).
  albedo *= toLinear(mat.color.rgb);

  // Optional triplanar albedo texture if assigned to the material.
  if (mat.textures.x >= 0) {
    vec3 tx = texture(textures[nonuniformEXT(mat.textures.x)], p.yz * 0.25).rgb;
    vec3 ty = texture(textures[nonuniformEXT(mat.textures.x)], p.xz * 0.25).rgb;
    vec3 tz = texture(textures[nonuniformEXT(mat.textures.x)], p.xy * 0.25).rgb;
    albedo *= (tx * triW.x + ty * triW.y + tz * triW.z);
  }

  // Oil soaks in with an uneven edge, and stands in the hollows.
  float oil = clamp((vUv.x - 1.0) * 0.5, 0.0, 1.0);
  oil = oil > 0.0 ? smoothstep(0.22, 0.58, oil + (midN - 0.5) * 0.35 + (fineN - 0.5) * 0.12) : 0.0;
  float pooled = oil * smoothstep(0.62, 0.35, midN);
  albedo = mix(albedo, mix(vec3(0.020, 0.013, 0.008), vec3(0.006, 0.005, 0.004), pooled), oil);

  // A vein of ore: see makeVertex in lava_forge_cms.cpp for the length of the
  // normal. Copper has a rim of rust round it.
  float lode = length(vNormal) - 1.0 + (midN - 0.5) * 0.35 + (fineN - 0.5) * 0.3;
  float ore = length(vNormal) > 1.02 ? smoothstep(0.3, 0.6, lode) : 0.0;
  float copper = ore * smoothstep(1.25, 1.6, lode);
  float grain = triNoise(p * 17.0, triW);
  float specks = 0.6 * smoothstep(0.62, 0.78, grain) * smoothstep(0.4, 0.6, fineN) * fineDetail;
  vec3 rust = mix(vec3(0.045, 0.017, 0.012), vec3(0.215, 0.080, 0.032), clamp(midN * 0.9 + fineN * 0.8 - 0.35, 0.0, 1.0));
  vec3 green = mix(vec3(0.020, 0.062, 0.048), vec3(0.060, 0.235, 0.165), clamp(midN * 0.9 + fineN * 0.8 - 0.35, 0.0, 1.0));
  vec3 oreCol = mix(mix(rust, vec3(0.30, 0.27, 0.25), specks), mix(green, vec3(0.55, 0.24, 0.10), specks), copper);
  oreCol *= mix(0.6, 1.1, rockH);
  albedo = mix(albedo, oreCol, ore);

  // Triplanar bump perturbation in local space, from the analytic gradient.
  vec3 grad = terrainHeightGrad(p, triW, wRock, wDirt, wSnow, wIce, wGrass);
  // Project gradient onto the surface tangent plane so it only tilts N.
  vec3 surfGrad = grad - Ngeom * dot(grad, Ngeom);
  float bumpStrength = (1.0 - 0.45 * oil - 0.5 * pooled) * (0.36 * wRock + 0.18 * wDirt + 0.08 * wSnow + 0.10 * wIce + 0.14 * wGrass);
  vec3 N = normalize(Ngeom - surfGrad * (bumpStrength * fineDetail));

  // Per-layer PBR roughness (ice is glossy, snow has subtle micro-glint).
  float glint = pow(triNoise(p * 14.0, triW), 6.0) * wSnow * fineDetail;
  float baseRough = 0.88 * wRock + 0.92 * wDirt +
                    mix(0.44, 0.20, glint) * wSnow + 0.14 * wIce + 0.95 * wGrass;
  float roughness = clamp(baseRough * clamp(mat.pbr.y / 0.88, 0.35, 1.4), 0.08, 0.98);
  roughness = mix(roughness, mix(0.42, 0.10, pooled), oil);
  roughness = mix(roughness, mix(0.62, 0.30, specks), ore);
  float metallic = max(clamp(mat.pbr.x, 0.0, 1.0), ore * specks * 0.85);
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

  // Combine standing water (ocean / lakes) and volumetric water (flood) into
  // a single Beer-Lambert pass so ground across the static/dynamic boundary
  // (bed - kBedMargin) is never double-tinted or stepped in brightness, while
  // dry caves under a lake still stay dry.
  if (vWaxParams.z > 0.5 && (oceanOn() || floodOn())) {
    vec3 up = oceanUp(vWorld - oceanSphere.xyz);
    float rawLakeDepth = 0.0;
    float lakeDepth = 0.0;
    float lakePath = 0.0;
    if (oceanOn()) {
      rawLakeDepth = max(waterLevelAt(p) - (length(p) - gPlanetRadius), 0.0);
      lakeDepth = waterDepthAt(p, gPlanetRadius);
      if (lakeDepth > 0.0) {
        vec3 toEye = pc.eye.xyz - vWorld;
        float dist = length(toEye);
        vec3 v = toEye / max(dist, 1e-6);
        lakePath = oceanParams.x < 0.0 ? dist : min(lakeDepth / max(dot(up, v), 0.05), dist);
      }
    }
    float fPath = 0.0;
    float fAbove = 0.0;
    if (floodOn() && floodMap()) {
      // A hybrid flood's map: the water over this ground exactly, seen
      // along the slant to the eye as the lakes are (no march, no cells
      // stepping through relief), or all the way from an eye inside it.
      float depth = floodMapDepth(p) * oceanMap.w;
      if (depth > 0.0) {
        vec3 toEye = pc.eye.xyz - vWorld;
        float dist = length(toEye);
        vec3 v = toEye / max(dist, 1e-6);
        fPath = floodMapInside(floodEye.xyz) ? dist : min(depth / max(dot(up, v), 0.05), dist);
        fAbove = max(depth, rawLakeDepth);
      }
    } else if (floodOn()) {
      // Interleaved gradient noise (as lighting.glsl's ray-traced ign).
      float jitter = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
      fPath = floodPath(p, floodEye.xyz, jitter) * oceanMap.w;
      if (fPath > 0.0) {
        vec3 upLocal = oceanUpLocal(p);
        fAbove = floodPath(p, p + upLocal * (32.0 * floodOrigin.w), jitter) * oceanMap.w;
        // Under a standing lake, sunlight also traversed the lake column above
        // the volumetric grid.
        if (rawLakeDepth > 0.0) fAbove = max(fAbove, rawLakeDepth);
      }
    }
    float totalPath = max(lakePath, fPath);
    if (totalPath > 0.0) {
      float totalDepth = max(lakeDepth, fAbove);
      lit = throughWater(lit, totalDepth, totalPath, up, ambientScale);
    }
  }
  outColor = vec4(hdrEncode(lit), 1.0);
}
