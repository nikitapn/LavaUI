#version 450
// Unlit 3D overlay geometry (transform gizmos): position + sRGB RGBA color.

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
} pc;

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec4 inColor;

layout(location = 0) out vec4 vColor;

void main() {
  gl_Position = pc.viewProj * vec4(inPos, 1.0);
  vColor = inColor;
}
