#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <mutex>

#include "render/quad_renderer.hpp"
#include "render/draw_command.hpp"
#include "render/shaders.hpp"
#include "render/render_device.hpp"
#include "render/render_window.hpp"

namespace {

// Growth headroom so a frame that adds a few quads doesn't reallocate.
constexpr size_t kInitialVertexCapacity = 4096;  // 1024 quads
constexpr size_t kInitialInstanceCapacity = 4096;

}  // namespace

// ─── Lifetime ──────────────────────────────────────────────────────────────

void QuadRenderer::init() {
  createWhiteTexture();
  setupDescriptors();
  createPipelineLayout();
  // The main pass is single-sampled: everything drawn in it antialiases
  // itself. See `RenderDevice::createRenderPass`.
  createPipeline(device_.getRenderPass(), VK_SAMPLE_COUNT_1_BIT, pipeline_);
  createInstancePipeline(device_.getRenderPass(), VK_SAMPLE_COUNT_1_BIT,
                         instancePipeline_);
  // Same shaders, same geometry, opposite job: this one multiplies what is
  // already in the target by the shape's coverage instead of drawing over it.
  // See `Blend::Mask` and `pushCornerMask`.
  createPipeline(device_.getRenderPass(), VK_SAMPLE_COUNT_1_BIT,
                 maskPipeline_, Blend::Mask);
  createInstancePipeline(device_.getRenderPass(), VK_SAMPLE_COUNT_1_BIT,
                         instanceMaskPipeline_, Blend::Mask);
  createLinePipeline(device_.getRenderPass(), VK_SAMPLE_COUNT_1_BIT,
                     linePipeline_);
  // Depth-tested triangles are drawn only in a 3D scene's own pass, which is
  // where the multisampling went.
  createSpatialPipeline(device_.spatialRenderPass(), device_.spatialSamples(),
                        spatialPipeline_, true);
  ensureBufferCapacity(kInitialVertexCapacity,
                       (kInitialVertexCapacity / 4) * 6,
                       kInitialInstanceCapacity);
}

void QuadRenderer::destroyFrameBuffers(FrameResources &fr) {
  if (fr.vertexMapped != nullptr) {
    if (fr.vertexAlloc != VK_NULL_HANDLE) device_.unmapBuffer(fr.vertexAlloc);
    fr.vertexMapped = nullptr;
  }
  if (fr.indexMapped != nullptr) {
    if (fr.indexAlloc != VK_NULL_HANDLE) device_.unmapBuffer(fr.indexAlloc);
    fr.indexMapped = nullptr;
  }
  if (fr.instanceMapped != nullptr) {
    if (fr.instanceAlloc != VK_NULL_HANDLE) device_.unmapBuffer(fr.instanceAlloc);
    fr.instanceMapped = nullptr;
  }
  device_.destroyBuffer(fr.vertexBuffer, fr.vertexAlloc);
  device_.destroyBuffer(fr.indexBuffer, fr.indexAlloc);
  device_.destroyBuffer(fr.instanceBuffer, fr.instanceAlloc);
  fr.capacity = 0;
  fr.indexCapacity = 0;
  fr.instanceCapacity = 0;
}

void QuadRenderer::cleanUp() {
  VkDevice device = device_.getDevice();

  for (auto &fr : frames_) {
    destroyFrameBuffers(fr);
    fr.textureSlots.clear();
  }

  if (whiteImageView_ != VK_NULL_HANDLE) {
    vkDestroyImageView(device, whiteImageView_, nullptr);
    whiteImageView_ = VK_NULL_HANDLE;
  }
  device_.destroyImage(whiteImage_, whiteImageAlloc_);
  // Not owned here, and stale for any later init().
  glyphAtlasView_ = VK_NULL_HANDLE;
  glyphAtlasSampler_ = VK_NULL_HANDLE;
  if (sampler_ != VK_NULL_HANDLE) {
    vkDestroySampler(device, sampler_, nullptr);
    sampler_ = VK_NULL_HANDLE;
  }

  pipeline_.destroy(device);
  instancePipeline_.destroy(device);
  instanceMaskPipeline_.destroy(device);
  maskPipeline_.destroy(device);
  pipelineScene_.destroy(device);
  instancePipelineScene_.destroy(device);
  instanceMaskPipelineScene_.destroy(device);
  linePipeline_.destroy(device);
  linePipelineScene_.destroy(device);
  spatialPipeline_.destroy(device);
  spatialPipelineScene_.destroy(device);
  pipelineLayout_.destroy(device);
  descriptorPool_.destroy(device);
  descriptorSetLayout_.destroy(device);
}

QuadRenderer::FrameResources &QuadRenderer::activeFrame() {
  return frames_[activeFrameSlot_];
}

// ─── Setup ─────────────────────────────────────────────────────────────────

void QuadRenderer::createWhiteTexture() {
  device_.createImage(1, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_R8_UNORM,
                      VK_IMAGE_TILING_OPTIMAL,
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, whiteImage_,
                      whiteImageAlloc_);

  const uint8_t white = 0xff;
  VkBuffer      staging{};
  VmaAllocation stagingAlloc{};
  device_.createBuffer(sizeof(white), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       staging, stagingAlloc,
                       canvas::GpuTag{canvas::GpuCategory::Staging, 0,
                                      "1x1 white upload"});

  void *mapped = device_.mapBuffer(stagingAlloc);
  std::memcpy(mapped, &white, sizeof(white));
  device_.unmapBuffer(stagingAlloc);

  device_.transitionImageLayout(whiteImage_, VK_FORMAT_R8_UNORM,
                                VK_IMAGE_LAYOUT_UNDEFINED,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  device_.copyBufferToImage(staging, whiteImage_, 1, 1);
  device_.transitionImageLayout(whiteImage_, VK_FORMAT_R8_UNORM,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

  device_.destroyBuffer(staging, stagingAlloc);

  whiteImageView_ =
    device_.createImageView(whiteImage_, VK_FORMAT_R8_UNORM,
                            VK_IMAGE_ASPECT_COLOR_BIT, 1);
  sampler_ = device_.createTextureSampler();
}

uint32_t QuadRenderer::ownerWindowId() const
{
  return owner_ != nullptr ? owner_->ownerId() : 0;
}

void QuadRenderer::setupDescriptors() {
  VkDevice device = device_.getDevice();

  const auto &limits = device_.getDeviceProperties().limits;
  maxBindlessTextures_ = std::min(
    kDesiredBindlessTextures,
    std::min(limits.maxPerStageDescriptorSampledImages,
             limits.maxDescriptorSetSampledImages));
  // Each slot is a sampler too. Metal binds 16 of those directly, and more
  // only through an argument buffer, which Vulkan spells update-after-bind
  // and gives limits of its own.
  const uint32_t samplers = std::min(limits.maxPerStageDescriptorSamplers,
                                     limits.maxDescriptorSetSamplers);
  bool updateAfterBind = false;
  if (samplers < maxBindlessTextures_) {
    if (device_.sampledImageUpdateAfterBind()) {
      VkPhysicalDeviceVulkan12Properties v12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
      };
      VkPhysicalDeviceProperties2 props{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &v12,
      };
      vkGetPhysicalDeviceProperties2(device_.physicalDevice(), &props);
      maxBindlessTextures_ = std::min({
        kDesiredBindlessTextures,
        v12.maxPerStageDescriptorUpdateAfterBindSampledImages,
        v12.maxPerStageDescriptorUpdateAfterBindSamplers,
        v12.maxDescriptorSetUpdateAfterBindSampledImages,
        v12.maxDescriptorSetUpdateAfterBindSamplers,
      });
      updateAfterBind = true;
    } else {
      maxBindlessTextures_ = samplers;
    }
  }
  if (maxBindlessTextures_ < 3) {
    throw std::runtime_error("GPU exposes fewer than three sampled-image descriptors");
  }
  // The top two slots are the blur result and the sharp glass capture; every
  // other texture of a frame takes a slot below them.
  blurTextureIndex_ = maxBindlessTextures_ - 1;
  sharpTextureIndex_ = maxBindlessTextures_ - 2;

  VkDescriptorSetLayoutBinding samplerBinding{
    .binding         = 0,
    .descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = maxBindlessTextures_,
    .stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT,
  };

  VkDescriptorBindingFlags bindingFlags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
  if (updateAfterBind) bindingFlags |= VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo bindingFlagsInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
    .bindingCount = 1,
    .pBindingFlags = &bindingFlags,
  };
  VkDescriptorSetLayoutCreateInfo layoutInfo{
    .sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .pNext        = &bindingFlagsInfo,
    .flags        = updateAfterBind
                      ? VkDescriptorSetLayoutCreateFlags{
                          VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT}
                      : 0,
    .bindingCount = 1,
    .pBindings    = &samplerBinding,
  };
  VR(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr,
                                 &descriptorSetLayout_),
     "Failed to create quad descriptor set layout");

  const uint32_t totalDescriptors = kMaxFramesInFlight * maxBindlessTextures_;
  VkDescriptorPoolSize poolSize{
    .type            = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = totalDescriptors,
  };
  VkDescriptorPoolCreateInfo poolInfo{
    .sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .flags         = updateAfterBind
                       ? VkDescriptorPoolCreateFlags{
                           VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT}
                       : 0,
    .maxSets       = kMaxFramesInFlight,
    .poolSizeCount = 1,
    .pPoolSizes    = &poolSize,
  };
  VR(vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool_),
     "Failed to create quad descriptor pool");

  // One ring of sets per frame slot so in-flight frames never rewrite each
  // other's descriptors.
  for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
    auto &fr = frames_[f];
    VkDescriptorSetLayout layout = descriptorSetLayout_;
    VkDescriptorSetAllocateInfo allocInfo{
      .sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool     = descriptorPool_,
      .descriptorSetCount = 1,
      .pSetLayouts        = &layout,
    };
    VR(vkAllocateDescriptorSets(device, &allocInfo, &fr.descriptorSet),
       "Failed to allocate bindless quad descriptor set");
  }

  // Only a placeholder. A RenderWindow registers with the device in its
  // constructor, before this runs, and is handed the shared atlas there; a
  // host that does not bind it again afterwards (Forge's canvas bridge) would
  // sample this white texel for every glyph and draw solid boxes.
  if (glyphAtlasView_ == VK_NULL_HANDLE) setAtlas(whiteImageView_, sampler_);
}

void QuadRenderer::writeTextureSlot(uint32_t slot, VkImageView view,
                                    VkSampler sampler) {
  VkDescriptorImageInfo imageInfo{
    .sampler = sampler,
    .imageView = view,
    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
  };
  VkWriteDescriptorSet write{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .dstSet = activeFrame().descriptorSet,
    .dstBinding = 0,
    .dstArrayElement = slot,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .pImageInfo = &imageInfo,
  };
  vkUpdateDescriptorSets(device_.getDevice(), 1, &write, 0, nullptr);
  ++frameStats_.descriptorWrites;
}

