#version 450
#extension GL_GOOGLE_include_directive : require

// A lake's surface, shaded as the sea's (waterSurface) with calmer waves:
// sheltered water has less fetch for the wind to build them over. Each
// quad stands over a whole cell of the water map, and the shore's ground,
// above the lake's level, hides the rest of it by depth as it does the sea.

#include "lighting.glsl"
#include "water.glsl"
#include "lake_waves.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj; // planet space to clip (lake.vert)
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vLocal;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vWaveInfo;
layout(location = 0) out vec4 outColor;

void main() {
  if (!oceanOn()) discard;
  // A quad draining away, or one rising into the sea, which the ocean pass
  // draws once it gets there.
  float level = waterLevelAt(vLocal);
  if (level < -1e29 || abs(level - oceanMap.z) <= 1e-3) discard;
  if (pc.debug.y > 0.5) {
    // Wireframe overlay for inspecting adaptive lake tessellation.
    outColor = vec4(hdrEncode(vec3(0.25, 0.85, 1.0)), 0.85);
    return;
  }
  vec3 q = oceanWorldOffset(vLocal);
  vec3 hit = oceanSphere.xyz + q;
  gSkyAt = hit;
  vec3 d = normalize(hit - pc.eye.xyz);
  // Looking up at the surface is seeing it from under the water.
  bool below = dot(d, q) > 0.0;
  // As the ocean's: three depth steps toward the eye so shallow ground
  // does not z-fight the surface.
  gl_FragDepth = max(gl_FragCoord.z - 3.0 / 16777216.0, 0.0);
  // From the planet-space position: the world one is the difference of two
  // numbers the planet's size, and its derivatives would be noise.
  float footprint = max(length(dFdx(vLocal)), length(dFdy(vLocal))) * oceanMap.w;
  if (vWaveInfo.y > 0.5) {
    // Tessellated path: vNormal carries the Gerstner trains the geometry
    // could hold at this distance; the longer trains it dropped are shaded
    // here as normals (lakeWaveSlope), and the sub-3.5m micro-ripples on top
    // (waterSurfaceTessellated), so no train is counted twice.
    float triSize = lakeTriSize(max(length(hit - pc.eye.xyz), 1.0));
    vec3 macro = lakeWaveSlope(q, oceanUp(q), oceanParams.y, vWaveInfo.x, triSize, footprint);
    vec3 N = normalize(normalize(vNormal) - macro);
    float microSteep = 0.5 * mix(0.25, 1.0, vWaveInfo.x);
    outColor = waterSurfaceTessellated(hit, q, N, d, below,
                                       footprint, microSteep, max(pc.eye.w, 0.0));
  } else {
    outColor = waterSurface(hit, q, d, below, footprint, 0.5, max(pc.eye.w, 0.0));
  }
}
