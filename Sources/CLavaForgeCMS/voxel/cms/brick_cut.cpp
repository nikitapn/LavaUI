#include "voxel/cms/brick_cut.hpp"
#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>

#include "tracy/Tracy.hpp"

namespace cms {

void BrickCut::rebuild(const BrickField& field) {
  ZoneScopedN("BrickCut rebuild");
  shape_.assign(field.nodes().size(), -1);
  error_.assign(field.nodes().size(), -1.0f);
  tree_.clear();
  depth_ = field.brickDepth();
  recut(field);
}

void BrickCut::update(const BrickField& field, const vec3& lo, const vec3& hi) {
  forget(field, lo, hi);
  recut(field);
}

void BrickCut::recut(const BrickField& field) {
  ZoneScopedN("BrickCut recut");
  if (depth_ != field.brickDepth()) {
    tree_.clear();
    shape_.assign(field.nodes().size(), -1);
    error_.assign(field.nodes().size(), -1.0f);
  }
  depth_ = field.brickDepth();
  std::vector<Block> before;
  before.swap(tree_);
  leaves_.clear();
  stale_.clear();
  if (field.empty()) return;

  // Rebuild the inexpensive topology from cached decisions. Starting with
  // the balanced tree would keep refinements that an edit made unnecessary.
  tree_.reserve(before.size());
  tree_.emplace_back();
  if (uniformLevel_ >= 0) tree_[0].reason = CutReason::Fixed;
  edited_ = field.hasEdits();
  chooseCut(field, 0);
  if (!edited_ && uniformLevel_ < 0) balanceCut(field);
  if (field.generated()) {
    ++field.epoch_;
    std::vector<u32> pending;
    for (const Block& b : tree_)
      if (b.child == ~0u) field.requestBlock(b.origin, b.depth, pending);
    parallelFor(tree_.size(), [&](size_t i) {
      const Block& b = tree_[i];
      if (b.child == ~0u) field.pinNeighbours(b.origin, b.depth);
    });
    field.finishGeneration(pending);
    for (const Block& b : tree_)
      if (b.child == ~0u) field.pruneBelowCut(b.node);
  }
  stale_.assign(field.nodes().size(), before.empty());
  if (!before.empty()) staleAround(before, 0, 0);

  for (u32 i = 0; i < tree_.size(); ++i)
    if (tree_[i].child == ~0u) leaves_.push_back(i);
  // Preserve the old z/y/x scan order for mesh concatenation and versions.
  std::sort(leaves_.begin(), leaves_.end(), [&](u32 a, u32 b) {
    const auto& p = tree_[a].origin;
    const auto& q = tree_[b].origin;
    return std::tie(p.z, p.y, p.x) < std::tie(q.z, q.y, q.x);
  });
}

const BrickCut::Block& BrickCut::leaf(LatticeIndex b) const {
  b = b.clamped(grid() - 1);
  u32 i = 0;
  while (tree_[i].child != ~0u)
    i = tree_[i].child + b.octant(depth_ - tree_[i].depth - 1);
  return tree_[i];
}

void BrickCut::split(const BrickField& field, u32 i, CutReason reason) {
  const Block parent = tree_[i];
  if (field.generated()) field.splitGenerated(parent.node);
  const FieldNode& n = field.nodes()[parent.node];
  tree_[i].child = u32(tree_.size());
  const u8 d = parent.depth + 1;
  for (u32 k = 0; k < 8; ++k) {
    const auto origin = parent.origin + LatticeIndex(cornerOffset(k)) * span(d);
    tree_.push_back({origin, n.isLeaf() ? parent.node : n.child0 + k, ~0u, d, reason});
  }
}

void BrickCut::chooseCut(const BrickField& field, u32 i) {
  const u32 node = tree_[i].node;
  const FieldNode& n = field.nodes()[node];
  if (field.generated() ? n.uniform != 0 || n.depth == depth_ : n.isLeaf()) return;
  CutReason why = CutReason::Fixed;
  if (uniformLevel_ >= 0 ? tree_[i].depth >= uniformLevel_ : coarseEnough(field, node, why))
    return;
  if (edited_) {
    if (!trySplit(field, i, why)) return;
  } else {
    split(field, i, why);
  }
  for (u32 k = 0; k < 8; ++k) chooseCut(field, tree_[i].child + k);
}

// A split at depth d requires all 18 face/edge neighbours to reach d.
// Request strictly shallower splits first. A stored leaf can veto a whole
// chain of refinements, so we never have to undo an unbalanced split.
bool BrickCut::trySplit(const BrickField& field, u32 i, CutReason reason) {
  const Block b = tree_[i];
  if (b.child != ~0u) return true;
  if (field.nodes()[b.node].edited) return false;
  if (b.depth >= 2) {
    for (int z = -1; z <= 1; ++z)
      for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
          const int distance = std::abs(x) + std::abs(y) + std::abs(z);
          if (distance == 0 || distance == 3) continue;
          const auto q = b.origin + LatticeIndex(x, y, z) * span(b.depth);
          if (!q.inside(grid())) continue;
          u32 j = 0;
          for (int d = 0; d < b.depth; ++d) {
            if (tree_[j].child == ~0u && !trySplit(field, j, CutReason::Balance)) return false;
            j = tree_[j].child + q.octant(depth_ - d - 1);
          }
        }
  }
  split(field, i, reason);
  return true;
}

