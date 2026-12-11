// See post.hpp.

#include "renderer_internal.hpp"

namespace lf {

PostProcess::~PostProcess() {
  if (!gpu.device) return;
  for (VkPipeline p : {bloomDownPipeline, bloomUpPipeline, tonemapPipeline}) {
    if (p) vkDestroyPipeline(gpu.device, p, nullptr);
  }
  if (bloomLayout) vkDestroyPipelineLayout(gpu.device, bloomLayout, nullptr);
  if (tonemapLayout) vkDestroyPipelineLayout(gpu.device, tonemapLayout, nullptr);
  if (tonemapSetLayout) vkDestroyDescriptorSetLayout(gpu.device, tonemapSetLayout, nullptr);
  for (VkRenderPass rp : {bloomDownPass, bloomUpPass, compositePass}) {
    if (rp) vkDestroyRenderPass(gpu.device, rp, nullptr);
  }
}

bool PostProcess::create(VkDescriptorPool pool,
                         VkDescriptorSetLayout singleSamplerLayout,
                         VkSampler imageSampler,
                         const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                         PostTarget *const *targets, uint32_t count,
                         char *error, size_t cap) {
  sampler = imageSampler;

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
  if (vkCreateRenderPass(gpu.device, &bloomDownInfo, nullptr, &bloomDownPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &bloomUpInfo, nullptr, &bloomUpPass) != VK_SUCCESS ||
      vkCreateRenderPass(gpu.device, &compositeInfo, nullptr, &compositePass) != VK_SUCCESS) {
    say(error, cap, "post-processing render passes failed");
    return false;
  }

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
  if (vkCreateDescriptorSetLayout(gpu.device, &tonemapSetInfo, nullptr,
                                  &tonemapSetLayout) != VK_SUCCESS) {
    say(error, cap, "tonemap descriptor set layout failed");
    return false;
  }

  for (uint32_t i = 0; i < count; ++i) {
    VkDescriptorSetAllocateInfo singleAlloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool,
      .descriptorSetCount = 1,
      .pSetLayouts = &singleSamplerLayout,
    };
    if (vkAllocateDescriptorSets(gpu.device, &singleAlloc, &targets[i]->hdrSet) != VK_SUCCESS) {
      say(error, cap, "HDR descriptor set failed");
      return false;
    }
    for (uint32_t m = 0; m < kBloomMips; ++m) {
      if (vkAllocateDescriptorSets(gpu.device, &singleAlloc, &targets[i]->bloomSet[m]) !=
          VK_SUCCESS) {
        say(error, cap, "bloom descriptor set failed");
        return false;
      }
    }
    VkDescriptorSetAllocateInfo tmAlloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool,
      .descriptorSetCount = 1,
      .pSetLayouts = &tonemapSetLayout,
    };
    if (vkAllocateDescriptorSets(gpu.device, &tmAlloc, &targets[i]->tonemapSet) != VK_SUCCESS) {
      say(error, cap, "tonemap descriptor set failed");
      return false;
    }
  }

  VkPushConstantRange postRange{
    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    .offset = 0,
    .size = sizeof(PostPush),
  };
  VkPipelineLayoutCreateInfo bloomLayoutInfo{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1,
    .pSetLayouts = &singleSamplerLayout,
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
  if (vkCreatePipelineLayout(gpu.device, &bloomLayoutInfo, nullptr, &bloomLayout) != VK_SUCCESS ||
      vkCreatePipelineLayout(gpu.device, &tonemapLayoutInfo, nullptr, &tonemapLayout) != VK_SUCCESS) {
    say(error, cap, "post-processing pipeline layout failed");
    return false;
  }

  VkPipeline made[3] = {};
  if (!buildPipelines(graphics, spv, made, error, cap)) return false;
  bloomDownPipeline = made[0];
  bloomUpPipeline = made[1];
  tonemapPipeline = made[2];
  return true;
}

