// Render passes, layouts and pipelines: graphics and compute.

#include "renderer_internal.hpp"

bool LFRenderer::createPipeline(char *error, size_t cap) {
  const bool msaa = hasMsaa();
  VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference depthRef{
    1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkAttachmentReference resolveRef{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass{
    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .colorAttachmentCount = 1,
    .pColorAttachments = &colorRef,
    .pResolveAttachments = msaa ? &resolveRef : nullptr,
    .pDepthStencilAttachment = &depthRef,
  };

  // The scene pass: cleared, kept, and left for sampling (or resolved into
  // `scene` when MSAA is on, keeping the multisampled colour for pass 2).
  VkAttachmentDescription sceneAttachments[3] = {
    {
      .format = kHdrFormat,
      .samples = gpu.samples,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    },
    {
      .format = kDepthFormat,
      .samples = gpu.samples,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    },
    {
      .format = kHdrFormat,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    },
  };
  // One scene image, one MSAA colour image, and one depth image serve every
  // buffer. In: after the last frame's present pass has finished reading/
  // writing them. Out: before this frame's present pass loads/samples them.
  VkSubpassDependency sceneDependencies[2] = {
    {
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
    },
    {
      .srcSubpass = 0,
      .dstSubpass = VK_SUBPASS_EXTERNAL,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
    },
  };
  const uint32_t attachmentCount = msaa ? 3u : 2u;
  VkRenderPassCreateInfo sceneInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = attachmentCount,
    .pAttachments = sceneAttachments,
    .subpassCount = 1,
    .pSubpasses = &subpass,
    .dependencyCount = 2,
    .pDependencies = sceneDependencies,
  };

  // The HDR present pass: draws glass + see-through geometry into linear HDR
  // and resolves into `hdrResolved` (SHADER_READ_ONLY_OPTIMAL) for bloom +
  // AgX tonemapping.
  VkAttachmentDescription presentAttachments[3] = {
    {
      .format = kHdrFormat,
      .samples = gpu.samples,
      .loadOp = msaa ? VK_ATTACHMENT_LOAD_OP_LOAD
                     : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                      : VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                            : VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    },
    {
      .format = kDepthFormat,
      .samples = gpu.samples,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
      .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    },
    {
      .format = kHdrFormat,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    },
  };
  VkRenderPassCreateInfo presentInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = attachmentCount,
    .pAttachments = presentAttachments,
    .subpassCount = 1,
    .pSubpasses = &subpass,
    .dependencyCount = 2,
    .pDependencies = sceneDependencies,
  };

  // Single-attachment post-processing render passes (bloom down/up, final
  // AgX composite + 3D editor overlays).
  VkAttachmentReference postColorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription postSubpass{
    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .colorAttachmentCount = 1,
    .pColorAttachments = &postColorRef,
  };
  VkSubpassDependency postDeps[2] = {
    {
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT,
    },
    {
      .srcSubpass = 0,
      .dstSubpass = VK_SUBPASS_EXTERNAL,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    },
  };
  VkAttachmentDescription bloomDownAtt{
    .format = kHdrFormat,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
  };
  VkAttachmentDescription bloomUpAtt = bloomDownAtt;
  bloomUpAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  bloomUpAtt.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkAttachmentDescription compositeAtt{
    .format = kColorFormat,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
  };
  VkRenderPassCreateInfo bloomDownInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &bloomDownAtt,
    .subpassCount = 1,
    .pSubpasses = &postSubpass,
    .dependencyCount = 2,
    .pDependencies = postDeps,
  };
  VkRenderPassCreateInfo bloomUpInfo = bloomDownInfo;
  bloomUpInfo.pAttachments = &bloomUpAtt;
  VkRenderPassCreateInfo compositeInfo = bloomDownInfo;
  compositeInfo.pAttachments = &compositeAtt;

  // Depth-only render pass for the omnidirectional point-light shadow cubemap.
  VkAttachmentDescription shadowAtt{
    .format = kDepthFormat,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
  };
  VkAttachmentReference shadowDepthRef{
    0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
  };
  VkSubpassDescription shadowSubpass{
    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .pDepthStencilAttachment = &shadowDepthRef,
  };
  VkSubpassDependency shadowDeps[2] = {
    {
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
    },
    {
      .srcSubpass = 0,
      .dstSubpass = VK_SUBPASS_EXTERNAL,
      .srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    },
  };
  VkRenderPassCreateInfo shadowPassInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &shadowAtt,
    .subpassCount = 1,
    .pSubpasses = &shadowSubpass,
    .dependencyCount = 2,
    .pDependencies = shadowDeps,
  };

  if (vkCreateRenderPass(gpu.device, &sceneInfo, nullptr, &pass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &presentInfo, nullptr, &presentPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &bloomDownInfo, nullptr, &bloomDownPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &bloomUpInfo, nullptr, &bloomUpPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &compositeInfo, nullptr, &compositePass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &shadowPassInfo, nullptr, &shadowPass) != VK_SUCCESS) {
    say(error, cap, "vkCreateRenderPass failed");
    return false;
  }

  // Create the omnidirectional shadow cubemap array (512x512 x 6*4 D32_SFLOAT) via VMA.
  shadowSize = gpu.hasRayQuery ? 1u : kShadowSize;
  constexpr uint32_t kShadowLayers = kMaxShadowCubes * 6;
  VkImageCreateInfo shadowImgInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = kDepthFormat,
    .extent = {shadowSize, shadowSize, 1},
    .mipLevels = 1,
    .arrayLayers = kShadowLayers,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VmaAllocationCreateInfo shadowAllocInfo{};
  shadowAllocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  shadowAllocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
  if (vmaCreateImage(gpu.allocator, &shadowImgInfo, &shadowAllocInfo, &shadowCube,
                     &shadowCubeAlloc, nullptr) != VK_SUCCESS) {
    say(error, cap, "shadow cubemap array image failed");
    return false;
  }
  VkImageViewCreateInfo cubeViewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = shadowCube,
    .viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
    .format = kDepthFormat,
    .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kShadowLayers},
  };
  if (vkCreateImageView(gpu.device, &cubeViewInfo, nullptr, &shadowCubeView) != VK_SUCCESS) {
    say(error, cap, "shadow cubemap array view failed");
    return false;
  }
  for (uint32_t layer = 0; layer < kShadowLayers; ++layer) {
    VkImageViewCreateInfo faceViewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = shadowCube,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kDepthFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1},
    };
    if (vkCreateImageView(gpu.device, &faceViewInfo, nullptr, &shadowFaceViews[layer]) != VK_SUCCESS) {
      say(error, cap, "shadow face view failed");
      return false;
    }
    VkFramebufferCreateInfo faceFbInfo{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = shadowPass,
      .attachmentCount = 1,
      .pAttachments = &shadowFaceViews[layer],
      .width = shadowSize,
      .height = shadowSize,
      .layers = 1,
    };
    if (vkCreateFramebuffer(gpu.device, &faceFbInfo, nullptr, &shadowFramebuffers[layer]) != VK_SUCCESS) {
      say(error, cap, "shadow face framebuffer failed");
      return false;
    }
  }

  VkSamplerCreateInfo samplerInfo{
    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
    .magFilter = VK_FILTER_LINEAR,
    .minFilter = VK_FILTER_LINEAR,
    .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  };
  if (vkCreateSampler(gpu.device, &samplerInfo, nullptr, &sampler) != VK_SUCCESS) {
    say(error, cap, "vkCreateSampler failed");
    return false;
  }
  VkSamplerCreateInfo shadowSamplerInfo = samplerInfo;
  shadowSamplerInfo.magFilter = VK_FILTER_NEAREST;
  shadowSamplerInfo.minFilter = VK_FILTER_NEAREST;
  shadowSamplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
  if (vkCreateSampler(gpu.device, &shadowSamplerInfo, nullptr, &shadowSampler) != VK_SUCCESS) {
    say(error, cap, "shadow sampler failed");
    return false;
  }

  VkPushConstantRange range{
    .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
    .offset = 0,
    .size = sizeof(PushConstants),
  };
  // Binding 0: instance table (vertex). Binding 1: scene lights (fragment).
  // Binding 2: omnidirectional point-light shadow cubemap (fragment).
  // Binding 3 (RT GPUs): TLAS for hardware VK_KHR_ray_query shadows & RTAO.
  // Bindings 4, 5 (RT GPUs): the denoised shadows and the surface they are
  // for (`RenderTarget::shadowFiltered`, `shadowPos`).
  VkDescriptorSetLayoutBinding bindings[6] = {
    {
      .binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
    },
    {
      .binding = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
    {
      .binding = 2,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
    {
      .binding = 3,
      .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
    {
      .binding = 4,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
    {
      .binding = 5,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
  };
  VkDescriptorSetLayoutCreateInfo setInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = gpu.hasRayQuery ? 6u : 3u,
    .pBindings = bindings,
  };
  VkDescriptorSetLayoutBinding sceneBinding{
    .binding = 0,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = 1,
    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
  };
  VkDescriptorSetLayoutCreateInfo sceneSetInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = 1,
    .pBindings = &sceneBinding,
  };
  VkDescriptorSetLayoutBinding tonemapBindings[2] = {
    {
      .binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
    {
      .binding = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
  };
  VkDescriptorSetLayoutCreateInfo tonemapSetInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = 2,
    .pBindings = tonemapBindings,
  };
  if (vkCreateDescriptorSetLayout(gpu.device, &setInfo, nullptr, &setLayout) !=
        VK_SUCCESS ||
      vkCreateDescriptorSetLayout(gpu.device, &sceneSetInfo, nullptr, &sceneSetLayout) !=
        VK_SUCCESS ||
      vkCreateDescriptorSetLayout(gpu.device, &tonemapSetInfo, nullptr, &tonemapSetLayout) !=
        VK_SUCCESS) {
    say(error, cap, "vkCreateDescriptorSetLayout failed");
    return false;
  }
  // Per buffer: 1 set (2 SSBOs). Per target: sceneSet + hdrResolvedSet +
  // kBloomMips bloomSets (1 sampler each) + tonemapSet (2 samplers).
  // Ray tracing adds two samplers to each buffer's set, and per target two
  // temporal and two filter sets of kShadowSamplers each.
  constexpr uint32_t kSamplersPerTarget =
    1 + 1 + kBloomMips + 2 + 4 * kShadowSamplers;
  constexpr uint32_t kImageSetsPerTarget = 1 + 1 + kBloomMips + 1 + 4;
  VkDescriptorPoolSize poolSizes[3] = {
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxSets * kMaxTargets * 2},
    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
     (kSamplersPerTarget + kMaxSets * 3) * kMaxTargets},
    {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kMaxSets * kMaxTargets},
  };
  VkDescriptorPoolCreateInfo poolInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
    .maxSets = (kMaxSets + kImageSetsPerTarget) * kMaxTargets,
    .poolSizeCount = gpu.hasRayQuery ? 3u : 2u,
    .pPoolSizes = poolSizes,
  };
  if (vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &descriptorPool) !=
      VK_SUCCESS) {
    say(error, cap, "vkCreateDescriptorPool failed");
    return false;
  }
  for (uint32_t i = 0; i < kMaxTargets; ++i) {
    VkDescriptorSetAllocateInfo sceneAlloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = descriptorPool,
      .descriptorSetCount = 1,
      .pSetLayouts = &sceneSetLayout,
    };
    if (vkAllocateDescriptorSets(gpu.device, &sceneAlloc, &targets[i].sceneSet) != VK_SUCCESS ||
        vkAllocateDescriptorSets(gpu.device, &sceneAlloc, &targets[i].hdrResolvedSet) != VK_SUCCESS) {
      say(error, cap, "scene descriptor set failed");
      return false;
    }
    for (uint32_t m = 0; m < kBloomMips; ++m) {
      if (vkAllocateDescriptorSets(gpu.device, &sceneAlloc, &targets[i].bloomSet[m]) != VK_SUCCESS) {
        say(error, cap, "bloom descriptor set failed");
        return false;
      }
    }
    VkDescriptorSetAllocateInfo tmAlloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = descriptorPool,
      .descriptorSetCount = 1,
      .pSetLayouts = &tonemapSetLayout,
    };
    if (vkAllocateDescriptorSets(gpu.device, &tmAlloc, &targets[i].tonemapSet) != VK_SUCCESS) {
      say(error, cap, "tonemap descriptor set failed");
      return false;
    }
  }
  // Set 1 is bound for the present pass only; the scene pass's pipelines
  // never touch it while `scene` is the attachment being drawn.
  const VkDescriptorSetLayout setLayouts[2] = {setLayout, sceneSetLayout};
  VkPipelineLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 2,
    .pSetLayouts = setLayouts,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &range,
  };
  VkPushConstantRange postRange{
    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    .offset = 0,
    .size = sizeof(PostPush),
  };
  VkPipelineLayoutCreateInfo bloomLayoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1,
    .pSetLayouts = &sceneSetLayout,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &postRange,
  };
  VkPipelineLayoutCreateInfo tonemapLayoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1,
    .pSetLayouts = &tonemapSetLayout,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &postRange,
  };
  if (vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &layout) != VK_SUCCESS ||
      vkCreatePipelineLayout(gpu.device, &bloomLayoutInfo, nullptr, &bloomLayout) != VK_SUCCESS ||
      vkCreatePipelineLayout(gpu.device, &tonemapLayoutInfo, nullptr, &tonemapLayout) != VK_SUCCESS) {
    say(error, cap, "vkCreatePipelineLayout failed");
    return false;
  }

  VkPipeline made[kGraphicsPipelines] = {};
  if (!buildGraphicsPipelines(graphicsSpv, made, error, cap)) return false;
  pipeline = made[0];
  blendPipeline = made[1];
  glassPipeline = made[2];
  copyPipeline = made[3];
  linePipeline = made[4];
  overlayTriPipeline = made[5];
  bloomDownPipeline = made[6];
  bloomUpPipeline = made[7];
  tonemapPipeline = made[8];
  shadowPipeline = made[9];
  wirePipeline = made[10];
  if (gpu.hasRayQuery) {
    ShadowTarget *shadowTargets[kMaxTargets];
    for (uint32_t i = 0; i < kMaxTargets; ++i) shadowTargets[i] = &targets[i].shadow;
    if (!shadows.create(descriptorPool, layout, sampler, graphicsSpv, shadowTargets,
                        kMaxTargets, error, cap)) {
      return false;
    }
  }
  return createVolumePipelines(error, cap);
}