uint32_t QuadRenderer::textureSlot(VkImageView view, VkSampler sampler) {
  if (view == VK_NULL_HANDLE) view = whiteImageView_;
  if (sampler == VK_NULL_HANDLE) {
    sampler = (view == glyphAtlasView_ && glyphAtlasSampler_ != VK_NULL_HANDLE)
                ? glyphAtlasSampler_ : sampler_;
  }
  auto &fr = activeFrame();
  const FrameResources::TextureSampler key{view, sampler};
  if (const auto found = fr.textureSlots.find(key); found != fr.textureSlots.end()) {
    return found->second;
  }
  if (fr.nextTextureIndex >= sharpTextureIndex_) {
    // Draw the placeholder rather than throw. This is reachable input — the
    // table is `maxPerStageDescriptorSampledImages` wide, and the Vulkan floor
    // for that is 16, so "enough textures in one frame" is as much a property
    // of the driver as of the scene.
    //
    // Throwing does not crash — `AppWindow::repaint` catches and returns false
    // — but it abandons the frame half-recorded, and it does so again on every
    // frame after, because the next one exhausts the table at the same point.
    // The window stops drawing entirely and never starts again: a black
    // surface and one "failed to draw" per frame in the log. A quad with the
    // wrong texture is the better failure, and it is one the frame recovers
    // from as soon as the scene needs fewer textures.
    ++frameStats_.textureSlotOverflows;
    static bool warned = false;
    if (!warned) {
      warned = true;
      std::cerr << "canvas: bindless texture table exhausted ("
                << sharpTextureIndex_ << " slots); drawing the placeholder for "
                   "the rest of this frame. Reported once per process; "
                   "LAVA_RENDER_STATS counts every occurrence.\n";
    }
    return fallbackTextureIndex_;
  }
  const uint32_t slot = fr.nextTextureIndex++;
  fr.textureSlots.emplace(key, slot);
  writeTextureSlot(slot, view, sampler);
  frameStats_.uniqueTextureSamplers = static_cast<uint32_t>(fr.textureSlots.size());
  return slot;
}

void QuadRenderer::setAtlas(VkImageView view, VkSampler sampler) {
  glyphAtlasView_    = view;
  glyphAtlasSampler_ = sampler != VK_NULL_HANDLE ? sampler : sampler_;
  currentBatchTexture_ = glyphAtlasView_;
}

void QuadRenderer::createSceneTargetPipeline(VkRenderPass sceneRenderPass) {
  if (sceneRenderPass == VK_NULL_HANDLE) return;
  // Single sample: the result is about to be blurred, so MSAA would only buy a
  // resolve attachment and the coverage it recovers is gone a pass later.
  createPipeline(sceneRenderPass, VK_SAMPLE_COUNT_1_BIT, pipelineScene_);
  createInstancePipeline(sceneRenderPass, VK_SAMPLE_COUNT_1_BIT,
                         instancePipelineScene_);
  createInstancePipeline(sceneRenderPass, VK_SAMPLE_COUNT_1_BIT,
                         instanceMaskPipelineScene_, Blend::Mask);
  createLinePipeline(sceneRenderPass, VK_SAMPLE_COUNT_1_BIT,
                     linePipelineScene_);
  createSpatialPipeline(sceneRenderPass, VK_SAMPLE_COUNT_1_BIT,
                        spatialPipelineScene_, false);
}

void QuadRenderer::createLinePipeline(VkRenderPass renderPass,
                                      VkSampleCountFlagBits samples,
                                      vk::Handle<VkPipeline> &out) {
  VkDevice device = device_.getDevice();
  Shaders &shaders = device_.getShaders();
  VkShaderModule vertModule = shaders.loadShader("shaders/polyline.vert.bin");
  VkShaderModule fragModule = shaders.loadShader("shaders/polyline.frag.bin");
  std::array<VkPipelineShaderStageCreateInfo, 2> stages{
    VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertModule, .pName = "main"},
    VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragModule, .pName = "main"},
  };
  VkVertexInputBindingDescription binding{.binding = 0, .stride = sizeof(Vertex),
                                           .inputRate = VK_VERTEX_INPUT_RATE_VERTEX};
  std::array<VkVertexInputAttributeDescription, 2> attributes{
    VkVertexInputAttributeDescription{0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, pos)},
    VkVertexInputAttributeDescription{1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, color)},
  };
  VkPipelineVertexInputStateCreateInfo vertexInput{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
    .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
    .pVertexAttributeDescriptions = attributes.data()};
  VkPipelineInputAssemblyStateCreateInfo inputAssembly{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
    .primitiveRestartEnable = VK_FALSE};
  VkPipelineViewportStateCreateInfo viewportState{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
    .viewportCount = 1, .scissorCount = 1};
  VkPipelineRasterizationStateCreateInfo rasterizer{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
    .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
  VkPipelineMultisampleStateCreateInfo multisampling{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples = samples};
  VkPipelineDepthStencilStateCreateInfo depthStencil{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable = VK_FALSE, .depthWriteEnable = VK_FALSE,
    .depthCompareOp = VK_COMPARE_OP_ALWAYS};
  VkPipelineColorBlendAttachmentState blendAttachment{
    .blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .alphaBlendOp = VK_BLEND_OP_ADD,
    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
  VkPipelineColorBlendStateCreateInfo colorBlending{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1, .pAttachments = &blendAttachment};
  std::array<VkDynamicState, 2> dynamicStates{VK_DYNAMIC_STATE_VIEWPORT,
                                              VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamicState{
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount = static_cast<uint32_t>(dynamicStates.size()),
    .pDynamicStates = dynamicStates.data()};
  VkGraphicsPipelineCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .stageCount = static_cast<uint32_t>(stages.size()), .pStages = stages.data(),
    .pVertexInputState = &vertexInput, .pInputAssemblyState = &inputAssembly,
    .pViewportState = &viewportState, .pRasterizationState = &rasterizer,
    .pMultisampleState = &multisampling, .pDepthStencilState = &depthStencil,
    .pColorBlendState = &colorBlending, .pDynamicState = &dynamicState,
    .layout = pipelineLayout_, .renderPass = renderPass, .subpass = 0};
  VR(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &out),
     "Failed to create polyline pipeline");
}

void QuadRenderer::createSpatialPipeline(VkRenderPass renderPass,
                                         VkSampleCountFlagBits samples,
                                         vk::Handle<VkPipeline> &out,
                                         bool depthEnabled) {
  VkDevice device = device_.getDevice();
  Shaders &shaders = device_.getShaders();
  VkShaderModule vert = shaders.loadShader("shaders/spatial.vert.bin");
  VkShaderModule frag = shaders.loadShader("shaders/spatial.frag.bin");
  std::array<VkPipelineShaderStageCreateInfo, 2> stages{
    VkPipelineShaderStageCreateInfo{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage=VK_SHADER_STAGE_VERTEX_BIT,.module=vert,.pName="main"},
    VkPipelineShaderStageCreateInfo{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=frag,.pName="main"}};
  VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
  std::array<VkVertexInputAttributeDescription, 6> attrs{
    VkVertexInputAttributeDescription{0,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Vertex,pos)},
    VkVertexInputAttributeDescription{1,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Vertex,local)},
    VkVertexInputAttributeDescription{2,0,VK_FORMAT_R8G8B8A8_UNORM,offsetof(Vertex,color)},
    VkVertexInputAttributeDescription{3,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Vertex,halfSize)},
    VkVertexInputAttributeDescription{4,0,VK_FORMAT_R32_UINT,offsetof(Vertex,textureIndex)},
    VkVertexInputAttributeDescription{5,0,VK_FORMAT_R32_SFLOAT,offsetof(Vertex,radius)}};
  VkPipelineVertexInputStateCreateInfo vi{.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount=1,.pVertexBindingDescriptions=&binding,
    .vertexAttributeDescriptionCount=static_cast<uint32_t>(attrs.size()),.pVertexAttributeDescriptions=attrs.data()};
  VkPipelineInputAssemblyStateCreateInfo ia{.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkPipelineViewportStateCreateInfo vp{.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
    .viewportCount=1,.scissorCount=1};
  VkPipelineRasterizationStateCreateInfo rs{.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode=VK_POLYGON_MODE_FILL,.cullMode=VK_CULL_MODE_NONE,
    .frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE,.lineWidth=1.f};
  VkPipelineMultisampleStateCreateInfo ms{.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples=samples};
  VkPipelineDepthStencilStateCreateInfo ds{.sType=VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable=depthEnabled ? VK_TRUE : VK_FALSE,
    .depthWriteEnable=depthEnabled ? VK_TRUE : VK_FALSE,
    .depthCompareOp=depthEnabled ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_ALWAYS};
  VkPipelineColorBlendAttachmentState ba{.blendEnable=VK_TRUE,
    .srcColorBlendFactor=VK_BLEND_FACTOR_SRC_ALPHA,.dstColorBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .colorBlendOp=VK_BLEND_OP_ADD,.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,.alphaBlendOp=VK_BLEND_OP_ADD,
    .colorWriteMask=VK_COLOR_COMPONENT_R_BIT|VK_COLOR_COMPONENT_G_BIT|VK_COLOR_COMPONENT_B_BIT|VK_COLOR_COMPONENT_A_BIT};
  VkPipelineColorBlendStateCreateInfo cb{.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount=1,.pAttachments=&ba};
  std::array<VkDynamicState,2> dyns{VK_DYNAMIC_STATE_VIEWPORT,VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dyn{.sType=VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount=2,.pDynamicStates=dyns.data()};
  VkGraphicsPipelineCreateInfo info{.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .stageCount=2,.pStages=stages.data(),.pVertexInputState=&vi,.pInputAssemblyState=&ia,
    .pViewportState=&vp,.pRasterizationState=&rs,.pMultisampleState=&ms,.pDepthStencilState=&ds,
    .pColorBlendState=&cb,.pDynamicState=&dyn,.layout=pipelineLayout_,.renderPass=renderPass,.subpass=0};
  VR(vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&info,nullptr,&out),
     "Failed to create spatial pipeline");
}

