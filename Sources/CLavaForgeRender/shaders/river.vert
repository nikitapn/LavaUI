#version 450

// A river at rest (lf_cms_rivers_mesh): planet-space vertices under the
// planet's own clip transform, as lake.vert's.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inVelocity; // m/s, downstream and downhill
layout(location = 2) in vec2 inUv;       // depth in metres, -1..1 across

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) out vec3 vLocal;
layout(location = 1) out vec3 vVelocity;
layout(location = 2) out vec2 vUv;

void main() {
  vLocal = inPosition;
  vVelocity = inVelocity;
  vUv = inUv;
  gl_Position = pc.viewProj * vec4(inPosition, 1.0);
}
