#pragma once
// What a scene is arranged with while no other tool is in hand: things are
// picked, put down, moved, turned and scaled by the handles on the one that is
// chosen, and all of it can be taken back.
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "forge/client/view.hpp"

namespace forge {

class Engine;

class Arranger {
 public:
  explicit Arranger(Engine& engine) : engine_(engine) {}

  /// What the app has in its list. The worlds first, by their number; a thing
  /// keeps its number for as long as it is known, also when it is taken away
  /// and brought back.
  struct Node {
    int id = -1;
    std::string name;
    std::optional<Item> item{};
  };
  std::vector<Node> nodes();
  int chosen() const { return chosen_; }
  void choose(int node);
  /// The world that is chosen, or that the chosen one is in.
  WorldId world() const;
  std::optional<Item> item(int node) const;
  int nodeOf(EntityId thing);

  enum class Kind : uint8_t { Box, Crate, Ship };
  /// Where the camera looks. Its node.
  int add(Kind kind);
  void remove(int node);
  /// Beside it.
  int duplicate(int node);
  /// Changes one as it is told, in one step with the last change of that sort
  /// to it. False when it cannot be so.
  bool change(int node, const Item& to, const char* what);

  /// Named, for a menu; empty when there is nothing.
  std::string undone() const { return undo_.empty() ? "" : undo_.back().what; }
  std::string redone() const { return redo_.empty() ? "" : redo_.back().what; }
  void undo() { goBack(undo_, redo_); }
  void redo() { goBack(redo_, undo_); }

  enum class Handles : uint8_t { Move, Turn, Scale };
  Handles handles() const { return handles_; }
  void set(Handles handles) { handles_ = handles, drag_.reset(); }

  // The pointer, on a picture that is 1 by 1, from the top left.
  void hover(float x, float y) { x_ = x, y_ = y; }
  void down(float x, float y);
  void move(float x, float y);
  void up(float x, float y, float moved);

  /// Before each picture.
  void frame();
  void reset();
  const View::Ghost* ghost() const { return ghost_.lines.empty() && ghost_.over.empty() ? nullptr : &ghost_; }

 private:
  struct Frame {
    DVec3 at;
    Vec3 axes[3];
    float size = 1;
  };
  /// 0 to 2 are along an axis or round it, 3 to 5 in the plane across it.
  static constexpr int kNone = -1;
  struct Drag {
    int node = -1, handle = kNone;
    Item was, is;
    Frame frame;
    double along = 0;
    DVec3 hit;
  };
  struct Step {
    int node = -1;
    std::optional<Item> was, is;
    std::string what;
  };
  Frame frameOf(const Item& item) const;
  int handleAt(const Frame& frame, float x, float y) const;
  std::optional<DVec3> across(const Frame& frame, int axis, float x, float y) const;
  std::optional<double> along(const Frame& frame, int axis, float x, float y) const;
  Item dragged(const Drag& drag, float x, float y) const;
  void pick(float x, float y);
  bool make(int node, const std::optional<Item>& is);
  void record(Step step);
  void goBack(std::vector<Step>& from, std::vector<Step>& to);

  Engine& engine_;
  float x_ = 0.5f, y_ = 0.5f;
  int chosen_ = -1, last_ = 1000;
  Handles handles_ = Handles::Move;
  std::map<int, EntityId> things_;
  std::map<EntityId, int> numbers_;
  std::optional<Drag> drag_;
  std::vector<Step> undo_, redo_;
  /// The last step may still grow by more of the same.
  bool open_ = false;
  View::Ghost ghost_;
};

}  // namespace forge
