#version 450
#extension GL_GOOGLE_include_directive : require

// Volumetric water's surface (lf_cms_flood_mesh), drawn with lake.vert: in
// planet space, shaded as the lakes but facing along its own normal, so a
// tunnel's flood is lit as the wall it is; a falling particle's streak (uv.y
// past 0.5) is shaded as white water instead. Where the solver's velocity
// comes with it (uv.y far below 0), running water looks as a river does.
// The ground behind it is already tinted by the water in between
// (voxel_body.glsl's floodPath).

#include "lighting.glsl"
#include "water.glsl"
#include "stream.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj; // planet space to clip (lake.vert)
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vLocal;
layout(location = 1) in vec3 vNormal;
layout(location = 3) in vec2 vUv; // y: 0 a surface, 1..2 across a falling streak, < -50: velocity (floodFlow)
layout(location = 0) out vec4 outColor;

// A falling splash particle's streak (CLavaForgeCMS mpm_surface.comp's
// streakOf): a thin stream is white, aerated water, so it is lit as a rough,
// pale body rather than mirrored as a surface, with light wrapped around it
// the way it scatters through a stream, and fades to its edges, `body`.
vec4 streakShade(vec3 hit, vec3 N, vec3 V, float body, float ambientScale) {
  const vec3 albedo = vec3(0.82, 0.88, 0.9);
  vec3 col = evalEnvironment(N, 1.0) * ambientScale * albedo * 0.5;
  float NdotV = max(dot(N, V), 1e-4);
  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    int kind;
    vec3 L;
    float dist;
    vec3 radiance;
    if (!evalLightVectors(lights[i], hit, kind, L, dist, radiance)) continue;
    float wrap = clamp(dot(N, L) * 0.5 + 0.5, 0.0, 1.0);
    col += evalDirectPBR(albedo, N, V, L, dist, lights[i].spotRadius.z, NdotV, wrap, 0.0, 0.6, 0.36,
                         vec3(0.02), radiance, 1.0, 1.0);
  }
  float alpha = 0.8 * body;
  return vec4(hdrEncode(col) * alpha, alpha); // premultiplied, as waterShadeNormal
}

// A visible face's normal, no further from the eye than edge-on.
vec3 turned(vec3 n, vec3 d) {
  float away = dot(n, d) + 0.05;
  return away > 0.0 ? normalize(n - d * away) : n;
}

void main() {
  // The planet's frame, with or without a sea (LFOcean::no_sea), or a flat
  // volume's (LFOcean::flat).
  if (!oceanFramed()) discard;
  vec3 q = oceanWorldOffset(vLocal);
  vec3 hit = oceanSphere.xyz + q;
  gSkyAt = hit;
  vec3 d = normalize(hit - pc.eye.xyz);
  // The normal into world space: oceanLocal's rows are the world-to-planet
  // rotation, so its transpose (oceanWorldOffset without the scale) maps back.
  vec3 n = oceanWorldOffset(vNormal) / oceanMap.w;
  float len = length(n);
  vec3 facing = len > 1e-6 ? n / len : oceanUp(q);
  // A face turned away from the eye is the water's far side. From inside
  // the water it is the surface seen from below; from outside, it is seen
  // through the water, which the ground behind already carries
  // (voxel_body.glsl's floodPath), and drawing it would darken the water
  // twice. The triangle's own side, not its normals': those are shared along
  // the sheet, and on a sharp crest they turned faces in plain view away,
  // which left dark notches in it.
  bool below = !gl_FrontFacing;
  // A streak faces the eye it was built for, a step ago: either side is it.
  bool streak = vUv.y > 0.5;
  if (below && !streak && !(floodOn() && floodAt(floodEye.xyz) > 0.5)) discard;
  // Where the flood runs into a lake or the sea, the lake's surface is the
  // water's: a flood sheet at or under its level would be blended over it a
  // second time (neither writes depth). Water in a cave under the lake's
  // bed keeps its surface (waterDepthAt's bed test). Just above the level
  // the sheet takes the lake's look, so the two meet without a line.
  float shore = 1.0; // 1: the flood's own look, 0: the lake's
  if (oceanOn()) {
    float level = waterLevelAt(vLocal);
    if (level > -1e29) {
      float datum = oceanDatum();
      float above = (length(vLocal) - datum - level) * oceanMap.w; // world units
      if (above < 0.02 && (above >= 0.0 || waterDepthAt(vLocal, datum) > 0.0)) discard;
      shore = smoothstep(0.02, 1.0, above);
    }
  }
  if (streak) {
    float across = 2.0 * (vUv.y - 1.5);
    float body = 1.0 - across * across;
    if (body <= 0.0) discard;
    if (dot(d, facing) > 0.0) facing = -facing;
    gl_FragDepth = max(gl_FragCoord.z - 3.0 / 16777216.0, 0.0);
    outColor = streakShade(hit, facing, -d, body, max(pc.eye.w, 0.0));
    return;
  }
  facing = normalize(mix(oceanUp(q), facing, shore));
  if (!below) facing = turned(facing, d);
  // As the lakes': three depth steps toward the eye so the floor under a
  // thin sheet does not z-fight it.
  gl_FragDepth = max(gl_FragCoord.z - 3.0 / 16777216.0, 0.0);
  float footprint = max(length(dFdx(vLocal)), length(dFdy(vLocal))) * oceanMap.w;
  float ambient = max(pc.eye.w, 0.0);
  outColor = waterSurfaceAlong(hit, q, facing, d, below, footprint, mix(0.5, 0.35, shore), ambient);
  if (vUv.y > -50.0 || below || !floodOn() || !floodMap()) return;
  vec3 level = floodFlow(vUv, vLocal);
  float running = smoothstep(0.15, 0.8, length(level)) * shore;
  if (running <= 0.0) return;
  // Along the surface: the level velocity, falling or rising with it.
  // Not a cave's stream, which would show through its roof, nor a flat
  // volume's, whose ground is not drawn coarser.
  // And no further than the ground lets the eye see: a dam's pool showed
  // through the dam.
  if (floodOpen(vUv) && !oceanFlat()) {
    float dist = length(hit - pc.eye.xyz);
    vec3 toEye = normalize(floodEye.xyz - vLocal) * (streamPull(dist) / oceanMap.w);
    gl_FragDepth = min(gl_FragDepth, streamDepth(dist, running * floodMapClear(vLocal, toEye)));
  }
  vec3 normal = normalize(vNormal), up = oceanUpLocal(vLocal);
  vec3 velocity = level - up * (dot(level, normal) / max(dot(up, normal), 0.2));
  // A drop within one row of cells is as steep as the row is short: uncapped,
  // it was a solid white line along the grid.
  vec4 ripples = streamRipples(vLocal, velocity, normal, footprint / oceanMap.w, 0.2);
  float depth = floodMapColumn(vLocal);
  ripples.w *= smoothstep(0.05, 0.25, depth); // a film on the banks does not foam
  vec3 N = turned(normalize(oceanWorldOffset(ripples.xyz)), d);
  vec4 stream = waterShadeNormal(hit, q, N, d, false, ambient);
  stream = streamBody(stream, q, d, depth, ambient);
  stream = streamFoam(stream, ripples.w, hit, N, ambient);
  outColor = mix(outColor, stream, running);
}
