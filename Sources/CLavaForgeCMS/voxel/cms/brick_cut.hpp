#pragma once

// Which node meshes each part of the domain: the LOD cut shared by the CPU and
// GPU brick meshers. A node at depth d is meshed as 8^3 cells at stride
// 2^(brickDepth - d). Only the selected leaves and their ancestors exist.
// A balance split can extend past a homogeneous field leaf, so the cut
// owns its topology independently of the stored tree.

#include <optional>
#include <vector>

#include "voxel/cms/field.hpp"
#include "voxel/cms/types.hpp"

namespace cms {

// Where the cut is seen from, in field units. A node may be meshed at its own
// level when its geometric error (see BrickCut::geometricError) projects to no
// more than `pixelError` pixels.
struct LodView {
  vec3  eye{0.0f};
  float focalPx = 1.0f;    // viewport height / (2 tan(fovY / 2))
  float pixelError = 4.0f;
};

// Why a block of the cut is not one level coarser, for the debug view.
enum class CutReason : u8 {
  Coarsest,       // the root: nothing coarser exists
  SecondCrossing, // a coarse edge would hide a ripple taller than kHiddenDetailCells
  NormalAngle,    // crossing normals in a coarse cell disagree past the angle
  ViewError,      // the coarser level's error is too large on screen
  Balance,        // the shape allowed coarser; the 2:1 balance did not
  Fixed,          // uniform level, or no adaptive test at all
};
inline const char* cutReasonName(CutReason r) {
  switch (r) {
    case CutReason::Coarsest:       return "coarsest";
    case CutReason::SecondCrossing: return "second crossing";
    case CutReason::NormalAngle:    return "normal angle";
    case CutReason::ViewError:      return "view error";
    case CutReason::Balance:        return "2:1 balance";
    case CutReason::Fixed:          return "fixed";
  }
  return "?";
}

// A coarse edge may drop a ripple up to this many fine cells tall and still
// count as holding the shape. Gentle terrain lies almost along the horizontal
// edges, and sub-cell undulations crossed them twice everywhere: before the
// ripple was sized, a hidden second crossing of any height held 1064 of the
// full-detail blocks of a depth-5 terrain at full detail. A dropped crossing
// on an edge a finer neighbour also reads is not lost: the mesher reads every
// edge at the finest stride around it.
constexpr float kHiddenDetailCells = 0.5f;

class BrickCut {
public:
  // Every brick at `level` (-1: full detail), or shallower where the tree
  // already stops.
  void setUniformLevel(int level) { uniformLevel_ = level; }
  int  uniformLevel() const { return uniformLevel_; }

  // Adaptive: coarsen wherever no coarse edge hides a second crossing and the
  // crossing normals in every cell agree to within `normalAngleDeg`, then
  // balance to 2:1 across faces and edges. Ignored while a uniform level is set,
  // and while a view is set (the view's error test then decides alone).
  void  setLod(bool on, float normalAngleDeg) { lod_ = on; lodAngleDeg_ = normalAngleDeg; }
  bool  lod() const { return lod_; }
  float lodAngleDeg() const { return lodAngleDeg_; }
  // Cut by projected error from this view (see LodView), in place of the shape
  // test; nullopt turns it off. Takes effect on the next rebuild / update / recut.
  void setView(const std::optional<LodView>& view) { view_ = view; }
  const std::optional<LodView>& view() const { return view_; }

  // Faces are contoured at the finer neighbour's stride only in this mode.
  bool  mixed() const { return edited_ || ((lod_ || view_) && uniformLevel_ < 0); }

  void rebuild(const BrickField& field);
  // Forget shape and error tests only where [lo, hi] reaches, then recut.
  void update(const BrickField& field, const vec3& lo, const vec3& hi);
  // Re-choose the whole cut for the current view without an edit: the shape
  // test is cached per node, so this is a tree walk and a rebalance.
  void recut(const BrickField& field);

  bool matches(const BrickField& field) const {
    return !tree_.empty() && depth_ == field.brickDepth();
  }
  i64 grid() const { return i64(1) << depth_; }
  u8 levelOfBrick(LatticeIndex b) const { return leaf(b).depth; }
  CutReason reasonOfBrick(LatticeIndex b) const { return leaf(b).reason; }
  u8 levelOfCell(LatticeIndex cell) const { return levelOfBrick(cell / kBrickCells); }

  // Indexed by stored node, shared by both mesh caches.
  bool blockStale(u32 node) const { return stale_[node]; }
  size_t leafCount() const { return leaves_.size(); }

  // Virtual balance leaves share one empty field node and cache entry.
  template <class Fn> void forEachBlock(const BrickField& field, Fn&& fn) const {
    for (u32 i : leaves_) {
      const Block& b = tree_[i];
      const FieldNode& n = field.nodes()[b.node];
      if (b.origin == n.index * field.brickStride(n.depth)) fn(b.node, b.origin);
    }
  }

private:
  struct Block {
    LatticeIndex origin{}; // finest brick coordinates
    u32 node = 0;          // backing field node
    u32 child = ~0u;
    u8 depth = 0;
    CutReason reason = CutReason::Coarsest;
  };

  const Block& leaf(LatticeIndex b) const;
  void split(const BrickField& field, u32 i, CutReason reason);
  bool trySplit(const BrickField& field, u32 i, CutReason reason);
  void chooseCut(const BrickField& field, u32 i);
  void balanceCut(const BrickField& field);
  void staleAround(const std::vector<Block>& before, u32 old, u32 now);
  void markTouching(u32 i, LatticeIndex lo, LatticeIndex hi);
  i64 span(u8 d) const { return i64(1) << (depth_ - d); }

  // Coarsest if the node's shape survives meshing at its level, else why not.
  CutReason representable(const BrickField& field, u32 node) const;
  float geometricError(const BrickField& field, u32 node) const;
  bool  coarseEnough(const BrickField& field, u32 node, CutReason& why);
  void  forget(const BrickField& field, const vec3& lo, const vec3& hi);

  std::vector<Block> tree_;
  std::vector<u32> leaves_;
  std::vector<u8> stale_;
  int depth_ = 0;
  int   uniformLevel_ = -1;
  bool  edited_ = false;
  bool  lod_ = false;
  float lodAngleDeg_ = kNormalAngleThresholdDeg;
  std::optional<LodView> view_;
  // representable() (a CutReason) and geometricError() per node, -1 for not
  // asked yet. They survive camera moves. Edits invalidate affected nodes.
  std::vector<i8>    shape_;
  std::vector<float> error_;
};

} // namespace cms
