#pragma once
// What the ground is made of where nobody has dug: layers of rock, worked out
// from a place and a seed (docs/forge-geology.md). Nothing of it is kept.
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include <cmath>

#include "forge/math.hpp"

namespace forge {

enum class Rock : uint8_t { Soil, Clay, Sandstone, Shale, Limestone, Granite, Oil, Iron, Copper };
constexpr size_t kRocks = 9;
const char* nameOf(Rock rock);

/// What a drill brought up: such rock down to so many metres.
struct Bed {
  Rock is = Rock::Soil;
  float to = 0;
  friend constexpr bool operator==(const Bed&, const Bed&) = default;
};
constexpr size_t kMostBeds = 256;

/// Ore in a crack through the layers: a sheet that is bent a little. Everybody
/// works it out alike from these numbers (LFCmsVein), and guests get them once
/// it is laid bare.
struct Vein {
  DVec3 middle;
  Vec3 along{1, 0, 0}, across{0, 0, 1};
  float halfLength = 0, halfHeight = 0, halfThick = 0;  ///< m
  uint32_t seed = 0;
  Rock is = Rock::Iron;
  bool sound() const;
  /// How much of what is there is ore, 0 to 1.
  double share(DVec3 at) const;
  double reach() const { return std::hypot(double(halfLength), double(halfHeight)) + 4; }
  friend bool operator==(const Vein&, const Vein&) = default;
};

}  // namespace forge
struct LFCmsVein;
namespace forge {
LFCmsVein toC(const Vein& vein);

/// The seed is for the server alone: who knows it knows where the oil is.
class Geology {
 public:
  /// `radius` 0 for ground that is flat. Where there never was water there are
  /// no layers.
  Geology(uint32_t seed, double radius, bool airless = false);

  /// `under`: how far below the ground that is, m.
  Rock at(DVec3 place, double under) const;
  /// Further down from `top`, the ground there, to `to` metres under it. `ore`
  /// says where there is some instead.
  void log(DVec3 top, double to, std::vector<Bed>& beds, const std::function<std::optional<Rock>(DVec3)>& ore = {}) const;

  /// Where the layers are bent up into a dome, under which oil gathers.
  struct Trap {
    DVec3 middle;  ///< at the height of the planet's radius
    double wide;   ///< m, to where it is 0.6 as high
    double high;   ///< m
    double rich, push;  ///< how much is in it and how hard it presses, 0 to 1
  };
  std::vector<Trap> near(DVec3 place) const;
  /// Where a vein is, but for how high: that goes by the ground there.
  struct Lode {
    std::array<int64_t, 3> cell{};  ///< its name
    DVec3 middle;                   ///< at the height of the planet's radius
    std::array<double, 8> rolls{};  ///< 0 to 1
  };
  std::vector<Lode> lodes(DVec3 place) const;
  /// `ground`: the place over its middle.
  Vein vein(const Lode& lode, DVec3 ground, Vec3 up, bool* open = nullptr) const;
  /// Over the planet's radius, or over 0 where it is flat.
  double height(DVec3 place) const;
  /// How far up everything lies there from where it would.
  double bend(DVec3 place) const;
  /// The rock under a trap that oil can be in: sandstone below shale, at a depth
  /// that can be drilled to under ground that is so high there. Where that
  /// begins, if nothing were bent; some traps have none.
  std::optional<double> reservoir(const Trap& trap, double ground) const;

 private:
  double hills(DVec3 p, double wide, uint32_t which) const;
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
