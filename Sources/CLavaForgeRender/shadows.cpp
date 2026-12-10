// See shadows.hpp.

#include "renderer_internal.hpp"

namespace lf {

ShadowDenoiser::~ShadowDenoiser() {
  if (!gpu.device) return;
  for (VkPipeline p : {visPipeline, temporalPipeline, filterPipeline}) {
    if (p) vkDestroyPipeline(gpu.device, p, nullptr);
  }
  if (layout) vkDestroyPipelineLayout(gpu.device, layout, nullptr);
  if (setLayout) vkDestroyDescriptorSetLayout(gpu.device, setLayout, nullptr);
  for (VkRenderPass rp : {visPass, temporalPass, filterPass}) {
    if (rp) vkDestroyRenderPass(gpu.device, rp, nullptr);
  }
}

bool ShadowDenoiser::create(VkDescriptorPool pool, VkPipelineLayout scene,
                            VkSampler imageSampler,
                            const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                            ShadowTarget *const *targets, uint32_t count,
                            char *error, size_t cap) {
  sceneLayout = scene;
  sampler = imageSampler;
  auto colorAtt = [](VkFormat format) {
    return VkAttachmentDescription{
      .format = format,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
  };
  // Written as attachments, read by the next pass — or by this pass a
  // frame later, whose reads the next frame's writes must wait for.
  VkSubpassDependency deps[2] = {
    {
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_SHADER_READ_BIT,
    },
    {
      .srcSubpass = 0,
      .dstSubpass = VK_SUBPASS_EXTERNAL,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    },
  };
  VkAttachmentReference colorRefs[3] = {
    {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
    {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
    {2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
  };
  VkAttachmentReference visDepthRef{3, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

  VkAttachmentDescription visAtts[4] = {
    colorAtt(kShadowFormat), colorAtt(kShadowFormat), colorAtt(kShadowFormat),
    {
      .format = kDepthFormat,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    },
  };
  VkSubpassDescription visSubpass{
    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .colorAttachmentCount = 3,
    .pColorAttachments = colorRefs,
    .pDepthStencilAttachment = &visDepthRef,
  };
  VkRenderPassCreateInfo visInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = 4,
    .pAttachments = visAtts,
    .subpassCount = 1,
    .pSubpasses = &visSubpass,
    .dependencyCount = 2,
    .pDependencies = deps,
  };
  VkAttachmentDescription temporalAtts[2] = {colorAtt(kShadowFormat),
                                             colorAtt(kShadowLengthFormat)};
  VkSubpassDescription temporalSubpass{
    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .colorAttachmentCount = 2,
    .pColorAttachments = colorRefs,
  };
  VkRenderPassCreateInfo temporalInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = 2,
    .pAttachments = temporalAtts,
    .subpassCount = 1,
    .pSubpasses = &temporalSubpass,
    .dependencyCount = 2,
    .pDependencies = deps,
  };
  VkAttachmentDescription filterAtt = colorAtt(kShadowFormat);
  VkSubpassDescription filterSubpass{
    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
    .colorAttachmentCount = 1,
    .pColorAttachments = colorRefs,
  };
  VkRenderPassCreateInfo filterInfo{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &filterAtt,
    .subpassCount = 1,
    .pSubpasses = &filterSubpass,
    .dependencyCount = 2,
    .pDependencies = deps,
  };
  if (vkCreateRenderPass(gpu.device, &visInfo, nullptr, &visPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &temporalInfo, nullptr, &temporalPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &filterInfo, nullptr, &filterPass) != VK_SUCCESS) {
    say(error, cap, "shadow denoise render passes failed");
    return false;
  }

  VkDescriptorSetLayoutBinding samplers[kShadowSamplers];
  for (uint32_t i = 0; i < kShadowSamplers; ++i) {
    samplers[i] = {
      .binding = i,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
  }
  VkDescriptorSetLayoutCreateInfo setInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = kShadowSamplers,
    .pBindings = samplers,
  };
  VkPushConstantRange range{
    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    .offset = 0,
    .size = sizeof(ShadowPush),
  };
  if (vkCreateDescriptorSetLayout(gpu.device, &setInfo, nullptr, &setLayout) != VK_SUCCESS) {
    say(error, cap, "shadow denoise set layout failed");
    return false;
  }
  VkPipelineLayoutCreateInfo layoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1,
    .pSetLayouts = &setLayout,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges = &range,
  };
  if (vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &layout) != VK_SUCCESS) {
    say(error, cap, "shadow denoise pipeline layout failed");
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    VkDescriptorSetLayout layouts[4] = {setLayout, setLayout,
                                        setLayout, setLayout};
    VkDescriptorSetAllocateInfo alloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool,
      .descriptorSetCount = 4,
      .pSetLayouts = layouts,
    };
    VkDescriptorSet sets[4] = {};
    if (vkAllocateDescriptorSets(gpu.device, &alloc, sets) != VK_SUCCESS) {
      say(error, cap, "shadow denoise descriptor sets failed");
      return false;
    }
    targets[i]->temporalSet[0] = sets[0];
    targets[i]->temporalSet[1] = sets[1];
    targets[i]->filterSet[0] = sets[2];
    targets[i]->filterSet[1] = sets[3];
  }
  VkPipeline made[3] = {};
  if (!buildPipelines(graphics, spv, made, error, cap)) return false;
  visPipeline = made[0];
  temporalPipeline = made[1];
  filterPipeline = made[2];
  return true;
}

bool ShadowDenoiser::buildPipelines(const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                                    const std::vector<uint32_t> (&own)[3], VkPipeline made[3],
                                    char *error, size_t cap) {
  auto module = [this](const std::vector<uint32_t> &spv, const uint32_t *code,
                       size_t bytes) {
    VkShaderModuleCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = spv.empty() ? bytes : spv.size() * 4,
      .pCode = spv.empty() ? code : spv.data(),
    };
    VkShaderModule created = VK_NULL_HANDLE;
    vkCreateShaderModule(gpu.device, &info, nullptr, &created);
    return created;
  };
  VkShaderModule modules[5] = {
    module(graphics[kMeshVert], kGraphicsShaders[kMeshVert].code,
           kGraphicsShaders[kMeshVert].bytes),
    module(graphics[kFullscreenVert], kGraphicsShaders[kFullscreenVert].code,
           kGraphicsShaders[kFullscreenVert].bytes),
    module(own[0], kShadowShaders[0].code, kShadowShaders[0].bytes),
    module(own[1], kShadowShaders[1].code, kShadowShaders[1].bytes),
    module(own[2], kShadowShaders[2].code, kShadowShaders[2].bytes),
  };
  auto destroyModules = [&] {
    for (VkShaderModule m : modules) {
      if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
    }
  };
  for (VkShaderModule m : modules) {
    if (!m) {
      destroyModules();
      say(error, cap, "shadow denoise shader module failed");
      return false;
    }
  }
  auto stage = [](VkShaderStageFlagBits s, VkShaderModule m) {
    return VkPipelineShaderStageCreateInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = s,
      .module = m,
      .pName = "main",
    };
  };
  VkPipelineShaderStageCreateInfo visStages[2] = {
    stage(VK_SHADER_STAGE_VERTEX_BIT, modules[0]),
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[2]),
  };
  VkPipelineShaderStageCreateInfo temporalStages[2] = {
    stage(VK_SHADER_STAGE_VERTEX_BIT, modules[1]),
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[3]),
  };
  VkPipelineShaderStageCreateInfo filterStages[2] = {
    stage(VK_SHADER_STAGE_VERTEX_BIT, modules[1]),
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[4]),
  };
  // The scene pass's vertex layout, culling and depth test, single-sampled.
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
  VkPipelineVertexInputStateCreateInfo meshInput{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount = 1,
    .pVertexBindingDescriptions = &vertexBinding,
    .vertexAttributeDescriptionCount = 3,
    .pVertexAttributeDescriptions = vertexAttributes,
  };
  VkPipelineVertexInputStateCreateInfo noVertices{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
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
  VkPipelineRasterizationStateCreateInfo meshRaster{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode = VK_POLYGON_MODE_FILL,
    .cullMode = VK_CULL_MODE_BACK_BIT,
    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
    .lineWidth = 1.0f,
  };
  VkPipelineRasterizationStateCreateInfo screenRaster = meshRaster;
  screenRaster.cullMode = VK_CULL_MODE_NONE;
  VkPipelineMultisampleStateCreateInfo multisample{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
  };
  VkPipelineDepthStencilStateCreateInfo depthState{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable = VK_TRUE,
    .depthWriteEnable = VK_TRUE,
    .depthCompareOp = VK_COMPARE_OP_LESS,
  };
  VkPipelineDepthStencilStateCreateInfo noDepth{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
  };
  VkPipelineColorBlendAttachmentState writeAll[3] = {};
  for (auto &a : writeAll) {
    a.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                       VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  }
  VkPipelineColorBlendStateCreateInfo blend3{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 3,
    .pAttachments = writeAll,
  };
  VkPipelineColorBlendStateCreateInfo blend2 = blend3;
  blend2.attachmentCount = 2;
  VkPipelineColorBlendStateCreateInfo blend1 = blend3;
  blend1.attachmentCount = 1;
  VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount = 2,
    .pDynamicStates = dynamics,
  };
  VkGraphicsPipelineCreateInfo infos[3] = {};
  for (auto &info : infos) {
    info = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2,
      .pVertexInputState = &noVertices,
      .pInputAssemblyState = &assembly,
      .pViewportState = &viewport,
      .pRasterizationState = &screenRaster,
      .pMultisampleState = &multisample,
      .pDepthStencilState = &noDepth,
      .pDynamicState = &dynamic,
      .layout = layout,
    };
  }
  infos[0].pStages = visStages;
  infos[0].pVertexInputState = &meshInput;
  infos[0].pRasterizationState = &meshRaster;
  infos[0].pDepthStencilState = &depthState;
  infos[0].pColorBlendState = &blend3;
  infos[0].layout = sceneLayout;  // the scene's: instances, lights, TLAS
  infos[0].renderPass = visPass;
  infos[1].pStages = temporalStages;
  infos[1].pColorBlendState = &blend2;
  infos[1].renderPass = temporalPass;
  infos[2].pStages = filterStages;
  infos[2].pColorBlendState = &blend1;
  infos[2].renderPass = filterPass;
  const VkResult result =
    vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 3, infos, nullptr, made);
  destroyModules();
  if (result != VK_SUCCESS) {
    say(error, cap, "shadow denoise pipelines failed");
    return false;
  }
  return true;
}

