#pragma once

#include "util/types.hpp"

#include <mutex>
#include <string>

#include <vulkan/vulkan.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#endif
#include "vk_mem_alloc.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace cms {

// The device, queue and family a CMS compute pass submits to. The editor
// shares its renderer's queue and passes the mutex that guards it, and its
// allocator: every CMS buffer comes from it (gpu_buffer.hpp). VMA locks
// internally, so worker threads may allocate at once.
struct ComputeContext {
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice         device = VK_NULL_HANDLE;
  VkQueue          queue = VK_NULL_HANDLE;
  u32              queueFamily = 0;
  std::string      shaderDir = "shaders";
  std::mutex*      queueMutex = nullptr;
  VmaAllocator     allocator = VK_NULL_HANDLE; // borrowed
};

} // namespace cms
