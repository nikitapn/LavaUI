#version 450

// Pass-through vertex shader for tessellated static lakes (lake.tesc ->
// lake.tese -> lake.frag). Applies the water-level transition lift in planet
// space and hands the control point to the tessellation control shader.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) out vec3 vPos;
layout(location = 1) out vec3 vNorm;

void main() {
  vPos = inPosition + inNormal * (inUv.x * (1.0 - clamp(pc.debug.z, 0.0, 1.0)));
  vNorm = inNormal;
}