// Every split at depth d puts children at d+1 on all faces and edges.
// Its 18 adjacent depth-d regions therefore have to reach at least d.
// Queue newly forced splits too, including those over homogeneous space.
void BrickCut::balanceCut(const BrickField& field) {
  ZoneScopedN("BrickCut balance");
  std::vector<u32> queue;
  for (u32 i = 0; i < tree_.size(); ++i)
    if (tree_[i].child != ~0u) queue.push_back(i);
  for (size_t j = 0; j < queue.size(); ++j) {
    const Block b = tree_[queue[j]];
    if (b.depth < 2) continue;
    for (int z = -1; z <= 1; ++z)
      for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
          const int distance = std::abs(x) + std::abs(y) + std::abs(z);
          if (distance == 0 || distance == 3) continue;
          const auto q = b.origin + LatticeIndex(x, y, z) * span(b.depth);
          if (!q.inside(grid())) continue;
          u32 i = 0;
          for (int d = 0; d < b.depth; ++d) {
            if (tree_[i].child == ~0u) {
              split(field, i, CutReason::Balance);
              queue.push_back(i);
            }
            i = tree_[i].child + q.octant(depth_ - d - 1);
          }
        }
  }
}

// Compare corresponding subtrees. At the first split/merge the whole box
// changed level. Closed bounds include the one-brick halo of the old cut.
void BrickCut::staleAround(const std::vector<Block>& before, u32 old, u32 now) {
  const Block& b = tree_[now];
  const u32 child = before[old].child;
  if ((child == ~0u) != (b.child == ~0u) || before[old].node != b.node) {
    markTouching(0, b.origin, b.origin + LatticeIndex(span(b.depth)));
  } else if (child != ~0u) {
    for (u32 k = 0; k < 8; ++k) staleAround(before, child + k, b.child + k);
  }
}

void BrickCut::markTouching(u32 i, LatticeIndex lo, LatticeIndex hi) {
  const Block& b = tree_[i];
  for (int a = 0; a < 3; ++a)
    if (b.origin[a] > hi[a] || b.origin[a] + span(b.depth) < lo[a]) return;
  if (b.child == ~0u) stale_[b.node] = 1;
  else for (u32 k = 0; k < 8; ++k) markTouching(b.child + k, lo, hi);
}

void BrickCut::forget(const BrickField& field, const vec3& lo, const vec3& hi) {
  shape_.resize(field.nodes().size(), -1);
  error_.resize(field.nodes().size(), -1.0f);
  for (u32 i = 0; i < static_cast<u32>(shape_.size()); ++i) {
    if (shape_[i] < 0 && error_[i] < 0.0f) continue;
    vec3 nlo, nhi;
    field.nodeBounds(i, nlo, nhi);
    if (hlslpp::any(nhi < lo) || hlslpp::any(nlo > hi)) continue;
    shape_[i] = -1;
    error_[i] = -1.0f;
  }
}

// May this node be meshed at its own level? With a view, only if its error is
// small on screen from here; otherwise only if its shape survives that (lod_).
// The view alone decides because the shape test is blind to distance: it lets
// a cell sag by up to ~0.15 of its size (a 70-degree normal turn) however
// close the camera is, so OR-ing it in kept coarse blocks right in front of
// the eye and left the view able only to coarsen further. geometricError reads
// the same normal-angle and hidden-ripple signals, so a node the shape test
// would accept with no visible error still passes here.
bool BrickCut::coarseEnough(const BrickField& field, u32 node, CutReason& why) {
  if (!field.generated() && node >= shape_.size()) {
    shape_.resize(field.nodes().size(), -1);
    error_.resize(field.nodes().size(), -1.0f);
  }
  why = CutReason::Fixed;
  if (view_) {
    // A generated block has no guaranteed finer samples. Its projected
    // cell width bounds refinement without materialising the next level.
    float error;
    if (field.generated()) {
      error = field.cellSize() * float(field.brickStride(field.nodes()[node].depth));
    } else {
      if (error_[node] < 0.0f) error_[node] = geometricError(field, node);
      error = error_[node];
    }
    vec3 lo, hi;
    field.nodeBounds(node, lo, hi);
    const float dist = hlslpp::length(hlslpp::max(hlslpp::max(lo - view_->eye, view_->eye - hi), vec3(0.0f)));
    if (error * view_->focalPx <= view_->pixelError * dist) return true;
    why = CutReason::ViewError;
    return false;
  }
  if (field.generated() || !lod_) return false;
  if (shape_[node] < 0) shape_[node] = i8(representable(field, node));
  why = CutReason(shape_[node]);
  return why == CutReason::Coarsest;
}

