// See textures.hpp.

#include "renderer_internal.hpp"
#include "stb_image.h"

namespace lf {

TextureStore::~TextureStore() {
  if (!gpu.device) return;
  for (Texture &tex : slots) destroyTexture(tex);
  slots.clear();
  freeSlots.clear();
  if (sampler) vkDestroySampler(gpu.device, sampler, nullptr);
  if (pool) vkDestroyDescriptorPool(gpu.device, pool, nullptr);
  if (setLayout) vkDestroyDescriptorSetLayout(gpu.device, setLayout, nullptr);
}

void TextureStore::destroyTexture(Texture &tex) {
  if (tex.view) vkDestroyImageView(gpu.device, tex.view, nullptr);
  if (tex.image) vmaDestroyImage(gpu.allocator, tex.image, tex.alloc);
  tex = Texture{};
}

bool TextureStore::create(char *error, size_t cap) {
  capacity = std::max<uint32_t>(gpu.maxBindlessTextures, 16u);

  VkDescriptorSetLayoutBinding binding{
    .binding = 0,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = capacity,
    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
  };
  VkDescriptorBindingFlags bindingFlags =
    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
    VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
    .bindingCount = 1,
    .pBindingFlags = &bindingFlags,
  };
  VkDescriptorSetLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .pNext = &flagsInfo,
    .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
    .bindingCount = 1,
    .pBindings = &binding,
  };
  if (vkCreateDescriptorSetLayout(gpu.device, &layoutInfo, nullptr, &setLayout) != VK_SUCCESS) {
    say(error, cap, "bindless texture set layout failed");
    return false;
  }

  VkDescriptorPoolSize poolSize{
    .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = capacity,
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

int32_t TextureStore::uploadPixels(const void *pixels, VkDeviceSize byteSize,
                                   uint32_t width, uint32_t height,
                                   VkFormat format, uint32_t *outMipLevels,
                                   char *error, size_t cap) {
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
  if (!canBlit) mipLevels = 1;

  Texture tex;
  tex.width = width;
  tex.height = height;
  tex.mipLevels = mipLevels;

  Allocation staging;
  if (!gpu.allocateShared(staging, byteSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    freeSlots.push_back(slot);
    say(error, cap, "texture staging buffer failed");
    return -1;
  }
  std::memcpy(staging.mapped, pixels, size_t(byteSize));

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
    VkImageMemoryBarrier toDst{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = tex.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toDst);

    VkBufferImageCopy copyRegion{
      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .imageExtent = {width, height, 1},
    };
    vkCmdCopyBufferToImage(cmd, staging.buffer, tex.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);

    int32_t mipW = int32_t(width);
    int32_t mipH = int32_t(height);
    for (uint32_t m = 1; m < mipLevels; ++m) {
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
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mipLevels - 1, 1, 0, 1},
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
    ok = vkQueueSubmit(gpu.queue, 1, &submit, fence) == VK_SUCCESS &&
         vkWaitForFences(gpu.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &cmd);
  if (fence) vkDestroyFence(gpu.device, fence, nullptr);
  gpu.release(staging);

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

void TextureStore::remove(int32_t index) {
  if (index < 0 || size_t(index) >= slots.size()) return;
  if (slots[size_t(index)].image == VK_NULL_HANDLE) return;
  vkDeviceWaitIdle(gpu.device);
  destroyTexture(slots[size_t(index)]);
  freeSlots.push_back(uint32_t(index));
}

}  // namespace lf
