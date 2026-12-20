// See gpu.hpp.

#include "renderer_internal.hpp"

namespace lf {

Gpu::~Gpu() {
  if (device) {
    trace.destroy();
    if (pool) vkDestroyCommandPool(device, pool, nullptr);
    if (allocator) vmaDestroyAllocator(allocator);
    vkDestroyDevice(device, nullptr);
  }
  if (debugMessenger && instance) {
    auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroyMessenger) destroyMessenger(instance, debugMessenger, nullptr);
    debugMessenger = VK_NULL_HANDLE;
  }
  if (instance) vkDestroyInstance(instance, nullptr);
}

bool Gpu::pickDevice(const char *node, char *error, size_t cap) {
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

bool Gpu::createDevice(bool rayTracing, char *error, size_t cap) {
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
  // Prefer a dedicated async compute family so background CMS compute never
  // blocks graphics vkQueueSubmit; else a second queue in the graphics family.
  computeQueueFamily = queueFamily;
  uint32_t computeQueueIndex = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if ((families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
        !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
      computeQueueFamily = i;
      computeQueueIndex = 0;
      break;
    }
  }
  const float priorities[2] = {1.0f, 0.5f};
  std::vector<VkDeviceQueueCreateInfo> queueInfos;
  if (computeQueueFamily != queueFamily) {
    queueInfos.push_back({
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = queueFamily,
      .queueCount = 1,
      .pQueuePriorities = &priorities[0],
    });
    queueInfos.push_back({
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = computeQueueFamily,
      .queueCount = 1,
      .pQueuePriorities = &priorities[1],
    });
  } else if (families[queueFamily].queueCount >= 2) {
    computeQueueIndex = 1;
    queueInfos.push_back({
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = queueFamily,
      .queueCount = 2,
      .pQueuePriorities = priorities,
    });
  } else {
    queueInfos.push_back({
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = queueFamily,
      .queueCount = 1,
      .pQueuePriorities = &priorities[0],
    });
  }
  VkPhysicalDeviceFeatures supported{};
  vkGetPhysicalDeviceFeatures(physical, &supported);
  VkPhysicalDeviceFeatures enabled{};
  enabled.drawIndirectFirstInstance = supported.drawIndirectFirstInstance;
  indirectFirstInstance = supported.drawIndirectFirstInstance == VK_TRUE;
  enabled.shaderInt64 = supported.shaderInt64; // CMS lattice coordinates
  enabled.wideLines = supported.wideLines;
  wideLines = supported.wideLines == VK_TRUE;
  enabled.fillModeNonSolid = supported.fillModeNonSolid;
  lineFill = supported.fillModeNonSolid == VK_TRUE;
  enabled.sampleRateShading = supported.sampleRateShading;
  sampleRateShading = supported.sampleRateShading == VK_TRUE;
  enabled.tessellationShader = supported.tessellationShader;
  hasTessellation = supported.tessellationShader == VK_TRUE;
  enabled.imageCubeArray = supported.imageCubeArray;
  enabled.samplerAnisotropy = supported.samplerAnisotropy;
  VkPhysicalDeviceProperties devProps{};
  vkGetPhysicalDeviceProperties(physical, &devProps);
  maxTessellationLevel = hasTessellation
                           ? devProps.limits.maxTessellationGenerationLevel
                           : 1u;
  maxAnisotropy = supported.samplerAnisotropy
                    ? std::min(devProps.limits.maxSamplerAnisotropy, 16.0f)
                    : 1.0f;
  maxBindlessTextures = std::min<uint32_t>(
    kMaxTextures,
    std::min(devProps.limits.maxPerStageDescriptorSampledImages,
             devProps.limits.maxDescriptorSetSampledImages));

  // Probe optional hardware ray tracing (VK_KHR_ray_query + BLAS/TLAS)
  // and calibrated GPU timestamps for Tracy.
  std::vector<const char *> enabledExts(
    kDeviceExtensions,
    kDeviceExtensions + (sizeof kDeviceExtensions / sizeof kDeviceExtensions[0]));
  hasRayQuery = false;
  calibratedTimestampsSuffix = nullptr;
  // Without it VMA's usage counts only VMA's own blocks, and CMS (water,
  // GPU meshing) allocates on this device directly: the HUD read a few
  // hundred MiB while the flood ran out of device memory.
  bool memoryBudget = false;
  {
    uint32_t extCount = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> available(extCount);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount,
                                         available.data());
    if (hasExtension(available, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
      memoryBudget = true;
      enabledExts.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    }
#ifdef TRACY_ENABLE
    if (hasExtension(available, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) {
      calibratedTimestampsSuffix = "KHR";
      enabledExts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    } else if (hasExtension(available, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) {
      calibratedTimestampsSuffix = "EXT";
      enabledExts.push_back(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    }
#endif
    if (rayTracing &&
        hasExtension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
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
  VkPhysicalDeviceVulkan12Features enable12{
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
    .pNext = hasRayQuery ? static_cast<void *>(&enableAs) : nullptr,
    .shaderSampledImageArrayNonUniformIndexing = VK_TRUE,
    .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
    .descriptorBindingPartiallyBound = VK_TRUE,
    .runtimeDescriptorArray = VK_TRUE,
    .bufferDeviceAddress = hasRayQuery ? VK_TRUE : VK_FALSE,
  };

  VkPhysicalDeviceVulkan13Features enable13{
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
    .pNext = &enable12,
    // SPIR-V 1.6 (vulkan1.4) compiles GLSL `discard` to OpDemoteToHelperInvocation.
    .shaderDemoteToHelperInvocation = VK_TRUE,
    .synchronization2 = VK_TRUE,
    .dynamicRendering = VK_TRUE,
    // Allows fragment shaders sharing `mesh.vert` (e.g. shadow_rt.frag) to omit
    // unused vertex outputs without validation warnings.
    .maintenance4 = VK_TRUE,
  };

  VkDeviceCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
    .pNext = &enable13,
    .queueCreateInfoCount = uint32_t(queueInfos.size()),
    .pQueueCreateInfos = queueInfos.data(),
    .enabledExtensionCount = uint32_t(enabledExts.size()),
    .ppEnabledExtensionNames = enabledExts.data(),
    .pEnabledFeatures = &enabled,
  };
  if (vkCreateDevice(physical, &info, nullptr, &device) != VK_SUCCESS) {
    say(error, cap, "vkCreateDevice failed on %s", name.c_str());
    return false;
  }
  VmaAllocatorCreateInfo vmaInfo{};
  vmaInfo.vulkanApiVersion = VK_API_VERSION_1_4;
  vmaInfo.physicalDevice = physical;
  vmaInfo.device = device;
  vmaInfo.instance = instance;
  if (hasRayQuery) {
    vmaInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
  }
  if (memoryBudget) {
    vmaInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
  }
  if (vmaCreateAllocator(&vmaInfo, &allocator) != VK_SUCCESS) {
    say(error, cap, "vmaCreateAllocator failed on %s", name.c_str());
    return false;
  }
  vkGetDeviceQueue(device, queueFamily, 0, &queue);
  vkGetDeviceQueue(device, computeQueueFamily, computeQueueIndex, &computeQueue);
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
  trace.create(instance, physical, device, queue, pool,
               calibratedTimestampsSuffix, "LavaForge: " + name);
  return true;
}

uint32_t Gpu::memoryType(uint32_t bits, VkMemoryPropertyFlags wanted,
                                VkMemoryPropertyFlags forbidden) const {
  VkPhysicalDeviceMemoryProperties props{};
  vkGetPhysicalDeviceMemoryProperties(physical, &props);
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    if ((bits & (1u << i)) &&
        (props.memoryTypes[i].propertyFlags & wanted) == wanted &&
        (props.memoryTypes[i].propertyFlags & forbidden) == 0) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool Gpu::allocate(Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage,
                          VkMemoryPropertyFlags properties) {
  if (allocator == VK_NULL_HANDLE) return false;
  VkBufferCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
    .size = size,
    .usage = usage,
    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
  };
  VmaAllocationCreateInfo allocInfo{};
  if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
    allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                      VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
      allocInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
  } else {
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  }
  VmaAllocationInfo resultInfo{};
  if (vmaCreateBuffer(allocator, &info, &allocInfo, &out.buffer,
                      &out.allocation, &resultInfo) != VK_SUCCESS) {
    out = Allocation{};
    return false;
  }
  out.mapped = resultInfo.pMappedData;
  out.size = size;
  return true;
}

void Gpu::release(Allocation &a) {
  if (allocator == VK_NULL_HANDLE) return;
  if (a.buffer) vmaDestroyBuffer(allocator, a.buffer, a.allocation);
  a = Allocation{};
}

bool Gpu::allocateShared(Allocation &out, VkDeviceSize size,
                                VkBufferUsageFlags usage) {
  return allocate(out, size, usage,
                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
}

bool Gpu::upload(Allocation &out, const void *bytes, VkDeviceSize size,
                        VkBufferUsageFlags usage) {
  LF_CPU_ZONE("GPU upload (sync)");
  Allocation staging;
  if (!allocateShared(staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    return false;
  }
  std::memcpy(staging.mapped, bytes, size);
  if (!allocate(out, size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    release(staging);
    return false;
  }
  VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  bool ok = vkAllocateCommandBuffers(device, &cmdInfo, &cmd) == VK_SUCCESS &&
            vkCreateFence(device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
  if (ok) {
    VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &begin);
    VkBufferCopy region{.size = size};
    vkCmdCopyBuffer(cmd, staging.buffer, out.buffer, 1, &region);
    if (usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) {
      barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit{
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &cmd,
    };
    // Fenced: the next frame's submit on the same queue would order the
    // copy before its reads anyway, but the staging buffer is freed below.
    ok = submitQueue(1, &submit, fence) == VK_SUCCESS &&
         vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
  }
  if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
  if (fence) vkDestroyFence(device, fence, nullptr);
  release(staging);
  if (!ok) release(out);
  return ok;
}

bool Gpu::stage(Allocation &out, Allocation &staging, const void *bytes,
                VkDeviceSize size, VkBufferUsageFlags usage, VkCommandBuffer cmd) {
  if (!allocateShared(staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) return false;
  std::memcpy(staging.mapped, bytes, size);
  if (!allocate(out, size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
    release(staging);
    return false;
  }
  VkBufferCopy region{.size = size};
  vkCmdCopyBuffer(cmd, staging.buffer, out.buffer, 1, &region);
  return true;
}

VkDeviceAddress Gpu::bufferAddress(VkBuffer buf) const {
  VkBufferDeviceAddressInfo info{
    .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
    .buffer = buf,
  };
  return vkGetBufferDeviceAddress(device, &info);
}

void Gpu::writeSampler(VkDescriptorSet set, uint32_t binding, VkSampler sampler,
                       VkImageView view) const {
  VkDescriptorImageInfo img{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet w{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = set,
    .dstBinding = binding,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &img,
  };
  vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
}

}  // namespace lf