bool PostProcess::buildPipelines(const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                                 const std::vector<uint32_t> (&own)[3], VkPipeline made[3],
                                 char *error, size_t cap) {
  auto module = [this](const std::vector<uint32_t> &bytesVec, const uint32_t *code,
                       size_t bytes) {
    VkShaderModuleCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = bytesVec.empty() ? bytes : bytesVec.size() * 4,
      .pCode = bytesVec.empty() ? code : bytesVec.data(),
    };
    VkShaderModule created = VK_NULL_HANDLE;
    vkCreateShaderModule(gpu.device, &info, nullptr, &created);
    return created;
  };
  VkShaderModule modules[4] = {
    module(graphics[kFullscreenVert], kGraphicsShaders[kFullscreenVert].code,
           kGraphicsShaders[kFullscreenVert].bytes),
    module(own[0], kPostShaders[0].code, kPostShaders[0].bytes),
    module(own[1], kPostShaders[1].code, kPostShaders[1].bytes),
    module(own[2], kPostShaders[2].code, kPostShaders[2].bytes),
  };
  auto destroyModules = [&] {
    for (VkShaderModule m : modules) {
      if (m) vkDestroyShaderModule(gpu.device, m, nullptr);
    }
  };
  for (VkShaderModule m : modules) {
    if (!m) {
      destroyModules();
      say(error, cap, "post-processing shader module failed");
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
  VkPipelineShaderStageCreateInfo bloomDownStages[2] = {
    stage(VK_SHADER_STAGE_VERTEX_BIT, modules[0]),
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[1]),
  };
  VkPipelineShaderStageCreateInfo bloomUpStages[2] = {
    stage(VK_SHADER_STAGE_VERTEX_BIT, modules[0]),
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[2]),
  };
  VkPipelineShaderStageCreateInfo tonemapStages[2] = {
    stage(VK_SHADER_STAGE_VERTEX_BIT, modules[0]),
    stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[3]),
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
  VkPipelineRasterizationStateCreateInfo bothFaces{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode = VK_POLYGON_MODE_FILL,
    .cullMode = VK_CULL_MODE_NONE,
    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
    .lineWidth = 1.0f,
  };
  VkPipelineMultisampleStateCreateInfo multisample1x{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
  };
  VkPipelineDepthStencilStateCreateInfo noDepth{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
  };
  constexpr VkColorComponentFlags kRgba =
    VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendAttachmentState replaceAttachment{
    .colorWriteMask = kRgba,
  };
  VkPipelineColorBlendStateCreateInfo replace{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &replaceAttachment,
  };
  VkPipelineColorBlendAttachmentState additiveAttachment{
    .blendEnable = VK_TRUE,
    .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .colorBlendOp = VK_BLEND_OP_ADD,
    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .alphaBlendOp = VK_BLEND_OP_ADD,
    .colorWriteMask = kRgba,
  };
  VkPipelineColorBlendStateCreateInfo additive{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments = &additiveAttachment,
  };
  VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount = 2,
    .pDynamicStates = dynamics,
  };

  VkGraphicsPipelineCreateInfo base{
    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .stageCount = 2,
    .pStages = bloomDownStages,
    .pVertexInputState = &noVertices,
    .pInputAssemblyState = &assembly,
    .pViewportState = &viewport,
    .pRasterizationState = &bothFaces,
    .pMultisampleState = &multisample1x,
    .pDepthStencilState = &noDepth,
    .pColorBlendState = &replace,
    .pDynamicState = &dynamic,
    .layout = bloomLayout,
    .renderPass = bloomDownPass,
  };
  VkGraphicsPipelineCreateInfo infos[3] = {base, base, base};
  // Bloom upsample (single-sample HDR, additive).
  infos[1].pStages = bloomUpStages;
  infos[1].pColorBlendState = &additive;
  infos[1].renderPass = bloomUpPass;
  // Final AgX tonemap + bloom composite (single-sample sRGB).
  infos[2].pStages = tonemapStages;
  infos[2].layout = tonemapLayout;
  infos[2].renderPass = compositePass;

  const VkResult result = vkCreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 3,
                                                    infos, nullptr, made);
  destroyModules();
  if (result != VK_SUCCESS) {
    say(error, cap, "post-processing pipelines failed");
    return false;
  }
  return true;
}

