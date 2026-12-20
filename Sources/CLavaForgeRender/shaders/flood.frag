#version 450
#extension GL_GOOGLE_include_directive : require

// Volumetric water's surface (lf_cms_flood_mesh), drawn with lake.vert: in
// planet space, shaded as the lakes but facing along its own normal, so a
// waterfall's sheet and a tunnel's flood are lit as the walls they are.
// The ground behind it is already tinted by the water in between
// (voxel_body.glsl's floodPath).

#include "lighting.glsl"
#include "water.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj; // planet space to clip (lake.vert)
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vLocal;
layout(location = 1) in vec3 vNormal;
layout(location = 0) out vec4 outColor;

void main() {
  // The planet's frame, with or without a sea (LFOcean::no_sea), or a flat
  // volume's (LFOcean::flat).
  if (!oceanFramed()) discard;
  vec3 q = oceanWorldOffset(vLocal);
  vec3 hit = oceanSphere.xyz + q;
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
  // twice.
  bool below = dot(d, facing) > 0.0;
  if (below && !(floodOn() && floodAt(floodEye.xyz) > 0.5)) discard;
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
  facing = normalize(mix(oceanUp(q), facing, shore));
  // As the lakes': three depth steps toward the eye so the floor under a
  // thin sheet does not z-fight it.
  gl_FragDepth = max(gl_FragCoord.z - 3.0 / 16777216.0, 0.0);
  float footprint = max(length(dFdx(vLocal)), length(dFdy(vLocal))) * oceanMap.w;
  outColor = waterSurfaceAlong(hit, q, facing, d, below, footprint, mix(0.5, 0.35, shore), max(pc.eye.w, 0.0));
}
