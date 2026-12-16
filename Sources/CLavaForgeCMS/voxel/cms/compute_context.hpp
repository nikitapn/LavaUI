#pragma once

#include "util/types.hpp"

#include <mutex>
#include <string>

#include <vulkan/vulkan.h>

namespace cms {

// The device, queue and family a CMS compute pass submits to. The editor
// shares its renderer's queue and passes the mutex that guards it.
struct ComputeContext {
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice         device = VK_NULL_HANDLE;
  VkQueue          queue = VK_NULL_HANDLE;
  u32              queueFamily = 0;
  std::string      shaderDir = "shaders";
  std::mutex* queueMutex = nullptr;
};

} // namespace cms
