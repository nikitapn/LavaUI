// See textures.hpp.

#include "renderer_internal.hpp"
#include "stb_image.h"

namespace lf {

TextureStore::~TextureStore() {
  if (!gpu.device) return;
  gpu.waitForDevice();
  for (Retired &r : retired) freeRetired(r);
  retired.clear();
  freeRetired(unfenced);
  destroyTexture(skyboxCube);
  destroyTexture(dummyCube);
  for (Texture &tex : slots) destroyTexture(tex);
  slots.clear();
  freeSlots.clear();
  if (cubeSampler) vkDestroySampler(gpu.device, cubeSampler, nullptr);
  if (sampler) vkDestroySampler(gpu.device, sampler, nullptr);
  if (pool) vkDestroyDescriptorPool(gpu.device, pool, nullptr);
  if (setLayout) vkDestroyDescriptorSetLayout(gpu.device, setLayout, nullptr);
}

void TextureStore::freeRetired(Retired &r) {
  if (r.fence) vkDestroyFence(gpu.device, r.fence, nullptr);
  if (r.cmd) vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &r.cmd);
  gpu.release(r.staging);
  for (auto &[slot, tex] : r.textures) {
    destroyTexture(tex);
    if (slot != UINT32_MAX) freeSlots.push_back(slot);
  }
  r = Retired{};
}

void TextureStore::collectRetired() {
  if (!unfenced.textures.empty()) {
    VkFenceCreateInfo fi{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(gpu.device, &fi, nullptr, &unfenced.fence) == VK_SUCCESS &&
        gpu.submitQueue(0, nullptr, unfenced.fence) == VK_SUCCESS) {
      retired.push_back(std::move(unfenced));
      unfenced = Retired{};
    } else {
      gpu.waitForDevice();
      freeRetired(unfenced);
    }
  }
  size_t keep = 0;
  for (size_t i = 0; i < retired.size(); ++i) {
    if (vkGetFenceStatus(gpu.device, retired[i].fence) == VK_SUCCESS) {
      freeRetired(retired[i]);
    } else {
      if (keep != i) retired[keep] = std::move(retired[i]);
      ++keep;
    }
  }
  retired.resize(keep);
}

void TextureStore::destroyTexture(Texture &tex) {
  if (!tex.external) {
    if (tex.view) vkDestroyImageView(gpu.device, tex.view, nullptr);
    if (tex.image) vmaDestroyImage(gpu.allocator, tex.image, tex.alloc);
  }
  tex = Texture{};
}

