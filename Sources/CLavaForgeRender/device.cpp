// Bring-up: picking the GPU behind a render node, the modifiers both sides
// can use, and the device with its optional ray tracing.

#include "renderer_internal.hpp"

bool LFRenderer::pickDevice(const char *node, char *error, size_t cap) {
  struct stat st {};
  if (stat(node, &st) != 0) {
    say(error, cap, "cannot stat %s", node);
    return false;
  }
  const unsigned wantMajor = major(st.st_rdev);
  const unsigned wantMinor = minor(st.st_rdev);

  uint32_t count = 0;
  vkEnumeratePhysicalDevices(instance, &count, nullptr);
  std::vector<VkPhysicalDevice> devices(count);
  vkEnumeratePhysicalDevices(instance, &count, devices.data());

  for (VkPhysicalDevice candidate : devices) {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(candidate, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> available(n);
    vkEnumerateDeviceExtensionProperties(candidate, nullptr, &n,
                                         available.data());
    // Without this extension a device cannot say which node it is, and the
    // GPU is not ours to guess: a buffer from the other GPU of a hybrid
    // laptop is one the compositor cannot import at all.
    if (!hasExtension(available, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
      continue;
    }
    VkPhysicalDeviceDrmPropertiesEXT drm{
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 props{
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &drm,
    };
    vkGetPhysicalDeviceProperties2(candidate, &props);
    const bool render = drm.hasRender &&
                        unsigned(drm.renderMajor) == wantMajor &&
                        unsigned(drm.renderMinor) == wantMinor;
    const bool primary = drm.hasPrimary &&
                         unsigned(drm.primaryMajor) == wantMajor &&
                         unsigned(drm.primaryMinor) == wantMinor;
    if (!render && !primary) continue;

    for (const char *ext : kDeviceExtensions) {
      if (!hasExtension(available, ext)) {
        say(error, cap, "%s lacks %s", props.properties.deviceName, ext);
        return false;
      }
    }
    physical = candidate;
    name = props.properties.deviceName;
    VkSampleCountFlags counts =
      props.properties.limits.framebufferColorSampleCounts &
      props.properties.limits.framebufferDepthSampleCounts;
    VkImageFormatProperties colorProps{}, depthProps{};
    if (vkGetPhysicalDeviceImageFormatProperties(
          physical, kColorFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, &colorProps) == VK_SUCCESS) {
      counts &= colorProps.sampleCounts;
    }
    if (vkGetPhysicalDeviceImageFormatProperties(
          physical, kDepthFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 0, &depthProps) ==
        VK_SUCCESS) {
      counts &= depthProps.sampleCounts;
    }
    if (counts & VK_SAMPLE_COUNT_8_BIT) samples = VK_SAMPLE_COUNT_8_BIT;
    else if (counts & VK_SAMPLE_COUNT_4_BIT) samples = VK_SAMPLE_COUNT_4_BIT;
    else if (counts & VK_SAMPLE_COUNT_2_BIT) samples = VK_SAMPLE_COUNT_2_BIT;
    else samples = VK_SAMPLE_COUNT_1_BIT;
    return true;
  }
  say(error, cap, "no Vulkan device is %s", node);
  return false;
}

void LFRenderer::keepUsableModifiers(const uint64_t *offered, size_t count) {
  VkDrmFormatModifierPropertiesListEXT list{
    .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
  };
  VkFormatProperties2 props{
    .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
    .pNext = &list,
  };
  vkGetPhysicalDeviceFormatProperties2(physical, kColorFormat, &props);
  std::vector<VkDrmFormatModifierPropertiesEXT> entries(
    list.drmFormatModifierCount);
  list.pDrmFormatModifierProperties = entries.data();
  vkGetPhysicalDeviceFormatProperties2(physical, kColorFormat, &props);

  auto probe = [&](VkFormatFeatureFlags feature, VkImageUsageFlags usage) {
    for (const auto &entry : entries) {
      if (entry.drmFormatModifierPlaneCount != 1) continue;
      if (!(entry.drmFormatModifierTilingFeatures & feature)) continue;
      if (std::find(offered, offered + count, entry.drmFormatModifier) ==
          offered + count) {
        continue;
      }
      VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierInfo{
        .sType =
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .drmFormatModifier = entry.drmFormatModifier,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      VkPhysicalDeviceExternalImageFormatInfo externalInfo{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .pNext = &modifierInfo,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      };
      VkPhysicalDeviceImageFormatInfo2 formatInfo{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &externalInfo,
        .format = kColorFormat,
        .type = VK_IMAGE_TYPE_2D,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = usage,
      };
      VkExternalImageFormatProperties externalProps{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
      };
      VkImageFormatProperties2 imageProps{
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        .pNext = &externalProps,
      };
      if (vkGetPhysicalDeviceImageFormatProperties2(physical, &formatInfo,
                                                    &imageProps) != VK_SUCCESS) {
        continue;
      }
      if (!(externalProps.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
        continue;
      }
      modifiers.push_back(entry.drmFormatModifier);
    }
  };

  exportViaCopy = false;
  probe(VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, kColorUsage);
  if (modifiers.empty()) {
    probe(VK_FORMAT_FEATURE_TRANSFER_DST_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!modifiers.empty()) exportViaCopy = true;
  }
}

bool LFRenderer::createDevice(char *error, size_t cap) {
  uint32_t n = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
  std::vector<VkQueueFamilyProperties> families(n);
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, families.data());
  queueFamily = UINT32_MAX;
  for (uint32_t i = 0; i < n; ++i) {
    if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
      queueFamily = i;
      break;
    }
  }
  if (queueFamily == UINT32_MAX) {
    say(error, cap, "%s has no graphics queue", name.c_str());
    return false;
  }
  const float priority = 1.0f;
  VkDeviceQueueCreateInfo queueInfo{
    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
    .queueFamilyIndex = queueFamily,
    .queueCount = 1,
    .pQueuePriorities = &priority,
  };
  VkPhysicalDeviceFeatures supported{};
  vkGetPhysicalDeviceFeatures(physical, &supported);
  VkPhysicalDeviceFeatures enabled{};
  enabled.drawIndirectFirstInstance = supported.drawIndirectFirstInstance;
  indirectFirstInstance = supported.drawIndirectFirstInstance == VK_TRUE;
  enabled.wideLines = supported.wideLines;
  wideLines = supported.wideLines == VK_TRUE;
  enabled.fillModeNonSolid = supported.fillModeNonSolid;
  lineFill = supported.fillModeNonSolid == VK_TRUE;
  enabled.imageCubeArray = supported.imageCubeArray;

  // Probe optional hardware ray tracing (VK_KHR_ray_query + BLAS/TLAS).
  std::vector<const char *> enabledExts(
    kDeviceExtensions,
    kDeviceExtensions + (sizeof kDeviceExtensions / sizeof kDeviceExtensions[0]));
  hasRayQuery = false;
  const bool disableRt =
    std::getenv("LAVA_FORGE_NO_RT") != nullptr &&
    std::strcmp(std::getenv("LAVA_FORGE_NO_RT"), "1") == 0;
  if (!disableRt) {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> available(extCount);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount,
                                         available.data());
    if (hasExtension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
        hasExtension(available, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
        hasExtension(available, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) {
      VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
      };
      VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeat{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        .pNext = &rqFeat,
      };
      VkPhysicalDeviceBufferDeviceAddressFeatures bdaFeat{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
        .pNext = &asFeat,
      };
      VkPhysicalDeviceFeatures2 feat2{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &bdaFeat,
      };
      vkGetPhysicalDeviceFeatures2(physical, &feat2);
      if (bdaFeat.bufferDeviceAddress && asFeat.accelerationStructure &&
          rqFeat.rayQuery) {
        hasRayQuery = true;
        enabledExts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        enabledExts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        enabledExts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
      }
    }
  }

  VkPhysicalDeviceRayQueryFeaturesKHR enableRq{
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
    .rayQuery = VK_TRUE,
  };
  VkPhysicalDeviceAccelerationStructureFeaturesKHR enableAs{
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
    .pNext = &enableRq,
    .accelerationStructure = VK_TRUE,
  };
  VkPhysicalDeviceBufferDeviceAddressFeatures enableBda{
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
    .pNext = &enableAs,
    .bufferDeviceAddress = VK_TRUE,
  };

  VkDeviceCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
    .pNext = hasRayQuery ? static_cast<const void *>(&enableBda) : nullptr,
    .queueCreateInfoCount = 1,
    .pQueueCreateInfos = &queueInfo,
    .enabledExtensionCount = uint32_t(enabledExts.size()),
    .ppEnabledExtensionNames = enabledExts.data(),
    .pEnabledFeatures = &enabled,
  };
  if (vkCreateDevice(physical, &info, nullptr, &device) != VK_SUCCESS) {
    say(error, cap, "vkCreateDevice failed on %s", name.c_str());
    return false;
  }
  VmaAllocatorCreateInfo vmaInfo{};
  vmaInfo.vulkanApiVersion = VK_API_VERSION_1_2;
  vmaInfo.physicalDevice = physical;
  vmaInfo.device = device;
  vmaInfo.instance = instance;
  if (hasRayQuery) {
    vmaInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
  }
  if (vmaCreateAllocator(&vmaInfo, &allocator) != VK_SUCCESS) {
    say(error, cap, "vmaCreateAllocator failed on %s", name.c_str());
    return false;
  }
  vkGetDeviceQueue(device, queueFamily, 0, &queue);
  getMemoryFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
    vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
  getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
    vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR"));
  getModifier = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
    vkGetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
  if (!getMemoryFd || !getModifier) {
    say(error, cap, "%s does not export dma-bufs", name.c_str());
    return false;
  }
  if (hasRayQuery) {
    createAS = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
      vkGetDeviceProcAddr(device, "vkCreateAccelerationStructureKHR"));
    destroyAS = reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
      vkGetDeviceProcAddr(device, "vkDestroyAccelerationStructureKHR"));
    getASBuildSizes = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
      vkGetDeviceProcAddr(device, "vkGetAccelerationStructureBuildSizesKHR"));
    cmdBuildAS = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
      vkGetDeviceProcAddr(device, "vkCmdBuildAccelerationStructuresKHR"));
    getASAddress = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
      vkGetDeviceProcAddr(device, "vkGetAccelerationStructureDeviceAddressKHR"));
    if (!createAS || !destroyAS || !getASBuildSizes || !cmdBuildAS || !getASAddress) {
      hasRayQuery = false;
    } else {
      VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,
      };
      VkPhysicalDeviceProperties2 props2{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &asProps,
      };
      vkGetPhysicalDeviceProperties2(physical, &props2);
      scratchAlign = std::max<VkDeviceSize>(
        asProps.minAccelerationStructureScratchOffsetAlignment, 1);
      fprintf(stderr, "LavaForgeRender: hardware ray tracing enabled (VK_KHR_ray_query) on %s\n",
              name.c_str());
    }
  }

  // Exporting a sync_file is an extension being present *and* the handle
  // type being exportable; a driver can have the first without the second.
  VkPhysicalDeviceExternalSemaphoreInfo semInfo{
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
  };
  VkExternalSemaphoreProperties semProps{
    .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
  };
  vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &semInfo,
                                                 &semProps);
  canExportFence = getSemaphoreFd != nullptr &&
                   (semProps.externalSemaphoreFeatures &
                    VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT);

  VkCommandPoolCreateInfo poolInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    .queueFamilyIndex = queueFamily,
  };
  if (vkCreateCommandPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
    say(error, cap, "vkCreateCommandPool failed");
    return false;
  }
  return true;
}
