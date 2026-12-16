#version 450

// A lake's surface: the flat quads lf_cms_water_lakes built, in planet
// space. For this draw the push's viewProj is the planet's own clip
// transform (frame.cpp), because the Lights buffer that holds the planet's
// frame is bound to fragments only; lake.frag rebuilds the world position.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) out vec3 vLocal;

void main() {
  vLocal = inPosition;
  gl_Position = pc.viewProj * vec4(inPosition, 1.0);
}
