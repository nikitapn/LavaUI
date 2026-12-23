#include <array>
#include <cmath>
#include <shared_mutex>
#include <vector>
#include <iostream>
#include <cstring>
#include <stdexcept>
#include <unordered_map>

#include "render/font.hpp"
#include "render/render_device.hpp"
#include "render/shaders.hpp"
#include "render/text_renderer.hpp"

namespace {

// Keyed by glyph index (canvas::PositionedGlyph::glyphId), not Unicode
// codepoint — a glyph index is what Font::rasterize() wants, and what lets
// a ligature (several codepoints, one substituted glyph) cache and draw
// correctly instead of only ever being reachable by codepoint.
struct GlyphInfo {
  vec2 atlasUV[2];  // Top-left and bottom-right UV coordinates
  vec2 size;        // Glyph dimensions in pixels
  vec2 bearing;     // Glyph bearing (offset from baseline)
};

}

// Implementation class - hidden from header
struct TextRenderer::Impl {
  RenderDevice& device_;
  Shaders shaders_;

  // Font/Atlas data. Shaping (HarfBuzz) and rasterization (FreeType) both
  // live behind canvas::Font now — this class only caches rasterized
  // bitmaps into its own Vulkan atlas and never touches FreeType/HarfBuzz
  // directly.
  // One entry per registered `FontKey`. Glyph ids are *face-relative*, so the
  // atlas must be keyed by (fontId, glyphId) — keying by glyphId alone
  // silently draws the wrong glyph as soon as a second face or size exists.
  std::vector<canvas::Font>   fonts_;
  std::vector<canvas::FontKey> fontKeys_;
  /// The file each id was registered from, parallel to `fontKeys_` — which is
  /// how `scaledFont` loads the same face at another size.
  std::vector<std::string>     fontPaths_;
  /// (fontId, 26.6 size) → the id of that face at that size. See
  /// `scaledFont`; -1 remembers a face that would not load, so it is not
  /// read again every frame.
  std::unordered_map<uint64_t, int> scaledFonts_;
  std::unordered_map<uint64_t, GlyphInfo> glyphMap_;

  /// (font, glyph, subpixel bin). Two bits for the bin, under the font id;
  /// glyph ids are 16-bit in every format FreeType loads, so the low word
  /// is never crowded.
  static uint64_t glyphKey(uint32_t fontId, uint32_t glyphId, uint32_t bin) {
    return (static_cast<uint64_t>(fontId) << 34) |
           (static_cast<uint64_t>(bin) << 32) | glyphId;
  }

  /// Snaps a device-pixel pen: the whole pixel the quad is placed on, and
  /// which of the face's `kSubpixelBins` the glyph is rasterized at.
  /// Unlocked like `findGlyph`; the caller holds `mutex_` either way.
  void snapPen(uint32_t fontId, float penX, float &whole, uint32_t &bin) const {
    const bool subpixel =
      fontId < fonts_.size() && fonts_[fontId].subpixelPositioning();
    if (!subpixel) {
      whole = std::round(penX);
      bin = 0;
      return;
    }
    constexpr float bins = static_cast<float>(canvas::kSubpixelBins);
    const float quantised = std::round(penX * bins) / bins;
    whole = std::floor(quantised);
    bin = static_cast<uint32_t>(std::lround((quantised - whole) * bins)) %
          canvas::kSubpixelBins;
  }

  // Vulkan resources
  VkImage       atlasTexture_;
  VmaAllocation atlasTextureAlloc_;
  VkImageView   atlasTextureView_;
  VkSampler     atlasSampler_;

  // Atlas management
  int atlasWidth_;
  int atlasHeight_;
  int currentX_;
  int currentY_;
  int shelfHeight_;   // tallest glyph on the current shelf
  /// Bumped whenever the atlas image is replaced, so QuadRenderer knows to
  /// re-point its descriptor at the new view.
  uint32_t atlasGeneration_ = 0;
  /// Set when a glyph did not fit; the atlas grows before the next replay.
  bool needsGrow_ = false;

