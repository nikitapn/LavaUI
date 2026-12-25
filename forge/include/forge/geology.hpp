#pragma once
// What the ground is made of where nobody has dug: layers of rock, worked out
// from a place and a seed (docs/forge-geology.md). Nothing of it is kept.
#include <cstdint>
#include <optional>
#include <vector>

#include "forge/math.hpp"

namespace forge {

enum class Rock : uint8_t { Soil, Clay, Sandstone, Shale, Limestone, Granite };
constexpr size_t kRocks = 6;
const char* nameOf(Rock rock);

/// What a drill brought up: such rock down to so many metres.
struct Bed {
  Rock is = Rock::Soil;
  float to = 0;
  friend constexpr bool operator==(const Bed&, const Bed&) = default;
};
constexpr size_t kMostBeds = 256;

/// The seed is for the server alone: who knows it knows where the oil is.
class Geology {
 public:
  /// `radius` 0 for ground that is flat. Where there never was water there are
  /// no layers.
  Geology(uint32_t seed, double radius, bool airless = false);

  /// `under`: how far below the ground that is, m.
  Rock at(DVec3 place, double under) const;
  /// Further down from `top`, the ground there, to `to` metres under it.
  void log(DVec3 top, double to, std::vector<Bed>& beds) const;

  /// Where the layers are bent up into a dome, under which oil gathers.
  struct Trap {
    DVec3 middle;  ///< at the height of the planet's radius
    double wide;   ///< m, to where it is 0.6 as high
    double high;   ///< m
  };
  std::vector<Trap> near(DVec3 place) const;
  /// Over the planet's radius, or over 0 where it is flat.
  double height(DVec3 place) const;

 private:
  double hills(DVec3 p, double wide, uint32_t which) const;
  double bend(DVec3 place) const;

  struct Layer {
    double from;  ///< its lower side, m
    Rock is;
  };
  uint32_t seed_;
  double radius_;
  bool bare_;
  /// The lowest first.
  std::vector<Layer> layers_;
};

}  // namespace forge
