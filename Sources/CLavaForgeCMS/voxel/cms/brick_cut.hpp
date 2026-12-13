#pragma once

// Which node meshes each part of the domain: the LOD cut shared by the CPU and
// GPU brick meshers. A node at depth d is meshed as 8^3 cells at stride
// 2^(brickDepth - d), so the cut is a level per brick of the finest grid.
//
// Levels live in a dense array over the brick grid rather than on the nodes,
// so "split this node" is a block fill and balancing is a couple of sweeps.

#include <array>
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
  bool  mixed() const { return (lod_ || view_) && uniformLevel_ < 0; }

  void rebuild(const BrickField& field);
  // Re-choose only where [lo, hi] reaches, then rebalance everything. Lands on
  // exactly the cut rebuild() would. Falls back to rebuild() when the grid
  // changed.
  void update(const BrickField& field, const vec3& lo, const vec3& hi);
  // Re-choose the whole cut for the current view without an edit: the shape
  // test is cached per node, so this is a tree walk and a rebalance.
  void recut(const BrickField& field);

  bool matches(const BrickField& field) const {
    return !level_.empty() && grid_ == (1 << field.brickDepth());
  }
  int grid() const { return grid_; }
  const std::vector<u8>& levels() const { return level_; }
  u8  levelOfBrick(ivec3 b) const;
  CutReason reasonOfBrick(ivec3 b) const;
  u8  levelOfCell(ivec3 fineCell) const {
    // Avoid hlslpp's `int3 >> uint` overload which shifts left in upstream hlslpp.
    return levelOfBrick(ivec3(int(fineCell.x) >> int(kBrickLogCells),
                              int(fineCell.y) >> int(kBrickLogCells),
                              int(fineCell.z) >> int(kBrickLogCells)));
  }

  // Per brick of the grid: does its block need meshing again after the cut
  // moved from `before` to now? A block is stale when its own level changes
  // and also when a neighbour's does (faces and edges are read at the finer
  // side's stride), so every brick within one of a change is marked. Shared
  // by the CPU and GPU meshers so both remesh the same blocks.
  std::vector<u8> staleAround(const std::vector<u8>& before) const;
  bool blockStale(const std::vector<u8>& stale, ivec3 origin, int span) const {
    for (int z = origin.z; z < int(origin.z) + span; ++z)
      for (int y = origin.y; y < int(origin.y) + span; ++y)
        for (int x = origin.x; x < int(origin.x) + span; ++x)
          if (stale[size_t((z * grid_ + y) * grid_ + x)]) return true;
    return false;
  }

  // The node meshing each block of the cut, with the brick-grid origin of its
  // block.
  template <class Fn> void forEachBlock(const BrickField& field, Fn&& fn) const {
    for (int z = 0; z < grid_; ++z)
      for (int y = 0; y < grid_; ++y)
        for (int x = 0; x < grid_; ++x) {
          const u8 lv = levelOfBrick(ivec3(x, y, z));
          const int span = 1 << (field.brickDepth() - int(lv));
          if ((x % span) || (y % span) || (z % span)) continue; // not a block origin
          fn(nodeOfBrick(field, ivec3(x, y, z), lv), ivec3(x, y, z));
        }
  }

private:
  // Coarsest if the node's shape survives meshing at its level, else why not.
  CutReason representable(const BrickField& field, u32 node) const;
  float geometricError(const BrickField& field, u32 node) const;
  bool  coarseEnough(const BrickField& field, u32 node, CutReason& why);
  void  forget(const BrickField& field, const vec3& lo, const vec3& hi);
  void chooseCut(const BrickField& field, u32 node, const vec3* lo, const vec3* hi);
  void chooseUniform(const BrickField& field, u32 node, int want);
  void balanceCut();
  // Balance the chosen cut to 2:1 across faces and edges.
  void finishCut(const BrickField& field);
  void fillBlock(ivec3 origin, int span, u8 value);
  void fillReason(ivec3 origin, int span, CutReason why);
  void markBalanced(); // reason_ = wantReason_, Balance where balancing refined
  u32  nodeOfBrick(const BrickField& field, ivec3 b, u8 depth) const;

  std::vector<u8> level_; // cut depth per brick-grid cell
  // The cut as chooseCut left it, before balancing. Balancing only refines,
  // so an update re-balances a copy of this rather than the last balanced cut;
  // otherwise a refinement the edit made unnecessary would never go away.
  std::vector<u8> want_;
  // Per brick: why its block is not coarser, before and after balancing.
  std::vector<u8> wantReason_;
  std::vector<u8> reason_;
  int   grid_ = 1; // 1 << brickDepth
  int   uniformLevel_ = -1;
  bool  lod_ = false;
  float lodAngleDeg_ = kNormalAngleThresholdDeg;
  std::optional<LodView> view_;
  // representable() (a CutReason) and geometricError() per node, -1 for not
  // asked yet. They
  // read only the field, so they survive camera moves; an edit forgets the
  // nodes it reached.
  std::vector<i8>    shape_;
  std::vector<float> error_;
};

} // namespace cms