bool ShadowDenoiser::makeImage(ShadowImage &img, const ShadowTarget &s, VkFormat format,
                               bool depth) {
  VkImageCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = format,
    .extent = {s.width, s.height, 1},
    .mipLevels = 1,
    .arrayLayers = 1,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = depth ? VkImageUsageFlags(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                   : VkImageUsageFlags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                       VK_IMAGE_USAGE_SAMPLED_BIT),
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VmaAllocationCreateInfo allocInfo{};
  allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  if (vmaCreateImage(gpu.allocator, &info, &allocInfo, &img.image, &img.alloc,
                     nullptr) != VK_SUCCESS) {
    return false;
  }
  VkImageViewCreateInfo viewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .image = img.image,
    .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = format,
    .subresourceRange = {depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                               : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                         0, 1, 0, 1},
  };
  return vkCreateImageView(gpu.device, &viewInfo, nullptr, &img.view) == VK_SUCCESS;
}

void ShadowDenoiser::freeImage(ShadowImage &img) {
  if (img.view) vkDestroyImageView(gpu.device, img.view, nullptr);
  if (img.image) vmaDestroyImage(gpu.allocator, img.image, img.alloc);
  img = {};
}

void ShadowDenoiser::bindScene(const ShadowTarget &s, VkDescriptorSet set) {
  if (!s.filtered.view) return;
  bind(set, 4, s.filtered.view);
  bind(set, 5, s.pos[0].view);
}

