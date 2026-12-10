// Render targets: the images, framebuffers and descriptor sets of a
// viewport, the exported dma-bufs it draws into, and which modifiers those
// can have.

#include "renderer_internal.hpp"

void LFRenderer::destroyTarget(RenderTarget &t) {
  if (gpu.device == VK_NULL_HANDLE) return;
  vkDeviceWaitIdle(gpu.device);
  for (Buffer &b : t.buffers) {
    if (b.cmd) vkFreeCommandBuffers(gpu.device, gpu.pool, 1, &b.cmd);
    if (b.fence) vkDestroyFence(gpu.device, b.fence, nullptr);
    if (b.done) vkDestroySemaphore(gpu.device, b.done, nullptr);
    if (b.framebuffer) vkDestroyFramebuffer(gpu.device, b.framebuffer, nullptr);
    if (b.view) vkDestroyImageView(gpu.device, b.view, nullptr);
    if (b.image) vkDestroyImage(gpu.device, b.image, nullptr);
    if (b.memory) vkFreeMemory(gpu.device, b.memory, nullptr);
    gpu.release(b.instances);
    gpu.release(b.commands);
    gpu.release(b.lightsBuffer);
    gpu.release(b.overlayLines);
    gpu.release(b.overlayTris);
    if (b.tlas && gpu.destroyAS) {
      gpu.destroyAS(gpu.device, b.tlas, nullptr);
      b.tlas = VK_NULL_HANDLE;
    }
    gpu.release(b.tlasBuffer);
    gpu.release(b.tlasScratch);
    gpu.release(b.tlasInstances);
    b.tlasCapacity = 0;
    if (b.set) vkFreeDescriptorSets(gpu.device, descriptorPool, 1, &b.set);
  }
  t.buffers.clear();
  destroyShadowTargets(t);
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    if (t.bloomFb[i]) vkDestroyFramebuffer(gpu.device, t.bloomFb[i], nullptr);
    if (t.bloomView[i]) vkDestroyImageView(gpu.device, t.bloomView[i], nullptr);
    if (t.bloom[i]) vmaDestroyImage(gpu.allocator, t.bloom[i], t.bloomAlloc[i]);
    t.bloomFb[i] = VK_NULL_HANDLE;
    t.bloomView[i] = VK_NULL_HANDLE;
    t.bloom[i] = VK_NULL_HANDLE;
    t.bloomAlloc[i] = VK_NULL_HANDLE;
    t.bloomWidth[i] = 0;
    t.bloomHeight[i] = 0;
  }
  if (t.compositeFramebuffer) vkDestroyFramebuffer(gpu.device, t.compositeFramebuffer, nullptr);
  if (t.compositeView) vkDestroyImageView(gpu.device, t.compositeView, nullptr);
  if (t.composite) vmaDestroyImage(gpu.allocator, t.composite, t.compositeAlloc);
  t.compositeFramebuffer = VK_NULL_HANDLE;
  t.compositeView = VK_NULL_HANDLE;
  t.composite = VK_NULL_HANDLE;
  t.compositeAlloc = VK_NULL_HANDLE;
  if (t.hdrPresentFramebuffer) vkDestroyFramebuffer(gpu.device, t.hdrPresentFramebuffer, nullptr);
  if (t.hdrResolvedView) vkDestroyImageView(gpu.device, t.hdrResolvedView, nullptr);
  if (t.hdrResolved) vmaDestroyImage(gpu.allocator, t.hdrResolved, t.hdrResolvedAlloc);
  t.hdrPresentFramebuffer = VK_NULL_HANDLE;
  t.hdrResolvedView = VK_NULL_HANDLE;
  t.hdrResolved = VK_NULL_HANDLE;
  t.hdrResolvedAlloc = VK_NULL_HANDLE;
  if (t.sceneFramebuffer) vkDestroyFramebuffer(gpu.device, t.sceneFramebuffer, nullptr);
  if (t.sceneView) vkDestroyImageView(gpu.device, t.sceneView, nullptr);
  if (t.scene) vmaDestroyImage(gpu.allocator, t.scene, t.sceneAlloc);
  t.sceneFramebuffer = VK_NULL_HANDLE;
  t.sceneView = VK_NULL_HANDLE;
  t.scene = VK_NULL_HANDLE;
  t.sceneAlloc = VK_NULL_HANDLE;
  if (t.msaaColorView) vkDestroyImageView(gpu.device, t.msaaColorView, nullptr);
  if (t.msaaColor) vmaDestroyImage(gpu.allocator, t.msaaColor, t.msaaColorAlloc);
  t.msaaColorView = VK_NULL_HANDLE;
  t.msaaColor = VK_NULL_HANDLE;
  t.msaaColorAlloc = VK_NULL_HANDLE;
  if (t.depthView) vkDestroyImageView(gpu.device, t.depthView, nullptr);
  if (t.depth) vmaDestroyImage(gpu.allocator, t.depth, t.depthAlloc);
  t.depthView = VK_NULL_HANDLE;
  t.depth = VK_NULL_HANDLE;
  t.depthAlloc = VK_NULL_HANDLE;
  t.width = 0;
  t.height = 0;
}

