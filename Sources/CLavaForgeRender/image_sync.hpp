// Tracked Vulkan images and batched synchronization2 layout/access transitions.
//
// Each render-target attachment remembers the layout, pipeline stage and
// access mask of its last use on the graphics queue. Callers ask for the next
// semantic usage (e.g. ColorWrite, FragmentSample, TransferSrc) and
// `ImageBarrierBatch` emits the exact `VkImageMemoryBarrier2` without manual
// `oldLayout` bookkeeping.

#pragma once

#include <array>
#include <cstdint>
#include <vulkan/vulkan.h>

// Included by renderer_internal.hpp, after gpu.hpp (VmaAllocation is in scope).

namespace lf {

/// Semantic image usage states mapped to synchronization2 stage/access/layout.
enum class ImageUsage {
  ColorWrite,       // COLOR_ATTACHMENT_OPTIMAL, overwrite/clear/resolve
  ColorReadWrite,   // COLOR_ATTACHMENT_OPTIMAL, LOAD + blend/resolve
  DepthWrite,       // DEPTH_STENCIL_ATTACHMENT_OPTIMAL, read + write (incl. storeOp)
  FragmentSample,   // SHADER_READ_ONLY_OPTIMAL (or DEPTH_STENCIL_READ_ONLY_OPTIMAL)
  TransferSrc,      // TRANSFER_SRC_OPTIMAL, copy source
  TransferDst,      // TRANSFER_DST_OPTIMAL, copy destination
};

/// Last recorded queue state of a VkImage.
struct ImageSyncState {
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
  VkAccessFlags2 access = VK_ACCESS_2_NONE;
};

/// An attachment image bundled with its view, optional VMA allocation, and
/// tracked synchronization2 state.
struct TrackedImage {
  VkImage image = VK_NULL_HANDLE;
  VmaAllocation alloc = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
  uint32_t layerCount = 1;
  ImageSyncState sync;

  explicit operator bool() const { return image != VK_NULL_HANDLE; }
  void resetSync() { sync = {}; }
};

inline constexpr VkAccessFlags2 kImageWriteAccessMask =
  VK_ACCESS_2_SHADER_WRITE_BIT |
  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
  VK_ACCESS_2_TRANSFER_WRITE_BIT |
  VK_ACCESS_2_MEMORY_WRITE_BIT;

inline ImageSyncState usageState(ImageUsage usage, VkImageAspectFlags aspect) {
  const bool isDepth = (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
  switch (usage) {
    case ImageUsage::ColorWrite:
      return {
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      };
    case ImageUsage::ColorReadWrite:
      return {
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      };
    case ImageUsage::DepthWrite:
      return {
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
          VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      };
    case ImageUsage::FragmentSample:
      return {
        isDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
      };
    case ImageUsage::TransferSrc:
      return {
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_PIPELINE_STAGE_2_COPY_BIT,
        VK_ACCESS_2_TRANSFER_READ_BIT,
      };
    case ImageUsage::TransferDst:
      return {
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_PIPELINE_STAGE_2_COPY_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT,
      };
  }
  return {};
}

/// Collects image barriers and emits them in a single `vkCmdPipelineBarrier2`.
struct ImageBarrierBatch {
  static constexpr uint32_t kCapacity = 16;
  std::array<VkImageMemoryBarrier2, kCapacity> barriers{};
  uint32_t count = 0;

  /// Transitions `img` to `usage` and updates `img.sync`.
  /// - `discard = true` passes `oldLayout = VK_IMAGE_LAYOUT_UNDEFINED` so the
  ///   driver can skip preserving prior contents while still keeping the
  ///   execution dependency on the prior stage.
  /// - `layerCount = 0` transitions all `img.layerCount` layers.
  void transition(TrackedImage &img, ImageUsage usage, bool discard = false,
                  uint32_t layerCount = 0) {
    if (!img) return;
    const ImageSyncState dst = usageState(usage, img.aspect);
    const VkAccessFlags2 prevWrites = img.sync.access & kImageWriteAccessMask;
    const bool dstWrites = (dst.access & kImageWriteAccessMask) != 0;

    // Pure read-after-read in the same layout needs no barrier; accumulate stage/access.
    if (!discard && img.sync.layout == dst.layout && prevWrites == 0 && !dstWrites) {
      img.sync.stage |= dst.stage;
      img.sync.access |= dst.access;
      return;
    }

    const VkImageMemoryBarrier2 b{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = img.sync.stage,
      .srcAccessMask = prevWrites,
      .dstStageMask = dst.stage,
      .dstAccessMask = dst.access,
      .oldLayout = discard ? VK_IMAGE_LAYOUT_UNDEFINED : img.sync.layout,
      .newLayout = dst.layout,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = img.image,
      .subresourceRange = {
        img.aspect, 0, 1, 0, layerCount ? layerCount : img.layerCount,
      },
    };
    push(b);
    img.sync = dst;
  }

  /// Releases an exported dma-buf image to `VK_QUEUE_FAMILY_EXTERNAL` in
  /// `VK_IMAGE_LAYOUT_GENERAL` for compositor import. Resets `img.sync` so the
  /// next frame treats it as freshly acquired / overwrite-only.
  void releaseToExternal(TrackedImage &img, uint32_t srcQueueFamily) {
    if (!img) return;
    const VkImageMemoryBarrier2 b{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = img.sync.stage,
      .srcAccessMask = img.sync.access & kImageWriteAccessMask,
      .dstStageMask = VK_PIPELINE_STAGE_2_NONE,
      .dstAccessMask = VK_ACCESS_2_NONE,
      .oldLayout = img.sync.layout,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = srcQueueFamily,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
      .image = img.image,
      .subresourceRange = {img.aspect, 0, 1, 0, img.layerCount},
    };
    push(b);
    img.resetSync();
  }

  void flush(VkCommandBuffer cmd) {
    if (count == 0) return;
    const VkDependencyInfo dep{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = count,
      .pImageMemoryBarriers = barriers.data(),
    };
    vkCmdPipelineBarrier2(cmd, &dep);
    count = 0;
  }

private:
  void push(const VkImageMemoryBarrier2 &b) {
    if (count < kCapacity) barriers[count++] = b;
  }
};

/// Single-image convenience wrapper around `ImageBarrierBatch`.
inline void transitionImage(VkCommandBuffer cmd, TrackedImage &img,
                            ImageUsage usage, bool discard = false,
                            uint32_t layerCount = 0) {
  ImageBarrierBatch batch;
  batch.transition(img, usage, discard, layerCount);
  batch.flush(cmd);
}

/// Destroys a VMA-backed `TrackedImage` and clears all handles and sync state.
inline void destroyTrackedImage(const Gpu &gpu, TrackedImage &img) {
  if (img.view) vkDestroyImageView(gpu.device, img.view, nullptr);
  if (img.image && img.alloc) vmaDestroyImage(gpu.allocator, img.image, img.alloc);
  img = {};
}

}  // namespace lf
