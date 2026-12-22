#pragma once

// Built structures as the water sees them: exact boxes, any way up.
//
// Terrain is asked "is this point rock?" at a few points per water column,
// which is enough for ground but not for a wall thinner than a column: it
// falls between the points and leaks. A box can answer a better question,
// which heights it blocks between two places, so a wall of any thickness and
// at any angle holds water as long as its boxes touch.
//
// Immutable once made: the flood's worker reads it while the engine makes the
// next one.

#include "voxel/cms/types.hpp"

#include <array>
#include <vector>

namespace cms {

class Solids {
public:
  struct Box {
    std::array<double, 3> centre{};
    std::array<vec3, 3> axes{vec3(1, 0, 0), vec3(0, 1, 0), vec3(0, 0, 1)}; // unit, at right angles
    std::array<float, 3> half{};
    bool operator==(const Box& o) const;
  };
  // Heights blocked along a way, and how far along it (0 to 1).
  struct Span { double lo, hi, at; };

  Solids() = default;
  explicit Solids(std::vector<Box> boxes);

  bool empty() const { return boxes_.empty(); }
  const std::vector<Box>& boxes() const { return boxes_; }

  // Heights h at which some box meets the way from `a + up h` to `b + up h`,
  // h in [lo, hi]; a column's own when a and b are the same. Sorted, with
  // spans that touch joined into one.
  void spans(const vec3& a, const vec3& b, const vec3& up, double lo, double hi, std::vector<Span>& out) const;

  // Distance to the nearest box, negative inside, or `reach` when none is
  // that near. Boxes count as at least `thin` thick to each side, for grids
  // too coarse to see them otherwise.
  float distance(const vec3& p, float reach, float thin = 0.0f) const;

  // The world box around one.
  static std::array<double, 6> bounds(const Box& b);

private:
  struct Node {
    std::array<double, 3> lo, hi;
    u32 first = 0, count = 0; // leaf: boxes order_[first, first + count)
    u32 right = 0;            // inner: the left child follows the node
  };
  std::vector<Box> boxes_;
  std::vector<u32> order_;
  std::vector<Node> nodes_;
  u32 build(u32 first, u32 count);
};

} // namespace cms
