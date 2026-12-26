#pragma once
// Where a part goes when somebody points somewhere: with a port to one that is
// open, against what is built, or on the ground. The same for a player who
// looks at a ghost of it, a brush and the agent; whether it may be built is
// for the world to say, which is asked with `Placing::build` as it is.
#include <optional>

#include "forge/simulation.hpp"

namespace forge {

struct Pointing {
  DVec3 from;
  /// Of any length.
  Vec3 ray;
  WorldId on = 0;
  /// How far off it is pointed at anything, m.
  double reach = 250;
};

struct Wish {
  std::string kind;
  /// Against a port it only says how far round the pipe it is turned.
  uint8_t rot = 0;
  /// Which of its ports it is to be joined by, if that one fits.
  uint8_t port = 0;
  /// On the ground it keeps to every so many cells.
  int step = 1;
  uint8_t material = 0;
};

struct Placing {
  enum class By : uint8_t { Port, Part, Ground };
  Build build;
  By by = By::Ground;
  /// What it was put to, and the side of that which was pointed at.
  PartRef to{};
  /// The grid it is on, also one that is still to be begun.
  Grid grid{};
  /// There is room for it as far as is known here.
  bool fits = true;
  Way side = 2;
  /// The very place.
  DVec3 at{};
};

/// None when it is pointed at nothing, or there is no such kind.
std::optional<Placing> snap(const Shown& world, const Pointing& at, const Wish& wish);

/// The part a ray meets first, m off, as far as it is long.
struct PartSpot {
  PartRef part;
  std::string kind;
  float far = 0;
};
std::optional<PartSpot> partAt(const Shown& world, DVec3 from, Vec3 ray, WorldId on);

/// The point of a touchscreen that a ray meets, m off. What stands before it
/// is not looked for.
struct ScreenSpot {
  EntityId machine;
  float x = 0, y = 0;
  float far = 0;
};
/// The sheet on a survey board. Null for anything else.
const MapSheet* sheetOf(const Shown& world, EntityId board);
/// The middle of its paper, and the way that faces.
std::optional<std::pair<DVec3, Vec3>> paperOf(const Shown& world, EntityId board);
/// Of a survey board as well, in points of a MapFace.
std::optional<ScreenSpot> screenAt(const Shown& world, DVec3 from, Vec3 ray, WorldId on);

}  // namespace forge
