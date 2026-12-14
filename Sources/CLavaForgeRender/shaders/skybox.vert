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
  // With large far/near ratios (e.g. 262144 / 0.1 on planets), unprojecting at
  // z = 1.0 suffers catastrophic float32 cancellation in worldFar.w. Near z = 0
  // has full 24-bit precision when eye is at the origin (camera-relative mode),
  // and z = 0.9 keeps both a long lever arm and good w precision otherwise.
  float z = dot(pc.eye.xyz, pc.eye.xyz) < 1.0 ? 0.0 : 0.9;
  mat4 invVP = inverse(pc.viewProj);
  vec4 worldPt = invVP * vec4(ndc, z, 1.0);
  vDir = worldPt.xyz / worldPt.w - pc.eye.xyz;
}