  Impl(RenderDevice& device)
      : device_(device),
        shaders_(device),
        atlasTexture_(VK_NULL_HANDLE),
        atlasTextureAlloc_(VK_NULL_HANDLE),
        atlasTextureView_(VK_NULL_HANDLE),
        atlasSampler_(VK_NULL_HANDLE),
        atlasWidth_(512),
        atlasHeight_(512),
        currentX_(0),
        currentY_(0),
        shelfHeight_(0)
  {
  }

  void init() {
    if (atlasSampler_ != VK_NULL_HANDLE) return;
    // Atlas only. Drawing belongs to QuadRenderer, which samples this atlas
    // through its own descriptor set — TextRenderer owns no pipeline.
    createAtlasTexture();
  }

  // Idempotent on purpose: called explicitly from Application::shutdown()
  // (before device.cleanUp() destroys the VkDevice) *and* implicitly from
  // ~Impl() below (whenever this object itself is destroyed, which happens
  // later, after the device is already gone). Every handle is reset to
  // VK_NULL_HANDLE after destruction so the second call's guards all see
  // null and skip — otherwise that second call tries to destroy already-
  // destroyed handles against an already-destroyed device. Same pattern
  // LineRenderer::destroy() already uses.
  void cleanUp() {
    VkDevice device = device_.getDevice();

    // Cleanup Shaders
    shaders_.cleanUp();

    // font_ (FreeType/HarfBuzz) has no Vulkan dependency, so its own
    // destructor (whenever Impl is destroyed) is sufficient — no explicit
    // teardown needed here the way the Vulkan resources below require.

    // Cleanup Vulkan resources
    if (atlasSampler_ != VK_NULL_HANDLE) {
      vkDestroySampler(device, atlasSampler_, nullptr);
      atlasSampler_ = VK_NULL_HANDLE;
    }
    if (atlasTextureView_ != VK_NULL_HANDLE) {
      vkDestroyImageView(device, atlasTextureView_, nullptr);
      atlasTextureView_ = VK_NULL_HANDLE;
    }
    device_.destroyImage(atlasTexture_, atlasTextureAlloc_);
  }

  ~Impl() {
    cleanUp();
  }

  /// Registers a face and returns its id, or -1 on failure. Ids are stable
  /// for the process; re-registering the same face returns the existing id,
  /// so a caller may register whenever rather than caching carefully.
  ///
  /// The file is read once, here, and identity comes from what it contained —
  /// see `FontKey` for why a path is neither necessary nor sufficient. The
  /// bytes are then handed to `Font` rather than re-opened, so content
  /// addressing costs one read and saves the two it replaces.
  int registerFont(const std::string &fontPath, uint32_t pixelSize26_6,
                   uint32_t faceIndex, uint32_t rasterFlags) {
    // `fontFileDigest` reads the file only when it has to — a face already
    // hashed once is answered from its stat — so re-registering one costs a
    // stat and the compare below, not a pass over 19 MiB.
    std::vector<uint8_t> bytes;
    canvas::FontDigest digest;
    if (!canvas::fontFileDigest(fontPath, digest, bytes)) return -1;

    canvas::FontKey key{
      .contentHash = digest,
      .faceIndex = faceIndex,
      .pixelSize26_6 = pixelSize26_6,
      .variationsHash = canvas::FontDigest{},
      .rasterFlags = rasterFlags,
    };
    for (size_t i = 0; i < fontKeys_.size(); ++i) {
      if (fontKeys_[i] == key) return static_cast<int>(i);
    }

    // Not registered at this size, so the bytes are wanted after all. Empty
    // means the digest came from the memo and nothing has read the file yet.
    if (bytes.empty() && !canvas::readFontFile(fontPath, bytes)) return -1;

    canvas::Font font;
    if (!font.loadFaceFromMemory(bytes.data(), bytes.size(), pixelSize26_6,
                                 faceIndex, rasterFlags)) {
      return -1;
    }
    fonts_.push_back(std::move(font));
    fontKeys_.push_back(key);
    fontPaths_.push_back(fontPath);
    return static_cast<int>(fonts_.size() - 1);
  }

  static uint64_t scaledKey(uint32_t fontId, uint32_t size26_6) {
    return (static_cast<uint64_t>(fontId) << 32) | size26_6;
  }

