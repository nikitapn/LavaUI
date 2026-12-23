#version 450
#extension GL_GOOGLE_include_directive : require

// A river at rest: nothing moves but the pattern on it, which the water's
// own velocity carries. Unlike a lake's, the ground under it is not tinted
// by voxel_body.glsl, so the water's colour is drawn here from its depth.

#include "lighting.glsl"
#include "water.glsl"
#include "stream.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj; // planet space to clip (river.vert)
  vec4 eye;
  vec4 debug; // z: how far the mesh reaches from the eye, world units
} pc;

layout(location = 0) in vec3 vLocal;
layout(location = 1) in vec3 vVelocity;
layout(location = 2) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() {
  float depth = vUv.x;
  if (!oceanOn() || depth <= 0.0) discard;
  // A lake or the sea draws its own surface over the river's.
  float level = waterLevelAt(vLocal);
  float height = length(vLocal) - oceanDatum();
  if (level > -1e29 && height < level + 0.02) discard;

  vec3 q = oceanWorldOffset(vLocal);
  vec3 hit = oceanSphere.xyz + q;
  gSkyAt = hit;
  vec3 toHit = hit - pc.eye.xyz;
  float dist = length(toHit);
  vec3 d = toHit / max(dist, 1e-6);
  float reach = 1.0 - smoothstep(0.7, 1.0, dist / pc.debug.z);
  if (reach <= 0.0) discard;

  gl_FragDepth = streamDepth(dist, 1.0);

  // The surface tilts with the river.
  vec3 up = oceanUpLocal(vLocal);
  vec3 flow = vVelocity / max(length(vVelocity), 1e-4);
  vec3 facing = normalize(up - flow * dot(up, flow));
  float footprint = max(length(dFdx(vLocal)), length(dFdy(vLocal)));
  vec4 ripples = streamRipples(vLocal, vVelocity, facing, footprint, 0.95);

  // Into world space, as flood.frag.
  vec3 N = normalize(oceanWorldOffset(ripples.xyz));
  float ambient = max(pc.eye.w, 0.0);
  bool below = dot(d, normalize(oceanWorldOffset(facing))) > 0.0;
  vec4 color = waterShadeNormal(hit, q, N, d, below, ambient);
  color = streamBody(color, q, d, depth, ambient);
  color = streamFoam(color, ripples.w, hit, N, ambient);
  // The water's edge, and the mesh's far one.
  float edge = smoothstep(0.0, 0.1, depth) * reach;
  outColor = color * edge;
}
