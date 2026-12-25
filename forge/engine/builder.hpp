#pragma once
// The build tool: what the pointer would put up, take away, tie or work, and
// what a click makes of it. It only asks, and shows what it is about to ask;
// the world, here or on a server, decides.
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "forge/client/view.hpp"
#include "forge/lay.hpp"

namespace forge {

class Engine;

class Builder {
 public:
  explicit Builder(Engine& engine) : engine_(engine) {}

  /// As the app sends it (SetBuildTool in idl/forge.npidl).
  struct Tool {
    enum class Mode : uint8_t { Place, Route, Remove, Operate, Cable };
    bool active = false;
    Mode mode = Mode::Place;
    std::string kind{};
    int step = 1;
    uint8_t material = 0, rot = 0, port = 0;
    friend bool operator==(const Tool&, const Tool&) = default;
  };
  /// Another port in the middle of a drag turns the plane that is dragged in.
  void set(Tool tool);
  const Tool& tool() const { return tool_; }

  // The pointer, on a picture that is 1 by 1, from the top left.
  void hover(float x, float y);
  void down(float x, float y);
  void move(float x, float y);
  /// `moved`: so many points since it went down.
  void up(float x, float y, float moved);

  /// Before each picture.
  void frame();
  /// Something was built, by whomever.
  void changed() { stale_ = marksStale_ = true; }
  /// Another world: nothing of this one is known there.
  void reset();

  /// The last thing that was built or taken away here. What a machine was set
  /// to, its cables and its program do not come back with it.
  void undo() { goBack(undo_, redo_); }
  void redo() { goBack(redo_, undo_); }
  bool undoes() const { return !undo_.empty(); }
  bool redoes() const { return !redo_.empty(); }

  /// The place on a touchscreen that is pointed at.
  const ScreenView::Touch& touch() const { return touch_; }
  const View::Ghost* ghost() const { return tool_.active ? &ghost_ : nullptr; }
  /// What is there would be allowed.
  bool fits() const { return fits_; }
  /// The part that is pointed at, to be worked or taken away.
  std::optional<PartRef> pointed() const { return hit_ ? std::optional(hit_->part) : std::nullopt; }

 private:
  struct Terminal {
    EntityId machine;
    int side = 0;
    DVec3 at;
    friend bool operator==(const Terminal& a, const Terminal& b) { return a.machine == b.machine && a.side == b.side; }
  };
  /// Parts that come back have other numbers: here they keep one of their own.
  using Token = uint32_t;
  /// What would take something back: these parts go, and those come.
  struct Step {
    uint32_t construct = 0;
    Pose pose{};
    WorldId on = 0;
    std::vector<Token> here{};
    std::vector<std::pair<Token, Piece>> gone{};
    /// Or this.
    std::optional<Tie> tie{};
  };
  Pointing pointing() const;
  void refresh();
  void place();
  void route();
  void cable();
  void marks();
  std::optional<Terminal> terminal(const PartSpot& hit) const;
  bool tied(const Terminal& a, const Terminal& b) const;
  std::vector<Piece> piecesOf(uint32_t construct, const std::vector<uint32_t>& parts) const;
  void build(Assemble how, WorldId on);
  void goBack(std::vector<Step>& from, std::vector<Step>& to);
  Token tokenOf(PartRef part);
  void click();
  std::optional<double> height() const;

  Engine& engine_;
  Tool tool_;
  float x_ = 0.5f, y_ = 0.5f;
  bool stale_ = true, marksStale_ = true, fits_ = false, busy_ = false;
  Camera seen_;
  View::Ghost ghost_;
  std::vector<View::Ghost::Line> marks_;
  DVec3 marked_;

  std::optional<PartSpot> hit_;
  ScreenView::Touch touch_;
  std::optional<Placing> placed_;
  struct Drag {
    Placing first;
    WorldId on = 0;
    Way across = 2;
    Assemble row{};
  };
  std::optional<Drag> drag_;
  std::optional<PipeEnd> start_;
  std::optional<Assemble> pipe_;
  std::optional<Terminal> from_, over_;
  struct Lift {
    EntityId gate;
    DVec3 at;
    Vec3 up;
    double travel = 1, height = 0;
    float open = 0, asked = 0;
  };
  std::optional<Lift> lift_;
  std::vector<Step> undo_, redo_;
  std::map<Token, PartRef> named_;
  Token last_ = 0;
};

}  // namespace forge
