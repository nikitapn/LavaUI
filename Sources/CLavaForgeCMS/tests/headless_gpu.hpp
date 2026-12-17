#pragma once

// The headless Vulkan device the GPU tests share (headless_gpu.cpp). The
// validation layer is enabled when installed, and every error it reports
// counts in gValidationErrors and is printed.

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include <vulkan/vulkan.h>

#include "voxel/cms/gpu_buffer.hpp"

namespace cms::test {

extern int gValidationErrors;

VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                            VkDebugUtilsMessageTypeFlagsEXT,
                                            const VkDebugUtilsMessengerCallbackDataEXT* data, void*);

struct Headless {
  VkInstance instance = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  ComputeContext ctx;
  bool ok = false;

  Headless() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_4;

    u32 nLayers = 0;
    vkEnumerateInstanceLayerProperties(&nLayers, nullptr);
    std::vector<VkLayerProperties> layers(nLayers);
    vkEnumerateInstanceLayerProperties(&nLayers, layers.data());
    bool validation = false;
    for (const auto& l : layers)
      validation |= std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    const char* ext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;

    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    if (validation) {
      ii.enabledLayerCount = 1;
      ii.ppEnabledLayerNames = &layer;
      ii.enabledExtensionCount = 1;
      ii.ppEnabledExtensionNames = &ext;
    }
    if (vkCreateInstance(&ii, nullptr, &instance) != VK_SUCCESS) return;
    if (validation) {
      auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
      VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
      mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT
                         | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
      mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
                     | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
      mi.pfnUserCallback = onValidation;
      if (create) create(instance, &mi, nullptr, &messenger);
    }

    u32 nDev = 0;
    vkEnumeratePhysicalDevices(instance, &nDev, nullptr);
    std::vector<VkPhysicalDevice> devs(nDev);
    vkEnumeratePhysicalDevices(instance, &nDev, devs.data());
    int best = -1;
    u32 family = 0;
    for (int i = 0; i < int(nDev); ++i) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(devs[size_t(i)], &p);
      u32 nq = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devs[size_t(i)], &nq, nullptr);
      std::vector<VkQueueFamilyProperties> qs(nq);
      vkGetPhysicalDeviceQueueFamilyProperties(devs[size_t(i)], &nq, qs.data());
      for (u32 q = 0; q < nq; ++q) {
        if (!(qs[q].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
        // Prefer a real GPU over a software rasteriser.
        if (best < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                     || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
          best = i;
          family = q;
        }
        break;
      }
    }
    if (best < 0) return;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    ctx.physical = devs[size_t(best)];
    VkPhysicalDeviceFeatures features{};
    features.shaderInt64 = VK_TRUE;
    di.pEnabledFeatures = &features;
    if (vkCreateDevice(ctx.physical, &di, nullptr, &ctx.device) != VK_SUCCESS) return;
    vkGetDeviceQueue(ctx.device, family, 0, &ctx.queue);
    ctx.queueFamily = family;
    ctx.allocator = createAllocator(instance, ctx.physical, ctx.device, VK_API_VERSION_1_4);
    ok = ctx.allocator != VK_NULL_HANDLE;
  }

  ~Headless() {
    if (ctx.allocator) vmaDestroyAllocator(ctx.allocator);
    if (ctx.device) vkDestroyDevice(ctx.device, nullptr);
    if (messenger) {
      auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
      if (destroy) destroy(instance, messenger, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
  }
};

Headless& headless();
void releaseHeadless();

} // namespace cms::test

#define REQUIRE_GPU()                                         \
  if (!::cms::test::headless().ok) GTEST_SKIP() << "no Vulkan compute device"
