// Shared GPU instance and material table layouts (std430), matching
// GpuInstance and GpuMaterial in renderer_internal.hpp / materials.hpp.

const uint kShadingPbr   = 0u;
const uint kShadingGlass = 1u;
const uint kShadingWax   = 2u;
const uint kShadingUnlit = 3u;

const uint kInstanceSelected  = 1u;
const uint kInstanceCubeEdges = 2u;

struct Instance {
  mat4 model;
  // The model's inverse transpose, the columns of its upper 3x3: right for
  // normals under any scale, which an imported model brings.
  vec4 normalColumns[3];
  uint materialIndex;
  uint flags;      // kInstanceSelected | kInstanceCubeEdges
  float scale;     // model uniform scale (for glass thickness in world units)
  float _pad;
  // Wax per-instance bounds & bulb scale: x = box_min.y, y = box_max.y,
  // z = bulb scale (1 at kReferenceBulb). Voxel terrain: x = planet radius
  // (0 for a flat volume), y = sea level above it, z = 1 under the ocean.
  vec4 waxParams;
};

struct Material {
  // sRGB base colour, alpha last.
  vec4 color;
  // x: metallic (0..1), y: perceptual roughness (0.04..1), z: emissive (0..1),
  // w: normal-map strength (0..1).
  vec4 pbr;
  // x: shading model (kShading*), y: glass IOR, z: glass thickness (local),
  // w: checker squares per side.
  vec4 params;
  // Texture indices (-1 = none): albedo, normal, metallic-roughness, emissive.
  ivec4 textures;
};

layout(std430, set = 0, binding = 6) readonly buffer Materials {
  Material materials[];
};