bool TextureStore::create(char *error, size_t cap) {
  capacity = std::max<uint32_t>(gpu.maxBindlessTextures, 16u);

  const VkShaderStageFlags texStages =
    VK_SHADER_STAGE_FRAGMENT_BIT |
    (gpu.hasTessellation ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : 0u);
  VkDescriptorSetLayoutBinding bindings[2] = {
    {
      .binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = capacity,
      .stageFlags = texStages,
    },
    {
      .binding = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
  };
  VkDescriptorBindingFlags bindingFlags[2] = {
    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
      VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
    VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
  };
  VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
    .bindingCount = 2,
    .pBindingFlags = bindingFlags,
  };
  VkDescriptorSetLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .pNext = &flagsInfo,
    .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
    .bindingCount = 2,
    .pBindings = bindings,
  };
  if (vkCreateDescriptorSetLayout(gpu.device, &layoutInfo, nullptr, &setLayout) != VK_SUCCESS) {
    say(error, cap, "bindless texture set layout failed");
    return false;
  }

  VkDescriptorPoolSize poolSize{
    .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = capacity + 1,
  };
  VkDescriptorPoolCreateInfo poolInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
    .maxSets = 1,
    .poolSizeCount = 1,
    .pPoolSizes = &poolSize,
  };
  if (vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
    say(error, cap, "bindless texture descriptor pool failed");
    return false;
  }

  VkDescriptorSetAllocateInfo allocInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
    .descriptorPool = pool,
    .descriptorSetCount = 1,
    .pSetLayouts = &setLayout,
  };
  if (vkAllocateDescriptorSets(gpu.device, &allocInfo, &set) != VK_SUCCESS) {
    say(error, cap, "bindless texture descriptor set failed");
    return false;
  }

  VkSamplerCreateInfo samplerInfo{
    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
    .magFilter = VK_FILTER_LINEAR,
    .minFilter = VK_FILTER_LINEAR,
    .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
    .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
    .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
    .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
    .anisotropyEnable = gpu.maxAnisotropy > 1.0f ? VK_TRUE : VK_FALSE,
    .maxAnisotropy = gpu.maxAnisotropy,
    .minLod = 0.0f,
    .maxLod = VK_LOD_CLAMP_NONE,
  };
  if (vkCreateSampler(gpu.device, &samplerInfo, nullptr, &sampler) != VK_SUCCESS) {
    say(error, cap, "bindless texture sampler failed");
    return false;
  }
  VkSamplerCreateInfo cubeSamplerInfo = samplerInfo;
  cubeSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  cubeSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  cubeSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (vkCreateSampler(gpu.device, &cubeSamplerInfo, nullptr, &cubeSampler) != VK_SUCCESS) {
    say(error, cap, "cubemap sampler failed");
    return false;
  }

  // Bind a 1x1 black cubemap at binding 1 so shaders always see a valid
  // `samplerCube` even when no skybox is loaded.
  static const uint8_t kBlack[4] = {0, 0, 0, 255};
  const void *dummyFaces[6] = {kBlack, kBlack, kBlack, kBlack, kBlack, kBlack};
  if (!uploadCubemap(dummyFaces, 4, 1, VK_FORMAT_R8G8B8A8_SRGB, dummyCube,
                     error, cap)) {
    return false;
  }
  bindSkyboxView(dummyCube.view);
  return true;
}

int32_t TextureStore::addEncoded(const uint8_t *bytes, size_t byteCount,
                                 bool srgb, char *error, size_t cap) {
  if (!bytes || byteCount == 0 || byteCount > size_t(INT32_MAX)) {
    say(error, cap, "empty or oversized encoded texture");
    return -1;
  }
  int w = 0, h = 0, comp = 0;
  stbi_uc *pixels = stbi_load_from_memory(bytes, int(byteCount), &w, &h, &comp, 4);
  if (!pixels || w <= 0 || h <= 0) {
    say(error, cap, "stb_image decode failed: %s",
        stbi_failure_reason() ? stbi_failure_reason() : "unknown");
    if (pixels) stbi_image_free(pixels);
    return -1;
  }
  const int32_t slot = addRgba8(pixels, uint32_t(w), uint32_t(h), srgb, error, cap);
  stbi_image_free(pixels);
  return slot;
}

namespace {

uint16_t floatToHalf(float f) {
  if (!std::isfinite(f) || f <= 0.0f) return 0;
  f = std::min(f, 65504.0f);
  uint32_t x = 0;
  std::memcpy(&x, &f, sizeof x);
  const uint32_t exp = (x >> 23) & 0xFFu;
  const uint32_t mant = x & 0x7FFFFFu;
  if (exp <= 112) {
    // Subnormal or underflow to zero.
    const int shift = 113 - int(exp);
    if (shift > 24) return 0;
    const uint32_t m = (0x800000u | mant) >> (shift + 13);
    return uint16_t(m);
  }
  return uint16_t(((exp - 112) << 10) | (mant >> 13));
}

}  // namespace

