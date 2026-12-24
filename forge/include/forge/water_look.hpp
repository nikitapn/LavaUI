#pragma once
// What a world's water looks like, for a picture made in the same process on
// the GPU it runs on. Handles of the terrain library: nothing of this is sent.
#include <cstdint>
#include <memory>
#include <vector>

#include "lava_forge_cms.h"

namespace forge {

/// The surface of the flood after one of its steps: a buffer to draw from, or
/// where it runs without one, its bytes.
struct FloodLook {
  LFCmsFloodDraw draw{};
  bool indirect = false;
  LFCmsFloodGrid grid{};
  std::vector<uint8_t> texels;
  std::vector<LFCmsVertex> vertices;
  std::vector<uint32_t> indices;

  FloodLook() = default;
  FloodLook(const FloodLook&) = delete;
  FloodLook& operator=(const FloodLook&) = delete;
  ~FloodLook() {
    if (draw.owner) lf_cms_flood_release_draw(draw.owner);
  }
};

/// To be read between two ticks on the simulation's thread, but for the
/// meshes of the rivers, which another may make: one at a time, and done
/// before the simulation goes. The numbers go up with what they are of.
struct WaterLook {
  /// The newest there is, until it is taken: whoever draws it moves it out.
  std::unique_ptr<FloodLook>* flood = nullptr;
  /// To be trimmed (lf_cms_water_trim) once it is uploaded.
  LFCmsWater* lakes = nullptr;
  uint64_t lakesAt = 0;
  LFCmsRivers* rivers = nullptr;
  uint64_t riversAt = 0, wavesAt = 0;
};

}  // namespace forge