void LFRenderer::destroyBuffers() {
  for (uint32_t i = 0; i < kMaxTargets; ++i) destroyTarget(targets[i]);
}

bool LFRenderer::createDepth(RenderTarget &t, char *error, size_t cap) {
  VkImageCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = kDepthFormat,
    .extent = {t.width, t.height, 1},
    .mipLevels = 1,
    .arrayLayers = 1,
    .samples = gpu.samples,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VmaAllocationCreateInfo allocInfo{};
  allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  allocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
  if (vmaCreateImage(gpu.allocator, &info, &allocInfo, &t.depth, &t.depthAlloc,
                     nullptr) != VK_SUCCESS) {
    say(error, cap, "depth image failed");
    return false;
  }
  VkImageViewCreateInfo viewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = t.depth,
    .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = kDepthFormat,
    .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1},
  };
  if (vkCreateImageView(gpu.device, &viewInfo, nullptr, &t.depthView) !=
      VK_SUCCESS) {
    say(error, cap, "depth view failed");
    return false;
  }
  return createScene(t, error, cap);
}

bool LFRenderer::createScene(RenderTarget &t, char *error, size_t cap) {
  VkImageCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = kHdrFormat,
    .extent = {t.width, t.height, 1},
    .mipLevels = 1,
    .arrayLayers = 1,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VmaAllocationCreateInfo allocInfo{};
  allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  allocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
  if (vmaCreateImage(gpu.allocator, &info, &allocInfo, &t.scene, &t.sceneAlloc,
                     nullptr) != VK_SUCCESS) {
    say(error, cap, "scene image failed");
    return false;
  }
  VkImageViewCreateInfo viewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = t.scene,
    .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = kHdrFormat,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
  };
  if (vkCreateImageView(gpu.device, &viewInfo, nullptr, &t.sceneView) != VK_SUCCESS) {
    say(error, cap, "scene view failed");
    return false;
  }
  if (vmaCreateImage(gpu.allocator, &info, &allocInfo, &t.hdrResolved,
                     &t.hdrResolvedAlloc, nullptr) != VK_SUCCESS) {
    say(error, cap, "HDR resolved image failed");
    return false;
  }
  viewInfo.image = t.hdrResolved;
  if (vkCreateImageView(gpu.device, &viewInfo, nullptr, &t.hdrResolvedView) != VK_SUCCESS) {
    say(error, cap, "HDR resolved view failed");
    return false;
  }
  if (hasMsaa()) {
    VkImageCreateInfo msaaInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kHdrFormat,
      .extent = {t.width, t.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = gpu.samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vmaCreateImage(gpu.allocator, &msaaInfo, &allocInfo, &t.msaaColor,
                       &t.msaaColorAlloc, nullptr) != VK_SUCCESS) {
      say(error, cap, "MSAA color image failed");
      return false;
    }
    VkImageViewCreateInfo msaaViewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = t.msaaColor,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kHdrFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(gpu.device, &msaaViewInfo, nullptr, &t.msaaColorView) != VK_SUCCESS) {
      say(error, cap, "MSAA color view failed");
      return false;
    }
  }
  VkImageView views[3] = {
    hasMsaa() ? t.msaaColorView : t.sceneView,
    t.depthView,
    t.sceneView,
  };
  VkFramebufferCreateInfo fbInfo{
    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
    .renderPass = pass,
    .attachmentCount = hasMsaa() ? 3u : 2u,
    .pAttachments = views,
    .width = t.width,
    .height = t.height,
    .layers = 1,
  };
  if (vkCreateFramebuffer(gpu.device, &fbInfo, nullptr, &t.sceneFramebuffer) != VK_SUCCESS) {
    say(error, cap, "scene framebuffer failed");
    return false;
  }
  VkImageView hdrViews[3] = {
    hasMsaa() ? t.msaaColorView : t.hdrResolvedView,
    t.depthView,
    t.hdrResolvedView,
  };
  VkFramebufferCreateInfo hdrFbInfo{
    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
    .renderPass = presentPass,
    .attachmentCount = hasMsaa() ? 3u : 2u,
    .pAttachments = hdrViews,
    .width = t.width,
    .height = t.height,
    .layers = 1,
  };
  if (vkCreateFramebuffer(gpu.device, &hdrFbInfo, nullptr, &t.hdrPresentFramebuffer) != VK_SUCCESS) {
    say(error, cap, "HDR present framebuffer failed");
    return false;
  }

  // 5-level HDR bloom mip chain (half-res down to 1/32).
  VmaAllocationCreateInfo bloomAllocInfo{};
  bloomAllocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  uint32_t bw = t.width, bh = t.height;
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    bw = std::max(1u, bw / 2);
    bh = std::max(1u, bh / 2);
    t.bloomWidth[i] = bw;
    t.bloomHeight[i] = bh;
    VkImageCreateInfo bi = info;
    bi.extent = {bw, bh, 1};
    if (vmaCreateImage(gpu.allocator, &bi, &bloomAllocInfo, &t.bloom[i],
                       &t.bloomAlloc[i], nullptr) != VK_SUCCESS) {
      say(error, cap, "bloom image failed");
      return false;
    }
    VkImageViewCreateInfo bvi = viewInfo;
    bvi.image = t.bloom[i];
    if (vkCreateImageView(gpu.device, &bvi, nullptr, &t.bloomView[i]) != VK_SUCCESS) {
      say(error, cap, "bloom view failed");
      return false;
    }
    VkFramebufferCreateInfo bfb{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = bloomDownPass,
      .attachmentCount = 1,
      .pAttachments = &t.bloomView[i],
      .width = bw,
      .height = bh,
      .layers = 1,
    };
    if (vkCreateFramebuffer(gpu.device, &bfb, nullptr, &t.bloomFb[i]) != VK_SUCCESS) {
      say(error, cap, "bloom framebuffer failed");
      return false;
    }
  }

  // Update all per-target sampler descriptor sets.
  auto updateSampler = [this](VkDescriptorSet set, uint32_t binding, VkImageView view) {
    VkDescriptorImageInfo img{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = set,
      .dstBinding = binding,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &img,
    };
    vkUpdateDescriptorSets(gpu.device, 1, &w, 0, nullptr);
  };
  updateSampler(t.sceneSet, 0, t.sceneView);
  updateSampler(t.hdrResolvedSet, 0, t.hdrResolvedView);
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    updateSampler(t.bloomSet[i], 0, t.bloomView[i]);
  }
  updateSampler(t.tonemapSet, 0, t.hdrResolvedView);
  updateSampler(t.tonemapSet, 1, t.bloomView[0]);
  if (gpu.hasRayQuery && !createShadowTargets(t, error, cap)) return false;

  if (exportViaCopy) {
    VkImageCreateInfo compImgInfo = info;
    compImgInfo.format = kColorFormat;
    compImgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vmaCreateImage(gpu.allocator, &compImgInfo, &allocInfo, &t.composite,
                       &t.compositeAlloc, nullptr) != VK_SUCCESS) {
      say(error, cap, "composite image failed");
      return false;
    }
    VkImageViewCreateInfo compViewInfo = viewInfo;
    compViewInfo.image = t.composite;
    compViewInfo.format = kColorFormat;
    if (vkCreateImageView(gpu.device, &compViewInfo, nullptr, &t.compositeView) != VK_SUCCESS) {
      say(error, cap, "composite view failed");
      return false;
    }
    VkFramebufferCreateInfo compFbInfo{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = compositePass,
      .attachmentCount = 1,
      .pAttachments = &t.compositeView,
      .width = t.width,
      .height = t.height,
      .layers = 1,
    };
    if (vkCreateFramebuffer(gpu.device, &compFbInfo, nullptr, &t.compositeFramebuffer) != VK_SUCCESS) {
      say(error, cap, "composite framebuffer failed");
      return false;
    }
  }
  return true;
}

