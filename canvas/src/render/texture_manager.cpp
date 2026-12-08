#include <iostream>
#include <cstring>
#include <algorithm>
#include <unistd.h>
#include <cstdlib>
#include <utility>
#include <vector>

#include "render/exif.hpp"
#include "render/image_load.hpp"
#include "render/imported_dmabuf.hpp"
#include "render/render_device.hpp"
#include "render/texture_manager.hpp"

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

// Single translation unit for both stb implementations. Callers
// (`Engine::decodeImage`, `encodeRgbaPng`) include the header for
// declarations and link against the definitions emitted here.
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>

#define STBI_rgb_alpha 4

namespace {

uint32_t mipLevelCount(uint32_t width, uint32_t height)
{
  uint32_t levels = 1;
  uint32_t dim = std::max(width, height);
  while (dim > 1) {
    dim >>= 1;
    ++levels;
  }
  return levels;
}

/// Uploads RGBA8 as a standalone sampled image, with a mip chain when the
/// GPU can linearly blit the format. Atlas cells stay 1-level — a coarse
/// mip would mix neighbouring covers.
bool createStandaloneTexture(RenderDevice &device, const std::string &key,
                             const uint8_t *rgba,
                             uint32_t width, uint32_t height, VkImage &image,
                             VmaAllocation &allocation, VkImageView &view)
{
  const bool mipsOk =
    device.formatSupportsLinearBlit(VK_FORMAT_R8G8B8A8_UNORM);
  const uint32_t mips = mipsOk ? mipLevelCount(width, height) : 1u;
  const VkDeviceSize imageSize =
    static_cast<VkDeviceSize>(width) * height * 4;

  VkBuffer stagingBuffer;
  VmaAllocation stagingAlloc;
  device.createBuffer(imageSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      stagingBuffer, stagingAlloc,
                      canvas::GpuTag{canvas::GpuCategory::Staging, 0,
                                     "texture upload"});
  void *data = device.mapBuffer(stagingAlloc);
  std::memcpy(data, rgba, static_cast<size_t>(imageSize));
  device.unmapBuffer(stagingAlloc);

  VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT;
  if (mips > 1) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

  device.createImage(width, height, mips, VK_SAMPLE_COUNT_1_BIT,
                     VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TILING_OPTIMAL, usage,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, image, allocation,
                     canvas::GpuTag{canvas::GpuCategory::Texture, 0, key});
  device.transitionImageLayout(image, VK_FORMAT_R8G8B8A8_UNORM,
                               VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mips);
  device.copyBufferToImage(stagingBuffer, image, width, height);
  if (mips > 1) {
    device.generateMipmaps(image, static_cast<int32_t>(width),
                           static_cast<int32_t>(height), mips);
  } else {
    device.transitionImageLayout(image, VK_FORMAT_R8G8B8A8_UNORM,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  device.destroyBuffer(stagingBuffer, stagingAlloc);

  view = device.createImageView(image, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_ASPECT_COLOR_BIT, mips);
  return view != VK_NULL_HANDLE;
}

constexpr VkImageSubresourceRange kBlitColor{
  VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

/// Records the crop blit into an image that already exists at `destW`×`destH`.
///
/// Split out of `blitImportedTexture` because the destination is not always
/// new: a plate that is recaptured many times a second — the backdrop frost is
/// the one that does — writes over the image it wrote last time rather than
/// minting one per capture. The old layout is `UNDEFINED` either way, which
/// says "none of what is there matters"; what it does *not* say is that
/// nothing is still reading it, and that is the caller's to know. See
/// `TextureManager::refreshDmabufTexture`.
void recordImportBlitCommands(VkCommandBuffer cmd,
                              const canvas::ImportedDmabuf &src, int32_t x,
                              int32_t y, uint32_t srcW, uint32_t srcH,
                              uint32_t destW, uint32_t destH, VkImage image)
{
  src.recordAcquire(cmd);

  VkImageMemoryBarrier toDst{
    .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
    .srcAccessMask       = 0,
    .dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT,
    .oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED,
    .newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .image               = image,
    .subresourceRange    = kBlitColor,
  };
  // After the last blit into this image and the last frame that sampled it.
  // Nothing to say while every blit waited on the CPU; with the frost blit
  // left pending (`submitAsyncBlit`), the one before may still be running.
  toDst.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,
                       VK_PIPELINE_STAGE_TRANSFER_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &toDst);

  const VkImageBlit region{
    .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
    .srcOffsets     = {{x, y, 0},
                       {x + static_cast<int32_t>(srcW),
                        y + static_cast<int32_t>(srcH), 1}},
    .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
    .dstOffsets     = {{0, 0, 0},
                       {static_cast<int32_t>(destW),
                        static_cast<int32_t>(destH), 1}},
  };
  vkCmdBlitImage(cmd, src.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                 VK_FILTER_LINEAR);

  VkImageMemoryBarrier toSample{
    .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
    .srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask       = VK_ACCESS_SHADER_READ_BIT,
    .oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
    .newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .image               = image,
    .subresourceRange    = kBlitColor,
  };
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &toSample);
  // Handed back, for the import that is used again: a video buffer the client
  // renders into next, which the next blit acquires from `GENERAL` again.
  src.recordRelease(cmd);
}

void recordImportBlit(RenderDevice &device, const canvas::ImportedDmabuf &src,
                      int32_t x, int32_t y, uint32_t srcW, uint32_t srcH,
                      uint32_t destW, uint32_t destH, VkImage image)
{
  VkCommandBuffer cmd = device.beginSingleTimeCommands();
  recordImportBlitCommands(cmd, src, x, y, srcW, srcH, destW, destH, image);
  device.endSingleTimeCommands(cmd);
}

/// GPU crop + format convert of an imported dma-buf into a *new* sampled
/// texture.
bool blitImportedTexture(RenderDevice &device, const std::string &key,
                         const canvas::ImportedDmabuf &src,
                         int32_t x, int32_t y, uint32_t srcW, uint32_t srcH,
                         uint32_t destW, uint32_t destH,
                         VkImage &image, VmaAllocation &allocation,
                         VkImageView &view)
{
  device.createImage(destW, destH, 1, VK_SAMPLE_COUNT_1_BIT,
                     VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TILING_OPTIMAL,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, image, allocation,
                     canvas::GpuTag{canvas::GpuCategory::Texture, 0, key});

  recordImportBlit(device, src, x, y, srcW, srcH, destW, destH, image);

  VkComponentMapping swizzle{};
  if (src.opaqueAlpha()) {
    swizzle.a = VK_COMPONENT_SWIZZLE_ONE;
  }
  VkImageViewCreateInfo viewInfo{
    .sType      = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image      = image,
    .viewType   = VK_IMAGE_VIEW_TYPE_2D,
    .format     = VK_FORMAT_R8G8B8A8_UNORM,
    .components = swizzle,
    .subresourceRange =
      {
        .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel   = 0,
        .levelCount     = 1,
        .baseArrayLayer = 0,
        .layerCount     = 1,
      },
  };
  if (vkCreateImageView(device.getDevice(), &viewInfo, nullptr, &view) !=
      VK_SUCCESS) {
    device.destroyImage(image, allocation);
    view = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

}  // namespace

void TextureManager::initialize(RenderDevice& device) {
    std::lock_guard lock(mutex_);
    device_ = &device;
    if (const char *raw = std::getenv("LAVA_IMAGE_CACHE_MB")) {
        char *end = nullptr;
        const unsigned long long mb = std::strtoull(raw, &end, 10);
        if (end != raw && *end == '\0') dormantBudgetBytes_ = mb * 1024ull * 1024ull;
    }
    if (const char *raw = std::getenv("LAVA_IMAGE_BUDGET_MB")) {
        char *end = nullptr;
        const unsigned long long mb = std::strtoull(raw, &end, 10);
        if (end != raw && *end == '\0') imageBudgetBytes_ = mb * 1024ull * 1024ull;
    }
    atlas_.initialize(device);
    std::cout << "TextureManager initialized\n";
}

void TextureManager::cleanUp() {
    std::lock_guard lock(mutex_);
    std::cout << "TextureManager cleaning up " << textures_.size() << " textures\n";
    // Before any image goes: a frost blit may still be writing one.
    destroyBlitPoolLocked();

    // Clean up all textures
    for (auto& [path, textureData] : textures_) {
        if (textureData && device_ && textureData->ownsImage) {
            if (textureData->view != VK_NULL_HANDLE) {
                vkDestroyImageView(device_->getDevice(), textureData->view, nullptr);
                textureData->view = VK_NULL_HANDLE;
            }
            device_->destroyImage(textureData->image, textureData->allocation);
        }
    }

    for (auto& superseded : superseded_) {
        if (device_ && superseded->view != VK_NULL_HANDLE)
            vkDestroyImageView(device_->getDevice(), superseded->view, nullptr);
        if (device_) device_->destroyImage(superseded->image, superseded->allocation);
    }
    superseded_.clear();

    for (auto& [key, prepared] : prepared_) destroyPreparedLocked(prepared);
    prepared_.clear();

    atlas_.cleanUp();
    textures_.clear();
    textureById_.clear();
    windowTextures_.clear();
    windowUsers_.clear();
    pendingSlots_.clear();
    dormantBytes_ = 0;
    imageBytes_ = 0;
    dormantSlots_ = 0;
    device_ = nullptr;
}

bool TextureManager::hasTexture(const std::string& key) const {
    std::lock_guard lock(mutex_);
    return textures_.find(key) != textures_.end();
}

TextureHandle TextureManager::uploadTexture(const std::string& key,
                                            const uint8_t* rgba,
                                            uint32_t width, uint32_t height) {
    std::lock_guard lock(mutex_);
    if (!device_ || rgba == nullptr || width == 0 || height == 0) {
        return {VK_NULL_HANDLE, 0};
    }

    auto existing = textures_.find(key);
    if (existing != textures_.end()) {
        reviveLocked(*existing->second);
        existing->second->refCount++;
        existing->second->lastUsed = ++useCounter_;
        return {existing->second->view, existing->second->id,
                existing->second->uv0, existing->second->uv1};
    }

    // Built already by whoever decoded it: only the filing is left.
    if (auto ready = prepared_.find(key); ready != prepared_.end()) {
        PreparedTexture prepared = ready->second;
        prepared_.erase(ready);
        if (prepared.width == width && prepared.height == height) {
            auto textureData = std::make_unique<TextureData>();
            textureData->image = prepared.image;
            textureData->allocation = prepared.allocation;
            textureData->view = prepared.view;
            textureData->path = key;
            textureData->refCount = 1;
            textureData->width = width;
            textureData->height = height;
            textureData->bytes = static_cast<uint64_t>(width) * height * 4;
            chargeImageBytesLocked(textureData->bytes);
            textureData->ownsImage = true;
            const uint32_t textureId = nextId_++;
            textureData->id = textureId;
            textureById_[textureId] = textureData.get();
            textures_[key] = std::move(textureData);
            return {prepared.view, textureId};
        }
        // Not these pixels after all; build what was asked for below.
        destroyPreparedLocked(prepared);
    }

    if (ImageAtlas::Region r = atlas_.add(rgba, width, height); r.valid) {
        auto atlasData = std::make_unique<TextureData>();
        atlasData->view = atlas_.pageView(r.page);
        atlasData->path = key;
        atlasData->refCount = 1;
        atlasData->width = width;
        atlasData->height = height;
        atlasData->bytes = static_cast<uint64_t>(width) * height * 4;
        atlasData->ownsImage = false;
        atlasData->atlased = true;
        atlasData->atlasPage = r.page;
        atlasData->atlasSlot = r.slot;
        atlasData->uv0 = r.uv0;
        atlasData->uv1 = r.uv1;

        uint32_t atlasId = nextId_++;
        atlasData->id = atlasId;
        textureById_[atlasId] = atlasData.get();
        textures_[key] = std::move(atlasData);
        return {atlas_.pageView(r.page), atlasId, r.uv0, r.uv1};
    }

    VkImage textureImage = VK_NULL_HANDLE;
    VmaAllocation textureAlloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    if (!createStandaloneTexture(*device_, key, rgba, width, height,
                                 textureImage, textureAlloc, view)) {
      return {VK_NULL_HANDLE, 0};
    }
    auto textureData = std::make_unique<TextureData>();
    textureData->image = textureImage;
    textureData->allocation = textureAlloc;
    textureData->view = view;
    textureData->path = key;
    textureData->refCount = 1;
    textureData->width = width;
    textureData->height = height;
    textureData->bytes = static_cast<uint64_t>(width) * height * 4;
    chargeImageBytesLocked(textureData->bytes);
    textureData->ownsImage = true;

    uint32_t textureId = nextId_++;
    textureData->id = textureId;
    textureById_[textureId] = textureData.get();
    textures_[key] = std::move(textureData);
    return {view, textureId};
}

void TextureManager::setSurfaceResolver(void *ctx, SurfaceResolver fn)
{
    std::lock_guard lock(mutex_);
    surfaceResolverCtx_ = ctx;
    surfaceResolver_ = fn;
}

int TextureManager::resolveSurfaceTexture(uint32_t surfaceId, uint32_t maxSide)
{
    SurfaceResolver fn = nullptr;
    void *ctx = nullptr;
    {
        std::lock_guard lock(mutex_);
        fn = surfaceResolver_;
        ctx = surfaceResolverCtx_;
    }
    if (fn == nullptr || surfaceId == 0) return 0;
    return fn(ctx, surfaceId, maxSide);
}

namespace {

std::pair<uint32_t, uint32_t> fitMaxSide(uint32_t width, uint32_t height,
                                         uint32_t maxSide)
{
    if (maxSide == 0 || (width <= maxSide && height <= maxSide)) {
        return {width, height};
    }
    if (width >= height) {
        return {maxSide, std::max(1u, height * maxSide / width)};
    }
    return {std::max(1u, width * maxSide / height), maxSide};
}

}  // namespace

TextureHandle TextureManager::importDmabufTexture(
    const std::string &key, const canvas::DmabufImport &src, int32_t x,
    int32_t y, uint32_t width, uint32_t height, uint32_t maxSide)
{
    if (!device_ || key.empty() || width == 0 || height == 0) {
        return {VK_NULL_HANDLE, 0};
    }
    if (x < 0 || y < 0 ||
        static_cast<uint32_t>(x) + width > src.width ||
        static_cast<uint32_t>(y) + height > src.height) {
        return {VK_NULL_HANDLE, 0};
    }
    const auto [destW, destH] = fitMaxSide(width, height, maxSide);

    {
        std::lock_guard lock(mutex_);
        auto existing = textures_.find(key);
        if (existing != textures_.end()) {
            reviveLocked(*existing->second);
            existing->second->refCount++;
            existing->second->lastUsed = ++useCounter_;
            return {existing->second->view, existing->second->id,
                    existing->second->uv0, existing->second->uv1};
        }
    }

    auto imported = canvas::ImportedDmabuf::create(*device_, src);
    if (!imported) return {VK_NULL_HANDLE, 0};
    imported->waitReady();

    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    if (!blitImportedTexture(*device_, key, *imported, x, y, width, height,
                             destW, destH, image, allocation, view)) {
        return {VK_NULL_HANDLE, 0};
    }

    std::lock_guard lock(mutex_);
    auto existing = textures_.find(key);
    if (existing != textures_.end()) {
        vkDestroyImageView(device_->getDevice(), view, nullptr);
        device_->destroyImage(image, allocation);
        reviveLocked(*existing->second);
        existing->second->refCount++;
        existing->second->lastUsed = ++useCounter_;
        return {existing->second->view, existing->second->id,
                existing->second->uv0, existing->second->uv1};
    }

    auto textureData = std::make_unique<TextureData>();
    textureData->image = image;
    textureData->allocation = allocation;
    textureData->view = view;
    textureData->path = key;
    textureData->refCount = 1;
    textureData->width = destW;
    textureData->height = destH;
    textureData->bytes = static_cast<uint64_t>(destW) * destH * 4;
    chargeImageBytesLocked(textureData->bytes);
    textureData->ownsImage = true;
    textureData->opaqueAlpha = imported->opaqueAlpha();

    uint32_t textureId = nextId_++;
    textureData->id = textureId;
    textureById_[textureId] = textureData.get();
    textures_[key] = std::move(textureData);
    return {view, textureId};
}

void TextureManager::noteSampled(uint32_t textureId)
{
    std::lock_guard lock(mutex_);
    if (device_ == nullptr) return;
    auto found = textureById_.find(textureId);
    if (found == textureById_.end()) return;
    found->second->sampledBefore = device_->pendingSubmissionMark();
}

TextureHandle TextureManager::refreshDmabufTexture(
    const std::string &key, const canvas::DmabufImport &src, int32_t x,
    int32_t y, uint32_t width, uint32_t height, const BlitQueue *async)
{
    if (!device_ || key.empty() || width == 0 || height == 0) {
        return {VK_NULL_HANDLE, 0};
    }
    auto imported = canvas::ImportedDmabuf::create(*device_, src);
    // Async waits on the GPU, or on the CPU at the point it finds it cannot.
    if (imported && async == nullptr) imported->waitReady();
    return refreshImported(key, imported.get(), x, y, width, height, async,
                           async != nullptr ? &imported : nullptr);
}

bool TextureManager::submitAsyncBlit(
    const BlitQueue &queue, std::unique_ptr<canvas::ImportedDmabuf> &source,
    int32_t x, int32_t y, uint32_t width, uint32_t height, VkImage image)
{
    if (!source || queue.queue == VK_NULL_HANDLE || queue.mutex == nullptr ||
        !device_->canImportSyncFd() || !device_->canExportSyncFd()) {
        return false;
    }
    int ready = -1;
    if (!source->exportWriteFence(ready)) return false;

    VkDevice dev = device_->getDevice();
    std::lock_guard lock(blitMutex_);
    reapBlitsLocked(false);

    if (blitPool_ == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo poolInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = device_->graphicsQueueFamily(),
        };
        if (vkCreateCommandPool(dev, &poolInfo, nullptr, &blitPool_) !=
            VK_SUCCESS) {
            blitPool_ = VK_NULL_HANDLE;
            if (ready >= 0) close(ready);
            return false;
        }
    }

    PendingBlit blit;
    blit.target = image;
    const auto abandon = [&]() {
        if (blit.cmd != VK_NULL_HANDLE) vkFreeCommandBuffers(dev, blitPool_, 1, &blit.cmd);
        if (blit.fence != VK_NULL_HANDLE) vkDestroyFence(dev, blit.fence, nullptr);
        if (blit.wait != VK_NULL_HANDLE) vkDestroySemaphore(dev, blit.wait, nullptr);
        if (blit.signal != VK_NULL_HANDLE) vkDestroySemaphore(dev, blit.signal, nullptr);
        if (ready >= 0) close(ready);
        return false;
    };

    VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkCreateFence(dev, &fenceInfo, nullptr, &blit.fence) != VK_SUCCESS) {
        blit.fence = VK_NULL_HANDLE;
        return abandon();
    }
    VkSemaphoreCreateInfo plain{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (ready >= 0) {
        if (vkCreateSemaphore(dev, &plain, nullptr, &blit.wait) != VK_SUCCESS) {
            blit.wait = VK_NULL_HANDLE;
            return abandon();
        }
        VkImportSemaphoreFdInfoKHR import{
            .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
            .semaphore = blit.wait,
            .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
            .fd = ready,
        };
        if (device_->importSemaphoreFd()(dev, &import) != VK_SUCCESS) {
            return abandon();
        }
        ready = -1;  // the import took it
    }
    VkExportSemaphoreCreateInfo exportable{
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkSemaphoreCreateInfo signalInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &exportable,
    };
    if (vkCreateSemaphore(dev, &signalInfo, nullptr, &blit.signal) !=
        VK_SUCCESS) {
        blit.signal = VK_NULL_HANDLE;
        return abandon();
    }

    VkCommandBufferAllocateInfo alloc{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = blitPool_,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (vkAllocateCommandBuffers(dev, &alloc, &blit.cmd) != VK_SUCCESS) {
        blit.cmd = VK_NULL_HANDLE;
        return abandon();
    }
    VkCommandBufferBeginInfo begin{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(blit.cmd, &begin);
    recordImportBlitCommands(blit.cmd, *source, x, y, width, height, width,
                             height, image);
    vkEndCommandBuffer(blit.cmd);

    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = blit.wait != VK_NULL_HANDLE ? 1u : 0u,
        .pWaitSemaphores = &blit.wait,
        .pWaitDstStageMask = &waitStage,
        .commandBufferCount = 1,
        .pCommandBuffers = &blit.cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &blit.signal,
    };
    {
        std::lock_guard queueLock(*queue.mutex);
        if (vkQueueSubmit(queue.queue, 1, &submit, blit.fence) != VK_SUCCESS) {
            return abandon();
        }
    }

    // The producer must not write this buffer again until our read is done.
    // If that cannot be said, wait here instead — rare, and correct.
    VkSemaphoreGetFdInfoKHR get{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = blit.signal,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    int done = -1;
    bool told = device_->getSemaphoreFd()(dev, &get, &done) == VK_SUCCESS;
    if (told && done >= 0) {
        told = source->attachReadFence(done);
        close(done);
    }
    if (!told) vkWaitForFences(dev, 1, &blit.fence, VK_TRUE, UINT64_MAX);

    blit.source = std::move(source);
    pendingBlits_.push_back(std::move(blit));
    return true;
}

void TextureManager::reapBlitsLocked(bool waitAll)
{
    if (pendingBlits_.empty() || !device_) return;
    VkDevice dev = device_->getDevice();
    std::erase_if(pendingBlits_, [&](PendingBlit &blit) {
        if (waitAll) {
            vkWaitForFences(dev, 1, &blit.fence, VK_TRUE, UINT64_MAX);
        } else if (vkGetFenceStatus(dev, blit.fence) != VK_SUCCESS) {
            return false;
        }
        vkFreeCommandBuffers(dev, blitPool_, 1, &blit.cmd);
        vkDestroyFence(dev, blit.fence, nullptr);
        if (blit.wait != VK_NULL_HANDLE) vkDestroySemaphore(dev, blit.wait, nullptr);
        vkDestroySemaphore(dev, blit.signal, nullptr);
        blit.source.reset();
        return true;
    });
}

void TextureManager::waitBlitsInto(VkImage image)
{
    std::lock_guard lock(blitMutex_);
    if (pendingBlits_.empty() || !device_) return;
    for (PendingBlit &blit : pendingBlits_) {
        if (blit.target == image) {
            vkWaitForFences(device_->getDevice(), 1, &blit.fence, VK_TRUE,
                            UINT64_MAX);
        }
    }
    reapBlitsLocked(false);
}

void TextureManager::destroyBlitPoolLocked()
{
    std::lock_guard lock(blitMutex_);
    reapBlitsLocked(true);
    if (blitPool_ != VK_NULL_HANDLE && device_) {
        vkDestroyCommandPool(device_->getDevice(), blitPool_, nullptr);
    }
    blitPool_ = VK_NULL_HANDLE;
}

TextureHandle TextureManager::refreshFromImported(
    const std::string &key, const canvas::ImportedDmabuf *imported, int32_t x,
    int32_t y, uint32_t width, uint32_t height)
{
    return refreshImported(key, imported, x, y, width, height, nullptr,
                           nullptr);
}

TextureHandle TextureManager::refreshImported(
    const std::string &key, const canvas::ImportedDmabuf *imported, int32_t x,
    int32_t y, uint32_t width, uint32_t height, const BlitQueue *async,
    std::unique_ptr<canvas::ImportedDmabuf> *owner)
{
    // Whether the producer's writes still have to be waited for on the CPU
    // before a blit that does not wait for them itself.
    bool mustWait = owner != nullptr;
    if (!device_ || key.empty() || width == 0 || height == 0) {
        return {VK_NULL_HANDLE, 0};
    }
    if (imported != nullptr &&
        (x < 0 || y < 0 ||
         static_cast<uint32_t>(x) + width > imported->width() ||
         static_cast<uint32_t>(y) + height > imported->height())) {
        return {VK_NULL_HANDLE, 0};
    }

    // Can this be written over, and if so, hold it still while we do.
    //
    // The pin matters because everything after this releases the lock:
    // importing waits on the source, and `endSingleTimeCommands` waits for the
    // queue to idle. Every window's replay takes this same lock once per image
    // command, so a blit held under it would hitch every other window on the
    // desktop thirty times a second. `importDmabufTexture` drops the lock over
    // its own blit for the same reason.
    VkImage reusable = VK_NULL_HANDLE;
    bool viewIsOpaque = false;
    {
        std::lock_guard lock(mutex_);
        if (auto it = textures_.find(key); it != textures_.end()) {
            TextureData &data = *it->second;
            const bool sameShape = data.ownsImage && !data.atlased
                && !data.discard && data.width == width
                && data.height == height;
            // A frame that named this texture may still be running. The clock
            // is a submission index rather than a frame count for the reason
            // `RenderDevice::collectGarbage` gives: with more than one window,
            // "three frames have passed" says nothing about the window that
            // actually sampled it.
            const bool quiet = lastRetired_ >= data.sampledBefore;
            if (sameShape && quiet) {
                reviveLocked(data);
                ++data.refCount;
                reusable = data.image;
                viewIsOpaque = data.opaqueAlpha;
            }
        }
    }

    if (reusable != VK_NULL_HANDLE) {
        // The view carries the source's alpha swizzle. A capture that
        // disagrees with the one this view was built for would be sampled
        // through the wrong mapping, so it has to have a view of its own.
        const bool usable =
            imported && imported->opaqueAlpha() == viewIsOpaque;
        if (usable) {
            const bool submitted =
                async != nullptr && owner != nullptr && *owner &&
                submitAsyncBlit(*async, *owner, x, y, width, height, reusable);
            if (!submitted) {
                if (mustWait) {
                    imported->waitReady();
                    mustWait = false;
                }
                recordImportBlit(*device_, *imported, x, y, width, height,
                                 width, height, reusable);
            }
        }
        std::lock_guard lock(mutex_);
        auto it = textures_.find(key);
        if (it != textures_.end() && it->second->image == reusable) {
            if (usable) {
                TextureData &data = *it->second;
                data.lastUsed = ++useCounter_;
                const TextureHandle handle{data.view, data.id, data.uv0,
                                           data.uv1};
                unloadLocked(it);  // drop the pin; the caller keeps its own
                return handle;
            }
            unloadLocked(it);
        }
        // Fall through and build a new one: either the swizzle changed or the
        // entry went away while the lock was down.
    }
    if (!imported) return {VK_NULL_HANDLE, 0};
    if (mustWait) imported->waitReady();

    {
        // Replacing, not overwriting: the old image is still being sampled.
        // It is not simply erased, because "a frame in flight samples it" is
        // the GPU's half of the story and the window's draw list is the other:
        // until the client sends a list naming the new id, any redraw of the
        // window — a scroll the renderer eases, a frost behind it, a resize —
        // replays the list it has, which names this one. Erased, that id
        // resolved to nothing and the picture drew blank for a frame, which
        // is the flicker a producer reusing one buffer used to cause.
        std::lock_guard lock(mutex_);
        if (auto it = textures_.find(key); it != textures_.end()) {
            supersedeLocked(it);
        }
    }

    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    if (!blitImportedTexture(*device_, key, *imported, x, y, width, height,
                             width, height, image, allocation, view)) {
        return {VK_NULL_HANDLE, 0};
    }

    std::lock_guard lock(mutex_);
    if (auto it = textures_.find(key); it != textures_.end()) {
        // Somebody else got here first. Ours is the one that goes.
        vkDestroyImageView(device_->getDevice(), view, nullptr);
        device_->destroyImage(image, allocation);
        TextureData &data = *it->second;
        // One reference for the life of the name, not one per call — see the
        // header. Taking another here would add one every capture, and the
        // plate's single `discardTexture` at teardown would never reach zero.
        if (data.refCount == 0) {
            reviveLocked(data);
            data.refCount = 1;
        }
        data.lastUsed = ++useCounter_;
        return {data.view, data.id, data.uv0, data.uv1};
    }

    auto textureData = std::make_unique<TextureData>();
    textureData->image = image;
    textureData->allocation = allocation;
    textureData->view = view;
    textureData->path = key;
    textureData->refCount = 1;
    textureData->width = width;
    textureData->height = height;
    textureData->bytes = static_cast<uint64_t>(width) * height * 4;
    chargeImageBytesLocked(textureData->bytes);
    textureData->ownsImage = true;
    textureData->opaqueAlpha = imported->opaqueAlpha();

    const uint32_t textureId = nextId_++;
    textureData->id = textureId;
    textureById_[textureId] = textureData.get();
    textures_[key] = std::move(textureData);
    return {view, textureId};
}

TextureHandle TextureManager::loadTexture(const std::string& path) {
    std::lock_guard lock(mutex_);
    if (!device_) {
        std::cerr << "TextureManager not initialized!\n";
        return {VK_NULL_HANDLE, 0};
    }

    // Check if texture already loaded
    auto it = textures_.find(path);
    if (it != textures_.end()) {
        reviveLocked(*it->second);
        it->second->refCount++;
        it->second->lastUsed = ++useCounter_;
        std::cout << "Texture '" << path << "' already loaded, ref count: " << it->second->refCount << "\n";
        return {it->second->view, it->second->id, it->second->uv0, it->second->uv1};
    }

    // Load image from file — the same one entry point the engine's own decode
    // uses, so a format either side can open is a format both can.
    int texWidth = 0, texHeight = 0;
    stbi_uc* pixels = canvas::loadImageFile(path, texWidth, texHeight);

    if (!pixels) {
        std::cerr << "Failed to load texture: " << path << "\n";
        return {VK_NULL_HANDLE, 0};
    }

    // The way up the file says it is, before anything measures it: the atlas
    // decides whether this fits a cell from these dimensions, and a portrait
    // photograph that arrives claiming to be landscape is asking the wrong
    // question. `orientedCopy` allocates the way stb does, so the buffer below
    // is still freed the same way.
    if (const canvas::ExifOrientation turn = canvas::readExifOrientation(path);
        !canvas::isIdentity(turn)) {
        int turnedW = 0, turnedH = 0;
        if (stbi_uc* turned = canvas::orientedCopy(pixels, texWidth, texHeight,
                                                   turn, turnedW, turnedH)) {
            stbi_image_free(pixels);
            pixels = turned;
            texWidth = turnedW;
            texHeight = turnedH;
        }
    }

    // Small enough to pack? A wall of covers then costs one descriptor bind
    // and one draw rather than one each, which is the difference between a
    // scrolling grid working and silently drawing the wrong art past the
    // per-frame descriptor limit.
    if (ImageAtlas::Region r = atlas_.add(pixels, texWidth, texHeight); r.valid) {
        stbi_image_free(pixels);

        auto atlasData = std::make_unique<TextureData>();
        atlasData->view = atlas_.pageView(r.page);
        atlasData->path = path;
        atlasData->refCount = 1;
        atlasData->width = texWidth;
        atlasData->height = texHeight;
        atlasData->bytes = static_cast<uint64_t>(texWidth) * texHeight * 4;
        atlasData->ownsImage = false;   // the page owns the memory
        atlasData->atlased = true;
        atlasData->atlasPage = r.page;
        atlasData->atlasSlot = r.slot;
        atlasData->uv0 = r.uv0;
        atlasData->uv1 = r.uv1;

        uint32_t atlasId = nextId_++;
        atlasData->id = atlasId;
        textureById_[atlasId] = atlasData.get();
        textures_[path] = std::move(atlasData);

        std::cout << "Atlased texture '" << path << "' (" << texWidth << "x"
                  << texHeight << ") page " << r.page << " slot " << r.slot
                  << " ID " << atlasId << "\n";
        return {atlas_.pageView(r.page), atlasId, r.uv0, r.uv1};
    }

    VkImage textureImage = VK_NULL_HANDLE;
    VmaAllocation textureAlloc = VK_NULL_HANDLE;
    VkImageView textureImageView = VK_NULL_HANDLE;
    const bool uploaded = createStandaloneTexture(
        *device_, path, pixels, static_cast<uint32_t>(texWidth),
        static_cast<uint32_t>(texHeight), textureImage, textureAlloc,
        textureImageView);
    stbi_image_free(pixels);
    if (!uploaded) {
      return {VK_NULL_HANDLE, 0};
    }

    // Create texture data entry
    auto textureData = std::make_unique<TextureData>();
    textureData->image = textureImage;
    textureData->allocation = textureAlloc;
    textureData->view = textureImageView;
    textureData->path = path;
    textureData->refCount = 1;
    textureData->width = texWidth;
    textureData->height = texHeight;
    textureData->bytes = static_cast<uint64_t>(texWidth) * texHeight * 4;
    chargeImageBytesLocked(textureData->bytes);
    textureData->ownsImage = true;

    uint32_t textureId = nextId_++;
    textureData->id = textureId;
    textureById_[textureId] = textureData.get();
    textures_[path] = std::move(textureData);

    std::cout << "Loaded texture '" << path << "' (" << texWidth << "x" << texHeight 
              << ") with ID " << textureId << "\n";

    return {textureImageView, textureId};
}

bool TextureManager::prepareTexture(const std::string& key,
                                    const uint8_t* rgba, uint32_t width,
                                    uint32_t height) {
    if (rgba == nullptr || width == 0 || height == 0) return false;
    // What fits a cell goes into the atlas, on the drawing thread: it is a
    // copy into a page that already exists, and small.
    if (width <= ImageAtlas::largestCell() && height <= ImageAtlas::largestCell()) {
        return false;
    }
    RenderDevice* device = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (!device_ || textures_.count(key) != 0 || prepared_.count(key) != 0 ||
            !preparing_.insert(key).second) {
            return false;
        }
        device = device_;
    }

    PreparedTexture prepared{.width = width, .height = height};
    const bool built = createStandaloneTexture(*device, key, rgba, width, height,
                                               prepared.image,
                                               prepared.allocation, prepared.view);

    std::lock_guard lock(mutex_);
    preparing_.erase(key);
    // The device went while this was building: `cleanUp` has run, and the
    // image belongs to an allocator that may be gone too. Nothing to file it
    // under, and nothing safe to free it with — the device is torn down.
    if (!device_) return false;
    if (!built) {
        destroyPreparedLocked(prepared);
        return false;
    }
    prepared_[key] = prepared;
    return true;
}

void TextureManager::dropPrepared(const std::string& key) {
    std::lock_guard lock(mutex_);
    auto it = prepared_.find(key);
    if (it == prepared_.end()) return;
    destroyPreparedLocked(it->second);
    prepared_.erase(it);
}

void TextureManager::destroyPreparedLocked(PreparedTexture& prepared) {
    // Never sampled — no frame was given its id — and its uploads waited for
    // the queue before `createStandaloneTexture` returned, so it can go now.
    if (!device_) return;
    if (prepared.view != VK_NULL_HANDLE) {
        vkDestroyImageView(device_->getDevice(), prepared.view, nullptr);
    }
    if (prepared.image != VK_NULL_HANDLE) {
        device_->destroyImage(prepared.image, prepared.allocation);
    }
    prepared = {};
}

TextureHandle TextureManager::registerTexture(const std::string& name, 
                                                             VkImageView imageView,
                                                             uint32_t width, uint32_t height) {
    std::lock_guard lock(mutex_);
    if (!device_) {
        std::cerr << "TextureManager not initialized!\n";
        return {VK_NULL_HANDLE, 0};
    }

    // Check if already registered
    auto it = textures_.find(name);
    if (it != textures_.end()) {
        reviveLocked(*it->second);
        it->second->refCount++;
        it->second->lastUsed = ++useCounter_;
        return {it->second->view, it->second->id};
    }

    // Create texture data entry for external texture
    auto textureData = std::make_unique<TextureData>();
    textureData->view = imageView;
    textureData->path = name;
    textureData->refCount = 1;
    textureData->width = width;
    textureData->height = height;
    // Note: image and memory are not owned by TextureManager for external textures
    textureData->ownsImage = false;

    uint32_t textureId = nextId_++;
    textureData->id = textureId;
    textureById_[textureId] = textureData.get();
    textures_[name] = std::move(textureData);

    std::cout << "Registered external texture '" << name << "' with ID " << textureId << "\n";

    return {imageView, textureId};
}

TextureHandle TextureManager::reviveTexture(const std::string& key) {
    std::lock_guard lock(mutex_);
    auto it = textures_.find(key);
    if (it == textures_.end()) return {VK_NULL_HANDLE, 0};
    reviveLocked(*it->second);
    it->second->refCount++;
    it->second->lastUsed = ++useCounter_;
    return {it->second->view, it->second->id, it->second->uv0, it->second->uv1};
}

void TextureManager::unloadTexture(const std::string& path) {
    std::lock_guard lock(mutex_);
    auto it = textures_.find(path);
    if (it != textures_.end()) unloadLocked(it);
}

void TextureManager::discardTexture(const std::string& key) {
    std::lock_guard lock(mutex_);
    auto it = textures_.find(key);
    if (it == textures_.end()) return;
    it->second->discard = true;
    // Same release the ordinary path does — including going dormant, because a
    // window's last drawn frame may still name this. What the flag changes is
    // what happens *next*: `sweepDiscardedLocked` erases it as soon as no
    // window is naming it, rather than leaving it for the byte budget to notice.
    unloadLocked(it);
    sweepDiscardedLocked();
}

void TextureManager::sweepDiscardedLocked() {
    // Same rule the eviction path uses: a pinned entry is one a submitted frame
    // may be sampling, and freeing it is a use-after-free that surfaces
    // somewhere else entirely. So this waits for the pin, however long that
    // takes — which is at most until the window that named it draws again.
    std::vector<TextureData *> gone;
    for (const auto &[key, data] : textures_) {
        if (data->discard && data->refCount == 0
            && !windowUsers_.contains(data->id)) {
            gone.push_back(data.get());
        }
    }
    for (TextureData *data : gone) eraseByPointerLocked(data);
}

void TextureManager::supersedeLocked(TextureIter it) {
    TextureData &data = *it->second;
    // Only an image of its own can outlive its key; an atlas cell is reused
    // in place and an external view has another owner.
    if (!data.ownsImage || data.atlased || !windowUsers_.contains(data.id)) {
        eraseTextureLocked(it);
        return;
    }
    if (data.dormant) {
        data.dormant = false;
        dormantBytes_ -= std::min(dormantBytes_, data.bytes);
    }
    superseded_.push_back(std::move(it->second));
    textures_.erase(it);
}

void TextureManager::sweepSupersededLocked() {
    std::erase_if(superseded_, [&](std::unique_ptr<TextureData> &data) {
        if (windowUsers_.contains(data->id)) return false;
        textureById_.erase(data->id);
        imageBytes_ -= std::min(imageBytes_, data->bytes);
        // A list naming it is gone, but a frame that drew that list may still
        // be running: the deferred queue waits for it, as for any eviction.
        waitBlitsInto(data->image);
        if (device_)
            device_->destroyImageDeferred(data->image, data->allocation, data->view);
        return true;
    });
}

void TextureManager::unloadTexture(uint32_t textureId) {
    // One lock for lookup *and* release. Resolving the id to a path, dropping
    // the lock and re-entering by path would let an eviction and a fresh
    // registration under the same key slip in between, landing the decrement
    // on a different texture than the caller named.
    std::lock_guard lock(mutex_);
    auto byId = textureById_.find(textureId);
    if (byId == textureById_.end()) return;
    auto it = textures_.find(byId->second->path);
    if (it != textures_.end() && it->second.get() == byId->second) unloadLocked(it);
}

void TextureManager::unloadLocked(TextureIter it) {
    TextureData &data = *it->second;
    if (data.refCount == 0) return;
    if (--data.refCount != 0) return;

    // An external view has an owner outside this cache, so there is nothing
    // here to keep warm — drop the entry and leave the view to its owner.
    // Anything we do own goes dormant instead, so reopening a window or
    // scrolling back reuses the same id and the pixels already on the GPU.
    if (!data.ownsImage && !data.atlased) {
        eraseTextureLocked(it);
        return;
    }
    markDormantLocked(data);
    // `it` may be erased by either of these — it is dormant and, if nothing
    // pins it, a candidate for its own eviction. Nothing touches it after.
    if (data.atlased) evictAtlasSlotsLocked();
    else evictDormantLocked();
}

void TextureManager::markDormantLocked(TextureData &data) {
    if (data.dormant) return;
    data.dormant = true;
    data.lastUsed = ++useCounter_;
    if (data.atlased) ++dormantSlots_;
    else if (data.ownsImage) dormantBytes_ += data.bytes;
}

void TextureManager::reviveLocked(TextureData &data) {
    if (!data.dormant) return;
    data.dormant = false;
    if (data.atlased) {
        if (dormantSlots_) --dormantSlots_;
    } else if (data.ownsImage) {
        dormantBytes_ -= std::min(dormantBytes_, data.bytes);
    }
    ++cacheHits_;
}

void TextureManager::updateWindowTextureReferences(
    const void *window, const std::unordered_set<uint32_t> &textureIds) {
    std::lock_guard lock(mutex_);
    auto &old = windowTextures_[window];
    for (uint32_t id : old) {
        if (textureIds.contains(id)) continue;
        auto users = windowUsers_.find(id);
        if (users != windowUsers_.end() && --users->second == 0) windowUsers_.erase(users);
    }
    for (uint32_t id : textureIds) {
        if (!old.contains(id)) ++windowUsers_[id];
        if (auto found = textureById_.find(id); found != textureById_.end())
            found->second->lastUsed = ++useCounter_;
    }
    old = textureIds;
    // Before the budget-driven eviction: an entry already known to be dead is
    // not a candidate to be weighed against a budget, it is simply finished.
    sweepDiscardedLocked();
    sweepSupersededLocked();
    evictDormantLocked();
    evictAtlasSlotsLocked();
}

void TextureManager::noteWindowSampled(const void *window,
                                       uint64_t submission) {
    std::lock_guard lock(mutex_);
    auto found = windowTextures_.find(window);
    if (found == windowTextures_.end()) return;
    // `lastRetired_` counts submissions *below* it as finished, so the frame
    // numbered `submission` is over once it reaches one past.
    for (uint32_t id : found->second) {
        auto texture = textureById_.find(id);
        if (texture == textureById_.end()) continue;
        texture->second->sampledBefore =
            std::max(texture->second->sampledBefore, submission + 1);
    }
}

void TextureManager::removeWindowTextureReferences(const void *window) {
    std::lock_guard lock(mutex_);
    auto found = windowTextures_.find(window);
    if (found == windowTextures_.end()) return;
    for (uint32_t id : found->second) {
        auto users = windowUsers_.find(id);
        if (users != windowUsers_.end() && --users->second == 0) windowUsers_.erase(users);
    }
    windowTextures_.erase(found);
    sweepDiscardedLocked();
    sweepSupersededLocked();
    evictDormantLocked();
    evictAtlasSlotsLocked();
}

void TextureManager::eraseTextureLocked(TextureIter it) {
    TextureData &data = *it->second;
    textureById_.erase(data.id);
    if (data.dormant) {
        if (data.atlased) {
            if (dormantSlots_) --dormantSlots_;
        } else if (data.ownsImage) {
            dormantBytes_ -= std::min(dormantBytes_, data.bytes);
        }
    }
    if (data.atlased) {
        // Queued, not freed. Handing the cell back now would let the next
        // `add()` overwrite pixels a submitted frame is still sampling, and
        // deferred *destruction* cannot help because nothing is destroyed —
        // the cell is reused in place. `collectGarbage` returns it once the
        // retire clock passes this mark. Blocking on every fence here would
        // also work and was what this used to do, but it is illegal from the
        // callers that reach this: eviction runs mid-frame under a shared
        // frame lock, where reading another window's fences races its own
        // `vkResetFences`.
        pendingSlots_.push_back({data.atlasPage, data.atlasSlot,
                                 device_ ? device_->pendingSubmissionMark() : 0});
    } else if (data.ownsImage) {
        imageBytes_ -= std::min(imageBytes_, data.bytes);
        // Deferred destruction counts window submissions; a frost blit is not
        // one, so one still writing this image is waited for here.
        waitBlitsInto(data.image);
        if (device_)
            device_->destroyImageDeferred(data.image, data.allocation, data.view);
    }
    textures_.erase(it);
}

std::vector<TextureManager::TextureData *>
TextureManager::dormantVictimsLocked(bool atlased) const {
    std::vector<TextureData *> victims;
    for (const auto &[key, data] : textures_) {
        if (data->dormant && data->atlased == atlased
            && !windowUsers_.contains(data->id)) {
            victims.push_back(data.get());
        }
    }
    std::sort(victims.begin(), victims.end(),
              [](const TextureData *a, const TextureData *b) {
                  return a->lastUsed < b->lastUsed;
              });
    return victims;
}

void TextureManager::eraseByPointerLocked(TextureData *data) {
    auto it = textures_.find(data->path);
    if (it == textures_.end() || it->second.get() != data) return;
    eraseTextureLocked(it);
    ++evictions_;
}

uint64_t TextureManager::liveBytesLocked() const {
    return imageBytes_ - std::min(imageBytes_, dormantBytes_);
}

uint64_t TextureManager::dormantAllowanceLocked() const {
    // Nothing on spec at all while the GPU is wanted elsewhere. Checked before
    // the arithmetic rather than folded into it, because this is a different
    // statement: the budget says how much of a bet is affordable, this says
    // whether there is a bet worth making.
    if (!speculating_) return 0;

    const uint64_t live = liveBytesLocked();
    // What is left under the ceiling once the in-use set has taken its share,
    // never more than the speculative budget itself. At and past the ceiling
    // this is zero, and the cache stops betting entirely — which is the whole
    // of what a budget can enforce against textures it does not own.
    const uint64_t room =
        imageBudgetBytes_ > live ? imageBudgetBytes_ - live : 0;
    return std::min(dormantBudgetBytes_, room);
}

void TextureManager::setSpeculationAllowed(bool allowed) {
    std::lock_guard lock(mutex_);
    if (speculating_ == allowed) return;
    speculating_ = allowed;
    // Straight away rather than at the next allocation: the whole point is to
    // hand the memory over before the thing that wants it starts asking, and
    // while a game is on screen this cache may not allocate again for hours.
    if (!allowed) evictDormantLocked();
}

void TextureManager::chargeImageBytesLocked(uint64_t bytes) {
    imageBytes_ += bytes;
    // The new entry is live and not yet in `textures_`, so it is neither a
    // victim here nor reachable from one; what this reclaims is other people's
    // dormant pixels, to pay for it.
    evictDormantLocked();
    warnIfLiveOverBudgetLocked();
}

void TextureManager::warnIfLiveOverBudgetLocked() {
    const uint64_t live = liveBytesLocked();
    if (live <= imageBudgetBytes_) {
        liveOverBudgetWarned_ = false;
        return;
    }
    if (liveOverBudgetWarned_) return;
    liveOverBudgetWarned_ = true;
    // Worth a line because it is the one cache state nothing else will show:
    // every dormant entry has already gone, and what is left is in use by
    // clients this side cannot ask to give anything back.
    std::cerr << "TextureManager: " << (live >> 20) << " MiB of textures in use, "
              << "over the " << (imageBudgetBytes_ >> 20) << " MiB budget. "
              << "Nothing is being held on spec any more; an in-use texture "
              << "cannot be reclaimed. Raise LAVA_IMAGE_BUDGET_MB, or find the "
              << "client asking for this.\n";
}

void TextureManager::evictDormantLocked() {
    const uint64_t allowance = dormantAllowanceLocked();
    if (dormantBytes_ <= allowance) return;
    for (TextureData *data : dormantVictimsLocked(/*atlased=*/false)) {
        if (dormantBytes_ <= allowance) break;
        eraseByPointerLocked(data);
    }
}

void TextureManager::evictAtlasSlotsLocked() {
    const uint32_t capacity = atlas_.capacitySlots();
    if (capacity == 0) return;
    // Cells already queued for return still read as used, but the space is on
    // its way back; charging for them would evict live entries to make room
    // that is about to appear anyway.
    const uint32_t queued = static_cast<uint32_t>(pendingSlots_.size());
    const uint32_t inUse = atlas_.usedSlots();
    uint32_t used = inUse > queued ? inUse - queued : 0;
    if (used * 100u < capacity * kSlotHighWaterPct) return;

    // Down to the low-water mark rather than just under the high one, so a
    // steadily scrolling grid pays for one sweep occasionally instead of an
    // eviction per image at the boundary.
    const uint32_t target = capacity * kSlotLowWaterPct / 100u;
    for (TextureData *data : dormantVictimsLocked(/*atlased=*/true)) {
        if (used <= target) break;
        eraseByPointerLocked(data);
        --used;
    }
}

void TextureManager::collectGarbage(uint64_t retiredSubmission) {
    std::lock_guard lock(mutex_);
    // Also what `refreshDmabufTexture` asks before it overwrites an image:
    // every submission numbered below this one has finished.
    lastRetired_ = retiredSubmission;
    size_t keep = 0;
    for (const PendingSlot &pending : pendingSlots_) {
        // Only submissions *before* the mark can name the cell; once the
        // oldest one still running has reached it, none of them can.
        if (pending.queuedAt > retiredSubmission) {
            pendingSlots_[keep++] = pending;
            continue;
        }
        atlas_.freeSlot(pending.page, pending.slot);
    }
    pendingSlots_.resize(keep);
}

TextureManager::CacheStats TextureManager::cacheStats() const {
    std::lock_guard lock(mutex_);
    CacheStats stats;
    stats.imageBytes = imageBytes_;
    stats.liveBytes = liveBytesLocked();
    stats.imageBudgetBytes = imageBudgetBytes_;
    stats.dormantBytes = dormantBytes_;
    stats.dormantBudgetBytes = dormantBudgetBytes_;
    stats.dormantAllowanceBytes = dormantAllowanceLocked();
    stats.speculating = speculating_;
    stats.atlasBytes = atlas_.allocatedBytes();
    stats.cacheHits = cacheHits_;
    stats.evictions = evictions_;
    stats.textures = static_cast<uint32_t>(textures_.size());
    stats.atlasSlotsUsed = atlas_.usedSlots();
    stats.atlasSlotsCapacity = atlas_.capacitySlots();
    stats.dormantSlots = dormantSlots_;
    stats.pendingSlots = static_cast<uint32_t>(pendingSlots_.size());
    // Only ids that still resolve: a draw list naming a texture that is gone
    // leaves a pin behind, and counting those would report more pinned
    // textures than there are textures.
    for (const auto &[id, count] : windowUsers_) {
        if (textureById_.contains(id)) ++stats.pinnedTextures;
    }
    return stats;
}

std::vector<TextureManager::Entry> TextureManager::entries() const {
    std::lock_guard lock(mutex_);
    std::vector<Entry> out;
    out.reserve(textures_.size());
    for (const auto &[key, data] : textures_) {
        Entry entry;
        entry.key       = key;
        entry.bytes     = data->bytes;
        entry.width     = data->width;
        entry.height    = data->height;
        entry.refCount  = data->refCount;
        entry.atlased   = data->atlased;
        entry.dormant   = data->dormant;
        entry.external  = !data->ownsImage;
        entry.lastUsed  = data->lastUsed;
        if (auto pins = windowUsers_.find(data->id); pins != windowUsers_.end()) {
            entry.windowPins = pins->second;
        }
        out.push_back(std::move(entry));
    }
    std::ranges::sort(out, [](const Entry &a, const Entry &b) {
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        return a.key < b.key;
    });
    return out;
}

void TextureManager::getTextureUV(uint32_t textureId, vec2 &uv0, vec2 &uv1) const {
    std::lock_guard lock(mutex_);
    auto it = textureById_.find(textureId);
    if (it == textureById_.end()) {
        uv0 = {0.f, 0.f};
        uv1 = {1.f, 1.f};
        return;
    }
    uv0 = it->second->uv0;
    uv1 = it->second->uv1;
}

VkImageView TextureManager::getTextureView(uint32_t textureId) const {
    std::lock_guard lock(mutex_);
    auto it = textureById_.find(textureId);
    if (it != textureById_.end()) {
        return it->second->view;
    }
    return VK_NULL_HANDLE;
}

std::pair<uint32_t, uint32_t> TextureManager::getTextureDimensions(uint32_t textureId) const {
    std::lock_guard lock(mutex_);
    auto it = textureById_.find(textureId);
    if (it != textureById_.end()) {
        return {it->second->width, it->second->height};
    }
    return {0, 0};
}