void QuadRenderer::createPipeline(VkRenderPass renderPass,
                                  VkSampleCountFlagBits samples,
                                  vk::Handle<VkPipeline> &out, Blend blend) {
  VkDevice device = device_.getDevice();
  Shaders &shaders = device_.getShaders();

  VkShaderModule vertModule = shaders.loadShader("shaders/quad.vert.bin");
  VkShaderModule fragModule = shaders.loadShader("shaders/quad.frag.bin");

  std::array<VkPipelineShaderStageCreateInfo, 2> stages{
    VkPipelineShaderStageCreateInfo{
      .sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage  = VK_SHADER_STAGE_VERTEX_BIT,
      .module = vertModule,
      .pName  = "main",
    },
    VkPipelineShaderStageCreateInfo{
      .sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage  = VK_SHADER_STAGE_FRAGMENT_BIT,
      .module = fragModule,
      .pName  = "main",
    },
  };

  VkVertexInputBindingDescription binding{
    .binding   = 0,
    .stride    = sizeof(Vertex),
    .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
  };

  // RGBA8 is fetched as R8G8B8A8_UNORM so the shader receives a normalised
  // vec4 without any unpack maths.
  std::array<VkVertexInputAttributeDescription, 9> attributes{
    VkVertexInputAttributeDescription{0, 0, VK_FORMAT_R32G32_SFLOAT,
                                      offsetof(Vertex, pos)},
    VkVertexInputAttributeDescription{1, 0, VK_FORMAT_R32G32_SFLOAT,
                                      offsetof(Vertex, local)},
    VkVertexInputAttributeDescription{2, 0, VK_FORMAT_R32G32_SFLOAT,
                                      offsetof(Vertex, halfSize)},
    VkVertexInputAttributeDescription{3, 0, VK_FORMAT_R32_SFLOAT,
                                      offsetof(Vertex, radius)},
    VkVertexInputAttributeDescription{4, 0, VK_FORMAT_R8G8B8A8_UNORM,
                                      offsetof(Vertex, color)},
    VkVertexInputAttributeDescription{5, 0, VK_FORMAT_R32_UINT,
                                      offsetof(Vertex, kind)},
    VkVertexInputAttributeDescription{6, 0, VK_FORMAT_R32_SFLOAT,
                                      offsetof(Vertex, aux)},
    VkVertexInputAttributeDescription{7, 0, VK_FORMAT_R32G32_SFLOAT,
                                      offsetof(Vertex, uv)},
    VkVertexInputAttributeDescription{8, 0, VK_FORMAT_R32_UINT,
                                      offsetof(Vertex, textureIndex)},
  };

  VkPipelineVertexInputStateCreateInfo vertexInput{
    .sType                           = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount   = 1,
    .pVertexBindingDescriptions      = &binding,
    .vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size()),
    .pVertexAttributeDescriptions    = attributes.data(),
  };

  VkPipelineInputAssemblyStateCreateInfo inputAssembly{
    .sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
  };

  VkPipelineViewportStateCreateInfo viewportState{
    .sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
    .viewportCount = 1,
    .scissorCount  = 1,
  };

  VkPipelineRasterizationStateCreateInfo rasterizer{
    .sType       = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode = VK_POLYGON_MODE_FILL,
    // Culling off: line quads are emitted rotated, so winding depends on the
    // segment direction and would otherwise drop half of them.
    .cullMode    = VK_CULL_MODE_NONE,
    .frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE,
    .lineWidth   = 1.0f,
  };

  VkPipelineMultisampleStateCreateInfo multisampling{
    .sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples = samples,
  };

  // Main UI render pass has a depth attachment, so the spec requires a valid
  // pDepthStencilState even though 2D UI paints in draw-list order and never
  // tests or writes depth. Required by VUID-VkGraphicsPipelineCreateInfo-renderPass-09028.
  VkPipelineDepthStencilStateCreateInfo depthStencil{
    .sType                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable       = VK_FALSE,
    .depthWriteEnable      = VK_FALSE,
    .depthCompareOp        = VK_COMPARE_OP_ALWAYS,
    .depthBoundsTestEnable = VK_FALSE,
    .stencilTestEnable     = VK_FALSE,
  };

  // Two ONEs, for two unrelated reasons.
  //
  // *Colour* is ONE because the source is premultiplied: quad.frag emits
  // `rgb * a` (see its last line), so the scale by alpha already happened and
  // SRC_ALPHA would apply it a second time, landing a half-covered fill at
  // quarter weight.
  //
  // *Alpha* is ONE whether or not anything is premultiplied — alpha is never
  // premultiplied by itself. `over` on that channel is
  // `a_src + a_dst * (1 - a_src)`, which carries no factor of a_src, so
  // SRC_ALPHA here would store a^2 and break the `rgb <= a` invariant that
  // the compositor handover and the blur both read the buffer under. The
  // Blend::Mask override below scales the two together for the same reason.
  //
  // Premultiplying at all is what content blur needs. Over an opaque target
  // premultiplied and straight alpha are the same image, but content blur
  // renders a subtree into a target cleared to transparent black, and
  // everything downstream of that averages texels: the filtered capture blit,
  // then the Dual Kawase pyramid down and back up. Averaging straight alpha
  // drags the colour of fully transparent texels — black — into every edge.
  VkPipelineColorBlendAttachmentState blendAttachment{
    .blendEnable         = VK_TRUE,
    .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .colorBlendOp        = VK_BLEND_OP_ADD,
    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .alphaBlendOp        = VK_BLEND_OP_ADD,
    .colorWriteMask      = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
  };

  // `dst *= src.a`, which is the one thing `over` cannot do: it can add
  // coverage but never take it away, so nothing drawn with the pipeline above
  // could cut a corner out of a finished window. Both factors are ZERO/SRC so
  // colour and alpha are scaled together — the target holds premultiplied
  // colour, and scaling one without the other would leave a bright fringe
  // where the alpha faded but the colour did not.
  if (blend == Blend::Mask) {
    blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  }

  VkPipelineColorBlendStateCreateInfo colorBlending{
    .sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount = 1,
    .pAttachments    = &blendAttachment,
  };

  std::array<VkDynamicState, 2> dynamicStates{VK_DYNAMIC_STATE_VIEWPORT,
                                              VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamicState{
    .sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount = static_cast<uint32_t>(dynamicStates.size()),
    .pDynamicStates    = dynamicStates.data(),
  };

  VkGraphicsPipelineCreateInfo pipelineInfo{
    .sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .stageCount          = static_cast<uint32_t>(stages.size()),
    .pStages             = stages.data(),
    .pVertexInputState   = &vertexInput,
    .pInputAssemblyState = &inputAssembly,
    .pViewportState      = &viewportState,
    .pRasterizationState = &rasterizer,
    .pMultisampleState   = &multisampling,
    .pDepthStencilState  = &depthStencil,
    .pColorBlendState    = &colorBlending,
    .pDynamicState       = &dynamicState,
    .layout              = pipelineLayout_,
    .renderPass          = renderPass,
    .subpass             = 0,
  };
  VR(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr,
                               &out),
     "Failed to create quad pipeline");
}

void QuadRenderer::createInstancePipeline(VkRenderPass renderPass,
                                          VkSampleCountFlagBits samples,
                                          vk::Handle<VkPipeline> &out,
                                          Blend blend) {
  VkDevice device = device_.getDevice();
  Shaders &shaders = device_.getShaders();
  VkShaderModule vert = shaders.loadShader("shaders/quad_instance.vert.bin");
  VkShaderModule frag = shaders.loadShader("shaders/quad_instance.frag.bin");
  std::array<VkPipelineShaderStageCreateInfo, 2> stages{
    VkPipelineShaderStageCreateInfo{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage=VK_SHADER_STAGE_VERTEX_BIT,.module=vert,.pName="main"},
    VkPipelineShaderStageCreateInfo{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=frag,.pName="main"}};

  VkVertexInputBindingDescription binding{0, sizeof(Instance),
                                           VK_VERTEX_INPUT_RATE_INSTANCE};
  std::array<VkVertexInputAttributeDescription, 14> attrs{
    VkVertexInputAttributeDescription{0,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Instance,topLeft)},
    VkVertexInputAttributeDescription{1,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Instance,size)},
    VkVertexInputAttributeDescription{2,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Instance,halfSize)},
    VkVertexInputAttributeDescription{3,0,VK_FORMAT_R32_SFLOAT,offsetof(Instance,radius)},
    VkVertexInputAttributeDescription{4,0,VK_FORMAT_R32_SFLOAT,offsetof(Instance,aux)},
    VkVertexInputAttributeDescription{5,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Instance,uv0)},
    VkVertexInputAttributeDescription{6,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Instance,uv1)},
    VkVertexInputAttributeDescription{7,0,VK_FORMAT_R8G8B8A8_UNORM,offsetof(Instance,color)},
    VkVertexInputAttributeDescription{8,0,VK_FORMAT_R32_UINT,offsetof(Instance,kind)},
    VkVertexInputAttributeDescription{9,0,VK_FORMAT_R32_UINT,offsetof(Instance,textureIndex)},
    VkVertexInputAttributeDescription{10,0,VK_FORMAT_R8G8B8A8_UNORM,offsetof(Instance,color1)},
    VkVertexInputAttributeDescription{11,0,VK_FORMAT_R32G32_SFLOAT,offsetof(Instance,gradAxis)},
    VkVertexInputAttributeDescription{12,0,VK_FORMAT_R32_SFLOAT,offsetof(Instance,gradBias)},
    VkVertexInputAttributeDescription{13,0,VK_FORMAT_R32G32B32A32_SFLOAT,offsetof(Instance,glass)}};
  VkPipelineVertexInputStateCreateInfo vi{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    .vertexBindingDescriptionCount=1,.pVertexBindingDescriptions=&binding,
    .vertexAttributeDescriptionCount=static_cast<uint32_t>(attrs.size()),
    .pVertexAttributeDescriptions=attrs.data()};
  VkPipelineInputAssemblyStateCreateInfo ia{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
  VkPipelineViewportStateCreateInfo vp{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
    .viewportCount=1,.scissorCount=1};
  VkPipelineRasterizationStateCreateInfo rs{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode=VK_POLYGON_MODE_FILL,.cullMode=VK_CULL_MODE_NONE,
    .frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE,.lineWidth=1.f};
  VkPipelineMultisampleStateCreateInfo ms{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
    .rasterizationSamples=samples};
  VkPipelineDepthStencilStateCreateInfo ds{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    .depthTestEnable=VK_FALSE,.depthWriteEnable=VK_FALSE,
    .depthCompareOp=VK_COMPARE_OP_ALWAYS};
  VkPipelineColorBlendAttachmentState ba{
    .blendEnable=VK_TRUE,.srcColorBlendFactor=VK_BLEND_FACTOR_ONE,
    .dstColorBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .colorBlendOp=VK_BLEND_OP_ADD,.srcAlphaBlendFactor=VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor=VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .alphaBlendOp=VK_BLEND_OP_ADD,
    .colorWriteMask=VK_COLOR_COMPONENT_R_BIT|VK_COLOR_COMPONENT_G_BIT|
                    VK_COLOR_COMPONENT_B_BIT|VK_COLOR_COMPONENT_A_BIT};
  if (blend == Blend::Mask) {
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  }
  VkPipelineColorBlendStateCreateInfo cb{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
    .attachmentCount=1,.pAttachments=&ba};
  std::array<VkDynamicState,2> dyns{VK_DYNAMIC_STATE_VIEWPORT,
                                    VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dyn{
    .sType=VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount=2,.pDynamicStates=dyns.data()};
  VkGraphicsPipelineCreateInfo info{
    .sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
    .stageCount=2,.pStages=stages.data(),.pVertexInputState=&vi,
    .pInputAssemblyState=&ia,.pViewportState=&vp,.pRasterizationState=&rs,
    .pMultisampleState=&ms,.pDepthStencilState=&ds,.pColorBlendState=&cb,
    .pDynamicState=&dyn,.layout=pipelineLayout_,.renderPass=renderPass,.subpass=0};
  VR(vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&info,nullptr,&out),
     "Failed to create instanced quad pipeline");
}

void QuadRenderer::createPipelineLayout() {
  // Must match quad.vert Push { vec2 viewport; vec2 pan; float zoom; float pad; }
  struct ViewPush {
    float viewport[2];
    float pan[2];
    float zoom;
    float pad;
  };
  static_assert(sizeof(ViewPush) == 24, "ViewPush must match shader std140");

  VkPushConstantRange pushRange{
    .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
    .offset     = 0,
    .size       = sizeof(ViewPush),
  };

  VkDescriptorSetLayout      setLayout = descriptorSetLayout_;
  VkPipelineLayoutCreateInfo layoutInfo{
    .sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount         = 1,
    .pSetLayouts            = &setLayout,
    .pushConstantRangeCount = 1,
    .pPushConstantRanges    = &pushRange,
  };
  VR(vkCreatePipelineLayout(device_.getDevice(), &layoutInfo, nullptr,
                            &pipelineLayout_),
     "Failed to create quad pipeline layout");
}

