#version 450
#extension GL_GOOGLE_include_directive : require
// Any mesh, many times: the vertex comes from the mesh's buffer, everything
// about the copy being drawn from the instance table, and surface properties
// from the GPU material table via `inst.materialIndex`. An indirect draw per
// mesh starts at that mesh's first instance (`firstInstance`), so
// `gl_InstanceIndex` is already the row.

#include "material.glsl"

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

layout(std430, set = 0, binding = 0) readonly buffer Instances {
  Instance items[];
};

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  // x: LF_DEBUG_* flags (1 normals, 2 wireframe); y: 1 while drawing edges.
  vec4 debug;
} pc;

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec3 vLocal;
layout(location = 2) out vec3 vWorld;
layout(location = 3) out vec2 vUv;
layout(location = 4) flat out uint vMaterialIndex;
layout(location = 5) flat out uint vFlags;
layout(location = 6) flat out float vScale;
layout(location = 7) flat out vec4 vWaxParams;

void main() {
  Instance inst = items[gl_InstanceIndex];
  vec4 world = inst.model * vec4(inPosition, 1.0);
  mat3 normalMatrix = mat3(inst.normalColumns[0].xyz, inst.normalColumns[1].xyz,
                           inst.normalColumns[2].xyz);
  vNormal = normalMatrix * inNormal;
  // Voxel noise and triplanar textures use continuous volume coordinates.
  // Non-voxel instances have zeroes in the padding of the normal matrix.
  vLocal = inPosition + vec3(inst.normalColumns[0].w, inst.normalColumns[1].w,
                             inst.normalColumns[2].w);
  vWorld = world.xyz;
  vUv = inUv;
  vMaterialIndex = inst.materialIndex;
  vFlags = inst.flags;
  vScale = inst.scale;
  vWaxParams = inst.waxParams;
  gl_Position = pc.viewProj * world;
}
