#pragma once
// The terrain as it is looked at: a volume of its own beside the one that is
// solid, cut finer where the eye is, and dug by the same cuts in the same
// order. Meshed on threads and swapped in whole, so nobody sees half a change.
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "forge/client/camera.hpp"
#include "forge/simulation.hpp"
#include "lava_forge_cms.h"
#include "lava_forge_render.h"

namespace forge {

class GroundView {
 public:
  /// Of the world as it is now. Null with a reason, or without one when it
  /// has no ground.
  static std::unique_ptr<GroundView> make(LFRenderer* renderer, const Shown& world, WorldId on, DVec3 eye, float focal, std::string& error);
  ~GroundView();
  GroundView(const GroundView&) = delete;
  GroundView& operator=(const GroundView&) = delete;

  /// False when it has to be made again: one was taken back that was dug
  /// before anybody looked.
  bool cut(const Cut& cut);
  /// All the ore that is to be seen.
  void show(std::span<const Vein> veins);
  /// Once a frame: takes in what is meshed, a part of it, and asks for what
  /// the eye needs next. `focal` in pixels.
  void advance(DVec3 eye, float focal);
  /// How many pixels its surface may be off. Never finer than some detail for
  /// how far off it is, whatever is asked for (kFinest).
  void coarse(float pixels) { error_ = std::clamp(pixels, 16.0f, 64.0f), quiet_ = 0; }
  static constexpr float kError = 32;
  /// Lines round the blocks it is cut into, by why they are as fine as they
  /// are, and round what the field keeps.
  void mark(bool bricks, bool octree);
  void marks(DVec3 eye, std::vector<LFOverlayVertex>& into) const;
  /// Of what was meshed last.
  const LFCmsStats& stats() const { return stats_; }
  /// `sea`: how high the water its frame is for stands (LFOcean).
  void draw(DVec3 eye, std::optional<double> sea, std::vector<LFInstance>& into) const;

  double radius() const { return lf_cms_planet_radius(volume_); }
  uint32_t chunks() const { return uint32_t(chunks_.size()); }
  /// Nothing newer is on its way to what is drawn.
  bool settled() const { return quiet_ > 1; }

 private:
  struct Chunk {
    uint32_t mesh = 0;
    Vec3 origin;
  };
  struct Staging {
    std::vector<uint32_t> ids;
    size_t next = 0;
    std::map<uint32_t, Chunk> made;
  };
  GroundView(LFRenderer* renderer) : renderer_(renderer), volume_(lf_cms_create()) {}
  float detail(DVec3 eye, float focal) const;
  void inspect();
  void upload();
  void drop(Staging& staging);

  LFRenderer* renderer_;
  LFCmsVolume* volume_;
  std::shared_ptr<const LFCmsPlanet> planet_;
  std::filesystem::path edits_;
  float extent_ = 0, error_ = kError;
  bool airless_ = false;
  uint32_t material_ = 0;
  std::map<uint32_t, Chunk> chunks_;
  Staging staging_;
  bool bricks_ = false, octree_ = false, marked_ = true;
  std::vector<LFOverlayVertex> marks_;
  LFCmsStats stats_{};
  /// Frames in which nothing came and nothing was missing.
  int quiet_ = 0;
  DVec3 quietAt_;
  /// Whether the last cut is one that no undo takes back.
  bool kept_ = false;
};

}  // namespace forge
