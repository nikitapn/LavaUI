// See include/lava_forge_render.h.
//
// The export follows canvas's `DmabufImage` (canvas/src/render/dmabuf_image.cpp)
// and the hand-off matches what the compositor's importer expects of a
// producer (`ImportedDmabuf::recordAcquire`): the image is left in GENERAL and
// released to VK_QUEUE_FAMILY_EXTERNAL, since the reader is another VkDevice
// on the same GPU.

#include "lava_forge_render.h"

#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "mesh_frag.h"
#include "mesh_vert.h"

namespace {

constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
// DRM_FORMAT_ABGR8888: the same bytes as R8G8B8A8, RGBA in memory.
constexpr uint32_t kFourcc = 0x34324241;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
constexpr VkImageUsageFlags kColorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

const char *const kDeviceExtensions[] = {
  VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
  VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
  VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
  VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
};

struct PushConstants {
  float mvp[16];
  float normalRows[12];
  float color[4];
};
static_assert(sizeof(PushConstants) == 128, "the guaranteed push size");

struct Buffer {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSemaphore done = VK_NULL_HANDLE;
  bool submitted = false;
};

void say(char *error, size_t capacity, const char *format, ...) {
  if (error == nullptr || capacity == 0) return;
  va_list args;
  va_start(args, format);
  vsnprintf(error, capacity, format, args);
  va_end(args);
}

bool hasExtension(const std::vector<VkExtensionProperties> &available,
                  const char *name) {
  return std::any_of(available.begin(), available.end(),
                     [name](const VkExtensionProperties &e) {
                       return std::strcmp(e.extensionName, name) == 0;
                     });
}

void multiply(const float *a, const float *b, float *out) {
  float r[16];
  for (int c = 0; c < 4; ++c) {
    for (int row = 0; row < 4; ++row) {
      float sum = 0;
      for (int k = 0; k < 4; ++k) sum += a[k * 4 + row] * b[c * 4 + k];
      r[c * 4 + row] = sum;
    }
  }
  std::memcpy(out, r, sizeof r);
}

}  // namespace

struct LFRenderer {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkRenderPass pass = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;

  VkImage depth = VK_NULL_HANDLE;
  VkDeviceMemory depthMemory = VK_NULL_HANDLE;
  VkImageView depthView = VK_NULL_HANDLE;

  std::vector<uint64_t> modifiers;
  std::vector<Buffer> buffers;
  uint32_t width = 0, height = 0;
  bool canExportFence = false;
  std::string name;

