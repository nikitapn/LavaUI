// Tracy CPU + Vulkan GPU profiling for CLavaForgeRender.
// Inert (compiles to nothing) unless built with `LAVA_TRACY=1` (TRACY_ENABLE).
// Shares the process-wide Tracy client compiled into `CTracy` (from `canvas`).

#pragma once

#include <string>
#include <vulkan/vulkan.h>

#ifdef TRACY_ENABLE
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif
#include "tracy/Tracy.hpp"
#include "tracy/TracyVulkan.hpp"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#endif

namespace lf {

class GpuTrace {
 public:
  GpuTrace() = default;
  GpuTrace(const GpuTrace &) = delete;
  GpuTrace &operator=(const GpuTrace &) = delete;
  ~GpuTrace() { destroy(); }

  void create(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
              VkQueue queue, VkCommandPool pool, const char *calibratedSuffix,
              const std::string &name) {
#ifdef TRACY_ENABLE
    destroy();
    PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT domains = nullptr;
    PFN_vkGetCalibratedTimestampsEXT calibrated = nullptr;
    if (calibratedSuffix) {
      const std::string domainsName =
        std::string("vkGetPhysicalDeviceCalibrateableTimeDomains") + calibratedSuffix;
      const std::string timestampsName =
        std::string("vkGetCalibratedTimestamps") + calibratedSuffix;
      domains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT>(
        vkGetInstanceProcAddr(instance, domainsName.c_str()));
      calibrated = reinterpret_cast<PFN_vkGetCalibratedTimestampsEXT>(
        vkGetDeviceProcAddr(device, timestampsName.c_str()));
    }
    VkCommandBufferAllocateInfo allocInfo{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device, &allocInfo, &cmd) != VK_SUCCESS) return;
    ctx_ = tracy::CreateVkContext(physical, device, queue, cmd, domains, calibrated);
    vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (ctx_ && !name.empty()) {
      ctx_->Name(name.c_str(), static_cast<uint16_t>(name.size()));
    }
#else
    (void)instance; (void)physical; (void)device;
    (void)queue; (void)pool; (void)calibratedSuffix; (void)name;
#endif
  }

  void destroy() {
#ifdef TRACY_ENABLE
    if (ctx_) {
      tracy::DestroyVkContext(ctx_);
      ctx_ = nullptr;
    }
#endif
  }

  /// Reads back finished timestamps and resets queries. Call outside any
  /// render pass, before this frame's first GPU zone.
  void collect(VkCommandBuffer cmd) {
#ifdef TRACY_ENABLE
    if (ctx_) ctx_->Collect(cmd);
#else
    (void)cmd;
#endif
  }

#ifdef TRACY_ENABLE
  tracy::VkCtx *context() const { return ctx_; }

 private:
  tracy::VkCtx *ctx_ = nullptr;
#endif
};

}  // namespace lf

#ifdef TRACY_ENABLE
#define LF_CPU_ZONE(name) ZoneScopedN(name)
#define LF_GPU_ZONE(trace, cmd, name)                                        \
  TracyVkNamedZone((trace).context(), TracyConcat(lfGpuZone, TracyLine),     \
                   cmd, name, (trace).context() != nullptr)
#define LF_FRAME_MARK FrameMark
#else
#define LF_CPU_ZONE(name) do {} while (0)
#define LF_GPU_ZONE(trace, cmd, name) do {} while (0)
#define LF_FRAME_MARK do {} while (0)
#endif