bool ShadowDenoiser::createTarget(ShadowTarget &s, uint32_t width, uint32_t height,
                                  char *error, size_t cap) {
  s.width = width;
  s.height = height;
  bool ok = makeImage(s.raw, s, kShadowFormat, false) &&
            makeImage(s.normal, s, kShadowFormat, false) &&
            makeImage(s.filtered, s, kShadowFormat, false) &&
            makeImage(s.depth, s, kDepthFormat, true);
  for (uint32_t c = 0; ok && c < 2; ++c) {
    ok = makeImage(s.pos[c], s, kShadowFormat, false) &&
         makeImage(s.accum[c], s, kShadowFormat, false) &&
         makeImage(s.length[c], s, kShadowLengthFormat, false);
  }
  if (!ok) {
    say(error, cap, "shadow denoise images failed");
    return false;
  }
  auto framebuffer = [&](VkRenderPass pass, const VkImageView *views, uint32_t n,
                         VkFramebuffer &out) {
    VkFramebufferCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = n,
      .pAttachments = views,
      .width = s.width,
      .height = s.height,
      .layers = 1,
    };
    return vkCreateFramebuffer(gpu.device, &info, nullptr, &out) == VK_SUCCESS;
  };
  for (uint32_t c = 0; c < 2; ++c) {
    const VkImageView vis[4] = {s.raw.view, s.pos[c].view,
                                s.normal.view, s.depth.view};
    const VkImageView temporal[2] = {s.accum[c].view, s.length[c].view};
    if (!framebuffer(visPass, vis, 4, s.visFb[c]) ||
        !framebuffer(temporalPass, temporal, 2, s.temporalFb[c])) {
      say(error, cap, "shadow denoise framebuffers failed");
      return false;
    }
    const uint32_t p = c ^ 1u;
    bind(s.temporalSet[c], 0, s.raw.view);
    bind(s.temporalSet[c], 1, s.pos[c].view);
    bind(s.temporalSet[c], 2, s.pos[p].view);
    bind(s.temporalSet[c], 3, s.accum[p].view);
    bind(s.temporalSet[c], 4, s.length[p].view);
    bind(s.filterSet[c], 0, s.accum[c].view);
    bind(s.filterSet[c], 1, s.length[c].view);
    bind(s.filterSet[c], 2, s.pos[c].view);
    bind(s.filterSet[c], 3, s.normal.view);
    bind(s.filterSet[c], 4, s.normal.view);
  }
  if (!framebuffer(filterPass, &s.filtered.view, 1, s.filterFb)) {
    say(error, cap, "shadow denoise framebuffers failed");
    return false;
  }
  s.frame = 0;
  s.ready = false;
  s.hasPrevious = false;
  return true;
}

