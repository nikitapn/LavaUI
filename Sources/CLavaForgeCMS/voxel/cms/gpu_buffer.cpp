#include "voxel/cms/gpu_buffer.hpp"

#include <cstdio>
#include <stdexcept>
#include <string>

namespace cms {

void createBuffer(const ComputeContext& ctx, GpuBuffer& out, VkDeviceSize bytes,
                  VkBufferUsageFlags usage, GpuMemory memory, const char* owner, u32 otherFamily) {
  destroyBuffer(ctx, out);
  if (!ctx.allocator) throw std::runtime_error(std::string(owner) + ": no memory allocator");
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = bytes;
  bi.usage = usage;
  const u32 families[] = {ctx.queueFamily, otherFamily};
  if (otherFamily != VK_QUEUE_FAMILY_IGNORED && otherFamily != ctx.queueFamily) {
    bi.sharingMode = VK_SHARING_MODE_CONCURRENT;
    bi.queueFamilyIndexCount = 2;
    bi.pQueueFamilyIndices = families;
  }
  VmaAllocationCreateInfo ai{};
  switch (memory) {
    case GpuMemory::Device:
      ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      break;
    case GpuMemory::Resident:
      ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      ai.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
      ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      break;
    case GpuMemory::Upload:
      // Staging stays in system memory: a host-visible device heap (BAR)
      // is small and the renderer's.
      ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
      ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
      ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      break;
    case GpuMemory::Readback:
      ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
      ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
      ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      ai.preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
      break;
  }
  VmaAllocationInfo info{};
  const VkResult r = vmaCreateBuffer(ctx.allocator, &bi, &ai, &out.buffer, &out.allocation, &info);
  if (r != VK_SUCCESS) {
    out = GpuBuffer{};
    // Name the heap the request would have come from and what is left of
    // its budget: device memory and host staging run out for different
    // reasons.
    const VkPhysicalDeviceMemoryProperties* props = nullptr;
    vmaGetMemoryProperties(ctx.allocator, &props);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(ctx.allocator, budgets);
    const bool device = memory == GpuMemory::Device || memory == GpuMemory::Resident;
    VkDeviceSize used = 0, budget = 0;
    for (u32 h = 0; props && h < props->memoryHeapCount; ++h) {
      if (bool(props->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != device) continue;
      used += budgets[h].usage;
      budget += budgets[h].budget;
    }
    constexpr double kMiB = 1024.0 * 1024.0;
    char text[256];
    std::snprintf(text, sizeof text, "%s: %.1f MiB of %s memory failed (%d); %.0f of %.0f MiB in use",
                  owner, double(bytes) / kMiB, device ? "device" : "host", int(r),
                  double(used) / kMiB, double(budget) / kMiB);
    throw std::runtime_error(text);
  }
  vmaSetAllocationName(ctx.allocator, out.allocation, owner); // for VMA's leak reports
  out.mapped = info.pMappedData;
  out.size = bytes;
}

void destroyBuffer(const ComputeContext& ctx, GpuBuffer& buffer) {
  if (buffer.buffer || buffer.allocation) destroyBuffer(ctx.allocator, buffer.buffer, buffer.allocation);
  buffer = GpuBuffer{};
}

void destroyBuffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation) {
  if (allocator && (buffer || allocation)) vmaDestroyBuffer(allocator, buffer, allocation);
}

VmaAllocator createAllocator(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                             u32 apiVersion) {
  VmaAllocatorCreateInfo info{};
  info.vulkanApiVersion = apiVersion;
  info.instance = instance;
  info.physicalDevice = physical;
  info.device = device;
  VmaAllocator allocator = VK_NULL_HANDLE;
  if (vmaCreateAllocator(&info, &allocator) != VK_SUCCESS) return VK_NULL_HANDLE;
  return allocator;
}

} // namespace cms
