// Render passes, layouts and pipelines: graphics and compute.

#include "renderer_internal.hpp"

bool LFRenderer::createPipeline(char *error, size_t cap) {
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
  shadowCube = {};
  shadowCube.aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
  shadowCube.layerCount = kShadowLayers;
  if (vmaCreateImage(gpu.allocator, &shadowImgInfo, &shadowAllocInfo, &shadowCube.image,
                     &shadowCube.alloc, nullptr) != VK_SUCCESS) {
    say(error, cap, "shadow cubemap array image failed");
    return false;
  }
  VkImageViewCreateInfo cubeViewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = shadowCube.image,
    .viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
    .format = kDepthFormat,
    .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kShadowLayers},
  };
  if (vkCreateImageView(gpu.device, &cubeViewInfo, nullptr, &shadowCube.view) != VK_SUCCESS) {
    say(error, cap, "shadow cubemap array view failed");
    return false;
  }
  for (uint32_t layer = 0; layer < kShadowLayers; ++layer) {
    VkImageViewCreateInfo faceViewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = shadowCube.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kDepthFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1},
    };
    if (vkCreateImageView(gpu.device, &faceViewInfo, nullptr, &shadowFaceViews[layer]) != VK_SUCCESS) {
      say(error, cap, "shadow face view failed");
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

  const VkShaderStageFlags tessStages =
    gpu.hasTessellation
      ? (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
         VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
      : 0u;
  VkPushConstantRange range{
    .stageFlags = gpu.pushStageFlags(),
    .offset = 0,
    .size = sizeof(PushConstants),
  };
  // Binding 0: instance table (vertex). Binding 1: scene lights (fragment).
  // Binding 2: omnidirectional point-light shadow cubemap (fragment).
  // Binding 6: GPU material table (vertex + fragment, present on every GPU).
  // Binding 3 (RT GPUs): TLAS for hardware VK_KHR_ray_query shadows & RTAO.
  // Bindings 4, 5 (RT GPUs): the denoised shadows and the surface they are
  // for (`ShadowTarget::filtered`, `pos`).
  VkDescriptorSetLayoutBinding bindings[7] = {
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
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | tessStages,
    },
    {
      .binding = 2,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    },
    {
      .binding = 6,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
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
    .bindingCount = gpu.hasRayQuery ? 7u : 4u,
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
  if (vkCreateDescriptorSetLayout(gpu.device, &setInfo, nullptr, &setLayout) !=
        VK_SUCCESS ||
      vkCreateDescriptorSetLayout(gpu.device, &sceneSetInfo, nullptr, &sceneSetLayout) !=
        VK_SUCCESS) {
    say(error, cap, "vkCreateDescriptorSetLayout failed");
    return false;
  }
  // Per buffer: 1 set (3 SSBOs: instances, lights, materials). Per target:
  // sceneSet + hdrResolvedSet + kBloomMips bloomSets + tonemapSet.
  // Ray tracing adds two samplers to each buffer's set, and per target two
  // temporal and two filter sets of kShadowSamplers each.
  constexpr uint32_t kSamplersPerTarget =
    1 + 1 + kBloomMips + 2 + 4 * kShadowSamplers;
  constexpr uint32_t kImageSetsPerTarget = 1 + 1 + kBloomMips + 1 + 4;
  VkDescriptorPoolSize poolSizes[3] = {
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxSets * kMaxTargets * 3},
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
    if (vkAllocateDescriptorSets(gpu.device, &sceneAlloc, &targets[i].sceneSet) != VK_SUCCESS) {
      say(error, cap, "scene descriptor set failed");
      return false;
    }
  }
  if (!textures.create(error, cap)) return false;

  // Set 1 is bound for the present pass only; the scene pass's pipelines
  // never touch it while `scene` is the attachment being drawn.
  // Set 2 is the bindless texture table (textures.hpp).
  const VkDescriptorSetLayout setLayouts[3] = {
    setLayout, sceneSetLayout, textures.setLayout,
  };
  VkPipelineLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 3,
    .pSetLayouts = setLayouts,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &range,
  };
  if (vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &layout) != VK_SUCCESS) {
    say(error, cap, "vkCreatePipelineLayout failed");
    return false;
  }

  PostTarget *postTargets[kMaxTargets];
  for (uint32_t i = 0; i < kMaxTargets; ++i) postTargets[i] = &targets[i].post;
  if (!post.create(descriptorPool, sceneSetLayout, sampler, graphicsSpv, postTargets,
                   kMaxTargets, error, cap)) {
    return false;
  }

  VkPipeline made[kGraphicsPipelines] = {};
  if (!buildGraphicsPipelines(graphicsSpv, made, error, cap)) return false;
  adoptGraphicsPipelines(made);
  if (gpu.hasRayQuery) {
    ShadowTarget *shadowTargets[kMaxTargets];
    for (uint32_t i = 0; i < kMaxTargets; ++i) shadowTargets[i] = &targets[i].shadow;
    if (!shadows.create(descriptorPool, layout, sampler, graphicsSpv, shadowTargets,
                        kMaxTargets, error, cap)) {
      return false;
    }
  }
  return wax.create(error, cap);
}

