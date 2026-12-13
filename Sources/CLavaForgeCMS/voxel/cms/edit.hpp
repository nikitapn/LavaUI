#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

#include "voxel/cms/stamp.hpp"
#include "voxel/cms/types.hpp"
#include "voxel/sdf.hpp"

namespace cms {

struct SphereBrush {
  vec3  center{0.0f};
  float radius = 0.5f;

  float distance(const vec3& p) const { return float(hlslpp::length(p - center)) - radius; }
  vec3  aabbLo() const { return center - vec3(radius); }
  vec3  aabbHi() const { return center + vec3(radius); }
};

struct BoxBrush {
  vec3 center{0.0f};
  vec3 half{0.5f};
  // Local -> world basis vectors stored as rows (`rot[0..2]` = local X, Y, Z
  // in world space), so `mul(rot, p - center)` projects into local space.
  mat3 rot = mat3::identity();

  float distance(const vec3& p) const {
    const vec3 local = hlslpp::mul(rot, p - center);
    return sdf::box(local, vec3(0.0f), half);
  }
  vec3 aabbExtent() const {
    vec3 ext(0.0f);
    for (int j = 0; j < 3; ++j) ext += hlslpp::abs(rot[j]) * half[j];
    return ext;
  }
  vec3 aabbLo() const { return center - aabbExtent(); }
  vec3 aabbHi() const { return center + aabbExtent(); }
};

struct Stroke {
  bool        add = false; // true = union, false = subtract
  bool        isBox = false;
  // Wins over isBox. The grid is shared, not copied: a stroke is copied into
  // the stroke tree, and a stamp can be megabytes.
  bool        isStamp = false;
  bool        paintOnly = false; // true = paint material without changing SDF
  u8          material = 0;      // 0=Auto, 1=Rock, 2=Dirt, 3=Snow, 4=Ice
  SphereBrush sphere;
  BoxBrush    box;
  StampBrush  stamp;
  int targetDepth = -1; // generated fields: negative selects by brush size

  float distance(const vec3& p) const {
    if (isStamp) return stamp.distance(p);
    return isBox ? box.distance(p) : sphere.distance(p);
  }
  // The brush's outward normal at a point on its surface, when it knows one
  // better than its distance's gradient: a stamp's mesh faces. Zero otherwise.
  vec3 exactNormal(const vec3& p) const { return isStamp ? stamp.normal(p) : vec3(0.0f); }
  vec3 aabbLo() const {
    if (isStamp) return stamp.aabbLo();
    return isBox ? box.aabbLo() : sphere.aabbLo();
  }
  vec3 aabbHi() const {
    if (isStamp) return stamp.aabbHi();
    return isBox ? box.aabbHi() : sphere.aabbHi();
  }

  Stroke moved(const vec3& delta) const {
    Stroke s = *this;
    s.sphere.center += delta;
    s.box.center += delta;
    s.stamp.center += delta;
    return s;
  }
};

// Exterior distance from p to an AABB; 0 anywhere inside it.
inline float aabbDistance(const vec3& p, const vec3& lo, const vec3& hi) {
  return hlslpp::length(hlslpp::max(hlslpp::max(lo - p, p - hi), vec3(0.0f)));
}

// Bounding hierarchy over the stroke list, so one sample does not have to
// touch every brush ever painted. A flat scan costs 8.9 ns + 1.3 ns per
// stroke, and a stroke re-extracts the whole model, so the flat scan is what
// makes a heavy sculpt slow.
//
// CSG is order-dependent, so a node spans a contiguous RANGE of the stroke
// list rather than a spatially sorted subset, and the cut within a range is
// picked by surface-area heuristic. Strokes that arrive together come from
// dragging one brush around one area, so those ranges do separate cleanly;
// where they do not, buildRange declines to split at all.
//
// The cull is exact, not an approximation. Applying a stroke is min(d, b) for
// an add and max(d, -b) for a subtract, so either one leaves d alone once
// b >= d (add) or b >= -d (subtract). Every brush contains its own AABB, so
// the exterior distance to a node's bounds lower-bounds b for every stroke
// beneath it -- but only from outside those bounds, since the distance reads 0
// anywhere inside while b keeps going negative. Clear the bound from outside
// and the whole subtree is a no-op. d cannot change while the subtree is
// skipped, so the one test stands for the whole range.
class StrokeTree {
public:
  StrokeTree() = default;
  explicit StrokeTree(std::vector<Stroke> strokes) : strokes_(std::move(strokes)) {
    if (strokes_.empty()) return;
    nodes_.reserve(strokes_.size() * 2);
    sufLo_.resize(strokes_.size());
    sufHi_.resize(strokes_.size());
    buildRange(0, static_cast<u32>(strokes_.size()), 0);
    sufLo_.clear();
    sufLo_.shrink_to_fit();
    sufHi_.clear();
    sufHi_.shrink_to_fit();
  }

