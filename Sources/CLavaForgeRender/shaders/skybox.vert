#version 450

// Fullscreen triangle at z = 1.0 (far plane) reconstructing the world-space
// view ray for each pixel from inverse(viewProj). Uses the shared PushConstants
// layout so no extra push-constant upload is needed at the end of Pass 1.

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) out vec3 vDir;

const vec2 kPos[3] = vec2[3](
  vec2(-1.0, -1.0),
  vec2( 3.0, -1.0),
  vec2(-1.0,  3.0)
);

void main() {
  vec2 ndc = kPos[gl_VertexIndex];
  gl_Position = vec4(ndc, 1.0, 1.0);
  mat4 invVP = inverse(pc.viewProj);
  vec4 worldFar = invVP * vec4(ndc, 1.0, 1.0);
  vDir = worldFar.xyz / worldFar.w - pc.eye.xyz;
}