void ShadowDenoiser::destroyTarget(ShadowTarget &s) {
  for (uint32_t c = 0; c < 2; ++c) {
    if (s.visFb[c]) vkDestroyFramebuffer(gpu.device, s.visFb[c], nullptr);
    if (s.temporalFb[c]) vkDestroyFramebuffer(gpu.device, s.temporalFb[c], nullptr);
    s.visFb[c] = VK_NULL_HANDLE;
    s.temporalFb[c] = VK_NULL_HANDLE;
    freeImage(s.pos[c]);
    freeImage(s.accum[c]);
    freeImage(s.length[c]);
  }
  if (s.filterFb) vkDestroyFramebuffer(gpu.device, s.filterFb, nullptr);
  s.filterFb = VK_NULL_HANDLE;
  freeImage(s.raw);
  freeImage(s.normal);
  freeImage(s.filtered);
  freeImage(s.depth);
  s.ready = false;
  s.hasPrevious = false;
}

void ShadowDenoiser::record(VkCommandBuffer cmd, ShadowTarget &s, const LFCamera &camera,
                            uint64_t sceneHash, bool waxMoving, VkDescriptorSet sceneSet,
                            const std::function<void()> &drawScene) {
  const uint32_t cur = s.frame & 1u;

  // Everything the temporal pass may read as last frame's is in a defined
  // layout before there was a last frame.
  if (!s.ready) {
    const VkImage images[] = {
      s.raw.image, s.normal.image, s.filtered.image,
      s.pos[0].image, s.pos[1].image, s.accum[0].image,
      s.accum[1].image, s.length[0].image, s.length[1].image,
    };
    VkImageMemoryBarrier barriers[std::size(images)];
    for (size_t i = 0; i < std::size(images); ++i) {
      barriers[i] = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = images[i],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, uint32_t(std::size(images)), barriers);
    s.ready = true;
    s.hasPrevious = false;
  }

  // A shadow can change with no surface moving — a light or an occluder
  // moved — and reprojection cannot see that. So the history is only kept
  // while the scene hash (the lights and every opaque transform) is exactly
  // last frame's.
  const bool history = s.hasPrevious && sceneHash == s.hash;

  // The scene pass reads this frame's surface buffer.
  bind(sceneSet, 5, s.pos[cur].view);

  VkViewport viewport{0, 0, float(s.width), float(s.height), 0, 1};
  VkRect2D scissor{{0, 0}, {s.width, s.height}};

  // 1. Visibility: this frame's rays, and the surface they were traced from.
  VkClearValue visClears[4] = {};
  for (float &c : visClears[0].color.float32) c = 1.0f;
  visClears[3].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo visBegin{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass = visPass,
    .framebuffer = s.visFb[cur],
    .renderArea = scissor,
    .clearValueCount = 4,
    .pClearValues = visClears,
  };
  PushConstants push{};
  std::memcpy(push.viewProj, camera.view_proj, sizeof push.viewProj);
  std::memcpy(push.eye, camera.eye, sizeof push.eye);
  vkCmdBeginRenderPass(cmd, &visBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, visPipeline);
  vkCmdSetViewport(cmd, 0, 1, &viewport);
  vkCmdSetScissor(cmd, 0, 1, &scissor);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sceneLayout, 0, 1,
                          &sceneSet, 0, nullptr);
  vkCmdPushConstants(cmd, sceneLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                     0, sizeof push, &push);
  drawScene();
  vkCmdEndRenderPass(cmd);

  // 2. Temporal: into accum[cur] from accum[prev] where the surface held.
  ShadowPush shadowPush{};
  std::memcpy(shadowPush.prevViewProj, s.prevViewProj,
              sizeof shadowPush.prevViewProj);
  shadowPush.params[0] = history ? 1.0f : 0.0f;
  shadowPush.params[1] = !waxMoving ? kShadowMaxHistory
                                               : kShadowMaxHistoryMoving;
  VkClearValue twoClears[2] = {};
  VkRenderPassBeginInfo temporalBegin{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass = temporalPass,
    .framebuffer = s.temporalFb[cur],
    .renderArea = scissor,
    .clearValueCount = 2,
    .pClearValues = twoClears,
  };
  vkCmdBeginRenderPass(cmd, &temporalBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, temporalPipeline);
  vkCmdSetViewport(cmd, 0, 1, &viewport);
  vkCmdSetScissor(cmd, 0, 1, &scissor);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                          &s.temporalSet[cur], 0, nullptr);
  vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                     sizeof shadowPush, &shadowPush);
  vkCmdDraw(cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(cmd);

  // 3. Spatial: what the scene pass reads.
  VkRenderPassBeginInfo filterBegin{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass = filterPass,
    .framebuffer = s.filterFb,
    .renderArea = scissor,
    .clearValueCount = 1,
    .pClearValues = twoClears,
  };
  vkCmdBeginRenderPass(cmd, &filterBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, filterPipeline);
  vkCmdSetViewport(cmd, 0, 1, &viewport);
  vkCmdSetScissor(cmd, 0, 1, &scissor);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                          &s.filterSet[cur], 0, nullptr);
  vkCmdDraw(cmd, 3, 1, 0, 0);
  vkCmdEndRenderPass(cmd);

  std::memcpy(s.prevViewProj, camera.view_proj, sizeof s.prevViewProj);
  s.hasPrevious = true;
  s.hash = sceneHash;
  ++s.frame;
}

void ShadowDenoiser::bind(VkDescriptorSet set, uint32_t binding, VkImageView view) {
  gpu.writeSampler(set, binding, sampler, view);
}

}  // namespace lf
