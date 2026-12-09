#version 450
// Writes normalized linear distance [0, 1] from the point light into the
// cubemap depth attachment for uniform-precision omnidirectional soft shadows.

layout(push_constant) uniform ShadowPush {
  mat4 viewProj;
  vec4 lightPosRange; // xyz = light world position, w = shadow far plane
} pc;

layout(location = 0) in vec3 vWorld;
layout(location = 1) flat in float vIsWax;

void main() {
  float dist = length(vWorld - pc.lightPosRange.xyz);
  // Let the molten wax pool directly surrounding the bulb transmit light
  // freely so rising plumes never swallow the bulb, while floating blobs
  // higher up cast real moving shadows across the room.
  if (vIsWax > 0.5 && dist < 0.25) {
    discard;
  }
  gl_FragDepth = clamp(dist / max(pc.lightPosRange.w, 0.01), 0.0, 1.0);
}