/// Grows this frame slot's vertex and index buffers to hold what was recorded.
///
/// The two are sized independently, and that is the whole point. The index
/// count used to be derived from the vertex count as `vertices / 4 * 6` — the
/// ratio a quad has, six indices per four vertices. Anything that is not a
/// quad has a different one: a triangle fan of N vertices needs 3(N-2)
/// indices, approaching *three* per vertex, and `pushMesh`, `pushPolyline` and
/// `pushSpatialTriangles` all produce those.
///
/// So a frame with enough mesh content overran the index buffer, and the
/// `memcpy` in `end()` wrote past the mapped allocation. The visible result was
/// a frame truncated partway through — the last text on screen cut off
/// mid-word, appearing and disappearing as scrolling brought a chart into
/// view and took it out again. Nothing reported it: no Vulkan error, no
/// dropped draw, just missing content.
void QuadRenderer::ensureBufferCapacity(size_t vertexCount, size_t indexCount,
                                        size_t instanceCount) {
  auto &fr = activeFrame();
  if (vertexCount <= fr.capacity && indexCount <= fr.indexCapacity &&
      instanceCount <= fr.instanceCapacity) {
    return;
  }
  ++frameStats_.bufferGrowths;

  // Growing destroys mapped buffers; both slots may need the same capacity
  // later, and any in-flight use of the *other* slot is unrelated — but this
  // slot was waited on before begin(). Still wait all if we ever grow shared
  // pipeline resources; for this buffer only this slot is rewritten.
  //
  // This window's frames, not the device's. These buffers are the owner's
  // alone, so no other window's submission can name them — and this runs
  // mid-frame, where reading another window's fences would collide with the
  // thread driving it.
  owner_->waitForAllFrames();

  size_t newCapacity = fr.capacity == 0 ? kInitialVertexCapacity : fr.capacity;
  while (newCapacity < vertexCount) {
    newCapacity *= 2;
  }

  // Never below what that many quads would need, so an all-quad frame still
  // grows in one step rather than twice.
  size_t newIndexCapacity = std::max<size_t>(
    fr.indexCapacity, (newCapacity / 4) * 6);
  while (newIndexCapacity < indexCount) {
    newIndexCapacity *= 2;
  }
  size_t newInstanceCapacity = fr.instanceCapacity == 0
    ? kInitialInstanceCapacity : fr.instanceCapacity;
  while (newInstanceCapacity < instanceCount) newInstanceCapacity *= 2;

  // Grow every frame slot to the same size so slot switches stay cheap.
  for (uint32_t s = 0; s < kMaxFramesInFlight; ++s) {
    auto &slot = frames_[s];
    if (slot.capacity >= newCapacity && slot.indexCapacity >= newIndexCapacity &&
        slot.instanceCapacity >= newInstanceCapacity) {
      continue;
    }

    destroyFrameBuffers(slot);

    const VkDeviceSize vertexBytes = newCapacity * sizeof(Vertex);
    const VkDeviceSize indexBytes  = newIndexCapacity * sizeof(uint32_t);
    const VkDeviceSize instanceBytes = newInstanceCapacity * sizeof(Instance);

    device_.createBuffer(vertexBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         slot.vertexBuffer, slot.vertexAlloc,
                         canvas::GpuTag{canvas::GpuCategory::VertexArena,
                                        ownerWindowId(), "vertices"});
    device_.createBuffer(indexBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         slot.indexBuffer, slot.indexAlloc,
                         canvas::GpuTag{canvas::GpuCategory::VertexArena,
                                        ownerWindowId(), "indices"});
    device_.createBuffer(instanceBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         slot.instanceBuffer, slot.instanceAlloc,
                         canvas::GpuTag{canvas::GpuCategory::VertexArena,
                                        ownerWindowId(), "instances"});

    slot.vertexMapped = device_.mapBuffer(slot.vertexAlloc);
    slot.indexMapped = device_.mapBuffer(slot.indexAlloc);
    slot.instanceMapped = device_.mapBuffer(slot.instanceAlloc);
    slot.capacity = newCapacity;
    slot.indexCapacity = newIndexCapacity;
    slot.instanceCapacity = newInstanceCapacity;
  }
}

// ─── Frame recording ───────────────────────────────────────────────────────

void QuadRenderer::begin(vec2 viewportSize, uint32_t frameSlot) {
  activeFrameSlot_ = frameSlot % kMaxFramesInFlight;
  auto &fr = activeFrame();
  fr.nextTextureIndex = 0;
  fr.textureSlots.clear();
  frameStats_ = {};

  // The placeholder takes the first slot of every frame, before any content
  // can compete for it. `textureSlot` hands this back when the table runs
  // out, so it has to be a slot that is written even in the frame that ran
  // out — claiming it lazily would mean the fallback needs a slot exactly
  // when there are none left. The table is at least two wide
  // (`setupDescriptors`), so this claim cannot itself overflow.
  fallbackTextureIndex_ = 0;
  fallbackTextureIndex_ = textureSlot(whiteImageView_, sampler_);

  viewportSize_ = viewportSize;
  vertices_.clear();
  indices_.clear();
  instances_.clear();
  batches_.clear();
  segmentEnds_.clear();
  scissorStack_.clear();
  batchStartIndex_ = 0;
  instanceBatchStart_ = 0;
  blurResultView_ = VK_NULL_HANDLE;
  blurResultSampler_ = VK_NULL_HANDLE;
  currentScissor_  = VkRect2D{
    {0, 0},
    {static_cast<uint32_t>(viewportSize.x), static_cast<uint32_t>(viewportSize.y)},
  };
  // Default open batch samples the glyph atlas (SDF ignores it).
  currentBatchTexture_ =
    glyphAtlasView_ != VK_NULL_HANDLE ? glyphAtlasView_ : whiteImageView_;
  currentTextureIndex_ = textureSlot(currentBatchTexture_);
}

void QuadRenderer::appendQuad(const vec2 corners[4], const vec2 locals[4],
                              vec2 halfSize, float radius, uint32_t rgba,
                              Kind kind, float aux, const vec2 *uvs) {
  flushInstanceBatch();
  const uint32_t base = static_cast<uint32_t>(vertices_.size());
  for (int i = 0; i < 4; ++i) {
    vertices_.push_back(Vertex{
      .pos      = corners[i],
      .local    = locals[i],
      .halfSize = halfSize,
      .radius   = radius,
      .color    = rgba,
      .kind     = static_cast<uint32_t>(kind),
      .aux      = aux,
      .uv       = uvs != nullptr ? uvs[i] : vec2{0.f, 0.f},
      .textureIndex = currentTextureIndex_,
    });
  }
  // 0-1-2, 0-2-3
  indices_.push_back(base + 0);
  indices_.push_back(base + 1);
  indices_.push_back(base + 2);
  indices_.push_back(base + 0);
  indices_.push_back(base + 2);
  indices_.push_back(base + 3);
}

void QuadRenderer::appendInstance(vec2 topLeft, vec2 size, vec2 halfSize,
                                  float radius, uint32_t rgba, Kind kind,
                                  float aux, vec2 uv0, vec2 uv1) {
  flushIndexedBatch();
  instances_.push_back(Instance{
    .topLeft=topLeft,.size=size,.halfSize=halfSize,.radius=radius,.aux=aux,
    .uv0=uv0,.uv1=uv1,.color=rgba,.kind=static_cast<uint32_t>(kind),
    .textureIndex=currentTextureIndex_,
    .glass={glass_.refractPx, glass_.rim, glass_.frost,
            glass_.lensScale()}});
}

void QuadRenderer::ensureBatchTexture(VkImageView view)
{
  if (view == VK_NULL_HANDLE) {
    view = glyphAtlasView_ != VK_NULL_HANDLE ? glyphAtlasView_ : whiteImageView_;
  }
  currentBatchTexture_ = view;
  currentTextureIndex_ = textureSlot(view);
}

void QuadRenderer::pushBox(vec2 topLeft, vec2 size, uint32_t rgba, float radius) {
  if (size.x <= 0.0f || size.y <= 0.0f) {
    return;
  }
  ensureBatchTexture(glyphAtlasView_);
  // One pixel of bleed so the SDF has room to antialias the outer edge instead
  // of it being clipped by the quad boundary.
  constexpr float kPad = 1.0f;

  const vec2 half{size.x * 0.5f, size.y * 0.5f};
  const vec2 center{topLeft.x + half.x, topLeft.y + half.y};
  const vec2 ext{half.x + kPad, half.y + kPad};
  const float r = std::min(radius, std::min(half.x, half.y));

  appendInstance({center.x-ext.x, center.y-ext.y}, {ext.x*2.f, ext.y*2.f},
                 half, r, rgba, Kind::Sdf);
}

void QuadRenderer::pushBoxStroke(vec2 topLeft, vec2 size, uint32_t rgba,
                                 float radius, float width) {
  if (size.x <= 0.0f || size.y <= 0.0f || width <= 0.0f) {
    return;
  }
  ensureBatchTexture(glyphAtlasView_);
  constexpr float kPad = 1.0f;

  const vec2 half{size.x * 0.5f, size.y * 0.5f};
  const vec2 center{topLeft.x + half.x, topLeft.y + half.y};
  const vec2 ext{half.x + kPad, half.y + kPad};
  const float r = std::min(radius, std::min(half.x, half.y));
  // The band the shader keeps is `-w <= d <= 0`, and no point inside the shape
  // is deeper than half its shorter side. A border that thick therefore leaves
  // no hole and is simply a fill; clamping there costs nothing and keeps a
  // caller's absurd width from being carried into the field.
  const float w = std::min(width, std::min(half.x, half.y));

  appendInstance({center.x-ext.x, center.y-ext.y}, {ext.x*2.f, ext.y*2.f},
                 half, r, rgba, Kind::Sdf, w);
}

void QuadRenderer::pushBoxGradient(vec2 topLeft, vec2 size, uint32_t rgba0,
                                   uint32_t rgba1, float angle, float radius) {
  if (size.x <= 0.0f || size.y <= 0.0f) {
    return;
  }
  ensureBatchTexture(glyphAtlasView_);
  constexpr float kPad = 1.0f;

  const vec2 half{size.x * 0.5f, size.y * 0.5f};
  const vec2 center{topLeft.x + half.x, topLeft.y + half.y};
  const vec2 ext{half.x + kPad, half.y + kPad};
  const float r = std::min(radius, std::min(half.x, half.y));

  // The ramp is defined in *pixels* and then expressed in corner space, which
  // is what makes a 45° gradient look like 45° on a wide box instead of being
  // sheared by the aspect ratio.
  //
  // Fitted to `size`, the shape, and not to `quad`, which is a pixel larger on
  // every side so the SDF has room to antialias. Those differ by 2px, so
  // fitting the ramp to the quad would hold both stops slightly inside the
  // edges — 0.2% of a full-screen gradient and nobody would ever see it, but
  // 20% of a 10px chip, which is exactly the size a gradient gets used at.
  const vec2 quad{ext.x * 2.f, ext.y * 2.f};
  const float c = std::cos(angle);
  const float s = std::sin(angle);
  // Extremes of the projection over the *shape*, corner ∈ {0,1}²: each axis
  // contributes its component only where that pushes the value further out.
  const float lo = std::min(c * size.x, 0.f) + std::min(s * size.y, 0.f);
  const float hi = std::max(c * size.x, 0.f) + std::max(s * size.y, 0.f);
  const float span = hi - lo;
  vec2 axis{0.f, 0.f};
  float bias = 0.f;
  if (span > 1e-6f) {
    // `corner` runs over the padded quad, so the projection is taken there and
    // the padding is subtracted back off in the bias.
    axis = {c * quad.x / span, s * quad.y / span};
    bias = (-kPad * (c + s) - lo) / span;
  } else {
    // A degenerate direction has no ramp to speak of; show the far stop rather
    // than half of each, so the result is a solid colour instead of a mix
    // nobody asked for.
    bias = 1.f;
  }

  flushIndexedBatch();
  instances_.push_back(Instance{
    .topLeft={center.x-ext.x, center.y-ext.y}, .size=quad, .halfSize=half,
    .radius=r, .aux=0.f, .uv0={0.f,0.f}, .uv1={0.f,0.f}, .color=rgba0,
    .kind=static_cast<uint32_t>(Kind::Sdf), .textureIndex=currentTextureIndex_,
    .color1=rgba1, .gradAxis=axis, .gradBias=bias,
    .glass={glass_.refractPx, glass_.rim, glass_.frost,
            glass_.lensScale()}});
}

