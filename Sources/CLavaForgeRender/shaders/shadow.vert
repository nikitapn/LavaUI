#version 450
// Omnidirectional point-light shadow map vertex shader.
// Reads the exact same LFVertex + Instances SSBO as `mesh.vert` so both static
// meshes and GPU-extracted wax volumes cast shadows.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

struct Instance {
  mat4 model;
  vec4 normalColumns[3];
  vec4 color;
  vec4 params;
  vec4 material;
  vec4 pbr;
};

layout(std430, set = 0, binding = 0) readonly buffer Instances {
  Instance items[];
};

layout(push_constant) uniform ShadowPush {
  mat4 viewProj;
  vec4 lightPosRange; // xyz = light world position, w = shadow far plane
} pc;

layout(location = 0) out vec3 vWorld;
layout(location = 1) flat out float vIsWax;

void main() {
  Instance inst = items[gl_InstanceIndex];
  vec4 world = inst.model * vec4(inPosition, 1.0);
  vWorld = world.xyz;
  vIsWax = inst.material.x > 1.5 ? 1.0 : 0.0;
  gl_Position = pc.viewProj * world;
}