void LFRenderer::adoptGraphicsPipelines(const VkPipeline (&made)[kGraphicsPipelines]) {
  VkPipeline *const all[] = {
    &pipeline, &blendPipeline, &glassPipeline, &copyPipeline, &linePipeline, &overlayTriPipeline,
    &shadowPipeline, &waxPipeline, &skyboxPipeline, &voxelPipeline, &depthLinePipeline, &oceanPipeline,
    &lakePipeline, &floodPipeline, &riverPipeline, &wirePipeline, &lakeWirePipeline};
  static_assert(std::size(all) == kGraphicsPipelines, "in the order they are built");
  for (size_t i = 0; i < kGraphicsPipelines; ++i) {
    if (*all[i]) vkDestroyPipeline(gpu.device, *all[i], nullptr);
    *all[i] = made[i];
  }
}

bool LFRenderer::setSamples(uint32_t wanted, char *error, size_t cap) {
  const VkSampleCountFlagBits before = gpu.samples, next = gpu.samplesUpTo(wanted);
  if (next == before) return true;
  gpu.samples = next;
  VkPipeline made[kGraphicsPipelines] = {};
  if (!buildGraphicsPipelines(graphicsSpv, made, error, cap)) {
    gpu.samples = before;
    return false;
  }
  gpu.waitForDevice();
  // Nothing outside the scene pass sees these images, so the frames that were
  // handed to the compositor stay as they are.
  const auto remake = [&] {
    for (RenderTarget &t : targets) {
      if (!t.width) continue;
      destroyTrackedImage(gpu, t.msaaColor);
      destroyTrackedImage(gpu, t.depth);
      if (!createSampled(t, error, cap)) return false;
    }
    return true;
  };
  if (!remake()) {
    // No memory for more: what there was fitted.
    gpu.samples = before;
    for (VkPipeline p : made) if (p) vkDestroyPipeline(gpu.device, p, nullptr);
    if (!remake()) destroyBuffers();
    return false;
  }
  adoptGraphicsPipelines(made);
  return true;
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
  VkShaderModule waxFrag = module(gpu.hasRayQuery ? kWaxRtFrag : kWaxFrag);
  VkShaderModule glassFrag = module(gpu.hasRayQuery ? kGlassRtFrag : kGlassFrag);
  VkShaderModule screenVert = module(kFullscreenVert);
  VkShaderModule copyFrag = module(kCopyFrag);
  VkShaderModule overlayVert = module(kOverlayVert);
  VkShaderModule overlayFrag = module(kOverlayFrag);
  VkShaderModule shadowVert = module(kShadowVert);
  VkShaderModule shadowFrag = module(kShadowFrag);
  VkShaderModule skyboxVert = module(kSkyboxVert);
  VkShaderModule skyboxFrag = module(kSkyboxFrag);
  VkShaderModule voxelFrag = module(gpu.hasRayQuery ? kVoxelRtFrag : kVoxelFrag);
  VkShaderModule oceanVert = module(kOceanVert);
  VkShaderModule oceanFrag = module(kOceanFrag);
  VkShaderModule lakeVert = module(kLakeVert);
  VkShaderModule lakeTessVert = gpu.hasTessellation ? module(kLakeTessVert) : VK_NULL_HANDLE;
  VkShaderModule lakeTesc = gpu.hasTessellation ? module(kLakeTesc) : VK_NULL_HANDLE;
  VkShaderModule lakeTese = gpu.hasTessellation ? module(kLakeTese) : VK_NULL_HANDLE;
  VkShaderModule lakeFrag = module(kLakeFrag);
  VkShaderModule floodFrag = module(kFloodFrag);
  VkShaderModule riverVert = module(kRiverVert);
  VkShaderModule riverFrag = module(kRiverFrag);
  if (!vert || !frag || !waxFrag || !glassFrag || !screenVert || !copyFrag ||
      !overlayVert || !overlayFrag || !shadowVert || !shadowFrag ||
      !skyboxVert || !skyboxFrag || !voxelFrag || !oceanVert || !oceanFrag || !lakeVert || !lakeFrag ||
      !floodFrag || !riverVert || !riverFrag || (gpu.hasTessellation && (!lakeTessVert || !lakeTesc || !lakeTese))) {
    for (VkShaderModule m : {vert, frag, waxFrag, glassFrag, screenVert, copyFrag,
                             overlayVert, overlayFrag, shadowVert, shadowFrag,
                             skyboxVert, skyboxFrag, voxelFrag, oceanVert, oceanFrag,
                             lakeVert, lakeTessVert, lakeTesc, lakeTese, lakeFrag, floodFrag,
                           riverVert, riverFrag}) {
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
  const VkFormat hdrFmt = kHdrFormat;
  const VkFormat colorFmt = kColorFormat;
  VkPipelineRenderingCreateInfo sceneRendering{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
    .colorAttachmentCount = 1,
    .pColorAttachmentFormats = &hdrFmt,
    .depthAttachmentFormat = kDepthFormat,
  };
  VkPipelineRenderingCreateInfo compRendering{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
    .colorAttachmentCount = 1,
    .pColorAttachmentFormats = &colorFmt,
  };
  VkPipelineRenderingCreateInfo shadowRendering{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
    .depthAttachmentFormat = kDepthFormat,
  };

  VkGraphicsPipelineCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .pNext = &sceneRendering,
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
  };
  // Wax: the mesh's vertices, its own fragment shader sharing lighting.glsl.
  VkPipelineShaderStageCreateInfo waxStages[2] = {stages[0], stages[1]};
  waxStages[1].module = waxFrag;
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

  VkPipelineShaderStageCreateInfo skyboxStages[2] = {stages[0], stages[1]};
  skyboxStages[0].module = skyboxVert;
  skyboxStages[1].module = skyboxFrag;
  VkPipelineShaderStageCreateInfo voxelStages[2] = {stages[0], stages[1]};
  voxelStages[1].module = voxelFrag;
  VkPipelineDepthStencilStateCreateInfo skyboxDepth = seeThroughDepth;
  skyboxDepth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

  VkGraphicsPipelineCreateInfo infos[kGraphicsPipelines] = {
    info, info, info, info, info, info, info, info,
    info, info, info, info, info, info, info, info,
    info,
  };
  infos[1].pDepthStencilState = &seeThroughDepth;
  infos[1].pColorBlendState = &over;
  infos[2].pStages = glassStages;
  infos[2].pDepthStencilState = &seeThroughDepth;
  infos[3].pStages = copyStages;
  infos[3].pVertexInputState = &noVertices;
  infos[3].pRasterizationState = &bothFaces;
  infos[3].pDepthStencilState = &noDepth;
  // Overlays draw in the composite pass (single-sample sRGB, after tonemapping).
  infos[4].pNext = &compRendering;
  infos[4].pStages = overlayStages;
  infos[4].pVertexInputState = &overlayVertexInput;
  infos[4].pInputAssemblyState = &lineAssembly;
  infos[4].pRasterizationState = &lineRaster;
  infos[4].pMultisampleState = &multisample1x;
  infos[4].pDepthStencilState = &noDepth;
  infos[4].pColorBlendState = &over;
  infos[5].pNext = &compRendering;
  infos[5].pStages = overlayStages;
  infos[5].pVertexInputState = &overlayVertexInput;
  infos[5].pRasterizationState = &bothFaces;
  infos[5].pMultisampleState = &multisample1x;
  infos[5].pDepthStencilState = &noDepth;
  infos[5].pColorBlendState = &over;
  // Omnidirectional point-light shadow cubemap pass (depth-only, 1x).
  infos[6].pNext = &shadowRendering;
  infos[6].pStages = shadowStages;
  infos[6].pRasterizationState = &shadowRaster;
  infos[6].pMultisampleState = &multisample1x;
  infos[6].pColorBlendState = &noColorBlend;
  // Molten wax: opaque scene pass with wax.frag / wax_rt.frag.
  infos[7].pStages = waxStages;
  // Skybox: fullscreen triangle at z = 1.0, tested against opaque/wax depth
  // (LESS_OR_EQUAL, no depth write), drawn at the end of Pass 1 so glass
  // refracts the background naturally.
  infos[8].pStages = skyboxStages;
  infos[8].pVertexInputState = &noVertices;
  infos[8].pRasterizationState = &bothFaces;
  infos[8].pDepthStencilState = &skyboxDepth;
  // Voxel: triplanar multi-material shading with voxel.frag / voxel_rt.frag.
  infos[9].pStages = voxelStages;
  // Depth-tested 3D lines (debug bricks/octree/contours, sculpt brush preview):
  // drawn at the end of Pass 1 (HDR MSAA scene pass) with LESS_OR_EQUAL depth
  // test and no depth write so lines behind opaque terrain/planets are culled.
  VkPipelineDepthStencilStateCreateInfo depthLineDepth = seeThroughDepth;
  depthLineDepth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
  infos[10].pStages = overlayStages;
  infos[10].pVertexInputState = &overlayVertexInput;
  infos[10].pInputAssemblyState = &lineAssembly;
  infos[10].pRasterizationState = &lineRaster;
  infos[10].pDepthStencilState = &depthLineDepth;
  infos[10].pColorBlendState = &over;
  // Wireframe (debug view): the mesh's own shaders, which answer with the
  // line's colour while `debug.y` is set. Both faces, so the far side of
  // the wax shows through where nothing opaque hides it; the bias pulls
  // the edges in front of the faces they bound, or half would z-fight.
  // Kept last so `!gpu.lineFill` skips only this pipeline.
  VkPipelineRasterizationStateCreateInfo wireRaster = bothFaces;
  wireRaster.polygonMode = VK_POLYGON_MODE_LINE;
  wireRaster.depthBiasEnable = VK_TRUE;
  wireRaster.depthBiasConstantFactor = -2.0f;
  wireRaster.depthBiasSlopeFactor = -1.5f;
  VkPipelineDepthStencilStateCreateInfo wireDepth = seeThroughDepth;
  wireDepth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
  // Ocean: a fullscreen triangle that writes the sea sphere's depth, tested
  // against what is opaque, blended premultiplied over it (ocean.frag).
  VkPipelineShaderStageCreateInfo oceanStages[2] = {stages[0], stages[1]};
  oceanStages[0].module = oceanVert;
  oceanStages[1].module = oceanFrag;
  VkPipelineColorBlendAttachmentState premultipliedAttachment = overAttachment;
  premultipliedAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
  VkPipelineColorBlendStateCreateInfo premultiplied{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &premultipliedAttachment,
  };
  infos[11].pStages = oceanStages;
  infos[11].pVertexInputState = &noVertices;
  infos[11].pRasterizationState = &bothFaces;
  infos[11].pDepthStencilState = &seeThroughDepth;
  infos[11].pColorBlendState = &premultiplied;
  // Lakes: hardware-tessellated triangle patches with Gerstner waves when
  // supported, else flat triangle-list fallback. Both faces (seen from under
  // the water too), depth as the ocean's, blended alike.
  VkPipelineShaderStageCreateInfo lakeStages[2] = {stages[0], stages[1]};
  lakeStages[0].module = lakeVert;
  lakeStages[1].module = lakeFrag;
  VkPipelineShaderStageCreateInfo lakeTessStages[4] = {
    {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_VERTEX_BIT,
      .module = lakeTessVert,
      .pName = "main",
    },
    {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
      .module = lakeTesc,
      .pName = "main",
    },
    {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
      .module = lakeTese,
      .pName = "main",
    },
    {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
      .module = lakeFrag,
      .pName = "main",
    },
  };
  VkPipelineInputAssemblyStateCreateInfo patchAssembly{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST,
  };
  VkPipelineTessellationStateCreateInfo patchTessState{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
    .patchControlPoints = 3,
  };
  if (gpu.hasTessellation) {
    infos[12].stageCount = 4;
    infos[12].pStages = lakeTessStages;
    infos[12].pInputAssemblyState = &patchAssembly;
    infos[12].pTessellationState = &patchTessState;
  } else {
    infos[12].pStages = lakeStages;
  }
  infos[12].pRasterizationState = &bothFaces;
  infos[12].pDepthStencilState = &seeThroughDepth;
  infos[12].pColorBlendState = &premultiplied;
  // Volumetric water: as the lakes, its own normals and no water map.
  VkPipelineShaderStageCreateInfo floodStages[2] = {stages[0], stages[1]};
  floodStages[0].module = lakeVert;
  floodStages[1].module = floodFrag;
  infos[13].pStages = floodStages;
  infos[13].pRasterizationState = &bothFaces;
  infos[13].pDepthStencilState = &seeThroughDepth;
  infos[13].pColorBlendState = &premultiplied;
  // Rivers at rest: they carry their own depth and velocity.
  VkPipelineShaderStageCreateInfo riverStages[2] = {stages[0], stages[1]};
  riverStages[0].module = riverVert;
  riverStages[1].module = riverFrag;
  infos[14].pStages = riverStages;
  infos[14].pRasterizationState = &bothFaces;
  infos[14].pDepthStencilState = &seeThroughDepth;
  infos[14].pColorBlendState = &premultiplied;
  infos[15].pRasterizationState = &wireRaster;
  infos[15].pDepthStencilState = &wireDepth;
  // Lake wireframe (debug view): mirrors infos[12] in line mode so adaptive
  // lake tessellation can be inspected directly.
  infos[16] = infos[12];
  infos[16].pRasterizationState = &wireRaster;
  infos[16].pDepthStencilState = &wireDepth;
  infos[10].pColorBlendState = &over;
  const uint32_t count = gpu.lineFill ? kGraphicsPipelines : kGraphicsPipelines - 2;

  const VkResult result = vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, count,
                                                    infos, nullptr, made);
  for (VkShaderModule m : {vert, frag, waxFrag, glassFrag, screenVert, copyFrag,
                           overlayVert, overlayFrag, shadowVert, shadowFrag,
                           skyboxVert, skyboxFrag, voxelFrag, oceanVert, oceanFrag,
                           lakeVert, lakeTessVert, lakeTesc, lakeTese, lakeFrag, floodFrag,
                           riverVert, riverFrag}) {
    if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
  }
  if (result != VK_SUCCESS) {
    say(error, cap, "vkCreateGraphicsPipelines failed");
    return false;
  }
  return true;
}



