#pragma once
// A GPU to run water on, without a window or anything to draw. Worlds share
// it, and keep it for as long as they live.
#include <cstdint>
#include <memory>
#include <string>

struct LFCmsDevice;

namespace forge {

class Compute {
 public:
  /// `name`: the first device whose name contains it, else the best there is.
  /// Null with a reason when there is none but in software.
  static std::shared_ptr<Compute> open(const std::string& name, std::string& error);
  /// A renderer's, whose worlds make their water to be looked at. All of it is
  /// borrowed (LFRenderVulkanContext), and has to outlive this.
  struct Borrowed {
    void *physicalDevice, *device, *queue, *queueMutex, *allocator;
    uint32_t queueFamily, graphicsFamily;
    std::string name;
  };
  static std::shared_ptr<Compute> borrow(const Borrowed& from);
  /// The queue family that what it makes is drawn on, if any is.
  bool drawn() const { return drawn_; }
  uint32_t graphicsFamily() const { return graphics_; }
  ~Compute();
  Compute(const Compute&) = delete;
  Compute& operator=(const Compute&) = delete;

  std::string name() const;
  LFCmsDevice* handle() const { return device_; }

 private:
  explicit Compute(LFCmsDevice* device) : device_(device) {}
  LFCmsDevice* device_;
  bool drawn_ = false;
  uint32_t graphics_ = 0;
};

}  // namespace forge
