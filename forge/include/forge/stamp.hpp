#pragma once
// A model to press into the ground, or out of it, sampled once.
#include <algorithm>
#include <memory>
#include <span>
#include <string>

#include "forge/model.hpp"

struct LFCmsStamp;
struct LFCmsVolume;

namespace forge {

class Stamp {
 public:
  /// `resolution`: samples along its longest side. Takes seconds for a fine
  /// one, on any thread. Null with a reason.
  static std::shared_ptr<const Stamp> make(std::span<const PackedVec3> vertices, std::span<const uint32_t> triangles, int resolution, std::string& error);
  ~Stamp();
  Stamp(const Stamp&) = delete;
  Stamp& operator=(const Stamp&) = delete;

  /// What it takes up, as the model has it.
  Vec3 lo, hi;
  /// Of its longest side.
  float half() const { return std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z}) / 2; }
  LFCmsStamp* get() const { return stamp_; }

 private:
  Stamp() = default;
  LFCmsStamp* stamp_ = nullptr;
};

/// Into any volume of that ground. False when there is nothing to take back.
bool apply(LFCmsVolume* to, const Cut& cut);

}  // namespace forge