void QuadRenderer::pushCornerMask(vec2 topLeft, vec2 size, float radius) {
  if (size.x <= 0.0f || size.y <= 0.0f || radius <= 0.0f) {
    return;
  }
  // Its own batch, before and after: this one geometry is drawn with a
  // different pipeline, and a batch is a run sharing one.
  flushBatch();
  ensureBatchTexture(glyphAtlasView_);

  const vec2 half{size.x * 0.5f, size.y * 0.5f};
  const vec2 center{topLeft.x + half.x, topLeft.y + half.y};
  const float r = std::min(radius, std::min(half.x, half.y));

  // No bleed, unlike `pushBox`. The quad is the region being *cleared* rather
  // than a shape being drawn, and a pixel of overhang would put it outside the
  // surface where there is nothing to clear.
  appendInstance(topLeft, size, half, r, 0xffffffffu, Kind::Mask);

  flushBatch();
  if (!batches_.empty()) batches_.back().mask = true;
}

void QuadRenderer::pushShadow(vec2 topLeft, vec2 size, float radius,
                              float blur, uint32_t rgba, bool hollow,
                              vec2 holeOffset) {
  if (size.x <= 0.0f || size.y <= 0.0f) {
    return;
  }
  ensureBatchTexture(glyphAtlasView_);
  const float spread = blur > 0.f ? blur : 0.f;

  const vec2 half{size.x * 0.5f, size.y * 0.5f};
  const vec2 center{topLeft.x + half.x, topLeft.y + half.y};
  // The quad has to hold the whole falloff, not just the shape: a shadow that
  // stopped at the rect's own edge would be a hard-edged rectangle with a
  // gradient painted inside it.
  const vec2 ext{half.x + spread + 1.f, half.y + spread + 1.f};
  const float r = std::min(radius, std::min(half.x, half.y));

  // Hollow rides on the sign of the blur, which is otherwise never negative:
  // the instance has no spare field, and the shader takes `abs` anyway.
  // The hole's offset rides in the UVs, which a shadow never samples: both
  // ends equal, so the shader sees it as a constant.
  appendInstance({center.x-ext.x, center.y-ext.y}, {ext.x*2.f, ext.y*2.f},
                 half, r, rgba, Kind::Shadow,
                 hollow ? -std::max(spread, 1e-3f) : spread,
                 holeOffset, holeOffset);
}

void QuadRenderer::pushCircle(vec2 center, float radius, uint32_t rgba) {
  pushBox({center.x - radius, center.y - radius}, {radius * 2.0f, radius * 2.0f},
          rgba, radius);
}

void QuadRenderer::pushLine(vec2 p0, vec2 p1, float width, uint32_t rgba) {
  pushStrokeSegment(p0, p1, width, rgba, nullptr, nullptr);
}