bool LFRenderer::buildGraphicsPipelines(
                const std::vector<uint32_t> (&spv)[kGraphicsShaderCount],
                VkPipeline made[kGraphicsPipelines], char *error, size_t cap) {
  auto module = [this, &spv](GraphicsShaderIndex idx) {
    const uint32_t *code =
      spv[idx].empty() ? kGraphicsShaders[idx].code : spv[idx].data();
    const size_t bytes =
      spv[idx].empty() ? kGraphicsShaders[idx].bytes : spv[idx].size() * 4;
    VkShaderModuleCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = bytes,
      .pCode = code,
    };
    VkShaderModule created = VK_NULL_HANDLE;
    vkCreateShaderModule(gpu.device, &info, nullptr, &created);
    return created;
  };
  VkShaderModule vert = module(kMeshVert);
  VkShaderModule frag = module(gpu.hasRayQuery ? kMeshRtFrag : kMeshFrag);
  VkShaderModule glassFrag = module(gpu.hasRayQuery ? kGlassRtFrag : kGlassFrag);
  VkShaderModule screenVert = module(kFullscreenVert);
  VkShaderModule copyFrag = module(kCopyFrag);
  VkShaderModule overlayVert = module(kOverlayVert);
  VkShaderModule overlayFrag = module(kOverlayFrag);
  VkShaderModule bloomDownFrag = module(kBloomDownFrag);
  VkShaderModule bloomUpFrag = module(kBloomUpFrag);
  VkShaderModule tonemapFrag = module(kTonemapFrag);
  VkShaderModule shadowVert = module(kShadowVert);
  VkShaderModule shadowFrag = module(kShadowFrag);
  if (!vert || !frag || !glassFrag || !screenVert || !copyFrag ||
      !overlayVert || !overlayFrag || !bloomDownFrag || !bloomUpFrag ||
      !tonemapFrag || !shadowVert || !shadowFrag) {
    for (VkShaderModule m : {vert, frag, glassFrag, screenVert, copyFrag,
                             overlayVert, overlayFrag, bloomDownFrag,
                             bloomUpFrag, tonemapFrag, shadowVert,
                             shadowFrag}) {
      if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
    }
    say(error, cap, "vkCreateShaderModule failed");
    return false;
  }
  VkPipelineShaderStageCreateInfo stages[2] = {
    {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_VERTEX_BIT,
      .module = vert,
      .pName = "main",
    },
    {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
      .module = frag,
      .pName = "main",
    },
  };
  VkVertexInputBindingDescription vertexBinding{
    .binding = 0,
    .stride = sizeof(LFVertex),
    .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
  };
  VkVertexInputAttributeDescription vertexAttributes[3] = {
    {0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFVertex, position))},
    {1, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFVertex, normal))},
    {2, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(LFVertex, uv))},
  };
  VkPipelineVertexInputStateCreateInfo vertexInput{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount = 1,
    .pVertexBindingDescriptions = &vertexBinding,
    .vertexAttributeDescriptionCount = 3,
    .pVertexAttributeDescriptions = vertexAttributes,
  };
  VkPipelineInputAssemblyStateCreateInfo assembly{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
  };
  VkPipelineViewportStateCreateInfo viewport{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
    .viewportCount = 1,
    .scissorCount = 1,
  };
  VkPipelineRasterizationStateCreateInfo raster{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode = VK_POLYGON_MODE_FILL,
    .cullMode = VK_CULL_MODE_BACK_BIT,
    // Counter-clockwise from outside, as meshes are wound. The
    // projection's Y flip puts the picture upright in Vulkan's y-down
    // framebuffer, and the winding as seen stays counter-clockwise.
    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
    .lineWidth = 1.0f,
  };
  VkPipelineMultisampleStateCreateInfo multisample{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples = gpu.samples,
  };
  VkPipelineDepthStencilStateCreateInfo depthState{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable = VK_TRUE,
    .depthWriteEnable = VK_TRUE,
    .depthCompareOp = VK_COMPARE_OP_LESS,
  };
  VkPipelineColorBlendAttachmentState blendAttachment{
    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
  };
  // Over what is there, in sRGB like the compositor; preserves compositable
  // alpha when the target was cleared transparent (clear.a = 0).
  VkPipelineColorBlendAttachmentState overAttachment{
    .blendEnable = VK_TRUE,
    .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .colorBlendOp = VK_BLEND_OP_ADD,
    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .alphaBlendOp = VK_BLEND_OP_ADD,
    .colorWriteMask = blendAttachment.colorWriteMask,
  };
  VkPipelineColorBlendStateCreateInfo over{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &overAttachment,
  };
  // Tested against what is opaque, never hiding what is behind it.
  VkPipelineDepthStencilStateCreateInfo seeThroughDepth{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable = VK_TRUE,
    .depthWriteEnable = VK_FALSE,
    .depthCompareOp = VK_COMPARE_OP_LESS,
  };
  VkPipelineColorBlendStateCreateInfo blend{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &blendAttachment,
  };
  VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT,
                               VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount = 2,
    .pDynamicStates = dynamics,
  };
  VkGraphicsPipelineCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .stageCount = 2,
    .pStages = stages,
    .pVertexInputState = &vertexInput,
    .pInputAssemblyState = &assembly,
    .pViewportState = &viewport,
    .pRasterizationState = &raster,
    .pMultisampleState = &multisample,
    .pDepthStencilState = &depthState,
    .pColorBlendState = &blend,
    .pDynamicState = &dynamic,
    .layout = layout,
    .renderPass = pass,
  };
  // Glass: the mesh's vertices, its own fragment shader, which writes the
  // whole colour itself — no blending — over the opaque depth.
  VkPipelineShaderStageCreateInfo glassStages[2] = {stages[0], stages[1]};
  glassStages[1].module = glassFrag;
  // The copy: no vertices, no depth, both faces of its one triangle.
  VkPipelineShaderStageCreateInfo copyStages[2] = {stages[0], stages[1]};
  copyStages[0].module = screenVert;
  copyStages[1].module = copyFrag;
  VkPipelineVertexInputStateCreateInfo noVertices{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
  };
  VkPipelineRasterizationStateCreateInfo bothFaces = raster;
  bothFaces.cullMode = VK_CULL_MODE_NONE;
  VkPipelineDepthStencilStateCreateInfo noDepth{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
  };

  // Overlays (transform gizmos): unlit position + RGBA, alpha-blended, no
  // depth test, both faces, line list (2px when wideLines is supported) and
  // triangle list.
  VkPipelineShaderStageCreateInfo overlayStages[2] = {stages[0], stages[1]};
  overlayStages[0].module = overlayVert;
  overlayStages[1].module = overlayFrag;
  VkVertexInputBindingDescription overlayBinding{
    .binding = 0,
    .stride = sizeof(LFOverlayVertex),
    .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
  };
  VkVertexInputAttributeDescription overlayAttributes[2] = {
    {0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFOverlayVertex, position))},
    {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, uint32_t(offsetof(LFOverlayVertex, color))},
  };
  VkPipelineVertexInputStateCreateInfo overlayVertexInput{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount = 1,
    .pVertexBindingDescriptions = &overlayBinding,
    .vertexAttributeDescriptionCount = 2,
    .pVertexAttributeDescriptions = overlayAttributes,
  };
  VkPipelineInputAssemblyStateCreateInfo lineAssembly{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
  };
  VkPipelineRasterizationStateCreateInfo lineRaster = bothFaces;
  lineRaster.lineWidth = gpu.wideLines ? 2.5f : 1.0f;

  VkPipelineMultisampleStateCreateInfo multisample1x{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
  };
  VkPipelineColorBlendAttachmentState additiveAttachment{
    .blendEnable = VK_TRUE,
    .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .colorBlendOp = VK_BLEND_OP_ADD,
    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .alphaBlendOp = VK_BLEND_OP_ADD,
    .colorWriteMask = blendAttachment.colorWriteMask,
  };
  VkPipelineColorBlendStateCreateInfo additive{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &additiveAttachment,
  };
  VkPipelineShaderStageCreateInfo bloomDownStages[2] = {stages[0], stages[1]};
  bloomDownStages[0].module = screenVert;
  bloomDownStages[1].module = bloomDownFrag;
  VkPipelineShaderStageCreateInfo bloomUpStages[2] = {stages[0], stages[1]};
  bloomUpStages[0].module = screenVert;
  bloomUpStages[1].module = bloomUpFrag;
  VkPipelineShaderStageCreateInfo tonemapStages[2] = {stages[0], stages[1]};
  tonemapStages[0].module = screenVert;
  tonemapStages[1].module = tonemapFrag;
  VkPipelineShaderStageCreateInfo shadowStages[2] = {stages[0], stages[1]};
  shadowStages[0].module = shadowVert;
  shadowStages[1].module = shadowFrag;
  VkPipelineRasterizationStateCreateInfo shadowRaster = bothFaces;
  shadowRaster.depthBiasEnable = VK_TRUE;
  shadowRaster.depthBiasConstantFactor = 1.5f;
  shadowRaster.depthBiasSlopeFactor = 2.0f;
  VkPipelineColorBlendStateCreateInfo noColorBlend{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 0,
  };

  VkGraphicsPipelineCreateInfo infos[kGraphicsPipelines] = {
    info, info, info, info, info, info, info, info, info, info, info,
  };
  infos[1].pDepthStencilState = &seeThroughDepth;
  infos[1].pColorBlendState = &over;
  infos[2].pStages = glassStages;
  infos[2].pDepthStencilState = &seeThroughDepth;
  infos[3].pStages = copyStages;
  infos[3].pVertexInputState = &noVertices;
  infos[3].pRasterizationState = &bothFaces;
  infos[3].pDepthStencilState = &noDepth;
  // Overlays draw in `compositePass` (single-sample sRGB, after tonemapping).
  infos[4].pStages = overlayStages;
  infos[4].pVertexInputState = &overlayVertexInput;
  infos[4].pInputAssemblyState = &lineAssembly;
  infos[4].pRasterizationState = &lineRaster;
  infos[4].pMultisampleState = &multisample1x;
  infos[4].pDepthStencilState = &noDepth;
  infos[4].pColorBlendState = &over;
  infos[4].renderPass = compositePass;
  infos[5].pStages = overlayStages;
  infos[5].pVertexInputState = &overlayVertexInput;
  infos[5].pRasterizationState = &bothFaces;
  infos[5].pMultisampleState = &multisample1x;
  infos[5].pDepthStencilState = &noDepth;
  infos[5].pColorBlendState = &over;
  infos[5].renderPass = compositePass;
  // Bloom downsample (single-sample HDR).
  infos[6].pStages = bloomDownStages;
  infos[6].pVertexInputState = &noVertices;
  infos[6].pRasterizationState = &bothFaces;
  infos[6].pMultisampleState = &multisample1x;
  infos[6].pDepthStencilState = &noDepth;
  infos[6].layout = bloomLayout;
  infos[6].renderPass = bloomDownPass;
  // Bloom upsample (single-sample HDR, additive).
  infos[7] = infos[6];
  infos[7].pStages = bloomUpStages;
  infos[7].pColorBlendState = &additive;
  infos[7].renderPass = bloomUpPass;
  // Final AgX tonemap + bloom composite (single-sample sRGB).
  infos[8] = infos[6];
  infos[8].pStages = tonemapStages;
  infos[8].layout = tonemapLayout;
  infos[8].renderPass = compositePass;
  // Omnidirectional point-light shadow cubemap pass (depth-only, 1x).
  infos[9].pStages = shadowStages;
  infos[9].pRasterizationState = &shadowRaster;
  infos[9].pMultisampleState = &multisample1x;
  infos[9].pColorBlendState = &noColorBlend;
  infos[9].renderPass = shadowPass;
  // Wireframe (debug view): the mesh's own shaders, which answer with the
  // line's colour while `debug.y` is set. Both faces, so the far side of
  // the wax shows through where nothing opaque hides it; the bias pulls
  // the edges in front of the faces they bound, or half would z-fight.
  VkPipelineRasterizationStateCreateInfo wireRaster = bothFaces;
  wireRaster.polygonMode = VK_POLYGON_MODE_LINE;
  wireRaster.depthBiasEnable = VK_TRUE;
  wireRaster.depthBiasConstantFactor = -2.0f;
  wireRaster.depthBiasSlopeFactor = -1.5f;
  VkPipelineDepthStencilStateCreateInfo wireDepth = seeThroughDepth;
  wireDepth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
  infos[10].pRasterizationState = &wireRaster;
  infos[10].pDepthStencilState = &wireDepth;
  infos[10].pColorBlendState = &over;
  const uint32_t count = gpu.lineFill ? kGraphicsPipelines : kGraphicsPipelines - 1;

  const VkResult result = vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, count,
                                                    infos, nullptr, made);
  for (VkShaderModule m : {vert, frag, glassFrag, screenVert, copyFrag,
                           overlayVert, overlayFrag, bloomDownFrag,
                           bloomUpFrag, tonemapFrag, shadowVert,
                           shadowFrag}) {
    vkDestroyShaderModule(gpu.device, m, nullptr);
  }
  if (result != VK_SUCCESS) {
    say(error, cap, "vkCreateGraphicsPipelines failed");
    return false;
  }
  return true;
}

