#pragma once
// The water as it is looked at: the flood's surface as it was made on the same
// GPU, the lakes' levels as a map, and the rivers near the eye.
#include <future>

#include "forge/client/camera.hpp"
#include "forge/simulation.hpp"
#include "forge/water_look.hpp"
#include "lava_forge_render.h"

namespace forge {

class WaterView {
 public:
  WaterView(LFRenderer* renderer, WorldId on) : renderer_(renderer), on_(on) {}
  ~WaterView();
  WaterView(const WaterView&) = delete;
  WaterView& operator=(const WaterView&) = delete;

  /// Once a frame, between two ticks. `now`: seconds of the world.
  void advance(Shown& world, DVec3 eye, double now);
  /// Nothing when there is no water to draw. Its colour is over the ground,
  /// so the ground has to be told of it.
  std::optional<LFOcean> draw(const Shown& world, DVec3 eye, double now) const;
  bool settled() const { return !job_.valid(); }

 private:
  struct Triangles {
    std::vector<LFCmsVertex> vertices;
    std::vector<uint32_t> indices;
  };
  struct Rivers {
    std::optional<Triangles> still;
    Triangles waves;
  };
  uint32_t upload(const LFCmsVertex* vertices, uint32_t count, const uint32_t* indices, uint32_t corners);
  void replace(uint32_t& mesh, uint32_t by);
  void showFlood(FloodLook& look);
  void showLakes(LFCmsWater* lakes, double now);
  void showRivers(const WaterLook& look, DVec3 eye);

  LFRenderer* renderer_;
  WorldId on_;
  bool any_ = false;
  uint32_t flood_ = 0;
  int32_t grid_ = -1;
  LFCmsFloodGrid gridOf_{};

  uint64_t lakesAt_ = 0;
  int32_t map_ = -1;
  uint32_t cells_ = 0, layers_ = 0, lakes_ = 0;
  double since_ = 0;
  float seconds_ = 0;

  uint64_t riversAt_ = 0, wavesAt_ = 0;
  uint32_t rivers_ = 0, waves_ = 0;
  DVec3 riversFrom_;
  std::future<Rivers> job_;
};

}  // namespace forge