void QuadRenderer::pushStrokeSegment(vec2 p0, vec2 p1, float width,
                                     uint32_t rgba, const vec2 *cutStart,
                                     const vec2 *cutEnd) {
  ensureBatchTexture(glyphAtlasView_);
  const float dx  = p1.x - p0.x;
  const float dy  = p1.y - p0.y;
  const float len = std::sqrt(dx * dx + dy * dy);
  if (len <= 0.0001f) {
    return;
  }

  // A stroked segment with round caps is a capsule, which is a rounded box in
  // the segment's local frame — so this reuses the SDF path with no shader
  // special case. Rotation is baked here to keep the vertex shader a
  // pass-through.
  const float halfW  = width * 0.5f;
  const float halfL  = len * 0.5f;
  constexpr float kPad = 1.0f;
  const float extL   = halfL + halfW + kPad;
  const float extW   = halfW + kPad;

  const vec2 dir{dx / len, dy / len};
  const vec2 nrm{-dir.y, dir.x};
  const vec2 center{(p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f};

  const vec2 corners[4] = {
    {center.x - dir.x * extL - nrm.x * extW, center.y - dir.y * extL - nrm.y * extW},
    {center.x + dir.x * extL - nrm.x * extW, center.y + dir.y * extL - nrm.y * extW},
    {center.x + dir.x * extL + nrm.x * extW, center.y + dir.y * extL + nrm.y * extW},
    {center.x - dir.x * extL + nrm.x * extW, center.y - dir.y * extL + nrm.y * extW},
  };
  const vec2 locals[4] = {
    {-extL, -extW}, {extL, -extW}, {extL, extW}, {-extL, extW},
  };
  // A cut is the line through an end point across which the neighbouring
  // segment takes over, given by its direction-of-travel normal `t`. In this
  // segment's frame it is `(x ∓ halfL) + k·y = 0` with `k = t_y / t_x`, and
  // the shader keeps the side this segment owns. `t_x` is positive for any
  // turn the caller cuts at (under 120°), so `k` is finite.
  vec2 uvs[4];
  float cuts = 0.f;
  vec2 slopes{0.f, 0.f};
  auto slope = [&](const vec2 &t) {
    const float tx = t.x * dir.x + t.y * dir.y;
    const float ty = t.x * nrm.x + t.y * nrm.y;
    return ty / tx;
  };
  // A cut steeper than the segment is long would carve into the body the
  // segment must still draw; leaving it uncut only overlaps the neighbour.
  if (cutStart != nullptr) {
    const float k = slope(*cutStart);
    if (std::abs(k) * halfW <= len) { slopes.x = k; cuts += 1.f; }
  }
  if (cutEnd != nullptr) {
    const float k = slope(*cutEnd);
    if (std::abs(k) * halfW <= len) { slopes.y = k; cuts += 2.f; }
  }
  for (auto &uv : uvs) uv = slopes;
  // The rounded-box SDF takes the outer half-extents, including both caps.
  // Its straight section therefore ends at the two input points.
  appendQuad(corners, locals, {halfL + halfW, halfW}, halfW, rgba, Kind::Stroke,
             cuts, uvs);
}

void QuadRenderer::pushPolyline(const vec2 *points, uint32_t count,
                                uint32_t rgba, float width) {
  if (points == nullptr || count < 2) return;
  // One antialiased capsule per segment. Drawn whole, neighbours overlap at
  // every vertex, and where both are partly covering a pixel blending adds
  // the two: c + c(1-c) instead of c. A flattened curve is many segments
  // shorter than the stroke is wide, so that was every edge pixel along it —
  // strokes a third too heavy, with round blobs at each joint.
  //
  // So each segment is cut at its joints along the bisector of the turn,
  // the line where the two capsules' distance fields meet, and each pixel is
  // drawn by one of them. Both sides of a cut evaluate the same distance
  // there, so coverage is continuous across it and the join stays round.
  // Turns of 120° or more are left uncut (the bisector runs nearly along
  // the stroke), as is anything that is not adjacent: a path that crosses
  // itself still darkens where it does.
  auto unit = [](vec2 a, vec2 b, vec2 &out) {
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float l = std::sqrt(dx * dx + dy * dy);
    if (l <= 1e-4f) return false;
    out = {dx / l, dy / l};
    return true;
  };
  const vec2 &first = points[0], &last = points[count - 1];
  const bool closed = count > 2 && std::abs(first.x - last.x) < 1e-3f &&
                      std::abs(first.y - last.y) < 1e-3f;
  // The cut at the joint between `in` and `out`, if the turn allows one.
  auto cutAt = [](vec2 in, vec2 out, vec2 &cut) {
    if (in.x * out.x + in.y * out.y < -0.5f) return false;
    const float x = in.x + out.x, y = in.y + out.y;
    const float l = std::sqrt(x * x + y * y);
    if (l <= 1e-4f) return false;
    cut = {x / l, y / l};
    return true;
  };
  // Direction of segment i, skipping degenerate ones by reporting false.
  auto direction = [&](uint32_t i, vec2 &out) {
    return unit(points[i], points[i + 1], out);
  };
  const uint32_t segments = count - 1;
  for (uint32_t i = 0; i < segments; ++i) {
    vec2 here;
    if (!direction(i, here)) continue;
    vec2 cutStart, cutEnd, other;
    bool hasStart = false, hasEnd = false;
    if (i > 0 ? direction(i - 1, other)
              : (closed && direction(segments - 1, other))) {
      hasStart = cutAt(other, here, cutStart);
    }
    if (i + 1 < segments ? direction(i + 1, other)
                         : (closed && direction(0, other))) {
      hasEnd = cutAt(here, other, cutEnd);
    }
    pushStrokeSegment(points[i], points[i + 1], width, rgba,
                      hasStart ? &cutStart : nullptr,
                      hasEnd ? &cutEnd : nullptr);
  }
}

void QuadRenderer::pushSpatialTriangles(const canvas::SpatialVertex *points,
                                        uint32_t count, VkImageView textureView,
                                        vec2 uv0, vec2 uv1, vec2 offset,
                                        float opacity) {
  if (points == nullptr || count < 3 || count % 3 != 0) return;
  flushBatch();
  const uint32_t first = static_cast<uint32_t>(vertices_.size());
  vertices_.reserve(vertices_.size() + count);
  // x/y are window pixels — projection happened in the producer — so the
  // node's transform is a plain translation of the projected result. Only
  // x/y: `z` is Vulkan depth and belongs to the scene's own ordering, which
  // moving the node across the screen does not change.
  const bool faded = opacity < 1.f;
  for (uint32_t i = 0; i < count; ++i) {
    vertices_.push_back(Vertex{
      .pos={points[i].x + offset.x, points[i].y + offset.y},
      .local={points[i].z,uv0.x+points[i].u*(uv1.x-uv0.x)},
      .halfSize={points[i].textured,uv0.y+points[i].v*(uv1.y-uv0.y)},
      // Camera-space Z → clip w. 0 would collapse the vertex; the producer
      // writes 1 when it has no perspective (a 2D-looking card).
      .radius=points[i].w > 0.f ? points[i].w : 1.f,
      .color=faded ? withScaledAlpha(points[i].color, opacity) : points[i].color,
      .kind=static_cast<uint32_t>(Kind::Mesh),
      .textureIndex=textureSlot(textureView)});
  }
  batches_.push_back(Batch{.geometry=Batch::Geometry::SpatialTriangles,
    .firstVertex=first,.vertexCount=count,.scissor=currentScissor_});
}

void QuadRenderer::pushSpatialBegin(vec2 topLeft, vec2 size) {
  flushBatch();
  const int32_t x = std::max(0, static_cast<int32_t>(topLeft.x));
  const int32_t y = std::max(0, static_cast<int32_t>(topLeft.y));
  const uint32_t w = static_cast<uint32_t>(std::max(0.f, size.x));
  const uint32_t h = static_cast<uint32_t>(std::max(0.f, size.y));
  batches_.push_back(Batch{.geometry=Batch::Geometry::SpatialBegin,
    .scissor=VkRect2D{{x,y},{w,h}}});
}

void QuadRenderer::pushGlyph(vec2 topLeft, vec2 size, vec2 uv0, vec2 uv1,
                             uint32_t rgba) {
  if (size.x <= 0.0f || size.y <= 0.0f) {
    return;
  }
  ensureBatchTexture(glyphAtlasView_);
  appendInstance(topLeft, size, {0.f,0.f}, 0.f, rgba, Kind::Glyph,
                 0.f, uv0, uv1);
}

void QuadRenderer::pushImage(vec2 topLeft, vec2 size, vec2 uv0, vec2 uv1,
                             uint32_t rgba, VkImageView textureView,
                             vec2 clipHalf, float clipRadius)
{
  if (size.x <= 0.0f || size.y <= 0.0f || textureView == VK_NULL_HANDLE) {
    return;
  }
  ensureBatchTexture(textureView);
  if (clipHalf.x > 0.f && clipHalf.y > 0.f) {
    // Cut to a rounded box centred on the picture (`ImageClip`); the shader
    // reads an image's outline from the half size it is given, glass or not.
    const float r = std::min(clipRadius, std::min(clipHalf.x, clipHalf.y));
    appendInstance(topLeft, size, clipHalf, r, rgba, Kind::Image, 0.f, uv0, uv1);
    return;
  }
  if (glass_.active()) {
    // Glass needs the outline the shader measures the rim from, which a plain
    // image never states. No bleed: the picture ends where its pixels do, and
    // a quad grown past them would sample the texture's clamped edge.
    const vec2 half{size.x * 0.5f, size.y * 0.5f};
    const float r = std::min(std::max(glass_.cornerRadius, 0.f),
                             std::min(half.x, half.y));
    appendInstance(topLeft, size, half, r, rgba, Kind::Image, 0.f, uv0, uv1);
    return;
  }
  appendInstance(topLeft, size, {0.f,0.f}, 0.f, rgba, Kind::Image,
                 0.f, uv0, uv1);
}

void QuadRenderer::pushMesh(const vec2 *points, uint32_t count, uint32_t rgba,
                            bool isRing, uint32_t ends) {
  if (points == nullptr) {
    return;
  }
  // Ring needs an even count (inner/outer pairs) and at least two pairs to
  // form one quad; fan needs at least a triangle.
  if (isRing ? (count < 4 || (count % 2) != 0) : count < 3) {
    return;
  }
  ensureBatchTexture(glyphAtlasView_);
  flushInstanceBatch();

  // The outline, as indices into `points`. A fan's points are its outline in
  // order; a ring's is the outer arc out and the inner arc back.
  meshOutline_.clear();
  if (isRing) {
    for (uint32_t i = 1; i < count; i += 2) meshOutline_.push_back(i);
    for (uint32_t i = count; i >= 2; i -= 2) meshOutline_.push_back(i - 2);
  } else {
    for (uint32_t i = 0; i < count; ++i) meshOutline_.push_back(i);
  }
  const uint32_t n = static_cast<uint32_t>(meshOutline_.size());

  // Winding decides which side of an edge is outside; producers use both.
  float area2 = 0.f;
  for (uint32_t k = 0; k < n; ++k) {
    const vec2 a = points[meshOutline_[k]];
    const vec2 b = points[meshOutline_[(k + 1) % n]];
    area2 += a.x * b.y - b.x * a.y;
  }
  const float outward = area2 >= 0.f ? 1.f : -1.f;

  // The edges that close the shape. A fan's outline starts at its pivot, so
  // edge 0 (pivot to the first rim point) is the start side and the last
  // edge (back to the pivot) the end side. A ring's runs out along the outer
  // arc and back along the inner, so the edge between the arcs at the far
  // end is the end side and the closing one the start side.
  const uint32_t startEdge = isRing ? n - 1 : 0;
  const uint32_t endEdge = isRing ? n / 2 - 1 : n - 1;
  // Under a neighbour drawn later: run past the seam, fade nothing.
  auto under = [&](uint32_t k) {
    return ((ends & kMeshStartUnder) && k == startEdge) ||
           ((ends & kMeshEndUnder) && k == endEdge);
  };
  // Hard at the seam: no fade and no offset.
  auto hard = [&](uint32_t k) {
    return !under(k) && (ends & kMeshHardEnds) && (k == startEdge || k == endEdge);
  };

  // Half a device pixel each way of the true edge: the fill stops half a
  // pixel inside it, the fringe fades out half a pixel beyond, and the
  // coverage midpoint stays on the edge the producer asked for.
  const float half = 0.5f / viewZoom_;
  auto edgeNormal = [&](uint32_t k) -> vec2 {
    // A hard edge contributes no offset, so a corner on it slides along it
    // under the other edge's normal and the edge stays where it was drawn.
    if (hard(k)) return {0.f, 0.f};
    const vec2 a = points[meshOutline_[k]];
    const vec2 b = points[meshOutline_[(k + 1) % n]];
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1e-6f) return {0.f, 0.f};
    // An edge under a neighbour turns its normal round: the fill below is
    // inset along the normal, so this pushes it half a pixel *out* past the
    // seam — where the neighbour's fade is, so the fade has this colour
    // underneath it and not the background.
    const float sign = under(k) ? -1.f : 1.f;
    return {sign * outward * dy / len, -sign * outward * dx / len};
  };
  meshOffset_.assign(count, vec2{0.f, 0.f});
  for (uint32_t k = 0; k < n; ++k) {
    // Miter of the two edges meeting here. A repeated point has no edge of
    // its own, so it borrows the neighbour's rather than collapsing; so does
    // a corner on a hard edge.
    vec2 prev = edgeNormal((k + n - 1) % n);
    vec2 next = edgeNormal(k);
    if (prev.x == 0.f && prev.y == 0.f) prev = next;
    if (next.x == 0.f && next.y == 0.f) next = prev;
    vec2 m{prev.x + next.x, prev.y + next.y};
    const float d = m.x * m.x + m.y * m.y;
    if (d < 1e-6f) continue;  // a hairpin: no sensible direction
    // m / |m|² scales a unit bisector to the miter length; a sharp tip is
    // capped at 4× so it does not spike out of the shape.
    float scale = 2.f / d;
    scale = std::min(scale, 4.f / std::sqrt(d));
    meshOffset_[meshOutline_[k]] = {m.x * scale * half, m.y * scale * half};
  }

  const uint32_t clear = rgba & 0x00FFFFFFu;
  auto vertex = [&](vec2 pos, uint32_t color) {
    vertices_.push_back(Vertex{
      .pos      = pos,
      .local    = {0.0f, 0.0f},
      .halfSize = {0.0f, 0.0f},
      .radius   = 0.0f,
      .color    = color,
      .kind     = static_cast<uint32_t>(Kind::Mesh),
      .textureIndex = currentTextureIndex_,
    });
  };

  // The fill, inset.
  const uint32_t base = static_cast<uint32_t>(vertices_.size());
  for (uint32_t i = 0; i < count; ++i) {
    const vec2 o = meshOffset_[i];
    vertex({points[i].x - o.x, points[i].y - o.y}, rgba);
  }
  if (isRing) {
    // Alternating inner[i], outer[i]: two triangles per step, the usual
    // zig-zag strip-to-list expansion.
    for (uint32_t i = 0; i + 3 < count; i += 2) {
      indices_.push_back(base + i);
      indices_.push_back(base + i + 1);
      indices_.push_back(base + i + 2);
      indices_.push_back(base + i + 1);
      indices_.push_back(base + i + 3);
      indices_.push_back(base + i + 2);
    }
  } else {
    // Fan around vertex 0 — correct wherever the shape is star-shaped from
    // its first point (any convex polygon, or a wedge fanned from centre).
    for (uint32_t i = 1; i + 1 < count; ++i) {
      indices_.push_back(base);
      indices_.push_back(base + i);
      indices_.push_back(base + i + 1);
    }
  }

  // The fringe: a quad per outline edge, from the inset fill out to a
  // transparent copy of the outline. Straight colour interpolates across it,
  // so the fade is linear in distance — what a box filter's coverage is.
  const uint32_t fringe = static_cast<uint32_t>(vertices_.size());
  for (uint32_t k = 0; k < n; ++k) {
    const uint32_t i = meshOutline_[k];
    const vec2 o = meshOffset_[i];
    vertex({points[i].x + o.x, points[i].y + o.y}, clear);
  }
  for (uint32_t k = 0; k < n; ++k) {
    if (hard(k) || under(k)) continue;
    const uint32_t k1 = (k + 1) % n;
    const uint32_t in0 = base + meshOutline_[k], in1 = base + meshOutline_[k1];
    const uint32_t out0 = fringe + k, out1 = fringe + k1;
    indices_.push_back(in0);
    indices_.push_back(in1);
    indices_.push_back(out1);
    indices_.push_back(in0);
    indices_.push_back(out1);
    indices_.push_back(out0);
  }
}

void QuadRenderer::flushIndexedBatch() {
  const uint32_t end = static_cast<uint32_t>(indices_.size());
  if (end > batchStartIndex_) {
    batches_.push_back(Batch{
      .geometry            = Batch::Geometry::IndexedTriangles,
      .firstIndex          = batchStartIndex_,
      .indexCount          = end - batchStartIndex_,
      .scissor             = currentScissor_,
      .sampleBlurResult  = false,
    });
  }
  batchStartIndex_ = end;
}

void QuadRenderer::flushInstanceBatch() {
  const uint32_t end = static_cast<uint32_t>(instances_.size());
  if (end > instanceBatchStart_) {
    batches_.push_back(Batch{
      .geometry=Batch::Geometry::Instances,
      .firstInstance=instanceBatchStart_,
      .instanceCount=end-instanceBatchStart_,
      .scissor=currentScissor_});
  }
  instanceBatchStart_ = end;
}

void QuadRenderer::flushBatch() {
  // Stream switches flush the other side before appending, so at most one of
  // these has an open tail. Calling both is therefore ordered, not a sort.
  flushIndexedBatch();
  flushInstanceBatch();
}

void QuadRenderer::closeSegment() {
  flushBatch();
  segmentEnds_.push_back(static_cast<uint32_t>(batches_.size()));
}