int32_t TextureStore::addHdr(const uint8_t *bytes, size_t byteCount,
                             float &outMaxLod, char *error, size_t cap) {
  outMaxLod = 0.0f;
  if (!bytes || byteCount == 0 || byteCount > size_t(INT32_MAX)) {
    say(error, cap, "empty or oversized HDR environment");
    return -1;
  }
  int w = 0, h = 0, comp = 0;
  float *pixels = stbi_loadf_from_memory(bytes, int(byteCount), &w, &h, &comp, 4);
  if (!pixels || w <= 0 || h <= 0) {
    say(error, cap, "HDR decode failed: %s",
        stbi_failure_reason() ? stbi_failure_reason() : "unknown");
    if (pixels) stbi_image_free(pixels);
    return -1;
  }
  const size_t count = size_t(w) * size_t(h) * 4;
  std::vector<uint16_t> half(count);
  for (size_t i = 0; i < count; ++i) {
    half[i] = floatToHalf(pixels[i]);
  }
  stbi_image_free(pixels);

  uint32_t mipLevels = 1;
  const int32_t slot = uploadPixels(
    half.data(), VkDeviceSize(count) * sizeof(uint16_t),
    uint32_t(w), uint32_t(h), VK_FORMAT_R16G16B16A16_SFLOAT,
    &mipLevels, error, cap);
  if (slot >= 0) outMaxLod = float(mipLevels > 0 ? mipLevels - 1 : 0);
  return slot;
}

int32_t TextureStore::addRgba8(const uint8_t *rgba, uint32_t width,
                               uint32_t height, bool srgb,
                               char *error, size_t cap) {
  if (!rgba || width == 0 || height == 0) {
    say(error, cap, "texture needs non-zero dimensions and pixels");
    return -1;
  }
  const VkFormat format = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
  return uploadPixels(rgba, VkDeviceSize(width) * VkDeviceSize(height) * 4,
                      width, height, format, nullptr, error, cap);
}

bool TextureStore::copyAndMip(Texture &tex, Allocation &staging,
                              bool rewrite, bool wait, VkBuffer source, VkDeviceSize offset) {
  VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = gpu.pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  bool ok = vkAllocateCommandBuffers(gpu.device, &cmdInfo, &cmd) == VK_SUCCESS &&
            vkCreateFence(gpu.device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
  if (ok) {
    VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &begin);

    // Transition all mips to TRANSFER_DST_OPTIMAL for staging copy + mip blits.
    // A texture being rewritten may still be read by frames already
    // submitted. The first scope of a barrier is every command earlier in
    // submission order on this queue, so waiting on all of them here is the
    // whole write-after-read dependency. Old contents are discarded
    // (UNDEFINED), since every level is written again.
    VkImageMemoryBarrier toDst{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = tex.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, tex.mipLevels, 0, 1},
    };
    vkCmdPipelineBarrier(cmd,
                         rewrite ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                                 : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toDst);

    VkBufferImageCopy copyRegion{
      .bufferOffset = offset,
      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .imageExtent = {tex.width, tex.height, 1},
    };
    vkCmdCopyBufferToImage(cmd, source ? source : staging.buffer, tex.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);

    int32_t mipW = int32_t(tex.width);
    int32_t mipH = int32_t(tex.height);
    for (uint32_t m = 1; m < tex.mipLevels; ++m) {
      VkImageMemoryBarrier toSrc{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tex.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 1, 0, 1},
      };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &toSrc);

      const int32_t nextW = std::max(1, mipW / 2);
      const int32_t nextH = std::max(1, mipH / 2);
      VkImageBlit blit{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 0, 1},
        .srcOffsets = {{0, 0, 0}, {mipW, mipH, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1},
        .dstOffsets = {{0, 0, 0}, {nextW, nextH, 1}},
      };
      vkCmdBlitImage(cmd, tex.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     1, &blit, VK_FILTER_LINEAR);

      VkImageMemoryBarrier toRead{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tex.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 1, 0, 1},
      };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &toRead);
      mipW = nextW;
      mipH = nextH;
    }

    VkImageMemoryBarrier lastToRead{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = tex.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, tex.mipLevels - 1, 1, 0, 1},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &lastToRead);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit{
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
    };
    ok = gpu.submitQueue(1, &submit, fence) == VK_SUCCESS;
    if (ok && !wait) {
      Retired upload;
      upload.staging = staging;
      staging = Allocation{};
      upload.fence = fence;
      upload.cmd = cmd;
      retired.push_back(std::move(upload));
      return true;
    }
    if (ok) ok = vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &cmd);
  if (fence) vkDestroyFence(gpu.device, fence, nullptr);
  return ok;
}

