#version 450
#extension GL_GOOGLE_include_directive : require

// A river at rest: nothing moves but the pattern on it, which the water's
// own velocity carries. Unlike a lake's, the ground under it is not tinted
// by voxel_body.glsl, so the water's colour is drawn here from its depth.

#include "lighting.glsl"
#include "water.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj; // planet space to clip (river.vert)
  vec4 eye;
  vec4 debug; // z: how far the mesh reaches from the eye, world units
} pc;

layout(location = 0) in vec3 vLocal;
layout(location = 1) in vec3 vVelocity;
layout(location = 2) in vec2 vUv;
layout(location = 0) out vec4 outColor;

// Noise carried downstream. One moving pattern would shear without end where
// neighbouring water runs at different speeds, so two take turns: each
// starts over while the other covers for it. xyz: its slope, w: its value.
vec4 carried(vec3 p, vec3 velocity, float time, float size) {
  const float period = 1.6;
  vec4 sum = vec4(0.0);
  for (int k = 0; k < 2; ++k) {
    float turn = time / period + 0.5 * float(k);
    float phase = fract(turn);
    vec3 at = (p - velocity * ((phase - 0.5) * period)) / size + vec3(17.3, 5.1, 9.7) * float(k);
    vec3 dx, dy, dz;
    vec3 n = waveNoise3(at, dx, dy, dz);
    float w = 1.0 - abs(2.0 * phase - 1.0);
    sum += vec4(dx.x, dy.x, dz.x, n.y) * w;
  }
  return sum;
}

void main() {
  float depth = vUv.x;
  if (!oceanOn() || depth <= 0.0) discard;
  // A lake or the sea draws its own surface over the river's.
  float level = waterLevelAt(vLocal);
  float height = length(vLocal) - oceanDatum();
  if (level > -1e29 && height < level + 0.02) discard;

  vec3 q = oceanWorldOffset(vLocal);
  vec3 hit = oceanSphere.xyz + q;
  vec3 toHit = hit - pc.eye.xyz;
  float dist = length(toHit);
  vec3 d = toHit / max(dist, 1e-6);
  float reach = 1.0 - smoothstep(0.7, 1.0, dist / pc.debug.z);
  if (reach <= 0.0) discard;

  // The ground is drawn coarser with distance and would cut through the
  // water: pull it toward the eye by about as much. For a far plane this
  // distant, 1 - z is the near plane over the view depth.
  float w = 1.0 / gl_FragCoord.w;
  float pull = min(0.04 + 0.03 * dist, 0.5 * w);
  gl_FragDepth = clamp(1.0 - (1.0 - gl_FragCoord.z) * w / (w - pull), 0.0, 1.0);

  float speed = length(vVelocity);
  vec3 up = oceanUpLocal(vLocal);
  vec3 flow = vVelocity / max(speed, 1e-4);
  float slope = clamp(-dot(flow, up), 0.0, 0.95);
  // The surface tilts with the river.
  vec3 facing = normalize(up - flow * dot(up, flow));

  float footprint = max(length(dFdx(vLocal)), length(dFdy(vLocal)));
  float time = oceanParams.y;
  float rough = mix(0.05, 0.4, smoothstep(0.2, 3.0, speed));
  vec3 ripple = vec3(0.0);
  float broken = 0.5;
  const float sizes[3] = float[3](2.6, 1.1, 0.42);
  for (int i = 0; i < 3; ++i) {
    float fade = 1.0 - smoothstep(sizes[i] * 0.25, sizes[i] * 0.8, footprint);
    if (fade <= 0.0) break;
    vec4 n = carried(vLocal, vVelocity, time, sizes[i]);
    ripple += n.xyz * (rough * fade * (i == 0 ? 0.6 : 0.4));
    broken += (n.w - 0.5) * fade * (i == 0 ? 1.0 : 0.6);
  }
  ripple -= facing * dot(ripple, facing);
  vec3 N = normalize(facing - ripple);

  // Into world space, as flood.frag.
  N = normalize(oceanWorldOffset(N));
  float ambient = max(pc.eye.w, 0.0);
  bool below = dot(d, normalize(oceanWorldOffset(facing))) > 0.0;
  vec4 surface = waterShadeNormal(hit, q, N, d, below, ambient);

  // What the water between the surface and the bed takes and gives. River
  // water carries silt, so it hides its bed sooner than the sea's would.
  vec3 worldUp = oceanUp(q);
  float path = depth * oceanMap.w / max(abs(dot(d, worldUp)), 0.25);
  float through = exp(-0.7 * path);
  vec3 body = oceanInscatter(worldUp, ambient) * vec3(2.6, 2.2, 1.7);
  vec3 color = surface.rgb + hdrEncode(body) * (1.0 - through) * (1.0 - surface.a);
  float alpha = 1.0 - (1.0 - surface.a) * through;

  // White water where the river is steep, in patches the current carries.
  float rapid = smoothstep(0.04, 0.35, slope);
  float foam = smoothstep(0.95 - 0.75 * rapid, 1.2 - 0.6 * rapid, broken + 0.25 * rapid) * rapid;
  if (foam > 0.0) {
    vec3 lit = evalEnvironment(N, 1.0) * ambient * 0.5;
    uint count = min(lightCount, 64u);
    for (uint i = 0u; i < count; ++i) {
      int kind;
      vec3 L;
      float far;
      vec3 radiance;
      if (!evalLightVectors(lights[i], hit, kind, L, far, radiance)) continue;
      lit += radiance * (max(dot(N, L), 0.0) * 0.7 + 0.1) / 3.14159265;
    }
    vec3 white = hdrEncode(lit * vec3(0.84, 0.9, 0.92));
    color = mix(color, white, 0.85 * foam);
    alpha = mix(alpha, 1.0, 0.85 * foam);
  }
  // The water's edge, and the mesh's far one.
  float edge = smoothstep(0.0, 0.1, depth) * reach;
  outColor = vec4(color, alpha) * edge;
}
