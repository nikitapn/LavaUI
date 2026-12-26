#pragma once
// Touchscreens as they are drawn: each that is near has a picture of its own,
// which is made again when what it shows changes.
#include <map>
#include <optional>
#include <string>

#include "forge/simulation.hpp"
#include "lava_forge_render.h"

namespace forge {

class ScreenView {
 public:
  explicit ScreenView(LFRenderer* renderer) : renderer_(renderer) {}
  ~ScreenView() { clear(); }
  ScreenView(const ScreenView&) = delete;
  ScreenView& operator=(const ScreenView&) = delete;

  /// What somebody does at one of them.
  struct Touch {
    EntityId screen;
    float x = 0, y = 0;
    /// They work it, and see where they are; and press there.
    bool cursor = false, down = false;
    /// What they draw with, at a survey board.
    std::optional<MapHand> hand{};
    friend bool operator==(const Touch&, const Touch&) = default;
  };
  /// A material with its picture, as it is now. 0 when there can be none, or
  /// too many are near.
  uint32_t material(const Shown& world, EntityId screen, float level, const Touch& touch);
  /// It shows something else than it did.
  void changed(EntityId screen);
  /// Somebody drew on a map.
  void drawn();
  /// After each frame: what was not asked for in a while goes.
  void rest();
  void forget(EntityId screen);
  void clear();

 private:
  struct Panel {
    int32_t surface = -1;
    uint32_t material = 0, unseen = 0;
    bool stale = true, powered = false, board = false;
    Touch touch;
  };
  bool open(Panel& panel);
  void close(Panel& panel);
  void draw(const Panel& panel, const ScreenState& state);
  void show(const Panel& panel, const struct Sheet& on);
  LFRenderer* renderer_;
  std::map<EntityId, Panel> panels_;
  /// There is nothing to draw them with here.
  bool never_ = false;
};

}  // namespace forge