int32_t TextureStore::uploadPixels(const void *pixels, VkDeviceSize byteSize,
                                   uint32_t width, uint32_t height,
                                   VkFormat format, uint32_t *outMipLevels,
                                   char *error, size_t cap, VkBuffer source, VkDeviceSize offset) {
  collectRetired();
  uint32_t slot = UINT32_MAX;
  if (!freeSlots.empty()) {
    slot = freeSlots.back();
    freeSlots.pop_back();
  } else if (slots.size() < capacity) {
    slot = uint32_t(slots.size());
    slots.emplace_back();
  } else {
    say(error, cap, "bindless texture table full (%u)", capacity);
    return -1;
  }

  uint32_t mipLevels = 1;
  for (uint32_t d = std::max(width, height); d > 1; d >>= 1) ++mipLevels;

  // Check if the format supports linear blitting for GPU mipmap generation.
  VkFormatProperties fmtProps{};
  vkGetPhysicalDeviceFormatProperties(gpu.physical, format, &fmtProps);
  const bool canBlit =
    (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0 &&
    (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0 &&
    (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
  if (!canBlit || source) mipLevels = 1; // Flood shaders fetch level zero only.

  Texture tex;
  tex.width = width;
  tex.height = height;
  tex.mipLevels = mipLevels;
  tex.format = format;

  Allocation staging;
  if (!source && !gpu.allocateShared(staging, byteSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    freeSlots.push_back(slot);
    say(error, cap, "texture staging buffer failed");
    return -1;
  }
  if (!source) std::memcpy(staging.mapped, pixels, size_t(byteSize));

  VkImageCreateInfo imgInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = format,
    .extent = {width, height, 1},
    .mipLevels = mipLevels,
    .arrayLayers = 1,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
             VK_IMAGE_USAGE_SAMPLED_BIT,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VmaAllocationCreateInfo allocInfo{};
  allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  if (vmaCreateImage(gpu.allocator, &imgInfo, &allocInfo, &tex.image,
                     &tex.alloc, nullptr) != VK_SUCCESS) {
    gpu.release(staging);
    freeSlots.push_back(slot);
    say(error, cap, "texture image allocation failed (%ux%u)", width, height);
    return -1;
  }

  const bool ok = copyAndMip(tex, staging, false, false, source, offset);
  gpu.release(staging); // no-op when async upload took ownership

  if (!ok) {
    destroyTexture(tex);
    freeSlots.push_back(slot);
    say(error, cap, "texture upload / mipmap generation failed");
    return -1;
  }

  VkImageViewCreateInfo viewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = tex.image,
    .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = format,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1},
  };
  if (vkCreateImageView(gpu.device, &viewInfo, nullptr, &tex.view) != VK_SUCCESS) {
    destroyTexture(tex);
    freeSlots.push_back(slot);
    say(error, cap, "texture image view failed");
    return -1;
  }

  VkDescriptorImageInfo imgDesc{
    .sampler = sampler,
    .imageView = tex.view,
    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = set,
    .dstBinding = 0,
    .dstArrayElement = slot,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &imgDesc,
  };
  vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
  slots[slot] = tex;
  if (outMipLevels) *outMipLevels = mipLevels;
  return int32_t(slot);
}

bool TextureStore::updateRgba8(int32_t index, const uint8_t *rgba,
                               uint32_t width, uint32_t height,
                               char *error, size_t cap) {
  if (index < 0 || size_t(index) >= slots.size() ||
      slots[size_t(index)].image == VK_NULL_HANDLE) {
    say(error, cap, "no texture in slot %d", index);
    return false;
  }
  Texture &tex = slots[size_t(index)];
  if (tex.format != VK_FORMAT_R8G8B8A8_SRGB && tex.format != VK_FORMAT_R8G8B8A8_UNORM) {
    say(error, cap, "texture %d is not RGBA8", index);
    return false;
  }
  if (!rgba || width != tex.width || height != tex.height) {
    say(error, cap, "texture %d is %ux%u, not %ux%u", index, tex.width,
        tex.height, width, height);
    return false;
  }
  const VkDeviceSize byteSize = VkDeviceSize(width) * VkDeviceSize(height) * 4;
  Allocation staging;
  if (!gpu.allocateShared(staging, byteSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    say(error, cap, "texture staging buffer failed");
    return false;
  }
  std::memcpy(staging.mapped, rgba, size_t(byteSize));
  // The descriptor keeps naming the same view, so nothing is rebound.
  const bool ok = copyAndMip(tex, staging, true);
  gpu.release(staging);
  if (!ok) say(error, cap, "texture update failed");
  return ok;
}

void TextureStore::remove(int32_t index) {
  if (index < 0 || size_t(index) >= slots.size()) return;
  if (slots[size_t(index)].image == VK_NULL_HANDLE && !slots[size_t(index)].external) return;
  unfenced.textures.emplace_back(uint32_t(index), slots[size_t(index)]);
  slots[size_t(index)] = Texture{};
}

int32_t TextureStore::addExternalView(VkImageView view, uint32_t width,
                                      uint32_t height, char *error, size_t cap) {
  if (view == VK_NULL_HANDLE || width == 0 || height == 0) {
    say(error, cap, "invalid external texture view");
    return -1;
  }
  collectRetired();
  uint32_t slot = 0;
  if (!freeSlots.empty()) {
    slot = freeSlots.back();
    freeSlots.pop_back();
  } else {
    if (slots.size() >= capacity) {
      say(error, cap, "texture store full (%u)", capacity);
      return -1;
    }
    slot = uint32_t(slots.size());
    slots.emplace_back();
  }

  Texture tex;
  tex.view = view;
  tex.width = width;
  tex.height = height;
  tex.mipLevels = 1;
  tex.format = VK_FORMAT_R8G8B8A8_UNORM;
  tex.external = true;

  VkDescriptorImageInfo imgDesc{
    .sampler = sampler,
    .imageView = view,
    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = set,
    .dstBinding = 0,
    .dstArrayElement = slot,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &imgDesc,
  };
  vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
  slots[slot] = tex;
  return int32_t(slot);
}

bool TextureStore::updateExternalView(int32_t index, VkImageView view,
                                      uint32_t width, uint32_t height) {
  if (index < 0 || size_t(index) >= slots.size() || !slots[size_t(index)].external ||
      view == VK_NULL_HANDLE) {
    return false;
  }
  Texture &tex = slots[size_t(index)];
  tex.view = view;
  tex.width = width;
  tex.height = height;

  VkDescriptorImageInfo imgDesc{
    .sampler = sampler,
    .imageView = view,
    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = set,
    .dstBinding = 0,
    .dstArrayElement = uint32_t(index),
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &imgDesc,
  };
  vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
  return true;
}

void TextureStore::bindSkyboxView(VkImageView view) {
  VkDescriptorImageInfo imgDesc{
    .sampler = cubeSampler,
    .imageView = view,
    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = set,
    .dstBinding = 1,
    .dstArrayElement = 0,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &imgDesc,
  };
  vkUpdateDescriptorSets(gpu.device, 1, &write, 0, nullptr);
}

bool TextureStore::uploadCubemap(const void *facePixels[6],
                                 VkDeviceSize faceByteSize, uint32_t size,
                                 VkFormat format, Texture &outTex,
                                 char *error, size_t cap) {
  uint32_t mipLevels = 1;
  for (uint32_t d = size; d > 1; d >>= 1) ++mipLevels;

  VkFormatProperties fmtProps{};
  vkGetPhysicalDeviceFormatProperties(gpu.physical, format, &fmtProps);
  const bool canBlit =
    (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0 &&
    (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0 &&
    (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
  if (!canBlit) mipLevels = 1;

  Texture tex;
  tex.width = size;
  tex.height = size;
  tex.mipLevels = mipLevels;

  Allocation staging;
  const VkDeviceSize totalSize = faceByteSize * 6;
  if (!gpu.allocateShared(staging, totalSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    say(error, cap, "cubemap staging buffer failed");
    return false;
  }
  auto *dst = static_cast<uint8_t *>(staging.mapped);
  for (uint32_t f = 0; f < 6; ++f) {
    std::memcpy(dst + f * faceByteSize, facePixels[f], size_t(faceByteSize));
  }

  VkImageCreateInfo imgInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = format,
    .extent = {size, size, 1},
    .mipLevels = mipLevels,
    .arrayLayers = 6,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
             VK_IMAGE_USAGE_SAMPLED_BIT,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VmaAllocationCreateInfo allocInfo{};
  allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  if (vmaCreateImage(gpu.allocator, &imgInfo, &allocInfo, &tex.image,
                     &tex.alloc, nullptr) != VK_SUCCESS) {
    gpu.release(staging);
    say(error, cap, "cubemap image allocation failed (%ux%u)", size, size);
    return false;
  }

  VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = gpu.pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence = VK_NULL_HANDLE;
  bool ok =
    vkAllocateCommandBuffers(gpu.device, &cmdInfo, &cmd) == VK_SUCCESS &&
    vkCreateFence(gpu.device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
  if (ok) {
    VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    ok = vkBeginCommandBuffer(cmd, &begin) == VK_SUCCESS;
  }
  if (ok) {
    VkImageMemoryBarrier toDst{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = tex.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 6},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &toDst);

    VkBufferImageCopy regions[6]{};
    for (uint32_t f = 0; f < 6; ++f) {
      regions[f] = VkBufferImageCopy{
        .bufferOffset = f * faceByteSize,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, f, 1},
        .imageExtent = {size, size, 1},
      };
    }
    vkCmdCopyBufferToImage(cmd, staging.buffer, tex.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 6, regions);

    int32_t mipSize = int32_t(size);
    for (uint32_t level = 1; level < mipLevels; ++level) {
      VkImageMemoryBarrier prevToSrc{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tex.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 6},
      };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                           0, nullptr, 0, nullptr, 1, &prevToSrc);

      const int32_t nextSize = std::max(mipSize / 2, 1);
      VkImageBlit blit{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 6},
        .srcOffsets = {{0, 0, 0}, {mipSize, mipSize, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 6},
        .dstOffsets = {{0, 0, 0}, {nextSize, nextSize, 1}},
      };
      vkCmdBlitImage(cmd,
                     tex.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     1, &blit, VK_FILTER_LINEAR);

      VkImageMemoryBarrier prevToRead{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tex.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 6},
      };
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                           0, nullptr, 0, nullptr, 1, &prevToRead);
      mipSize = nextSize;
    }

    VkImageMemoryBarrier lastToRead{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = tex.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mipLevels - 1, 1, 0, 6},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &lastToRead);

    ok = vkEndCommandBuffer(cmd) == VK_SUCCESS;
  }
  if (ok) {
    VkSubmitInfo submit{
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
    };
    ok = gpu.submitQueue(1, &submit, fence) == VK_SUCCESS &&
         vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &cmd);
  if (fence) vkDestroyFence(gpu.device, fence, nullptr);
  gpu.release(staging);

  if (!ok) {
    destroyTexture(tex);
    say(error, cap, "cubemap upload / mipmap generation failed");
    return false;
  }

  VkImageViewCreateInfo viewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = tex.image,
    .viewType = VK_IMAGE_VIEW_TYPE_CUBE,
    .format = format,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 6},
  };
  if (vkCreateImageView(gpu.device, &viewInfo, nullptr, &tex.view) != VK_SUCCESS) {
    destroyTexture(tex);
    say(error, cap, "cubemap image view failed");
    return false;
  }
  outTex = tex;
  return true;
}

