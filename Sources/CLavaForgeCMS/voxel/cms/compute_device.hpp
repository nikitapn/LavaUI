#pragma once

// A Vulkan instance and device with one compute queue, for offline tools
// and tests that run CMS kernels without a renderer. The editor passes its
// own device in a ComputeContext instead.

#include "voxel/cms/compute_context.hpp"

#include <string>

namespace cms {

class HeadlessDevice {
public:
  struct Options {
    // Enable VK_LAYER_KHRONOS_validation when it is installed. Errors are
    // counted and printed to stderr.
    bool validation = false;
    // Pick the first device whose name contains this, else prefer a
    // discrete GPU, then an integrated one, then anything with compute.
    std::string name;
  };
  explicit HeadlessDevice(const Options& options);
  HeadlessDevice() : HeadlessDevice(Options{}) {}
  ~HeadlessDevice();
  HeadlessDevice(const HeadlessDevice&) = delete;
  HeadlessDevice& operator=(const HeadlessDevice&) = delete;

  bool ok() const { return context_.device != VK_NULL_HANDLE; }
  const ComputeContext& context() const { return context_; }
  const std::string& name() const { return name_; }
  int validationErrors() const { return errors_; }

private:
  VkInstance instance_ = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
  ComputeContext context_;
  std::string name_;
  int errors_ = 0;
};

} // namespace cms