int PostProcess::reload(const std::set<std::string> &changed,
                        const std::string &shaderDir,
                        const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount]) {
  if (!bloomDownPipeline) return 0;
  bool any = changed.count("fullscreen.vert") != 0;
  for (size_t i = 0; i < 3; ++i) any = any || changed.count(kPostShaders[i].file);
  if (!any) return 0;

  std::vector<uint32_t> candidate[3] = {spv[0], spv[1], spv[2]};
  bool compiledAll = true;
  for (size_t i = 0; i < 3; ++i) {
    if (!changed.count(kPostShaders[i].file)) continue;
    std::string err;
    if (!compileShaderToSpv(shaderDir + "/" + kPostShaders[i].file, candidate[i], err)) {
      fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
              kPostShaders[i].file, err.c_str());
      compiledAll = false;
    }
  }
  VkPipeline made[3] = {};
  char err[256] = {};
  if (compiledAll && buildPipelines(graphics, candidate, made, err, sizeof err)) {
    vkDeviceWaitIdle(gpu.device);
    for (size_t i = 0; i < 3; ++i) spv[i] = std::move(candidate[i]);
    for (VkPipeline p : {bloomDownPipeline, bloomUpPipeline, tonemapPipeline}) {
      vkDestroyPipeline(gpu.device, p, nullptr);
    }
    bloomDownPipeline = made[0];
    bloomUpPipeline = made[1];
    tonemapPipeline = made[2];
    fprintf(stderr, "LavaForgeRender: hot-reloaded post-processing pipelines\n");
    return 3;
  }
  if (compiledAll) {
    fprintf(stderr, "LavaForgeRender: post-processing rebuild failed: %s\n", err);
  }
  return 0;
}

bool PostProcess::createTarget(PostTarget &p, uint32_t width, uint32_t height,
                               VkImageView hdrView, char *error, size_t cap) {
  p.width = width;
  p.height = height;

  // 5-level HDR bloom mip chain (half-res down to 1/32).
  VkImageCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
    .imageType = VK_IMAGE_TYPE_2D,
    .format = kHdrFormat,
    .extent = {width, height, 1},
    .mipLevels = 1,
    .arrayLayers = 1,
    .samples = VK_SAMPLE_COUNT_1_BIT,
    .tiling = VK_IMAGE_TILING_OPTIMAL,
    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
  };
  VkImageViewCreateInfo viewInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .viewType = VK_IMAGE_VIEW_TYPE_2D,
    .format = kHdrFormat,
    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
  };
  VmaAllocationCreateInfo bloomAllocInfo{};
  bloomAllocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  uint32_t bw = width, bh = height;
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    bw = std::max(1u, bw / 2);
    bh = std::max(1u, bh / 2);
    p.bloomWidth[i] = bw;
    p.bloomHeight[i] = bh;
    VkImageCreateInfo bi = info;
    bi.extent = {bw, bh, 1};
    if (vmaCreateImage(gpu.allocator, &bi, &bloomAllocInfo, &p.bloom[i],
                       &p.bloomAlloc[i], nullptr) != VK_SUCCESS) {
      say(error, cap, "bloom image failed");
      return false;
    }
    VkImageViewCreateInfo bvi = viewInfo;
    bvi.image = p.bloom[i];
    if (vkCreateImageView(gpu.device, &bvi, nullptr, &p.bloomView[i]) != VK_SUCCESS) {
      say(error, cap, "bloom view failed");
      return false;
    }
    VkFramebufferCreateInfo bfb{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = bloomDownPass,
      .attachmentCount = 1,
      .pAttachments = &p.bloomView[i],
      .width = bw,
      .height = bh,
      .layers = 1,
    };
    if (vkCreateFramebuffer(gpu.device, &bfb, nullptr, &p.bloomFb[i]) != VK_SUCCESS) {
      say(error, cap, "bloom framebuffer failed");
      return false;
    }
  }

  gpu.writeSampler(p.hdrSet, 0, sampler, hdrView);
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    gpu.writeSampler(p.bloomSet[i], 0, sampler, p.bloomView[i]);
  }
  gpu.writeSampler(p.tonemapSet, 0, sampler, hdrView);
  gpu.writeSampler(p.tonemapSet, 1, sampler, p.bloomView[0]);
  return true;
}

void PostProcess::destroyTarget(PostTarget &p) {
  if (!gpu.device) return;
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    if (p.bloomFb[i]) vkDestroyFramebuffer(gpu.device, p.bloomFb[i], nullptr);
    if (p.bloomView[i]) vkDestroyImageView(gpu.device, p.bloomView[i], nullptr);
    if (p.bloom[i]) vmaDestroyImage(gpu.allocator, p.bloom[i], p.bloomAlloc[i]);
    p.bloomFb[i] = VK_NULL_HANDLE;
    p.bloomView[i] = VK_NULL_HANDLE;
    p.bloom[i] = VK_NULL_HANDLE;
    p.bloomAlloc[i] = VK_NULL_HANDLE;
    p.bloomWidth[i] = 0;
    p.bloomHeight[i] = 0;
  }
  p.width = 0;
  p.height = 0;
}

