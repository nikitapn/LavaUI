#version 450
// Any mesh, many times: the vertex comes from the mesh's buffer, everything
// about the copy being drawn from the instance table. An indirect draw per
// mesh starts at that mesh's first instance (`firstInstance`), so
// `gl_InstanceIndex` is already the row.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

struct Instance {
  mat4 model;
  // The model's inverse transpose, the columns of its upper 3x3: right for
  // normals under any scale, which an imported model brings.
  vec4 normalColumns[3];
  // sRGB.
  vec4 color;
  // x: checker squares per side (0 = none); y: selected; z: cube edges;
  // w: emissive share.
  vec4 params;
  // x: 0 paint, 1 glass, 2 wax. Glass: y the index of refraction, z the
  // thickness in world units. Wax: y and z the heights, in the mesh's own
  // space, of the bulb and of the coolest point above it; w how bright its
  // bulb is, 1 at the one the wax was tuned under.
  vec4 material;
  // x: metallic (0..1), y: perceptual roughness (0.04..1).
  vec4 pbr;
};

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
layout(location = 3) flat out vec4 vColor;
layout(location = 4) flat out vec4 vParams;
layout(location = 5) flat out vec4 vMaterial;
layout(location = 6) out vec2 vUv;
layout(location = 7) flat out vec4 vPbr;

void main() {
  Instance inst = items[gl_InstanceIndex];
  vec4 world = inst.model * vec4(inPosition, 1.0);
  mat3 normalMatrix = mat3(inst.normalColumns[0].xyz, inst.normalColumns[1].xyz,
                           inst.normalColumns[2].xyz);
  vNormal = normalMatrix * inNormal;
  vLocal = inPosition;
  vWorld = world.xyz;
  vColor = inst.color;
  vParams = inst.params;
  vMaterial = inst.material;
  vUv = inUv;
  vPbr = inst.pbr;
  gl_Position = pc.viewProj * world;
}