  PFN_vkGetMemoryFdKHR getMemoryFd = nullptr;
  PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
  PFN_vkGetImageDrmFormatModifierPropertiesEXT getModifier = nullptr;

  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
      if ((bits & (1u << i)) &&
          (props.memoryTypes[i].propertyFlags & wanted) == wanted) {
        return i;
      }
    }
    return UINT32_MAX;
  }

  void destroyBuffers() {
    if (device == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device);
    for (Buffer &b : buffers) {
      if (b.cmd) vkFreeCommandBuffers(device, pool, 1, &b.cmd);
      if (b.fence) vkDestroyFence(device, b.fence, nullptr);
      if (b.done) vkDestroySemaphore(device, b.done, nullptr);
      if (b.framebuffer) vkDestroyFramebuffer(device, b.framebuffer, nullptr);
      if (b.view) vkDestroyImageView(device, b.view, nullptr);
      if (b.image) vkDestroyImage(device, b.image, nullptr);
      if (b.memory) vkFreeMemory(device, b.memory, nullptr);
    }
    buffers.clear();
    if (depthView) vkDestroyImageView(device, depthView, nullptr);
    if (depth) vkDestroyImage(device, depth, nullptr);
    if (depthMemory) vkFreeMemory(device, depthMemory, nullptr);
    depthView = VK_NULL_HANDLE;
    depth = VK_NULL_HANDLE;
    depthMemory = VK_NULL_HANDLE;
  }

  ~LFRenderer() {
    destroyBuffers();
    if (device) {
      if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
      if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
      if (pass) vkDestroyRenderPass(device, pass, nullptr);
      if (pool) vkDestroyCommandPool(device, pool, nullptr);
      vkDestroyDevice(device, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
  }

  // ─── Bring-up ──────────────────────────────────────────────────────────

  bool pickDevice(const char *node, char *error, size_t cap) {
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
      return true;
    }
    say(error, cap, "no Vulkan device is %s", node);
    return false;
  }

  /// The compositor's modifiers this device can render into and export.
  void keepUsableModifiers(const uint64_t *offered, size_t count) {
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

    for (const auto &entry : entries) {
      if (entry.drmFormatModifierPlaneCount != 1) continue;
      if (!(entry.drmFormatModifierTilingFeatures &
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
        continue;
      }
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
        .usage = kColorUsage,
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
  }

  bool createDevice(char *error, size_t cap) {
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
    VkDeviceCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queueInfo,
      .enabledExtensionCount =
        uint32_t(sizeof kDeviceExtensions / sizeof kDeviceExtensions[0]),
      .ppEnabledExtensionNames = kDeviceExtensions,
    };
    if (vkCreateDevice(physical, &info, nullptr, &device) != VK_SUCCESS) {
      say(error, cap, "vkCreateDevice failed on %s", name.c_str());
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

  bool createPipeline(char *error, size_t cap) {
    VkAttachmentDescription attachments[2] = {
      {
        .format = kColorFormat,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        // Every frame is drawn whole, so nothing of the last one is kept —
        // which is also why no acquire from EXTERNAL is needed before it.
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      },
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
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{
      1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &colorRef,
      .pDepthStencilAttachment = &depthRef,
    };
    // One depth image serves every buffer, so a frame's depth clear must wait
    // for the previous frame's depth writes.
    VkSubpassDependency dependency{
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
      .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
    };
    VkRenderPassCreateInfo passInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 2,
      .pAttachments = attachments,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 1,
      .pDependencies = &dependency,
    };
    if (vkCreateRenderPass(device, &passInfo, nullptr, &pass) != VK_SUCCESS) {
      say(error, cap, "vkCreateRenderPass failed");
      return false;
    }

    VkPushConstantRange range{
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
      .offset = 0,
      .size = sizeof(PushConstants),
    };
    VkPipelineLayoutCreateInfo layoutInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
    };
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout) !=
        VK_SUCCESS) {
      say(error, cap, "vkCreatePipelineLayout failed");
      return false;
    }

    auto module = [this](const uint32_t *code, size_t bytes) {
      VkShaderModuleCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = bytes,
        .pCode = code,
      };
      VkShaderModule made = VK_NULL_HANDLE;
      vkCreateShaderModule(device, &info, nullptr, &made);
      return made;
    };
    VkShaderModule vert = module(mesh_vert_spv, sizeof mesh_vert_spv);
    VkShaderModule frag = module(mesh_frag_spv, sizeof mesh_frag_spv);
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
    VkPipelineVertexInputStateCreateInfo vertexInput{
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
    VkPipelineRasterizationStateCreateInfo raster{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_BACK_BIT,
      // Counter-clockwise from outside, as the shader lists them. The
      // projection's Y flip puts the picture upright in Vulkan's y-down
      // framebuffer, and the winding as seen stays counter-clockwise.
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .lineWidth = 1.0f,
    };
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
    VkPipelineColorBlendAttachmentState blendAttachment{
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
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
    const VkResult made = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                                    &info, nullptr, &pipeline);
    vkDestroyShaderModule(device, vert, nullptr);
    vkDestroyShaderModule(device, frag, nullptr);
    if (made != VK_SUCCESS) {
      say(error, cap, "vkCreateGraphicsPipelines failed");
      return false;
    }
    return true;
  }

  // ─── Buffers ───────────────────────────────────────────────────────────

  bool createDepth(char *error, size_t cap) {
    VkImageCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kDepthFormat,
      .extent = {width, height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(device, &info, nullptr, &depth) != VK_SUCCESS) {
      say(error, cap, "depth image failed");
      return false;
    }
    VkMemoryRequirements reqs{};
    vkGetImageMemoryRequirements(device, depth, &reqs);
    VkMemoryAllocateInfo alloc{
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = reqs.size,
      .memoryTypeIndex =
        memoryType(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    if (vkAllocateMemory(device, &alloc, nullptr, &depthMemory) != VK_SUCCESS ||
        vkBindImageMemory(device, depth, depthMemory, 0) != VK_SUCCESS) {
      say(error, cap, "depth memory failed");
      return false;
    }
    VkImageViewCreateInfo viewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = depth,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kDepthFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(device, &viewInfo, nullptr, &depthView) !=
        VK_SUCCESS) {
      say(error, cap, "depth view failed");
      return false;
    }
    return true;
  }

  bool createBuffer(Buffer &b, LFBufferInfo &out, char *error, size_t cap) {
    VkImageDrmFormatModifierListCreateInfoEXT modifierList{
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
      .drmFormatModifierCount = uint32_t(modifiers.size()),
      .pDrmFormatModifiers = modifiers.data(),
    };
    VkExternalMemoryImageCreateInfo external{
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = &modifierList,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &external,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kColorFormat,
      .extent = {width, height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = kColorUsage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(device, &info, nullptr, &b.image) != VK_SUCCESS) {
      say(error, cap, "vkCreateImage (exportable) failed");
      return false;
    }
    VkMemoryRequirements reqs{};
    vkGetImageMemoryRequirements(device, b.image, &reqs);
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
    VkMemoryAllocateInfo alloc{
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &exportInfo,
      .allocationSize = reqs.size,
      .memoryTypeIndex =
        memoryType(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    if (alloc.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(device, &alloc, nullptr, &b.memory) != VK_SUCCESS ||
        vkBindImageMemory(device, b.image, b.memory, 0) != VK_SUCCESS) {
      say(error, cap, "exportable memory failed");
      return false;
    }

    // The driver picked from the list; which one is only known now.
    VkImageDrmFormatModifierPropertiesEXT chosen{
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
    };
    if (getModifier(device, b.image, &chosen) != VK_SUCCESS) {
      say(error, cap, "could not read back the modifier");
      return false;
    }
    VkImageSubresource plane{.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT};
    VkSubresourceLayout planeLayout{};
    vkGetImageSubresourceLayout(device, b.image, &plane, &planeLayout);

    VkMemoryGetFdInfoKHR fdInfo{
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
      .memory = b.memory,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    int fd = -1;
    if (getMemoryFd(device, &fdInfo, &fd) != VK_SUCCESS || fd < 0) {
      say(error, cap, "vkGetMemoryFdKHR failed");
      return false;
    }
    out = LFBufferInfo{
      .fd = fd,
      .width = width,
      .height = height,
      .fourcc = kFourcc,
      .modifier = chosen.drmFormatModifier,
      .offset = uint32_t(planeLayout.offset),
      .stride = uint32_t(planeLayout.rowPitch),
    };

    VkImageViewCreateInfo viewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = b.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kColorFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkImageView views[2];
    if (vkCreateImageView(device, &viewInfo, nullptr, &b.view) != VK_SUCCESS) {
      say(error, cap, "image view failed");
      return false;
    }
    views[0] = b.view;
    views[1] = depthView;
    VkFramebufferCreateInfo fbInfo{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = 2,
      .pAttachments = views,
      .width = width,
      .height = height,
      .layers = 1,
    };
    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &b.framebuffer) !=
        VK_SUCCESS) {
      say(error, cap, "framebuffer failed");
      return false;
    }

    VkCommandBufferAllocateInfo cmdInfo{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
    };
    VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkAllocateCommandBuffers(device, &cmdInfo, &b.cmd) != VK_SUCCESS ||
        vkCreateFence(device, &fenceInfo, nullptr, &b.fence) != VK_SUCCESS) {
      say(error, cap, "command buffer or fence failed");
      return false;
    }
    if (canExportFence) {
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
      if (vkCreateSemaphore(device, &semInfo, nullptr, &b.done) != VK_SUCCESS) {
        b.done = VK_NULL_HANDLE;
      }
    }
    return true;
  }

  // ─── Drawing ───────────────────────────────────────────────────────────

  void record(Buffer &b, const LFCamera &camera, const LFInstance *instances,
              uint32_t count) {
    VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(b.cmd, &begin);

    VkClearValue clears[2];
    std::memcpy(clears[0].color.float32, camera.clear, sizeof camera.clear);
    clears[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo passBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass,
      .framebuffer = b.framebuffer,
      .renderArea = {{0, 0}, {width, height}},
      .clearValueCount = 2,
      .pClearValues = clears,
    };
    vkCmdBeginRenderPass(b.cmd, &passBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    VkViewport viewport{0, 0, float(width), float(height), 0, 1};
    VkRect2D scissor{{0, 0}, {width, height}};
    vkCmdSetViewport(b.cmd, 0, 1, &viewport);
    vkCmdSetScissor(b.cmd, 0, 1, &scissor);

    for (uint32_t i = 0; i < count; ++i) {
      const LFInstance &inst = instances[i];
      PushConstants push{};
      multiply(camera.view_proj, inst.model, push.mvp);
      // Rows of the model's 3x3, normalised: right for rotation and uniform
      // scale, which is all the scene has. The ground's flattened scale
      // would need the inverse transpose; its normals are all +y anyway.
      for (int row = 0; row < 3; ++row) {
        float x = inst.model[0 * 4 + row], y = inst.model[1 * 4 + row],
              z = inst.model[2 * 4 + row];
        push.normalRows[row * 4 + 0] = x;
        push.normalRows[row * 4 + 1] = y;
        push.normalRows[row * 4 + 2] = z;
        push.normalRows[row * 4 + 3] = 0;
      }
      push.normalRows[3] = inst.checker;
      std::memcpy(push.color, inst.color, sizeof push.color);
      push.color[3] = inst.selected ? 2.0f : 1.0f;
      vkCmdPushConstants(b.cmd, layout,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof push, &push);
      vkCmdDraw(b.cmd, 36, 1, 0, 0);
    }
    vkCmdEndRenderPass(b.cmd);

    // Handed to the compositor's device: GENERAL, released to EXTERNAL —
    // the pair its importer acquires from.
    VkImageMemoryBarrier release{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = 0,
      .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = queueFamily,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
      .image = b.image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &release);
    vkEndCommandBuffer(b.cmd);
  }
};

extern "C" {

LFRenderer *lf_renderer_create(const char *render_node,
                               const uint64_t *modifiers, size_t modifier_count,
                               char *error, size_t error_capacity) {
  auto *r = new LFRenderer();
  VkApplicationInfo app{
    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
    .pApplicationName = "LavaForgeEngine",
    .apiVersion = VK_API_VERSION_1_2,
  };
  VkInstanceCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
    .pApplicationInfo = &app,
  };
  if (vkCreateInstance(&info, nullptr, &r->instance) != VK_SUCCESS) {
    say(error, error_capacity, "vkCreateInstance failed");
    delete r;
    return nullptr;
  }
  if (!r->pickDevice(render_node, error, error_capacity)) {
    delete r;
    return nullptr;
  }
  r->keepUsableModifiers(modifiers, modifier_count);
  if (r->modifiers.empty()) {
    say(error, error_capacity,
        "none of the compositor's %zu modifiers is one %s can render into",
        modifier_count, r->name.c_str());
    delete r;
    return nullptr;
  }
  if (!r->createDevice(error, error_capacity) ||
      !r->createPipeline(error, error_capacity)) {
    delete r;
    return nullptr;
  }
  return r;
}

void lf_renderer_destroy(LFRenderer *renderer) { delete renderer; }

int lf_renderer_allocate(LFRenderer *r, uint32_t width, uint32_t height,
                         uint32_t count, LFBufferInfo *out, char *error,
                         size_t error_capacity) {
  r->destroyBuffers();
  r->width = std::max(1u, width);
  r->height = std::max(1u, height);
  if (!r->createDepth(error, error_capacity)) return -1;
  r->buffers.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (!r->createBuffer(r->buffers[i], out[i], error, error_capacity)) {
      for (uint32_t j = 0; j < i; ++j) close(out[j].fd);
      r->destroyBuffers();
      return -1;
    }
  }
  return 0;
}

int lf_renderer_draw(LFRenderer *r, uint32_t index, const LFCamera *camera,
                     const LFInstance *instances, uint32_t count) {
  if (index >= r->buffers.size()) return -2;
  Buffer &b = r->buffers[index];
  // The caller only draws into a buffer the compositor has finished copying,
  // and that copy waited for this buffer's last frame — so this returns at
  // once. It is here for the command buffer, which is about to be reset.
  if (b.submitted) {
    vkWaitForFences(r->device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(r->device, 1, &b.fence);
  }
  vkResetCommandBuffer(b.cmd, 0);
  r->record(b, *camera, instances, count);

  VkSubmitInfo submit{
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1,
    .pCommandBuffers = &b.cmd,
    .signalSemaphoreCount = b.done ? 1u : 0u,
    .pSignalSemaphores = &b.done,
  };
  if (vkQueueSubmit(r->queue, 1, &submit, b.fence) != VK_SUCCESS) return -2;
  b.submitted = true;

  if (b.done) {
    VkSemaphoreGetFdInfoKHR get{
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
      .semaphore = b.done,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    int fd = -1;
    // Exporting a sync_file takes the payload, which leaves the semaphore
    // unsignalled and ready for the next submit.
    if (r->getSemaphoreFd(r->device, &get, &fd) == VK_SUCCESS && fd >= 0) {
      return fd;
    }
    // A signalled binary semaphore cannot be signalled again, and nothing
    // would ever wait this one down: stop using it for this buffer.
    vkWaitForFences(r->device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    vkQueueWaitIdle(r->queue);
    vkDestroySemaphore(r->device, b.done, nullptr);
    b.done = VK_NULL_HANDLE;
  }
  vkWaitForFences(r->device, 1, &b.fence, VK_TRUE, UINT64_MAX);
  return -1;
}

const char *lf_renderer_device_name(const LFRenderer *renderer) {
  return renderer->name.c_str();
}

int lf_die_with_parent(int parent, int signal) {
  prctl(PR_SET_PDEATHSIG, signal);
  // The parent may have gone before the line above: then nothing will ever
  // send the signal, and only this check notices.
  return getppid() == parent ? 1 : 0;
}

}  // extern "C"
