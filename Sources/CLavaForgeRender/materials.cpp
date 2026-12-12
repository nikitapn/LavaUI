// See materials.hpp.

#include "renderer_internal.hpp"

namespace lf {

GpuMaterial MaterialStore::pack(const LFMaterial &in) {
  GpuMaterial out{};
  std::memcpy(out.color, in.color, sizeof out.color);
  out.pbr[0] = std::clamp(in.metallic, 0.0f, 1.0f);
  out.pbr[1] = in.roughness > 0.0f ? std::clamp(in.roughness, 0.04f, 1.0f) : 0.45f;
  out.pbr[2] = std::clamp(in.emissive, 0.0f, 1.0f);
  out.pbr[3] = std::clamp(in.normal_strength, 0.0f, 1.0f);
  const uint32_t model = in.shading_model <= LF_SHADING_TERRAIN ? in.shading_model : LF_SHADING_PBR;
  out.params[0] = float(model);
  out.params[1] = in.ior > 0.0f ? in.ior : 1.5f;
  out.params[2] = std::max(in.thickness, 0.0f);
  out.params[3] = std::max(in.checker, 0.0f);
  out.textures[0] = in.albedo_tex;
  out.textures[1] = in.normal_tex;
  out.textures[2] = in.mr_tex;
  out.textures[3] = in.emissive_tex;
  return out;
}

GpuMaterial MaterialStore::fromInstance(const LFInstance &in) {
  LFMaterial m{};
  std::memcpy(m.color, in.color, sizeof m.color);
  m.metallic = in.metallic;
  m.roughness = in.roughness;
  m.emissive = in.emissive;
  m.normal_strength = 1.0f;
  m.shading_model = in.glass ? LF_SHADING_GLASS : LF_SHADING_PBR;
  m.ior = in.ior;
  m.thickness = in.thickness;
  m.checker = in.checker;
  m.albedo_tex = -1;
  m.normal_tex = -1;
  m.mr_tex = -1;
  m.emissive_tex = -1;
  return pack(m);
}

GpuMaterial MaterialStore::fromVolume(const LFVolume &in) {
  LFMaterial m{};
  std::memcpy(m.color, in.color, sizeof m.color);
  m.metallic = 0.0f;
  m.roughness = 0.18f;
  m.emissive = in.emissive;
  m.normal_strength = 1.0f;
  m.shading_model = LF_SHADING_WAX;
  m.albedo_tex = -1;
  m.normal_tex = -1;
  m.mr_tex = -1;
  m.emissive_tex = -1;
  return pack(m);
}

uint32_t MaterialStore::shadingModel(const GpuMaterial &m) {
  return uint32_t(m.params[0] + 0.5f);
}

uint32_t MaterialStore::add(const LFMaterial &in, char * /*error*/, size_t /*cap*/) {
  const uint32_t handle = next++;
  entries[handle] = pack(in);
  return handle;
}

void MaterialStore::update(uint32_t handle, const LFMaterial &in) {
  auto it = entries.find(handle);
  if (it == entries.end()) return;
  it->second = pack(in);
}

void MaterialStore::remove(uint32_t handle) {
  entries.erase(handle);
}

const GpuMaterial *MaterialStore::find(uint32_t handle) const {
  auto it = entries.find(handle);
  return it == entries.end() ? nullptr : &it->second;
}

bool MaterialStore::upload(Allocation &dst, VkDescriptorSet sceneSet,
                           const std::vector<GpuMaterial> &table) const {
  const VkDeviceSize count = std::max<VkDeviceSize>(16, table.size());
  const VkDeviceSize want = count * sizeof(GpuMaterial);
  if (dst.size < want) {
    gpu.release(dst);
    if (!gpu.allocateShared(dst, want * 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
      return false;
    }
    VkDescriptorBufferInfo info{dst.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = sceneSet,
      .dstBinding = 6,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &info,
    };
    vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
  }
  if (!table.empty() && dst.mapped) {
    std::memcpy(dst.mapped, table.data(), table.size() * sizeof(GpuMaterial));
  }
  return true;
}

}  // namespace lf