void QuadRenderer::pushBlurResultImage(vec2 topLeft, vec2 size, vec2 uv0,
                                         vec2 uv1, float cornerRadius,
                                         uint32_t rgba, Glass glass,
                                         float adapt, bool sharp,
                                         float saturation)
{
  if (size.x <= 0.0f || size.y <= 0.0f) {
    return;
  }
  // Force a dedicated batch so we can flip sampleBlurResult without mixing
  // atlas/SDF geometry into the same descriptor bind.
  flushBatch();
  currentBatchTexture_ = whiteImageView_;  // unused when sampleBlurResult
  currentTextureIndex_ = sharp ? sharpTextureIndex_ : blurTextureIndex_;

  const vec2 half{size.x * 0.5f, size.y * 0.5f};
  const float r = std::min(std::max(cornerRadius, 0.f), std::min(half.x, half.y));

  // The strength rides in the far ramp colour's alpha, which a composite
  // otherwise never reads (its gradient axis is zero). 8 bits is plenty for
  // a knob tuned by eye.
  const uint32_t adaptBits =
      static_cast<uint32_t>(std::clamp(adapt, 0.f, 1.f) * 255.f + 0.5f) << 24;
  // And the saturation in the same colour's red byte, which is 255 —
  // unchanged — for every composite that does not ask (see
  // `canvas::encodeSaturation`).
  const uint8_t saturationByte = canvas::encodeSaturation(saturation);
  const bool saturates = saturationByte != canvas::kSaturationUnchanged;
  const uint32_t color1 = adaptBits | saturationByte;

  // Stated for this quad alone, whatever a draw-list prefix left set.
  const Glass saved = glass_;
  glass_ = glass;
  if (r <= 0.f && adaptBits == 0 && !glass.active() && !saturates) {
    glass_ = {};
    appendInstance(topLeft, size, {0.f,0.f}, 0.f, rgba, Kind::Image,
                   0.f, uv0, uv1);
  } else if (r <= 0.f) {
    // Square, but adapting or glass: only the composite kind knows how. No
    // bleed — the shader gives r=0 a hard edge, so there is nothing to
    // antialias.
    appendInstance(topLeft, size, {size.x * 0.5f, size.y * 0.5f}, 0.f, rgba,
                   Kind::BlurComposite, 0.f, uv0, uv1);
    instances_.back().color1 = color1;
  } else {
    // A pixel of bleed for the SDF to antialias into, exactly as `pushBox`
    // takes. The UV rect is extended by the same pixel in texture units so
    // that a texel still lands where its pixel is — the sample there is
    // discarded by coverage, but a UV that did not follow the geometry would
    // shear the whole composite by a texel.
    constexpr float kPad = 1.0f;
    const vec2 center{topLeft.x + half.x, topLeft.y + half.y};
    const vec2 ext{half.x + kPad, half.y + kPad};
    const vec2 uvPerPx{(uv1.x - uv0.x) / size.x, (uv1.y - uv0.y) / size.y};
    const vec2 u0{uv0.x - uvPerPx.x * kPad, uv0.y - uvPerPx.y * kPad};
    const vec2 u1{uv1.x + uvPerPx.x * kPad, uv1.y + uvPerPx.y * kPad};

    appendInstance({center.x-ext.x, center.y-ext.y}, {ext.x*2.f,ext.y*2.f},
                   half, r, rgba, Kind::BlurComposite, 0.f, u0, u1);
    instances_.back().color1 = color1;
  }
  glass_ = saved;
  flushBatch();
  if (!batches_.empty()) {
    batches_.back().sampleBlurResult = true;
  }
  currentBatchTexture_ =
    glyphAtlasView_ != VK_NULL_HANDLE ? glyphAtlasView_ : whiteImageView_;
  currentTextureIndex_ = textureSlot(currentBatchTexture_);
}

void QuadRenderer::setSharpResultView(VkImageView view, VkSampler sampler) {
  if (view != VK_NULL_HANDLE) {
    writeTextureSlot(sharpTextureIndex_, view,
                     sampler != VK_NULL_HANDLE ? sampler : sampler_);
  }
}

void QuadRenderer::setBlurResultView(VkImageView view, VkSampler sampler) {
  blurResultView_ = view;
  blurResultSampler_ = sampler != VK_NULL_HANDLE ? sampler : sampler_;
  if (view != VK_NULL_HANDLE) {
    writeTextureSlot(blurTextureIndex_, view, blurResultSampler_);
  }
}

void QuadRenderer::pushScissor(vec2 topLeft, vec2 size) {
  flushBatch();
  scissorStack_.push_back(currentScissor_);

  if (size.x <= 0.0f || size.y <= 0.0f) {
    currentScissor_ = VkRect2D{{0, 0},
                               {static_cast<uint32_t>(viewportSize_.x),
                                static_cast<uint32_t>(viewportSize_.y)}};
    return;
  }

  // Intersect with the enclosing rect so nested clips behave.
  const int32_t x0 = std::max(static_cast<int32_t>(topLeft.x), currentScissor_.offset.x);
  const int32_t y0 = std::max(static_cast<int32_t>(topLeft.y), currentScissor_.offset.y);
  const int32_t x1 = std::min(static_cast<int32_t>(topLeft.x + size.x),
                              currentScissor_.offset.x +
                                static_cast<int32_t>(currentScissor_.extent.width));
  const int32_t y1 = std::min(static_cast<int32_t>(topLeft.y + size.y),
                              currentScissor_.offset.y +
                                static_cast<int32_t>(currentScissor_.extent.height));

  currentScissor_ = VkRect2D{
    {x0, y0},
    {static_cast<uint32_t>(std::max(x1 - x0, 0)),
     static_cast<uint32_t>(std::max(y1 - y0, 0))},
  };
}

void QuadRenderer::popScissor() {
  flushBatch();
  if (!scissorStack_.empty()) {
    currentScissor_ = scissorStack_.back();
    scissorStack_.pop_back();
  }
}

void QuadRenderer::end() {
  const auto uploadStart = std::chrono::steady_clock::now();
  flushBatch();
  // Close the trailing open segment so multiphase always has a range.
  if (segmentEnds_.empty() || segmentEnds_.back() != batches_.size()) {
    segmentEnds_.push_back(static_cast<uint32_t>(batches_.size()));
  }

  if (vertices_.empty() && instances_.empty()) {
    frameStats_.uploadCpuUs = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - uploadStart).count());
    return;
  }
  ensureBufferCapacity(vertices_.size(), indices_.size(), instances_.size());

  auto &fr = activeFrame();
  if (!vertices_.empty()) {
    std::memcpy(fr.vertexMapped, vertices_.data(),
                vertices_.size() * sizeof(Vertex));
  }
  if (!indices_.empty()) {
    std::memcpy(fr.indexMapped, indices_.data(),
                indices_.size() * sizeof(uint32_t));
  }
  if (!instances_.empty()) {
    std::memcpy(fr.instanceMapped, instances_.data(),
                instances_.size() * sizeof(Instance));
  }
  frameStats_.vertexBytes = vertices_.size() * sizeof(Vertex);
  frameStats_.indexBytes = indices_.size() * sizeof(uint32_t);
  frameStats_.vertexCapacityBytes = fr.capacity * sizeof(Vertex);
  frameStats_.indexCapacityBytes = fr.indexCapacity * sizeof(uint32_t);
  frameStats_.instanceCount = static_cast<uint32_t>(instances_.size());
  frameStats_.instanceBytes = instances_.size() * sizeof(Instance);
  frameStats_.instanceCapacityBytes = fr.instanceCapacity * sizeof(Instance);
  frameStats_.uploadCpuUs = static_cast<uint64_t>(
    std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - uploadStart).count());
}

void QuadRenderer::accumulateDamage(canvas::FrameDamage &damage) const
{
  using canvas::FrameDamage;
  // The camera moves everything after the fact; nothing below accounts for it.
  if (viewZoom_ != 1.f || viewPanX_ != 0.f || viewPanY_ != 0.f) {
    damage.markAll();
    return;
  }
  // A frame cut into segments is one that blurs: the composite samples what
  // was drawn *around* it as well, which no per-tile tally can follow.
  if (segmentEnds_.size() > 1) {
    damage.markAll();
    return;
  }

  // Slot → the view and sampler it was bound to. A slot index is only this
  // frame's numbering, so it says nothing across frames; the handles do.
  const auto &fr = frames_[activeFrameSlot_];
  std::vector<uint64_t> slotHash(fr.nextTextureIndex, 0);
  for (const auto &[key, slot] : fr.textureSlots) {
    if (slot < slotHash.size()) {
      const uint64_t handles[2] = {reinterpret_cast<uint64_t>(key.view),
                                   reinterpret_cast<uint64_t>(key.sampler)};
      slotHash[slot] = FrameDamage::hashBytes(handles, sizeof handles, 0);
    }
  }
  const auto textureHash = [&](uint32_t slot) {
    return slot < slotHash.size() ? slotHash[slot] : uint64_t{0};
  };

  // How far a pixel can be touched past the geometry that produced it: one,
  // for the antialiased edge and a sample position straddling a boundary.
  constexpr float kPad = 1.f;

  for (const Batch &batch : batches_) {
    if (batch.sampleBlurResult || batch.geometry == Batch::Geometry::SpatialTriangles ||
        batch.geometry == Batch::Geometry::SpatialBegin) {
      damage.markAll();
      return;
    }
    const float sx0 = static_cast<float>(batch.scissor.offset.x);
    const float sy0 = static_cast<float>(batch.scissor.offset.y);
    const float sx1 = sx0 + static_cast<float>(batch.scissor.extent.width);
    const float sy1 = sy0 + static_cast<float>(batch.scissor.extent.height);
    if (sx1 <= sx0 || sy1 <= sy0) continue;  // scissored away entirely
    // The scissor, the pipeline and the geometry kind decide pixels as much
    // as the vertices do: the same quad clipped elsewhere is another picture.
    const int32_t batchKey[6] = {batch.scissor.offset.x, batch.scissor.offset.y,
                                 static_cast<int32_t>(batch.scissor.extent.width),
                                 static_cast<int32_t>(batch.scissor.extent.height),
                                 static_cast<int32_t>(batch.geometry),
                                 batch.mask ? 1 : 0};
    const uint64_t seed = FrameDamage::hashBytes(batchKey, sizeof batchKey, 0);
    const auto add = [&](float x0, float y0, float x1, float y1, uint64_t h) {
      damage.add(std::max(x0 - kPad, sx0), std::max(y0 - kPad, sy0),
                 std::min(x1 + kPad, sx1), std::min(y1 + kPad, sy1), h);
    };

    switch (batch.geometry) {
    case Batch::Geometry::Instances:
      for (uint32_t i = 0; i < batch.instanceCount; ++i) {
        Instance inst = instances_[batch.firstInstance + i];
        const uint64_t tex = textureHash(inst.textureIndex);
        inst.textureIndex = 0;
        const uint64_t h =
          FrameDamage::mix(FrameDamage::hashBytes(&inst, sizeof inst, seed), tex);
        add(inst.topLeft.x, inst.topLeft.y, inst.topLeft.x + inst.size.x,
            inst.topLeft.y + inst.size.y, h);
      }
      break;
    case Batch::Geometry::IndexedTriangles:
    case Batch::Geometry::LineStrip: {
      // One shape as a whole: its vertices hashed in draw order, over the box
      // they span. Meshes are few, so the box being loose costs nothing.
      float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
      uint64_t h = seed;
      const auto fold = [&](const Vertex &source) {
        Vertex v = source;
        const uint64_t tex = textureHash(v.textureIndex);
        v.textureIndex = 0;
        h = FrameDamage::mix(FrameDamage::hashBytes(&v, sizeof v, h), tex);
        x0 = std::min(x0, v.pos.x);
        y0 = std::min(y0, v.pos.y);
        x1 = std::max(x1, v.pos.x);
        y1 = std::max(y1, v.pos.y);
      };
      if (batch.geometry == Batch::Geometry::IndexedTriangles) {
        for (uint32_t i = 0; i < batch.indexCount; ++i) {
          const uint32_t index = indices_[batch.firstIndex + i];
          if (index < vertices_.size()) fold(vertices_[index]);
        }
      } else {
        for (uint32_t i = 0; i < batch.vertexCount; ++i) {
          fold(vertices_[batch.firstVertex + i]);
        }
      }
      if (x1 >= x0 && y1 >= y0) add(x0, y0, x1, y1, h);
      break;
    }
    case Batch::Geometry::SpatialTriangles:
    case Batch::Geometry::SpatialBegin:
      break;  // handled above
    }
  }
}