bool TextureStore::setSkyboxCubemap(const uint8_t *const faceBytes[6],
                                    const size_t faceSizes[6],
                                    float &outMaxLod, char *error, size_t cap) {
  outMaxLod = 0.0f;
  if (!faceBytes || !faceSizes) {
    say(error, cap, "null cubemap face array");
    return false;
  }
  for (int f = 0; f < 6; ++f) {
    if (!faceBytes[f] || faceSizes[f] == 0 || faceSizes[f] > size_t(INT32_MAX)) {
      say(error, cap, "empty or oversized cubemap face %d", f);
      return false;
    }
  }
  const bool isHdr =
    stbi_is_hdr_from_memory(faceBytes[0], int(faceSizes[0])) != 0;

  uint32_t side = 0;
  Texture made;
  bool ok = false;
  if (isHdr) {
    std::vector<uint16_t> halfFaces[6];
    const void *ptrs[6]{};
    for (int f = 0; f < 6; ++f) {
      int w = 0, h = 0, comp = 0;
      float *px = stbi_loadf_from_memory(faceBytes[f], int(faceSizes[f]),
                                         &w, &h, &comp, 4);
      if (!px || w <= 0 || h <= 0 || w != h ||
          (f > 0 && uint32_t(w) != side)) {
        if (px) stbi_image_free(px);
        say(error, cap, "cubemap face %d invalid or mismatched (%dx%d)", f, w, h);
        return false;
      }
      side = uint32_t(w);
      const size_t count = size_t(side) * size_t(side) * 4;
      halfFaces[f].resize(count);
      for (size_t i = 0; i < count; ++i) halfFaces[f][i] = floatToHalf(px[i]);
      stbi_image_free(px);
      ptrs[f] = halfFaces[f].data();
    }
    ok = uploadCubemap(ptrs, VkDeviceSize(side) * side * 4 * sizeof(uint16_t),
                       side, VK_FORMAT_R16G16B16A16_SFLOAT, made, error, cap);
  } else {
    stbi_uc *decoded[6]{};
    const void *ptrs[6]{};
    for (int f = 0; f < 6; ++f) {
      int w = 0, h = 0, comp = 0;
      decoded[f] = stbi_load_from_memory(faceBytes[f], int(faceSizes[f]),
                                         &w, &h, &comp, 4);
      if (!decoded[f] || w <= 0 || h <= 0 || w != h ||
          (f > 0 && uint32_t(w) != side)) {
        for (int j = 0; j <= f; ++j) {
          if (decoded[j]) stbi_image_free(decoded[j]);
        }
        say(error, cap, "cubemap face %d invalid or mismatched (%dx%d)", f, w, h);
        return false;
      }
      side = uint32_t(w);
      ptrs[f] = decoded[f];
    }
    ok = uploadCubemap(ptrs, VkDeviceSize(side) * side * 4,
                       side, VK_FORMAT_R8G8B8A8_SRGB, made, error, cap);
    for (int f = 0; f < 6; ++f) stbi_image_free(decoded[f]);
  }
  if (!ok) return false;

  gpu.waitForDevice();
  destroyTexture(skyboxCube);
  skyboxCube = made;
  hasSkybox = true;
  bindSkyboxView(skyboxCube.view);
  outMaxLod = float(skyboxCube.mipLevels > 0 ? skyboxCube.mipLevels - 1 : 0);
  return true;
}

void TextureStore::clearSkybox() {
  if (!hasSkybox) return;
  gpu.waitForDevice();
  bindSkyboxView(dummyCube.view);
  destroyTexture(skyboxCube);
  hasSkybox = false;
}

}  // namespace lf
