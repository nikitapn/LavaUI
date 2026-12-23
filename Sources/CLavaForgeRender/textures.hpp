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
  VkFormat format = VK_FORMAT_UNDEFINED;
  /// True when the image/view are owned by an external subsystem (e.g. Canvas
  /// offscreen RenderWindow) and must not be destroyed by TextureStore.
  bool external = false;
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
  VkSampler cubeSampler = VK_NULL_HANDLE;
  uint32_t capacity = 0;
  std::vector<Texture> slots;
  std::vector<uint32_t> freeSlots;
  Texture dummyCube;
  Texture skyboxCube;
  bool hasSkybox = false;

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

  /// Binds an externally-owned `VkImageView` (in `SHADER_READ_ONLY_OPTIMAL`)
  /// into a bindless slot with zero copy. Caller retains ownership of the view.
  int32_t addExternalView(VkImageView view, uint32_t width, uint32_t height,
                          char *error, size_t cap);

  /// Updates an existing external bindless slot after its backing image was
  /// resized/recreated.
  bool updateExternalView(int32_t index, VkImageView view,
                          uint32_t width, uint32_t height);

  // The caller retains the source through its mesh retirement fence.
  int32_t addFloodGrid(VkBuffer source, VkDeviceSize offset, uint32_t width, uint32_t height,
                       char *error, size_t cap) {
    return uploadPixels(nullptr, 0, width, height, VK_FORMAT_R8G8B8A8_UNORM, nullptr,
                        error, cap, source, offset);
  }

  /// Rewrites an RGBA8 texture made by `addRgba8` (or `addEncoded`) with
  /// pixels of the same size, mips included, in its existing slot. Waits
  /// for the upload; frames already submitted finish reading the old
  /// pixels first. False with a reason in `error`.
  bool updateRgba8(int32_t index, const uint8_t *rgba, uint32_t width,
                   uint32_t height, char *error, size_t cap);

  /// Decodes a Radiance `.hdr` equirectangular environment map with stb_image
  /// and uploads it as RGBA16F with full GPU-generated mipmaps for roughness
  /// IBL. Returns the 0-based bindless slot index (and writes `outMaxLod`), or
  /// -1 on error.
  int32_t addHdr(const uint8_t *bytes, size_t byteCount, float &outMaxLod,
                 char *error, size_t cap);

  /// Decodes 6 encoded face images ([+X, -X, +Y, -Y, +Z, -Z]) and uploads a
  /// mipmapped cubemap bound at set 2, binding 1 (`skyboxCube`).
  bool setSkyboxCubemap(const uint8_t *const faceBytes[6],
                        const size_t faceSizes[6], float &outMaxLod,
                        char *error, size_t cap);

  /// Clears the active skybox cubemap and rebinds the 1x1 black dummy cubemap.
  void clearSkybox();

  /// Frees a bindless texture slot once every frame submitted so far has
  /// finished. Never waits.
  void remove(int32_t index);
  /// Frees removed textures and completed upload staging buffers. Call before each frame.
  void collectRetired();

private:
  struct Retired {
    Allocation staging;
    std::vector<std::pair<uint32_t, Texture>> textures;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
  };
  void freeRetired(Retired &r);
  Retired unfenced;
  std::vector<Retired> retired;

  int32_t uploadPixels(const void *pixels, VkDeviceSize byteSize,
                       uint32_t width, uint32_t height, VkFormat format,
                       uint32_t *outMipLevels, char *error, size_t cap,
                       VkBuffer source = VK_NULL_HANDLE, VkDeviceSize offset = 0);
  /// Copies `staging` into mip 0 of `tex`, blits the rest of the chain and
  /// leaves every level shader-readable. When `wait` is false, takes ownership
  /// of `staging` and retires it once the upload fence signals.
  bool copyAndMip(Texture &tex, Allocation &staging, bool rewrite, bool wait = true,
                  VkBuffer source = VK_NULL_HANDLE, VkDeviceSize offset = 0);
  bool uploadCubemap(const void *facePixels[6], VkDeviceSize faceByteSize,
                     uint32_t size, VkFormat format, Texture &outTex,
                     char *error, size_t cap);
  void bindSkyboxView(VkImageView view);
  void destroyTexture(Texture &tex);
};

}  // namespace lf
