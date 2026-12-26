#pragma once
// Radio beacons: from which side of one somebody is, and how well it is heard
// there (docs/forge-navigation.md). Worked out from places and the ground alone.
#include <functional>
#include <optional>
#include <string>

#include "forge/math.hpp"
#include "forge/parts.hpp"

namespace forge {

/// So far off one is heard at best, m, and the least that a receiver can use.
constexpr double kRadioReach = 8000, kRadioLeast = 0.05;

struct Beacon {
  PartRef part{};
  DVec3 top;         ///< of its mast
  std::string call;  ///< three letters
  bool sends = false;
  friend bool operator==(const Beacon&, const Beacon&) = default;
};

/// East and north there. `radius` 0 is flat ground, where north is -Z; else the
/// north pole is at +Y.
struct Compass {
  DVec3 east, north;
  static Compass at(DVec3 place, double radius);
  /// 0 for north, 90 for east, up to 360.
  double degrees(DVec3 way) const;
};
/// From one place to another along the ground, as somebody at the first sees it.
/// A beacon's is from itself to who hears it.
double bearing(DVec3 from, DVec3 to, double radius);

/// 0 to 1. `ground`: where the ground is along a line, as Shown::groundAlong.
/// What stands between weakens it by how far it reaches over the straight line:
/// a ridge, or the planet itself, which is all that a horizon is.
double radioSignal(DVec3 top, DVec3 ear, double radius, const std::function<std::optional<DVec3>(DVec3, Vec3)>& ground);

}  // namespace forge
