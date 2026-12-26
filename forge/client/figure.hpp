#pragma once
// Somebody who walks: person.glb, whose limbs hang on joints, and how those
// turn by what the world says of the one it stands for.
#include <array>
#include <filesystem>
#include <string>
#include <vector>

#include "forge/client/camera.hpp"
#include "forge/model.hpp"
#include "lava_forge_render.h"

namespace forge {

/// What is seen in their hand: nothing while both have to do something else.
InHand out(const PlayerState& who);

/// How far through their steps somebody is. Nobody else knows of it: it comes
/// from how they moved.
struct Stride {
  /// Where they face, which is not where they look.
  Vec3 facing{0, 0, 1};
  /// How far through a swing of both legs, radians, and how wide it is.
  float phase = 0, wide = 0;
  /// How much the arms are at what they hold, how much of a swimmer they are,
  /// how much that one strokes rather than treads water: 0 to 1.
  float holding = 0, swims = 0, strokes = 0;
  /// How far the right arm is up with something small, and the left with it: a
  /// receiver takes one hand, a map both.
  float shows = 0, both = 0;
  /// Forward, radians.
  float lean = 0;

  static Stride of(const PlayerState& who);
  void step(const PlayerState& who, float seconds);
  friend Stride between(const Stride& a, const Stride& b, float t);
};

class Figure {
 public:
  /// False with a reason. `close` before the renderer goes.
  bool open(LFRenderer* renderer, const std::filesystem::path& model, std::string& error);
  void close(LFRenderer* renderer);
  /// `shirt`: instead of its own colour.
  /// Gives back where the right hand is, and the left, from the eye.
  std::array<Vec3, 2> draw(const PlayerState& who, const Stride& stride, DVec3 feet, const Vec3* shirt, DVec3 eye, std::vector<LFInstance>& into) const;

 private:
  enum class Joint : uint8_t { None, Leg, Shin, Arm, Forearm };
  struct Limb {
    int parent = -1;
    Mat4 at{};
    Joint joint = Joint::None;
    bool right = false, shirt = false;
    uint32_t mesh = 0;
    Vec3 color{1, 1, 1};
    float metallic = 0, roughness = 0.8f;
  };
  std::vector<Limb> limbs_;
};

}  // namespace forge
