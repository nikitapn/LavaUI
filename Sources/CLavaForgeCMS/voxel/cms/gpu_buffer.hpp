#pragma once

// Buffers for the CMS compute passes (meshing, erosion, volumetric water),
// allocated through the VMA allocator in their ComputeContext. In the editor
// that is the renderer's own allocator, so water and meshing share its
// memory blocks and its budget, and the HUD's video memory includes them.

#include "voxel/cms/compute_context.hpp"

namespace cms {

enum class GpuMemory {
  Device,   // device local, never mapped
  Resident, // device local and within the heap's budget, or the allocation
            // fails: VMA would otherwise place it in system memory, where
            // a solver reading every cell runs over PCIe, 15-28x slower
  Upload,   // host visible and coherent, written sequentially by the CPU
  Readback, // host visible and coherent, cached where possible: CPU reads
            // from write-combined memory crawl
};

struct GpuBuffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  void* mapped = nullptr;
  VkDeviceSize size = 0;
};

// Throws std::runtime_error naming `owner`, the size and the memory heap's
// budget when the allocation fails. `otherFamily`, when set and different
// from the context's family, shares the buffer with that queue family.
void createBuffer(const ComputeContext& ctx, GpuBuffer& out, VkDeviceSize bytes,
                  VkBufferUsageFlags usage, GpuMemory memory, const char* owner,
                  u32 otherFamily = VK_QUEUE_FAMILY_IGNORED);
void destroyBuffer(const ComputeContext& ctx, GpuBuffer& buffer);
// The same, for a buffer handed to another owner (GpuFloodDraw).
void destroyBuffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation);

// An allocator for a device CMS created itself (HeadlessDevice, tests).
VmaAllocator createAllocator(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                             u32 apiVersion);

} // namespace cms