void PostProcess::record(VkCommandBuffer cmd, const PostTarget &p,
                         VkFramebuffer targetFb, bool showNormals,
                         const std::function<void()> &drawOverlays) {
  // 5-level HDR bloom downsample + additive tent upsample.
  for (uint32_t i = 0; i < kBloomMips; ++i) {
    const uint32_t srcW = (i == 0) ? p.width : p.bloomWidth[i - 1];
    const uint32_t srcH = (i == 0) ? p.height : p.bloomHeight[i - 1];
    VkDescriptorSet srcSet = (i == 0) ? p.hdrSet : p.bloomSet[i - 1];
    VkRenderPassBeginInfo downBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = bloomDownPass,
      .framebuffer = p.bloomFb[i],
      .renderArea = {{0, 0}, {p.bloomWidth[i], p.bloomHeight[i]}},
    };
    VkViewport bvp{0, 0, float(p.bloomWidth[i]), float(p.bloomHeight[i]), 0, 1};
    VkRect2D bsc{{0, 0}, {p.bloomWidth[i], p.bloomHeight[i]}};
    PostPush bp{{1.0f / float(srcW), 1.0f / float(srcH), i == 0 ? 1.0f : 0.0f, 0.95f}};
    vkCmdBeginRenderPass(cmd, &downBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomDownPipeline);
    vkCmdSetViewport(cmd, 0, 1, &bvp);
    vkCmdSetScissor(cmd, 0, 1, &bsc);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomLayout,
                            0, 1, &srcSet, 0, nullptr);
    vkCmdPushConstants(cmd, bloomLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof bp, &bp);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
  }
  for (int i = int(kBloomMips) - 2; i >= 0; --i) {
    const uint32_t srcW = p.bloomWidth[i + 1];
    const uint32_t srcH = p.bloomHeight[i + 1];
    VkRenderPassBeginInfo upBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = bloomUpPass,
      .framebuffer = p.bloomFb[i],
      .renderArea = {{0, 0}, {p.bloomWidth[i], p.bloomHeight[i]}},
    };
    VkViewport bvp{0, 0, float(p.bloomWidth[i]), float(p.bloomHeight[i]), 0, 1};
    VkRect2D bsc{{0, 0}, {p.bloomWidth[i], p.bloomHeight[i]}};
    PostPush bp{{1.5f / float(srcW), 1.5f / float(srcH), 0.0f, 0.0f}};
    vkCmdBeginRenderPass(cmd, &upBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomUpPipeline);
    vkCmdSetViewport(cmd, 0, 1, &bvp);
    vkCmdSetScissor(cmd, 0, 1, &bsc);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomLayout,
                            0, 1, &p.bloomSet[i + 1], 0, nullptr);
    vkCmdPushConstants(cmd, bloomLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof bp, &bp);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
  }

  // AgX tonemap + bloom composite + crisp sRGB 3D overlays.
  VkRenderPassBeginInfo compBegin{
    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass = compositePass,
    .framebuffer = targetFb,
    .renderArea = {{0, 0}, {p.width, p.height}},
  };
  VkViewport viewport{0, 0, float(p.width), float(p.height), 0, 1};
  VkRect2D scissor{{0, 0}, {p.width, p.height}};
  // Normals are colours to read, not light: no bloom, no tone curve.
  PostPush tmPush{{1.0f, 0.22f, showNormals ? 1.0f : 0.0f, 0.0f}};
  vkCmdBeginRenderPass(cmd, &compBegin, VK_SUBPASS_CONTENTS_INLINE);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemapPipeline);
  vkCmdSetViewport(cmd, 0, 1, &viewport);
  vkCmdSetScissor(cmd, 0, 1, &scissor);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemapLayout,
                          0, 1, &p.tonemapSet, 0, nullptr);
  vkCmdPushConstants(cmd, tonemapLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                     0, sizeof tmPush, &tmPush);
  vkCmdDraw(cmd, 3, 1, 0, 0);
  if (drawOverlays) drawOverlays();
  vkCmdEndRenderPass(cmd);
}

}  // namespace lf