void QuadRenderer::setViewTransform(float zoom, float panX, float panY)
{
  viewZoom_ = zoom > 0.f ? zoom : 1.f;
  viewPanX_ = panX;
  viewPanY_ = panY;
}

void QuadRenderer::draw(VkCommandBuffer commandBuffer) {
  drawBatchRange(commandBuffer, 0, static_cast<uint32_t>(batches_.size()), false);
}

void QuadRenderer::drawSegment(VkCommandBuffer commandBuffer,
                               uint32_t segmentIndex, bool intoSceneTarget) {
  if (segmentIndex >= segmentEnds_.size()) return;
  const uint32_t end = segmentEnds_[segmentIndex];
  const uint32_t start =
    segmentIndex == 0 ? 0u : segmentEnds_[segmentIndex - 1];
  if (end <= start) return;
  drawBatchRange(commandBuffer, start, end - start, intoSceneTarget);
}

void QuadRenderer::drawBatchRange(VkCommandBuffer commandBuffer,
                                  uint32_t firstBatch, uint32_t batchCount,
                                  bool intoSceneTarget) {
  if (batchCount == 0 || (vertices_.empty() && instances_.empty()) ||
      firstBatch >= batches_.size()) {
    return;
  }
  const uint32_t last =
    std::min(firstBatch + batchCount, static_cast<uint32_t>(batches_.size()));

  auto &fr = activeFrame();

  VkPipeline bound = VK_NULL_HANDLE;

  struct ViewPush {
    float viewport[2];
    float pan[2];
    float zoom;
    float pad;
  };
  ViewPush pc{
    {viewportSize_.x, viewportSize_.y},
    {viewPanX_, viewPanY_},
    viewZoom_,
    0.f,
  };
  vkCmdPushConstants(commandBuffer, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT,
                     0, sizeof(ViewPush), &pc);

  // A content blur draws its subtree into a target smaller than the window,
  // and shrinking the viewport is the whole of how: the push constant above
  // still says the window is the window, so NDC is unchanged and every quad
  // lands where it would have — just onto fewer pixels.
  const float targetScale = intoSceneTarget ? sceneTargetScale_ : 1.f;
  // The output scale goes in the same way, and for the same reason: the push
  // constant is the layout size, the viewport is the framebuffer's.
  const float sx = deviceScaleX_ * targetScale;
  const float sy = deviceScaleY_ * targetScale;
  VkViewport viewport{
    .x = 0.0f, .y = 0.0f,
    .width = viewportSize_.x * sx,
    .height = viewportSize_.y * sy,
    .minDepth = 0.0f, .maxDepth = 1.0f,
  };
  vkCmdSetViewport(commandBuffer, 0, 1, &viewport);

  // Scissors were recorded in layout space; map them through the same
  // center-zoom + pan used by the vertex shader.
  const float cx = viewportSize_.x * 0.5f;
  const float cy = viewportSize_.y * 0.5f;
  const float z  = viewZoom_;
  auto mapScissor = [&](VkRect2D s) -> VkRect2D {
    const float x0 = (static_cast<float>(s.offset.x) - cx) * z + cx + viewPanX_;
    const float y0 = (static_cast<float>(s.offset.y) - cy) * z + cy + viewPanY_;
    const float x1 = (static_cast<float>(s.offset.x + static_cast<int32_t>(s.extent.width)) - cx) * z
                     + cx + viewPanX_;
    const float y1 = (static_cast<float>(s.offset.y + static_cast<int32_t>(s.extent.height)) - cy) * z
                     + cy + viewPanY_;
    const int32_t ix0 = static_cast<int32_t>(std::floor(std::min(x0, x1)));
    const int32_t iy0 = static_cast<int32_t>(std::floor(std::min(y0, y1)));
    const int32_t ix1 = static_cast<int32_t>(std::ceil(std::max(x0, x1)));
    const int32_t iy1 = static_cast<int32_t>(std::ceil(std::max(y0, y1)));
    const int32_t cx0 = std::max(0, ix0);
    const int32_t cy0 = std::max(0, iy0);
    const int32_t cx1 = std::min(static_cast<int32_t>(viewportSize_.x), ix1);
    const int32_t cy1 = std::min(static_cast<int32_t>(viewportSize_.y), iy1);
    return VkRect2D{
      {cx0, cy0},
      {static_cast<uint32_t>(std::max(0, cx1 - cx0)),
       static_cast<uint32_t>(std::max(0, cy1 - cy0))},
    };
  };

  // Scissors are recorded in window pixels and the target may be smaller.
  // Outward-rounded, so a clip never eats a pixel the unscaled draw kept.
  // So is the output scale, which is where most of a HiDPI frame's scissors
  // grow rather than shrink.
  auto toTarget = [&](VkRect2D s) -> VkRect2D {
    if (sx == 1.f && sy == 1.f) return s;
    const int32_t x0 = static_cast<int32_t>(std::floor(float(s.offset.x) * sx));
    const int32_t y0 = static_cast<int32_t>(std::floor(float(s.offset.y) * sy));
    const int32_t x1 = static_cast<int32_t>(
      std::ceil(float(s.offset.x + int32_t(s.extent.width)) * sx));
    const int32_t y1 = static_cast<int32_t>(
      std::ceil(float(s.offset.y + int32_t(s.extent.height)) * sy));
    return VkRect2D{{x0, y0},
                    {static_cast<uint32_t>(std::max(0, x1 - x0)),
                     static_cast<uint32_t>(std::max(0, y1 - y0))}};
  };

  // Every segment shares the frame slot's descriptor table. Texture selection
  // is a vertex attribute, so binding it once per recorded range is enough.
  vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          pipelineLayout_, 0, 1, &fr.descriptorSet, 0, nullptr);
  ++frameStats_.textureBinds;

  for (uint32_t bi = firstBatch; bi < last; ++bi) {
    const auto &batch = batches_[bi];
    if (batch.scissor.extent.width == 0 || batch.scissor.extent.height == 0) {
      continue;
    }
    VkRect2D sc = toTarget((z == 1.f && viewPanX_ == 0.f && viewPanY_ == 0.f)
                             ? batch.scissor
                             : mapScissor(batch.scissor));
    if (hasDamageClip_) {
      // A partial redraw: only what falls in the damaged rectangle, and a
      // batch that misses it is never recorded — most of a frame, for a caret.
      const int32_t x0 = std::max(sc.offset.x, damageClip_.offset.x);
      const int32_t y0 = std::max(sc.offset.y, damageClip_.offset.y);
      const int32_t x1 = std::min(sc.offset.x + static_cast<int32_t>(sc.extent.width),
                                  damageClip_.offset.x +
                                    static_cast<int32_t>(damageClip_.extent.width));
      const int32_t y1 = std::min(sc.offset.y + static_cast<int32_t>(sc.extent.height),
                                  damageClip_.offset.y +
                                    static_cast<int32_t>(damageClip_.extent.height));
      if (x1 <= x0 || y1 <= y0) continue;
      sc = VkRect2D{{x0, y0},
                    {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
    }
    if (sc.extent.width == 0 || sc.extent.height == 0) continue;
    if (batch.geometry == Batch::Geometry::SpatialBegin) {
      VkClearAttachment attachment{.aspectMask=VK_IMAGE_ASPECT_DEPTH_BIT,
        .colorAttachment=0,.clearValue={.depthStencil={1.f,0}}};
      VkClearRect rect{.rect=sc,.baseArrayLayer=0,.layerCount=1};
      vkCmdClearAttachments(commandBuffer,1,&attachment,1,&rect);
      continue;
    }
    VkPipeline wanted = VK_NULL_HANDLE;
    if (batch.geometry == Batch::Geometry::Instances) {
      if (batch.mask) {
        wanted = intoSceneTarget
                     ? static_cast<VkPipeline>(instanceMaskPipelineScene_)
                     : static_cast<VkPipeline>(instanceMaskPipeline_);
      } else {
        wanted = intoSceneTarget ? static_cast<VkPipeline>(instancePipelineScene_)
                                 : static_cast<VkPipeline>(instancePipeline_);
      }
    } else if (batch.geometry == Batch::Geometry::LineStrip) {
      wanted = intoSceneTarget ? static_cast<VkPipeline>(linePipelineScene_)
                               : static_cast<VkPipeline>(linePipeline_);
    } else if (batch.geometry == Batch::Geometry::SpatialTriangles) {
      // Outside a content blur, only in the 3D scene's own pass: the main
      // pass has no depth to test against.
      wanted = intoSceneTarget ? static_cast<VkPipeline>(spatialPipelineScene_)
               : spatialPass_  ? static_cast<VkPipeline>(spatialPipeline_)
                               : VK_NULL_HANDLE;
    } else if (batch.mask) {
      wanted = intoSceneTarget ? VK_NULL_HANDLE
                               : static_cast<VkPipeline>(maskPipeline_);
    } else {
      wanted = intoSceneTarget ? static_cast<VkPipeline>(pipelineScene_)
                               : static_cast<VkPipeline>(pipeline_);
    }
    if (wanted == VK_NULL_HANDLE) continue;
    if (wanted != bound) {
      bound = wanted;
      vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, bound);
      vkCmdPushConstants(commandBuffer, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT,
                         0, sizeof(ViewPush), &pc);
    }
    if (batch.sampleBlurResult && blurResultView_ == VK_NULL_HANDLE) continue;
    vkCmdSetScissor(commandBuffer, 0, 1, &sc);
    VkDeviceSize offset = 0;
    if (batch.geometry == Batch::Geometry::Instances) {
      VkBuffer instanceBuffer = fr.instanceBuffer;
      vkCmdBindVertexBuffers(commandBuffer, 0, 1, &instanceBuffer, &offset);
      vkCmdDraw(commandBuffer, 6, batch.instanceCount, 0, batch.firstInstance);
    } else if (batch.geometry != Batch::Geometry::IndexedTriangles) {
      VkBuffer vertexBuffer = fr.vertexBuffer;
      vkCmdBindVertexBuffers(commandBuffer, 0, 1, &vertexBuffer, &offset);
      vkCmdDraw(commandBuffer, batch.vertexCount, 1, batch.firstVertex, 0);
    } else {
      VkBuffer vertexBuffer = fr.vertexBuffer;
      vkCmdBindVertexBuffers(commandBuffer, 0, 1, &vertexBuffer, &offset);
      vkCmdBindIndexBuffer(commandBuffer, fr.indexBuffer, 0,
                           VK_INDEX_TYPE_UINT32);
      vkCmdDrawIndexed(commandBuffer, batch.indexCount, 1, batch.firstIndex, 0, 0);
    }
    ++frameStats_.drawCalls;
  }
}
