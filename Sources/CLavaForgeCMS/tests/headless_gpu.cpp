// The one headless Vulkan device of the test binary. Every GPU test shares
// it: a second instance with the validation layer crashes at exit, when
// the layer has already freed its state and the later instance tears down.

#include "headless_gpu.hpp"

#include <memory>
#include <cstdio>
#include <cstring>
#include <vector>

namespace cms::test {

int gValidationErrors = 0;

VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                            VkDebugUtilsMessageTypeFlagsEXT,
                                            const VkDebugUtilsMessengerCallbackDataEXT* data,
                                            void*) {
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    ++gValidationErrors;
    std::fprintf(stderr, "validation: %s\n", data->pMessage);
  }
  return VK_FALSE;
}

// Tear down Vulkan before static destruction. The driver can still have
// shader compiler threads running when the last test returns.
static std::unique_ptr<Headless> device;

void releaseHeadless() { device.reset(); }

Headless& headless() {
  if (!device) device = std::make_unique<Headless>();
  return *device;
}

} // namespace cms::test
