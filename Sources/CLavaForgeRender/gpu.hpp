// The GPU the renderer draws on: instance, device, queue and allocator,
// what the device can do, and memory. Everything else in the renderer is
// built on it and destroyed before it (Gpu::~Gpu runs after
// LFRenderer's own teardown).

#pragma once

#include <mutex>

// Included by renderer_internal.hpp after the shared types.

namespace lf {

struct Gpu {
  Gpu() = default;
  Gpu(const Gpu &) = delete;
  Gpu &operator=(const Gpu &) = delete;
  ~Gpu();

  VkInstance instance = VK_NULL_HANDLE;
  /// Set when LAVA_FORGE_VK_VALIDATION asked for the validation layer.
  VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VmaAllocator allocator = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  VkQueue queue = VK_NULL_HANDLE;
  // Dedicated compute queue for CMS background work (meshing and volumetric
  // water) when the device exposes a compute-only family or a second queue, so
  // heavy compute submissions do not contend with the renderer's graphics
  // queue or queueMutex. Falls back to `queue` on single-queue devices.
  uint32_t computeQueueFamily = 0;
  VkQueue computeQueue = VK_NULL_HANDLE;
  // Serialise host access to each queue. Whole-device idle waits lock both.
  mutable std::mutex queueMutex;
  mutable std::mutex computeQueueMutex;
  VkResult submitQueue(uint32_t count, const VkSubmitInfo* info, VkFence fence) const {
    std::lock_guard lock(queueMutex);
    return vkQueueSubmit(queue, count, info, fence);
  }
  VkResult waitForQueue() const {
    std::lock_guard lock(queueMutex);
    return vkQueueWaitIdle(queue);
  }
  VkResult waitForDevice() const {
    std::scoped_lock lock(queueMutex, computeQueueMutex);
    return vkDeviceWaitIdle(device);
  }
  VkCommandPool pool = VK_NULL_HANDLE;
  /// The device's name, for the log.
  std::string name;
  /// The scene pass's samples (`lf_renderer_set_samples`), and what there is
  /// to choose from.
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  VkSampleCountFlags sampleCounts = VK_SAMPLE_COUNT_1_BIT;
  /// The most of those up to `wanted`, and never over 8.
  VkSampleCountFlagBits samplesUpTo(uint32_t wanted) const {
    for (const VkSampleCountFlagBits n : {VK_SAMPLE_COUNT_8_BIT, VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT})
      if (uint32_t(n) <= wanted && (sampleCounts & n)) return n;
    return VK_SAMPLE_COUNT_1_BIT;
  }

  // Exporting buffers and fences to the compositor.
  PFN_vkGetMemoryFdKHR getMemoryFd = nullptr;
  PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
  PFN_vkGetImageDrmFormatModifierPropertiesEXT getModifier = nullptr;

  // Hardware ray tracing (VK_KHR_ray_query + VK_KHR_acceleration_structure).
  bool hasRayQuery = false;
  VkDeviceSize scratchAlign = 256;
  PFN_vkCreateAccelerationStructureKHR createAS = nullptr;
  PFN_vkDestroyAccelerationStructureKHR destroyAS = nullptr;
  PFN_vkGetAccelerationStructureBuildSizesKHR getASBuildSizes = nullptr;
  PFN_vkCmdBuildAccelerationStructuresKHR cmdBuildAS = nullptr;
  PFN_vkGetAccelerationStructureDeviceAddressKHR getASAddress = nullptr;

  // Optional features.
  /// Whether an indirect draw may start past instance 0. Without it each
  /// mesh is drawn directly instead, with the same arguments.
  bool indirectFirstInstance = false;
  /// The gizmos' lines at 2.5 px rather than 1.
  bool wideLines = false;
  /// `fillModeNonSolid`: without it there is no wireframe.
  bool lineFill = false;
  /// `sampleRateShading`: per-sample shading on MSAA glass silhouettes.
  bool sampleRateShading = false;
  /// `tessellationShader`: hardware tessellation for static lake waves.
  bool hasTessellation = false;
  uint32_t maxTessellationLevel = 1;
  VkShaderStageFlags pushStageFlags() const {
    return VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
           (hasTessellation
              ? (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT |
                 VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
              : 0u);
  }
  /// A sync_file can be exported per frame for the compositor to wait on.
  bool canExportFence = false;
  /// Max anisotropic filtering level for mipmapped textures (1 if unsupported).
  float maxAnisotropy = 1.0f;
  /// Max bindless sampled-image descriptors supported per stage/set.
  uint32_t maxBindlessTextures = 0;
  /// Extension suffix ("KHR" or "EXT") for calibrated GPU timestamps, or null.
  const char *calibratedTimestampsSuffix = nullptr;
  /// Tracy Vulkan GPU trace context (inert unless TRACY_ENABLE is defined).
  GpuTrace trace;

  /// The physical device behind `node` (a render or primary node), and
  /// the sample count it allows.
  bool pickDevice(const char *node, char *error, size_t cap);
  /// The device, queue, pool and allocator, with ray tracing where the
  /// device has it.
  bool createDevice(bool rayTracing, char *error, size_t cap);

  // Memory.
  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted,
                      VkMemoryPropertyFlags forbidden = 0) const;
  bool allocate(Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage,
                VkMemoryPropertyFlags properties);
  void release(Allocation &a);
  /// Host memory the CPU writes each frame and the GPU reads once.
  bool allocateShared(Allocation &out, VkDeviceSize size,
                      VkBufferUsageFlags usage);
  /// Copies `bytes` into a new device-local buffer through a staging one,
  /// and waits: a mesh is uploaded once, between frames.
  bool upload(Allocation &out, const void *bytes, VkDeviceSize size,
              VkBufferUsageFlags usage);
  /// `upload` without the submit: records the copy into `cmd` and hands back
  /// the staging buffer, which the caller frees once `cmd` has run.
  bool stage(Allocation &out, Allocation &staging, const void *bytes,
             VkDeviceSize size, VkBufferUsageFlags usage, VkCommandBuffer cmd);
  /// For acceleration-structure inputs.
  VkDeviceAddress bufferAddress(VkBuffer buf) const;

  /// Points a combined image sampler at `view`, in SHADER_READ_ONLY.
  void writeSampler(VkDescriptorSet set, uint32_t binding, VkSampler sampler,
                    VkImageView view) const;
};

}  // namespace lf