  static uint32_t scaledSize(const canvas::FontKey &key, float scale) {
    return static_cast<uint32_t>(
      std::lround(static_cast<double>(key.pixelSize26_6) * scale));
  }

  /// Lookup only, for the shared path. 0 = not resolved yet.
  bool findScaled(uint32_t fontId, float scale, int &out) const {
    const canvas::FontKey *key = fontKey(fontId);
    if (key == nullptr) { out = -1; return true; }
    auto it = scaledFonts_.find(scaledKey(fontId, scaledSize(*key, scale)));
    if (it == scaledFonts_.end()) return false;
    out = it->second;
    return true;
  }

  int scaledFont(uint32_t fontId, float scale) {
    int found = -1;
    if (findScaled(fontId, scale, found)) return found;
    const canvas::FontKey key = fontKeys_[fontId];
    const uint32_t size = scaledSize(key, scale);
    const int id = registerFont(fontPaths_[fontId], size, key.faceIndex,
                                key.rasterFlags);
    scaledFonts_[scaledKey(fontId, size)] = id;
    return id;
  }

  /// The key a registered id was loaded under. Null if the id is not one this
  /// registry handed out.
  const canvas::FontKey *fontKey(uint32_t fontId) const {
    return fontId < fontKeys_.size() ? &fontKeys_[fontId] : nullptr;
  }

