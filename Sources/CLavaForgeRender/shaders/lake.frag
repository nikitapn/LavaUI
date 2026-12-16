#version 450
#extension GL_GOOGLE_include_directive : require

// A lake's surface, shaded as the sea's (waterSurface) with calmer waves:
// sheltered water has less fetch for the wind to build them over. Each
// quad stands over a whole cell of the water map, and the shore's ground,
// above the lake's level, hides the rest of it by depth as it does the sea.

#include "lighting.glsl"
#include "water.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj; // planet space to clip (lake.vert)
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vLocal;
layout(location = 0) out vec4 outColor;

void main() {
  if (!oceanOn()) discard;
  // A quad draining away, or one rising into the sea, which the ocean pass
  // draws once it gets there.
  float level = waterLevelAt(vLocal);
  if (level < -1e29 || abs(level - oceanMap.z) <= 1e-3) discard;
  vec3 q = oceanWorldOffset(vLocal);
  vec3 hit = oceanSphere.xyz + q;
  vec3 d = normalize(hit - pc.eye.xyz);
  // Looking up at the surface is seeing it from under the water.
  bool below = dot(d, q) > 0.0;
  // As the ocean's: three depth steps toward the eye so shallow ground
  // does not z-fight the surface.
  gl_FragDepth = max(gl_FragCoord.z - 3.0 / 16777216.0, 0.0);
  // From the planet-space position: the world one is the difference of two
  // numbers the planet's size, and its derivatives would be noise.
  float footprint = max(length(dFdx(vLocal)), length(dFdy(vLocal))) * oceanMap.w;
  outColor = waterSurface(hit, q, d, below, footprint, 0.5, max(pc.eye.w, 0.0));
}
