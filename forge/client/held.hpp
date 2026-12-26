#pragma once
// What the one who looks has in their hands: a compass with a radio receiver,
// or a map on a clipboard (docs/forge-navigation.md).
#include <array>
#include <filesystem>
#include <string>
#include <vector>

#include "forge/client/camera.hpp"
#include "forge/client/screen_view.hpp"
#include "lava_forge_render.h"

namespace forge {

/// As it is at the moment. The engine moves it (Engine::carry).
struct Held {
  using What = InHand;
  What what = What::None;
  /// 0 while it is in the pocket, 1 in the hand; and of the map, 1 when it is
  /// held up to be drawn on.
  float out = 0, up = 0;
  /// How far it swings behind, m.
  Vec3 sway{};
  /// How far the card and the radio needle have turned, radians, to the left.
  float card = 0, radial = 0;
  /// The beacon it is tuned to, and which of how many that is.
  std::optional<Station> station{};
  size_t which = 0, of = 0;
  /// The sheet, and the hand that draws there.
  WorldId on = 0;
  uint32_t sheet = 0;
  ScreenView::Touch touch{};
};

class HeldView {
 public:
  /// Without its models there is nothing to see, with a reason.
  bool open(LFRenderer* renderer, const std::filesystem::path& models, std::string& error);
  void close(LFRenderer* renderer);
  void draw(const Held& held, const Shown& world, const Camera& from, ScreenView& screens, std::vector<LFInstance>& into) const;

  /// In somebody else's hands, `at` them from the eye, its face towards +Z. How
  /// far the card has turned, radians; what it says is theirs to know.
  void carried(InHand what, const Pose& at, float card, ScreenView& screens, std::vector<LFInstance>& into) const;

  /// So far before the eyes the paper is when it is held up, m, and how wide
  /// that is.
  static float reach(float fovY, float aspect);
  static constexpr float kPaper = 0.32f;

 private:
  struct Piece {
    std::string name;
    Vec3 at, color;
    float metallic, roughness;
    uint32_t mesh;
  };
  bool read(LFRenderer* renderer, const std::filesystem::path& file, std::vector<Piece>& into, std::string& error);
  std::vector<Piece> receiver_, clipboard_;
  uint32_t dial_ = 0, display_ = 0, paper_ = 0;
};

}  // namespace forge