  void createAtlasTexture() {
    // Create atlas texture
    device_.createImage(
      atlasWidth_,
      atlasHeight_,
      1,
      VK_SAMPLE_COUNT_1_BIT,
      VK_FORMAT_R8_UNORM,
      VK_IMAGE_TILING_OPTIMAL,
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
      atlasTexture_,
      atlasTextureAlloc_,
      canvas::GpuTag{canvas::GpuCategory::GlyphAtlas, 0,
                     "coverage atlas, shared by every window"});

    device_.transitionImageLayout(atlasTexture_,
                                  VK_FORMAT_R8_UNORM,
                                  VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    clearAtlasImage(atlasTexture_);
    device_.transitionImageLayout(atlasTexture_,
                                  VK_FORMAT_R8_UNORM,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    // Create image view
    atlasTextureView_ = device_.createImageView(
      atlasTexture_, VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 1);

    // Create sampler
    atlasSampler_ = device_.createTextureSampler();
  }

  /// Zeroes an atlas image in TRANSFER_DST layout. A glyph upload writes
  /// only its own rectangle, but a glyph drawn at a fractional position is
  /// sampled bilinearly, so its edge texels blend in the padding beside and
  /// below it — and a new image's contents are undefined. Fresh VRAM is often
  /// zero, which hides it; recycled VRAM in a long session drew a faint box
  /// round every glyph.
  void clearAtlasImage(VkImage image) {
    VkCommandBuffer cmd = device_.beginSingleTimeCommands();
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &zero, 1, &range);
    device_.endSingleTimeCommands(cmd);
  }

  /// Lookup only — no rasterizing, no packing, no upload. This is what the
  /// shared (reader) path calls; a null means "take the exclusive lock and
  /// try again", not "no such glyph".
  const GlyphInfo* findGlyph(uint32_t fontId, uint32_t glyphId,
                             uint32_t bin) const {
    auto it = glyphMap_.find(glyphKey(fontId, glyphId, bin));
    return it == glyphMap_.end() ? nullptr : &it->second;
  }

  /// Rasterizes and packs on first use. Returns nullptr when the glyph does
  /// not fit; the caller drops it for this frame and the atlas grows before
  /// the next replay (see growAtlasIfNeeded).
  const GlyphInfo* getOrCreateGlyph(uint32_t fontId, uint32_t glyphId,
                                    uint32_t bin) {
    const uint64_t key = glyphKey(fontId, glyphId, bin);
    auto it = glyphMap_.find(key);
    if (it != glyphMap_.end()) {
      return &it->second;
    }
    if (fontId >= fonts_.size() || !fonts_[fontId].isLoaded()) {
      return nullptr;
    }

    canvas::GlyphBitmap bitmap =
      fonts_[fontId].rasterize(glyphId, bin * (64 / canvas::kSubpixelBins));

    // Shelf packing with a per-shelf height: a period no longer reserves a
    // full line-height row, which is most of the vertical waste.
    if (currentX_ + bitmap.width > atlasWidth_) {
      currentX_ = 0;
      currentY_ += shelfHeight_;
      shelfHeight_ = 0;
    }
    if (currentY_ + bitmap.height > atlasHeight_) {
      needsGrow_ = true;
      return nullptr;  // dropped for one frame, then re-rasterized
    }

    if (bitmap.width > 0 && bitmap.height > 0) {
      updateAtlasTexture(bitmap, currentX_, currentY_);
    }

    GlyphInfo glyph;
    glyph.atlasUV[0] = {static_cast<float>(currentX_) / atlasWidth_,
                        static_cast<float>(currentY_) / atlasHeight_};
    glyph.atlasUV[1] = {
      static_cast<float>(currentX_ + bitmap.width) / atlasWidth_,
      static_cast<float>(currentY_ + bitmap.height) / atlasHeight_};
    glyph.size    = {static_cast<float>(bitmap.width),
                     static_cast<float>(bitmap.height)};
    glyph.bearing = {bitmap.bearingX, bitmap.bearingY};

    currentX_ += bitmap.width + 1;  // 1px padding avoids bilinear bleed
    shelfHeight_ = std::max(shelfHeight_, bitmap.height + 1);

    return &(glyphMap_[key] = glyph);
  }

  /// Doubles the atlas when a glyph did not fit. Existing glyphs are copied
  /// at their current pixel positions, so packing state stays valid and only
  /// the normalised UVs need rescaling — no re-rasterisation, no bitmap
  /// retention. Call between frames: it replaces the image view that
  /// QuadRenderer's descriptor points at.
  bool growAtlasIfNeeded() {
    if (!needsGrow_) return false;
    needsGrow_ = false;

    const int newW = atlasWidth_ * 2;
    const int newH = atlasHeight_ * 2;
    const int maxDim = static_cast<int>(
      device_.getDeviceProperties().limits.maxImageDimension2D);
    if (newW > maxDim || newH > maxDim) {
      std::cerr << "TextRenderer: atlas at device maximum (" << atlasWidth_
                << "); further glyphs will be dropped\n";
      return false;
    }

    VkDevice device = device_.getDevice();
    VkImage       newImage{};
    VmaAllocation newAlloc{};
    device_.createImage(newW, newH, 1, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_R8_UNORM,
                        VK_IMAGE_TILING_OPTIMAL,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, newImage, newAlloc,
                        canvas::GpuTag{canvas::GpuCategory::GlyphAtlas, 0,
                                       "coverage atlas, grown"});

    device_.transitionImageLayout(newImage, VK_FORMAT_R8_UNORM,
                                  VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    clearAtlasImage(newImage);
    device_.transitionImageLayout(atlasTexture_, VK_FORMAT_R8_UNORM,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    VkCommandBuffer cmd = device_.beginSingleTimeCommands();
    VkImageCopy region{
      .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .srcOffset      = {0, 0, 0},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .dstOffset      = {0, 0, 0},
      .extent         = {static_cast<uint32_t>(atlasWidth_),
                         static_cast<uint32_t>(atlasHeight_), 1},
    };
    vkCmdCopyImage(cmd, atlasTexture_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   newImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    device_.endSingleTimeCommands(cmd);

    device_.transitionImageLayout(newImage, VK_FORMAT_R8_UNORM,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    vkDestroyImageView(device, atlasTextureView_, nullptr);
    atlasTextureView_ = VK_NULL_HANDLE;
    device_.destroyImage(atlasTexture_, atlasTextureAlloc_);

    atlasTexture_      = newImage;
    atlasTextureAlloc_ = newAlloc;
    atlasTextureView_  = device_.createImageView(
      atlasTexture_, VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 1);

    // Pixel positions are unchanged; only the normalisation denominator grew.
    const float sx = static_cast<float>(atlasWidth_) / newW;
    const float sy = static_cast<float>(atlasHeight_) / newH;
    for (auto& [key, g] : glyphMap_) {
      (void)key;
      g.atlasUV[0] = {g.atlasUV[0].x * sx, g.atlasUV[0].y * sy};
      g.atlasUV[1] = {g.atlasUV[1].x * sx, g.atlasUV[1].y * sy};
    }

    atlasWidth_  = newW;
    atlasHeight_ = newH;
    ++atlasGeneration_;
    std::cerr << "TextRenderer: atlas grown to " << newW << "x" << newH << '\n';
    return true;
  }

  void updateAtlasTexture(const canvas::GlyphBitmap& bitmap, int x, int y) {
    // Create staging buffer
    VkDeviceSize bufferSize = static_cast<VkDeviceSize>(bitmap.width) * bitmap.height;
    if (bufferSize == 0) return;

    VkBuffer      stagingBuffer;
    VmaAllocation stagingAlloc;

    device_.createBuffer(bufferSize,
                         VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         stagingBuffer,
                         stagingAlloc,
                         canvas::GpuTag{canvas::GpuCategory::Staging, 0,
                                        "glyph upload"});

    // Copy bitmap data to staging buffer
    void *data = device_.mapBuffer(stagingAlloc);
    memcpy(data, bitmap.pixels.data(), bufferSize);
    device_.unmapBuffer(stagingAlloc);

    // Copy from staging buffer to texture
    VkCommandBuffer commandBuffer = device_.beginSingleTimeCommands();

    // Transition image layout for transfer
    VkImageMemoryBarrier barrier {
      .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask       = 0,
      .dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image               = atlasTexture_,
      .subresourceRange =
        {
          .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
          .baseMipLevel   = 0,
          .levelCount     = 1,
          .baseArrayLayer = 0,
          .layerCount     = 1,
        },
    };

    vkCmdPipelineBarrier(commandBuffer,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0,
                         0,
                         nullptr,
                         0,
                         nullptr,
                         1,
                         &barrier);

    // Copy buffer to image
    VkBufferImageCopy region {
      .bufferOffset      = 0,
      .bufferRowLength   = 0,
      .bufferImageHeight = 0,
      .imageSubresource =
        {
          .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
          .mipLevel       = 0,
          .baseArrayLayer = 0,
          .layerCount     = 1,
        },
      .imageOffset = {x, y, 0},
      .imageExtent = {static_cast<uint32_t>(bitmap.width),
                      static_cast<uint32_t>(bitmap.height),
                      1},
    };

    vkCmdCopyBufferToImage(commandBuffer,
                           stagingBuffer,
                           atlasTexture_,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1,
                           &region);

    // Transition back to shader read
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    vkCmdPipelineBarrier(commandBuffer,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0,
                         0,
                         nullptr,
                         0,
                         nullptr,
                         1,
                         &barrier);

    device_.endSingleTimeCommands(commandBuffer);

    device_.destroyBuffer(stagingBuffer, stagingAlloc);
  }
};

// TextRenderer public interface implementation
TextRenderer::TextRenderer(RenderDevice& device)
    : impl_(std::make_unique<TextRenderer::Impl>(device)) {}

TextRenderer::~TextRenderer() = default;

void TextRenderer::init() { impl_->init(); }

namespace {
void fillQuad(const GlyphInfo &g, TextRenderer::GlyphQuad &out) {
  out.uv0     = g.atlasUV[0];
  out.uv1     = g.atlasUV[1];
  out.size    = g.size;
  out.bearing = g.bearing;
}
}  // namespace

bool TextRenderer::glyphQuad(uint32_t fontId, uint32_t glyphId, float penX,
                             GlyphQuad &out) {
  float whole = 0.f;
  uint32_t bin = 0;
  // Hit path first, under the shared lock: text that has been drawn once
  // costs a map lookup and blocks no other window.
  {
    std::shared_lock lock(mutex_);
    impl_->snapPen(fontId, penX, whole, bin);
    if (const GlyphInfo *g = impl_->findGlyph(fontId, glyphId, bin)) {
      fillQuad(*g, out);
      out.penX = whole;
      return true;
    }
  }

  // Miss. Rasterizes + packs on first use. Must be called during draw-list
  // replay, never inside a command-buffer callback: the atlas upload path
  // submits and waits on its own single-time command buffer.
  //
  // `getOrCreateGlyph` re-checks the map, which it has to: the lock was
  // dropped and reacquired above, so another window may have added exactly
  // this glyph in between.
  std::unique_lock lock(mutex_);
  const GlyphInfo *g = impl_->getOrCreateGlyph(fontId, glyphId, bin);
  if (!g) return false;  // didn't fit; atlas grows before the next frame
  fillQuad(*g, out);
  out.penX = whole;
  return true;
}

int TextRenderer::scaledFont(uint32_t fontId, float scale) {
  if (scale == 1.f) return static_cast<int>(fontId);
  {
    std::shared_lock lock(mutex_);
    int id = -1;
    if (impl_->findScaled(fontId, scale, id)) return id;
  }
  // First sight of this face at this scale: reads the file (or its memo) and
  // loads a second FreeType face, once per session per size.
  std::unique_lock lock(mutex_);
  return impl_->scaledFont(fontId, scale);
}

int TextRenderer::registerFont(const std::string &path, float pixelSize) {
  return registerFont(path, canvas::pixelSizeTo26_6(pixelSize), 0,
                      canvas::RasterFlags::of(canvas::FontHinting::Normal));
}

int TextRenderer::registerFont(const std::string &path, uint32_t pixelSize26_6,
                               uint32_t faceIndex, uint32_t rasterFlags) {
  std::unique_lock lock(mutex_);
  return impl_->registerFont(path, pixelSize26_6, faceIndex, rasterFlags);
}

bool TextRenderer::fontKey(uint32_t fontId, canvas::FontKey &out) const {
  std::shared_lock lock(mutex_);
  const canvas::FontKey *key = impl_->fontKey(fontId);
  if (key == nullptr) return false;
  out = *key;
  return true;
}
bool TextRenderer::atlasNeedsGrow() const {
  std::shared_lock lock(mutex_);
  return impl_->needsGrow_;
}
bool TextRenderer::growAtlasIfNeeded() {
  std::unique_lock lock(mutex_);
  return impl_->growAtlasIfNeeded();
}
uint32_t TextRenderer::atlasGeneration() const {
  std::shared_lock lock(mutex_);
  return impl_->atlasGeneration_;
}

// Locked like every other reader. `growAtlasIfNeeded` replaces both of these
// under the same mutex, so reading them without it is the classic half-applied
// lock: the writer is protected from nobody.
VkImageView TextRenderer::atlasView() const {
  std::shared_lock lock(mutex_);
  return impl_->atlasTextureView_;
}
VkSampler TextRenderer::atlasSampler() const {
  std::shared_lock lock(mutex_);
  return impl_->atlasSampler_;
}

TextRenderer::AtlasStats TextRenderer::atlasStats() const {
  std::shared_lock lock(mutex_);
  AtlasStats stats;
  stats.width  = static_cast<uint32_t>(impl_->atlasWidth_);
  stats.height = static_cast<uint32_t>(impl_->atlasHeight_);
  // The shelf being filled counts as packed: its rows are spoken for.
  stats.packedRows = static_cast<uint32_t>(impl_->currentY_ + impl_->shelfHeight_);
  stats.generation = impl_->atlasGeneration_;
  stats.glyphs     = static_cast<uint32_t>(impl_->glyphMap_.size());
  stats.faces      = static_cast<uint32_t>(impl_->fontKeys_.size());
  stats.bytes      = static_cast<uint64_t>(stats.width) * stats.height;
  stats.image      = impl_->atlasTexture_;
  return stats;
}

canvas::VoidResult TextRenderer::loadFont(const std::string& fontPath, int fontSize) {
  // Back-compat shim: registers as font 0 (the default face).
  return registerFont(fontPath, static_cast<float>(fontSize)) >= 0
           ? canvas::ok()
           : canvas::VoidResult(std::unexpected(
               canvas::Error{"failed to load font: " + fontPath}));
}

void TextRenderer::cleanUp() { impl_->cleanUp(); }
