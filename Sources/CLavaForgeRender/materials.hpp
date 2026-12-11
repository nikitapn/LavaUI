// Materials as first-class objects: a GPU material table (one row per material,
// std430 SSBO at set 0 binding 6) with shading model (PBR, glass, wax, unlit),
// colour, metallic/roughness, emissive, normal-map strength and texture indices.
// Instances and volumes refer to a row by index.

#pragma once

// Included by renderer_internal.hpp, after gpu.hpp and the shared types.

namespace lf {

/// A row of the GPU material table, as the shaders read it (std430).
struct GpuMaterial {
  /// sRGB base colour, alpha last.
  float color[4];
  /// x: metallic (0..1), y: perceptual roughness (0.04..1), z: emissive (0..1),
  /// w: normal-map strength (0..1).
  float pbr[4];
  /// x: shading model (LF_SHADING_*), y: glass IOR, z: glass thickness (local),
  /// w: checker squares per side.
  float params[4];
  /// Texture indices (-1 = none): albedo, normal, metallic-roughness, emissive.
  int32_t textures[4];
};
static_assert(sizeof(GpuMaterial) == 64, "the shader's Material");

struct MaterialStore {
  explicit MaterialStore(Gpu &gpu) : gpu(gpu) {}
  MaterialStore(const MaterialStore &) = delete;
  MaterialStore &operator=(const MaterialStore &) = delete;

  Gpu &gpu;
  /// Persistent materials by the handle `add` returned.
  std::map<uint32_t, GpuMaterial> entries;
  uint32_t next = 1;

  uint32_t add(const LFMaterial &in, char *error, size_t cap);
  void update(uint32_t handle, const LFMaterial &in);
  void remove(uint32_t handle);
  const GpuMaterial *find(uint32_t handle) const;

  static GpuMaterial pack(const LFMaterial &in);
  static GpuMaterial fromInstance(const LFInstance &in);
  static GpuMaterial fromVolume(const LFVolume &in);
  static uint32_t shadingModel(const GpuMaterial &m);

  /// Grows `dst` if needed, rebinds `sceneSet` binding 6 when grown, and
  /// uploads `table` into it.
  bool upload(Allocation &dst, VkDescriptorSet sceneSet,
              const std::vector<GpuMaterial> &table) const;
};

}  // namespace lf
