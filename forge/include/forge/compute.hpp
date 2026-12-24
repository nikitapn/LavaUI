#pragma once
// A GPU to run water on, without a window or anything to draw. Worlds share
// it, and keep it for as long as they live.
#include <memory>
#include <string>

struct LFCmsDevice;

namespace forge {

class Compute {
 public:
  /// `name`: the first device whose name contains it, else the best there is.
  /// Null with a reason when there is none but in software.
  static std::shared_ptr<Compute> open(const std::string& name, std::string& error);
  ~Compute();
  Compute(const Compute&) = delete;
  Compute& operator=(const Compute&) = delete;

  std::string name() const;
  LFCmsDevice* handle() const { return device_; }

 private:
  explicit Compute(LFCmsDevice* device) : device_(device) {}
  LFCmsDevice* device_;
};

}  // namespace forge