  const std::vector<Stroke>& strokes() const { return strokes_; }

  float distance(Scene scene, const vec3& p) const {
    float d = evalScene(scene, p);
    if (nodes_.empty()) return d;
    // Depth-first, left before right, so strokes still land in paint order.
    u32 stack[64];
    int sp = 0;
    stack[sp++] = 0;
    while (sp > 0) {
      const u32 self = stack[--sp];
      const Node& n = nodes_[self];
      // A pure-add range only has to clear d, a pure-subtract range only -d;
      // a mixed range has to clear both.
      float thr = 0.0f; // p must be outside the bounds at all: a brush is only
                        // known to be >= the AABB distance from OUTSIDE it.
      if (n.kinds & kHasAdd) thr = std::max(thr, d);
      if (n.kinds & kHasSub) thr = std::max(thr, -d);
      if (aabbDistance(p, n.lo, n.hi) > thr) continue;
      if (n.right == 0) {
        for (u32 i = n.begin; i < n.end; ++i) {
          const Stroke& s = strokes_[i];
          const float b = s.distance(p);
          d = s.add ? std::min(d, b) : std::max(d, -b);
        }
      } else {
        stack[sp++] = n.right; // popped after the left subtree drains
        stack[sp++] = self + 1;
      }
    }
    return d;
  }

private:
  static constexpr u32   kLeafSize  = 4;
  static constexpr u32   kMaxDepth  = 48; // keeps distance()'s stack bounded
  static constexpr u32   kHasAdd    = 1u;
  static constexpr u32   kHasSub    = 2u;
  // A split has to shrink the halves by at least this much to be worth a node.
  static constexpr float kSplitGain = 0.85f;

  struct Node {
    vec3 lo{0.0f}, hi{0.0f};
    u32  begin = 0, end = 0; // stroke range [begin, end)
    u32  right = 0;          // right child; 0 means leaf. Left child is self + 1.
    u32  kinds = 0;
  };

  static float halfArea(const vec3& lo, const vec3& hi) {
    const vec3 e = hlslpp::max(hi - lo, vec3(0.0f));
    return e.x * e.y + e.y * e.z + e.z * e.x;
  }