void LFRenderer::writeSampler(VkDescriptorSet set, uint32_t binding, VkImageView view) {
  VkDescriptorImageInfo img{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  VkWriteDescriptorSet w{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = set,
    .dstBinding = binding,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &img,
  };
  vkUpdateDescriptorSets(gpu.device, 1, &w, 0, nullptr);
}

bool LFRenderer::createBuffer(RenderTarget &t, Buffer &b, LFBufferInfo &out, char *error, size_t cap) {
  // When exporting a linear dma-buf cross-GPU (e.g. NVIDIA -> AMD RADV),
  // NVIDIA aligns linear rowPitch to 128 bytes while AMD RADV requires
  // 256-byte alignment. Passing an explicit 256-byte aligned rowPitch lets
  // both GPUs agree on the exact stride for every viewport width.
  const bool useExplicitLinear =
    exportViaCopy && modifiers.size() == 1 && modifiers[0] == 0;
  VkSubresourceLayout explicitPlane{
    .offset = 0,
    .size = 0,
    .rowPitch = (VkDeviceSize(t.width) * 4u + 255u) & ~VkDeviceSize(255u),
    .arrayPitch = 0,
    .depthPitch = 0,
  };
  VkImageDrmFormatModifierExplicitCreateInfoEXT explicitMod{
    .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
    .drmFormatModifier = 0,
    .drmFormatModifierPlaneCount = 1,
    .pPlaneLayouts = &explicitPlane,
  };
  VkImageDrmFormatModifierListCreateInfoEXT modifierList{
    .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
    .drmFormatModifierCount = uint32_t(modifiers.size()),
    .pDrmFormatModifiers = modifiers.data(),
  };
  VkExternalMemoryImageCreateInfo external{
    .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
    .pNext = useExplicitLinear ? static_cast<const void *>(&explicitMod)
                               : static_cast<const void *>(&modifierList),
    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  VkImageCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .pNext = &external,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = kColorFormat,
    .extent = {t.width, t.height, 1},
    .mipLevels = 1,
    .arrayLayers = 1,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
    .usage = exportViaCopy ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : kColorUsage,
    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  if (vkCreateImage(gpu.device, &info, nullptr, &b.image) != VK_SUCCESS) {
    say(error, cap, "vkCreateImage (exportable) failed");
    return false;
  }
  VkMemoryRequirements reqs{};
  vkGetImageMemoryRequirements(gpu.device, b.image, &reqs);
  // Dedicated: the memory leaves the process, and a suballocated block
  // would export the whole block.
  VkMemoryDedicatedAllocateInfo dedicated{
    .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
    .image = b.image,
  };
  VkExportMemoryAllocateInfo exportInfo{
    .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
    .pNext = &dedicated,
    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  // Cross-GPU PRIME export (e.g. NVIDIA dGPU -> AMD iGPU compositor): the
  // exported linear dma-buf must live in shared system RAM (HOST_VISIBLE,
  // not DEVICE_LOCAL discrete VRAM), otherwise `amdgpu` fails command
  // submission with ENOMEM when trying to pin discrete VRAM into GTT.
  uint32_t memType = UINT32_MAX;
  if (exportViaCopy) {
    memType = gpu.memoryType(
      reqs.memoryTypeBits,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  }
  if (memType == UINT32_MAX) {
    memType = gpu.memoryType(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  }
  VkMemoryAllocateInfo alloc{
    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
    .pNext = &exportInfo,
    .allocationSize = reqs.size,
    .memoryTypeIndex = memType,
  };
  if (alloc.memoryTypeIndex == UINT32_MAX ||
      vkAllocateMemory(gpu.device, &alloc, nullptr, &b.memory) != VK_SUCCESS ||
      vkBindImageMemory(gpu.device, b.image, b.memory, 0) != VK_SUCCESS) {
    say(error, cap, "exportable memory failed");
    return false;
  }

  // The driver picked from the list; which one is only known now.
  VkImageDrmFormatModifierPropertiesEXT chosen{
    .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
  };
  if (gpu.getModifier(gpu.device, b.image, &chosen) != VK_SUCCESS) {
    say(error, cap, "could not read back the modifier");
    return false;
  }
  VkImageSubresource plane{.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT};
  VkSubresourceLayout planeLayout{};
  vkGetImageSubresourceLayout(gpu.device, b.image, &plane, &planeLayout);

  VkMemoryGetFdInfoKHR fdInfo{
    .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
    .memory = b.memory,
    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
  };
  int fd = -1;
  if (gpu.getMemoryFd(gpu.device, &fdInfo, &fd) != VK_SUCCESS || fd < 0) {
    say(error, cap, "vkGetMemoryFdKHR failed");
    return false;
  }
  out = LFBufferInfo{
    .fd = fd,
    .width = t.width,
    .height = t.height,
    .fourcc = kFourcc,
    .modifier = chosen.drmFormatModifier,
    .offset = uint32_t(planeLayout.offset),
    .stride = uint32_t(planeLayout.rowPitch),
  };

  if (!exportViaCopy) {
    VkImageViewCreateInfo viewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = b.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kColorFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(gpu.device, &viewInfo, nullptr, &b.view) != VK_SUCCESS) {
      say(error, cap, "image view failed");
      return false;
    }
    VkFramebufferCreateInfo fbInfo{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = compositePass,
      .attachmentCount = 1,
      .pAttachments = &b.view,
      .width = t.width,
      .height = t.height,
      .layers = 1,
    };
    if (vkCreateFramebuffer(gpu.device, &fbInfo, nullptr, &b.framebuffer) !=
        VK_SUCCESS) {
      say(error, cap, "framebuffer failed");
      return false;
    }
  }

  VkCommandBufferAllocateInfo cmdInfo{
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = gpu.pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if (vkAllocateCommandBuffers(gpu.device, &cmdInfo, &b.cmd) != VK_SUCCESS ||
      vkCreateFence(gpu.device, &fenceInfo, nullptr, &b.fence) != VK_SUCCESS) {
    say(error, cap, "command buffer or fence failed");
    return false;
  }
  VkDescriptorSetAllocateInfo setAlloc{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
    .descriptorPool = descriptorPool,
    .descriptorSetCount = 1,
    .pSetLayouts = &setLayout,
  };
  if (vkAllocateDescriptorSets(gpu.device, &setAlloc, &b.set) != VK_SUCCESS ||
      !gpu.allocateShared(b.lightsBuffer, sizeof(GpuLightsBuffer),
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
      !reserve(b, 0, 0)) {
    say(error, cap, "instance table failed");
    return false;
  }
  VkDescriptorBufferInfo lightsInfo{b.lightsBuffer.buffer, 0, sizeof(GpuLightsBuffer)};
  VkDescriptorImageInfo shadowInfo{
    shadowSampler, shadowCubeView, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
  };
  VkWriteDescriptorSet bufferWrites[2] = {
    {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = b.set,
      .dstBinding = 1,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &lightsInfo,
    },
    {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = b.set,
      .dstBinding = 2,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &shadowInfo,
    },
  };
  vkUpdateDescriptorSets(gpu.device, 2, bufferWrites, 0, nullptr);
  writeShadowBindings(t, b.set);
  if (gpu.canExportFence) {
    VkExportSemaphoreCreateInfo exportable{
      .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkSemaphoreCreateInfo semInfo{
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      .pNext = &exportable,
    };
    // Losing this costs the fence, not the buffer: draw falls back to a
    // CPU wait.
    if (vkCreateSemaphore(gpu.device, &semInfo, nullptr, &b.done) != VK_SUCCESS) {
      b.done = VK_NULL_HANDLE;
    }
  }
  return true;
}

void LFRenderer::keepUsableModifiers(const uint64_t *offered, size_t count) {
  VkDrmFormatModifierPropertiesListEXT list{
    .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
  };
  VkFormatProperties2 props{
    .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
    .pNext = &list,
  };
  vkGetPhysicalDeviceFormatProperties2(gpu.physical, kColorFormat, &props);
  std::vector<VkDrmFormatModifierPropertiesEXT> entries(
    list.drmFormatModifierCount);
  list.pDrmFormatModifierProperties = entries.data();
  vkGetPhysicalDeviceFormatProperties2(gpu.physical, kColorFormat, &props);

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
      if (vkGetPhysicalDeviceImageFormatProperties2(gpu.physical, &formatInfo,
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
