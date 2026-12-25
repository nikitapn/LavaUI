#pragma once
// The brush that worlds are shaped with: it digs, fills, paints, pours water
// and sets springs where the pointer is. Only in a world that runs here.
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <vector>

#include "forge/client/view.hpp"
#include "forge/stamp.hpp"

namespace forge {

class Engine;

class Brush {
 public:
  explicit Brush(Engine& engine) : engine_(engine) {}

  /// As the app sends it (SetSculptBrush in idl/forge.npidl).
  struct Tool {
    enum class Op : uint8_t { Carve, Add, Paint, Water, Spring };
    bool active = false;
    Op op = Op::Carve;
    Cut::Shape shape = Cut::Shape::Ball;
    float radius = 3;
    uint8_t material = 0;
    float yaw = 0, pitch = 0, roll = 0;  ///< degrees
    /// So far from the eye along the pointer, rather than on the ground and
    /// upright there.
    bool free = false;
    float distance = 20;
    /// Over the ground, or in it.
    float offset = 0;
  };
  void set(Tool tool);
  const Tool& tool() const { return tool_; }

  // The pointer, on a picture that is 1 by 1, from the top left.
  void hover(float x, float y) { x_ = x, y_ = y; }
  void down(float x, float y);
  /// Another stroke as soon as it is far enough from the last one. Springs and
  /// stamps are set down once a click.
  void move(float x, float y);
  void up() { last_.reset(); }
  /// Takes back the last stroke in the world that the camera is in.
  void undo();

  /// Samples a model on a thread. `then` hears how, and half of how large the
  /// model is. One asked for later is waited for instead.
  using Loaded = std::function<void(const std::string& error, float half)>;
  void load(const std::filesystem::path& model, int resolution, Loaded then);

  /// Before each picture.
  void frame();
  void reset();
  /// The brush and the springs, as lines.
  const View::Ghost* ghost() const { return tool_.active ? &ghost_ : nullptr; }

  // MARK: Springs, of the world that the camera is in
  struct Spring {
    EntityId id;
    SpringSpec is;
  };
  std::vector<Spring> springs() const;
  /// By their place in that list; -1 for none.
  int chosen() const;
  void choose(int spring);
  /// Of the chosen one, and of those to come, m3/s.
  void setFlow(float flow);
  void remove(int spring);
  void focus(int spring);

 private:
  std::optional<DVec3> spot() const;
  Quat turn(DVec3 at) const;
  void stroke(DVec3 at);
  void lines();
  float shown(const SpringSpec& spring) const;

  Engine& engine_;
  Tool tool_;
  float x_ = 0.5f, y_ = 0.5f, flow_ = 2;
  std::optional<DVec3> last_;
  EntityId chosen_;
  View::Ghost ghost_;
  std::shared_ptr<const Stamp> stamp_;
  struct Baked {
    std::shared_ptr<const Stamp> stamp;
    std::string error;
  };
  std::future<Baked> baking_;
  Loaded loaded_;
  std::optional<std::tuple<std::filesystem::path, int, Loaded>> next_;
};

}  // namespace forge
