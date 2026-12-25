#pragma once
// What a scene is arranged with while no other tool is in hand: things are
// picked, put down, moved, turned and scaled by the handles on the one that is
// chosen, and all of it can be taken back.
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "forge/client/view.hpp"

namespace forge {

class Engine;

/// A scene that was put away, in a folder of its own that goes with it.
struct Shelf {
  std::filesystem::path folder;
  explicit Shelf(std::filesystem::path at) : folder(std::move(at)) {}
  ~Shelf();
  Shelf(const Shelf&) = delete;
  Shelf& operator=(const Shelf&) = delete;
};

/// Where one is that hangs on what was here and is there now.
inline Item hung(const Item& is, const Item& was, const Item& to) {
  const Vec3 k{to.sides.x / was.sides.x, to.sides.y / was.sides.y, to.sides.z / was.sides.z};
  const Quat back = was.pose.turn.inverse();
  const Vec3 at = back.turn(Vec3(is.pose.at - was.pose.at));
  Item out = is;
  out.pose = {to.pose.at + DVec3(to.pose.turn.turn({at.x * k.x, at.y * k.y, at.z * k.z})), normalized(to.pose.turn * back * is.pose.turn)};
  // What is turned aside in there is stretched along its own sides.
  if (is.is != Item::Is::Ship && is.is != Item::Is::Light && is.is != Item::Is::Camera) out.sides = {is.sides.x * k.x, is.sides.y * k.y, is.sides.z * k.z};
  return out;
}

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
    /// The node that it hangs on.
    int parent = -1;
  };
  std::vector<Node> nodes();
  bool scripted() const;
  int chosen() const { return chosen_; }
  void choose(int node);
  /// The world that is chosen, or that the chosen one is in.
  WorldId world() const;
  std::optional<Item> item(int node) const;
  int nodeOf(EntityId thing);
  EntityId thing(int node) const { const auto it = things_.find(node); return it == things_.end() ? EntityId{} : it->second; }

  /// Where the camera looks, on a node or on none. Its node.
  int add(Item::Is is, int on = -1);
  /// With what hangs on it, as what follows.
  void remove(int node);
  /// All of a .glb, in a group of its name. Throws what is wrong with it.
  int import(const std::filesystem::path& file, std::vector<std::string>& skipped);
  /// Beside it.
  int duplicate(int node);
  /// Changes one as it is told, in one step with the last change of that sort
  /// to it. False when it cannot be so.
  bool change(int node, const Item& to, const char* what);
  void pull(int world, float gravity);
  /// The brush did that to a spring. `more`: of the same, with the last step.
  void sprung(WorldId on, DVec3 at, std::optional<float> was, std::optional<float> is, bool more);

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
  /// The scene is another one now, made from what is in there.
  void remade(std::shared_ptr<Shelf> before, const std::string& what) { undo_.push_back({{}, what, std::move(before)}), redo_.clear(); }
  /// Steps that are all that there was outlive the scene that they were made
  /// in; what was done to things between them does not, as those have other ids
  /// then.
  struct Kept;
  std::shared_ptr<Kept> kept() const;
  void restore(const Kept& kept);
  void forget() { undo_.clear(), redo_.clear(); }
  const View::Ghost* ghost() const { return ghost_.lines.empty() && ghost_.over.empty() ? nullptr : &ghost_; }

 private:
  struct Frame {
    DVec3 at;
    Vec3 axes[3];
    float size = 1;
  };
  /// 0 to 2 are along an axis or round it, 3 to 5 in the plane across it.
  static constexpr int kNone = -1;
  /// The first is what somebody took, the others hang on it.
  struct One {
    int node = -1;
    std::optional<Item> was, is;
  };
  struct Drag {
    int node = -1, handle = kNone;
    Item was, is;
    Frame frame;
    double along = 0;
    DVec3 hit;
    std::vector<One> with{};
  };
  struct Step {
    std::vector<One> of;
    std::string what;
    /// Or all that there was.
    std::shared_ptr<Shelf> scene{};
    /// Or how hard a world pulls.
    struct Pull {
      int world;
      float was, is;
    };
    std::optional<Pull> pull{};
    /// Or a spring, by where it is: how much comes out of it, or that it is
    /// not there.
    struct Spring {
      WorldId on;
      DVec3 at;
      std::optional<float> was, is;
    };
    std::optional<Spring> spring{};
  };
  Frame frameOf(const Item& item) const;
  std::pair<Vec3, Vec3> boundsOf(const Item& item, int node = -1);
  int handleAt(const Frame& frame, float x, float y) const;
  std::optional<DVec3> across(const Frame& frame, int axis, float x, float y) const;
  std::optional<double> along(const Frame& frame, int axis, float x, float y) const;
  Item dragged(const Drag& drag, float x, float y) const;
  void pick(float x, float y);
  void mark(const Item& item, Vec3 color, int node = -1);
  bool make(int node, const std::optional<Item>& is);
  /// All of them, or none.
  bool make(const std::vector<One>& all);
  /// One, and what hangs on it after it.
  std::vector<int> family(int node);
  std::vector<One> carried(int node, const Item& to);
  void record(Step step);
  void goBack(std::vector<Step>& from, std::vector<Step>& to);

  Engine& engine_;
  float x_ = 0.5f, y_ = 0.5f;
  int chosen_ = -1, last_ = 1000;
  Handles handles_ = Handles::Move;
  std::map<int, EntityId> things_;
  std::map<EntityId, int> numbers_;
  /// By all that they ever were: a thing that is changed is another one.
  std::map<EntityId, int> once_;
  std::optional<Drag> drag_;
  std::vector<Step> undo_, redo_;
  /// The last step may still grow by more of the same.
  bool open_ = false;
  View::Ghost ghost_;
};

}  // namespace forge