bool LFRenderer::createComputePipeline(const uint32_t *code, size_t bytes, VkPipeline &out) {
  VkShaderModuleCreateInfo moduleInfo{
    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
    .codeSize = bytes,
    .pCode = code,
  };
  VkShaderModule module = VK_NULL_HANDLE;
  if (vkCreateShaderModule(gpu.device, &moduleInfo, nullptr, &module) != VK_SUCCESS) {
    return false;
  }
  VkComputePipelineCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    .stage = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
      .module = module,
      .pName = "main",
    },
    .layout = volumeLayout,
  };
  const bool ok = vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &info,
                                           nullptr, &out) == VK_SUCCESS;
  vkDestroyShaderModule(gpu.device, module, nullptr);
  return ok;
}

bool LFRenderer::createVolumePipelines(char *error, size_t cap) {
  constexpr uint32_t kBindings = 18;
  VkDescriptorSetLayoutBinding bindings[kBindings];
  for (uint32_t i = 0; i < kBindings; ++i) {
    bindings[i] = VkDescriptorSetLayoutBinding{
      .binding = i,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
  }
  VkDescriptorSetLayoutCreateInfo setInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = kBindings,
    .pBindings = bindings,
  };
  VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                kBindings * kMaxVolumes};
  VkDescriptorPoolCreateInfo poolInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
    .maxSets = kMaxVolumes,
    .poolSizeCount = 1,
    .pPoolSizes = &poolSize,
  };
  VkPushConstantRange range{
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .offset = 0,
    .size = sizeof(VolumePush),
  };
  if (vkCreateDescriptorSetLayout(gpu.device, &setInfo, nullptr, &volumeSetLayout) != VK_SUCCESS ||
      vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &volumePool) != VK_SUCCESS) {
    say(error, cap, "volume descriptors failed");
    return false;
  }
  VkPipelineLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1,
    .pSetLayouts = &volumeSetLayout,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &range,
  };
  if (vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &volumeLayout) != VK_SUCCESS) {
    say(error, cap, "volume pipeline layout failed");
    return false;
  }
  for (const ComputeShaderDesc &desc : computeShaders()) {
    if (!createComputePipeline(desc.code, desc.bytes, this->*desc.pipeline)) {
      say(error, cap, "volume compute pipeline failed (%s)", desc.file);
      return false;
    }
  }
  return true;
}
