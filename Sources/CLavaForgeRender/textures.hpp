// Bindless texture store: owns the Vulkan descriptor set layout, pool,
// persistent bindless descriptor set (set = 2, binding = 0), trilinear +
// anisotropic repeat sampler, and GPU texture images with full mipmaps.
// Material rows reference textures directly by their 0-based bindless slot
// index (-1 = none).

#pragma once

// Included by renderer_internal.hpp, after gpu.hpp.

namespace lf {

struct Texture {
  VkImage image = VK_NULL_HANDLE;
  VmaAllocation alloc = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mipLevels = 1;
};

struct TextureStore {
  explicit TextureStore(Gpu &gpu) : gpu(gpu) {}
  TextureStore(const TextureStore &) = delete;
  TextureStore &operator=(const TextureStore &) = delete;
  ~TextureStore();

  Gpu &gpu;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  uint32_t capacity = 0;
  std::vector<Texture> slots;
  std::vector<uint32_t> freeSlots;

  /// Creates the bindless descriptor set layout, pool, set, and mipmapped
  /// anisotropic sampler.
  bool create(char *error, size_t cap);

  /// Decodes PNG/JPEG/etc. bytes with stb_image and uploads with mipmaps.
  /// Returns the 0-based bindless slot index, or -1 on error.
  int32_t addEncoded(const uint8_t *bytes, size_t byteCount, bool srgb,
                     char *error, size_t cap);

  /// Uploads RGBA8 pixels with full GPU-generated mipmaps.
  /// Returns the 0-based bindless slot index, or -1 on error.
  int32_t addRgba8(const uint8_t *rgba, uint32_t width, uint32_t height,
                   bool srgb, char *error, size_t cap);

  /// Decodes a Radiance `.hdr` equirectangular environment map with stb_image
  /// and uploads it as RGBA16F with full GPU-generated mipmaps for roughness
  /// IBL. Returns the 0-based bindless slot index (and writes `outMaxLod`), or
  /// -1 on error.
  int32_t addHdr(const uint8_t *bytes, size_t byteCount, float &outMaxLod,
                 char *error, size_t cap);

  /// Frees a bindless texture slot after the GPU finishes using it.
  void remove(int32_t index);

private:
  int32_t uploadPixels(const void *pixels, VkDeviceSize byteSize,
                       uint32_t width, uint32_t height, VkFormat format,
                       uint32_t *outMipLevels, char *error, size_t cap);
  void destroyTexture(Texture &tex);
};

}  // namespace lf
