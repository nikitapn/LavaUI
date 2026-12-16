#version 450

// The ocean: a fullscreen triangle whose fragments intersect their view
// ray with the sea sphere (ocean.frag). The ray is built as skybox.vert
// builds it, for the same float reasons.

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
  gl_Position = vec4(ndc, 0.5, 1.0);
  float z = dot(pc.eye.xyz, pc.eye.xyz) < 1.0 ? 0.0 : 0.9;
  vec4 worldPt = inverse(pc.viewProj) * vec4(ndc, z, 1.0);
  vDir = worldPt.xyz / worldPt.w - pc.eye.xyz;
}