  u32 buildRange(u32 begin, u32 end, u32 depth) {
    const u32 self = static_cast<u32>(nodes_.size());
    nodes_.emplace_back();

    Node n;
    n.begin = begin;
    n.end = end;
    n.lo = vec3(std::numeric_limits<float>::max());
    n.hi = vec3(std::numeric_limits<float>::lowest());
    for (u32 i = begin; i < end; ++i) {
      n.lo = hlslpp::min(n.lo, strokes_[i].aabbLo());
      n.hi = hlslpp::max(n.hi, strokes_[i].aabbHi());
      n.kinds |= strokes_[i].add ? kHasAdd : kHasSub;
    }

    const u32 count = end - begin;
    u32 split = 0;
    if (count > kLeafSize && depth < kMaxDepth) {
      // Sweep back for the bounds of every suffix, then forward for every
      // prefix, so both halves of every candidate cut are known in two passes.
      vec3 lo(std::numeric_limits<float>::max());
      vec3 hi(std::numeric_limits<float>::lowest());
      for (u32 k = count; k-- > 1;) {
        lo = hlslpp::min(lo, strokes_[begin + k].aabbLo());
        hi = hlslpp::max(hi, strokes_[begin + k].aabbHi());
        sufLo_[k] = lo;
        sufHi_[k] = hi;
      }
      // Surface-area heuristic, and the parent is in the running: strokes
      // scattered across the domain cannot be separated by ANY contiguous cut,
      // and there one wide leaf scanned flat beats a tree that never culls.
      // That is what keeps this from being slower than the loop it replaced.
      float best = halfArea(n.lo, n.hi) * static_cast<float>(count) * kSplitGain;
      lo = vec3(std::numeric_limits<float>::max());
      hi = vec3(std::numeric_limits<float>::lowest());
      for (u32 k = 1; k < count; ++k) {
        lo = hlslpp::min(lo, strokes_[begin + k - 1].aabbLo());
        hi = hlslpp::max(hi, strokes_[begin + k - 1].aabbHi());
        const float cost = halfArea(lo, hi) * static_cast<float>(k)
                         + halfArea(sufLo_[k], sufHi_[k]) * static_cast<float>(count - k);
        if (cost < best) {
          best = cost;
          split = k;
        }
      }
    }

    if (split != 0) {
      buildRange(begin, begin + split, depth + 1); // lands at self + 1
      n.right = buildRange(begin + split, end, depth + 1);
    }
    nodes_[self] = n; // assign last: the recursion may have reallocated nodes_
    return self;
  }

  std::vector<Stroke> strokes_;
  std::vector<Node>   nodes_;
  std::vector<vec3>   sufLo_, sufHi_; // build scratch, released afterwards
};

class EditableField {
public:
  explicit EditableField(Scene scene = Scene::Box) : scene_(scene) { rebuild(); }

  Scene scene() const { return scene_; }
  const std::vector<Stroke>& strokes() const { return strokes_; }
  bool empty() const { return strokes_.empty(); }

  void reset(Scene scene) {
    scene_ = scene;
    strokes_.clear();
    rebuild();
  }

  void addStroke(Stroke s) {
    strokes_.push_back(s);
    rebuild();
  }

  bool undo() {
    if (strokes_.empty()) return false;
    strokes_.pop_back();
    rebuild();
    return true;
  }

  DensityFn function() const {
    // The tree is immutable once built, so a snapshot is a refcount bump
    // rather than a copy of every stroke -- function() is called per frame.
    const Scene scene = scene_;
    auto tree = tree_;
    return [scene, tree](const vec3& p) { return tree->distance(scene, p); };
  }

private:
  // O(n log n) per edit, against the hundreds of thousands of samples that
  // follow it.
  void rebuild() { tree_ = std::make_shared<const StrokeTree>(strokes_); }

  Scene scene_ = Scene::Box;
  std::vector<Stroke> strokes_;
  std::shared_ptr<const StrokeTree> tree_;
};

inline std::optional<vec3> raycast(const DensityFn& sdf, vec3 origin, vec3 dir,
                                   float tmax = 60.0f, float eps = 2e-3f, int steps = 256) {
  const float len = hlslpp::length(dir);
  if (len < 1e-12f) return std::nullopt;
  dir /= len;
  float t = 0.0f;
  if (sdf(origin) < 0.0f) {
    while (t < tmax && sdf(origin + dir * t) < 0.0f) t += 0.05f;
  }
  for (int i = 0; i < steps; ++i) {
    const vec3 p = origin + dir * t;
    const float v = sdf(p);
    if (v < eps) return p;
    t += std::max(v * 0.8f, eps);
    if (t > tmax) break;
  }
  return std::nullopt;
}

} // namespace cms