// How far the node's mesh at its own level can stray from the full-detail
// surface, in field units. Per coarse cell of size h whose crossing normals
// turn by up to theta, a smooth surface sags about h * theta / 8 from the flat
// patch the cell can hold; a coarse edge hiding a second crossing loses the
// ripple between them, which counts as its height (hiddenDetail). Read from
// the same crossings the mesher uses, so a bump that no coarse edge reaches
// goes unseen.
float BrickCut::geometricError(const BrickField& field, u32 node) const {
  const FieldNode& n = field.nodes()[node];
  const i64 stride = field.brickStride(n.depth);
  if (stride <= 1) return 0.0f;
  const int shift = field.cellDepth() - int(n.depth);
  const LatticeIndex base = n.index * (i64(1) << shift);
  const float h = field.cellSize() * float(stride);

  float worst = 0.0f;
  for (u32 cz = 0; cz < kBrickCells; ++cz) {
    for (u32 cy = 0; cy < kBrickCells; ++cy) {
      for (u32 cx = 0; cx < kBrickCells; ++cx) {
        const LatticeIndex g = base + LatticeIndex(int(cx), int(cy), int(cz)) * stride;
        if (!field.regionHasSurface(g, stride)) continue;
        vec3 normals[12];
        int count = 0;
        for (u32 axis = 0; axis < 3; ++axis) {
          const auto [b, c] = otherAxes(static_cast<int>(axis));
          for (int u = 0; u < 2; ++u) {
            for (int v = 0; v < 2; ++v) {
              LatticeIndex e = g;
              e[b] += u * stride;
              e[c] += v * stride;
              vec3 p, nrm;
              int extra = 0;
              const bool hit = field.crossingAtStride(int(axis), e, stride, p, nrm, &extra);
              if (extra > 1) worst = std::max(worst, field.hiddenDetail(int(axis), e, stride));
              if (hit) normals[count++] = nrm;
            }
          }
        }
        float minDot = 1.0f;
        for (int i = 0; i < count; ++i)
          for (int j = i + 1; j < count; ++j)
            minDot = std::min(minDot, float(hlslpp::dot(normals[i], normals[j])));
        worst = std::max(worst, h * std::acos(std::clamp(minDot, -1.0f, 1.0f)) / 8.0f);
      }
    }
  }
  return worst;
}

// Can this whole subtree be meshed at its own level? Two ways to fail: a
// coarse edge that spans more than one crossing (detail the level cannot
// hold), or crossings inside one cell whose normals disagree -- the same
// normal-angle criterion the octree used to split on.
CutReason BrickCut::representable(const BrickField& field, u32 node) const {
  const FieldNode& n = field.nodes()[node];
  const i64 stride = field.brickStride(n.depth);
  if (stride <= 1) return CutReason::Coarsest;
  const int shift = field.cellDepth() - int(n.depth);
  const LatticeIndex base = n.index * (i64(1) << shift);
  const float cosLo = std::cos(float(hlslpp::radians(hlslpp::float1(lodAngleDeg_))));
  const float tol = kHiddenDetailCells * field.cellSize();

  for (u32 cz = 0; cz < kBrickCells; ++cz) {
    for (u32 cy = 0; cy < kBrickCells; ++cy) {
      for (u32 cx = 0; cx < kBrickCells; ++cx) {
        const LatticeIndex g = base + LatticeIndex(int(cx), int(cy), int(cz)) * stride;
        // Every cell the octree cannot prove empty, not just the ones whose
        // coarse corners straddle -- see BrickMesher::meshBrick.
        if (!field.regionHasSurface(g, stride)) continue;
        vec3 normals[12];
        int count = 0;
        for (u32 axis = 0; axis < 3; ++axis) {
          const auto [b, c] = otherAxes(static_cast<int>(axis));
          for (int u = 0; u < 2; ++u) {
            for (int v = 0; v < 2; ++v) {
              LatticeIndex e = g;
              e[b] += u * stride;
              e[c] += v * stride;
              vec3 p, nrm;
              int extra = 0;
              const bool hit = field.crossingAtStride(int(axis), e, stride, p, nrm, &extra);
              if (extra > 1 && field.hiddenDetail(int(axis), e, stride) > tol)
                return CutReason::SecondCrossing;
              if (hit) normals[count++] = nrm;
            }
          }
        }
        for (int i = 0; i < count; ++i)
          for (int j = i + 1; j < count; ++j)
            if (float(hlslpp::dot(normals[i], normals[j])) < cosLo) return CutReason::NormalAngle;
      }
    }
  }
  return CutReason::Coarsest;
}

} // namespace cms
