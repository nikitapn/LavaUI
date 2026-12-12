#include "voxel/cms/brick_cut.hpp"

#include <algorithm>
#include <cmath>

#include "tracy/Tracy.hpp"

namespace cms {

void BrickCut::rebuild(const BrickField& field) {
  ZoneScopedN("BrickCut rebuild");
  shape_.assign(field.nodes().size(), -1);
  error_.assign(field.nodes().size(), -1.0f);
  faceHidden_.assign(field.nodes().size(), {});
  faceHiddenKnown_.assign(field.nodes().size(), 0);
  grid_ = 1 << field.brickDepth();
  level_.assign(size_t(grid_) * grid_ * grid_, static_cast<u8>(field.brickDepth()));
  wantReason_.assign(level_.size(), u8(CutReason::Fixed));
  if (uniformLevel_ >= 0) {
    chooseUniform(field, 0, std::min(uniformLevel_, field.brickDepth()));
    want_.clear();
    reason_ = wantReason_;
  } else {
    chooseCut(field, 0, nullptr, nullptr);
    want_ = level_;
    finishCut(field);
    markBalanced();
  }
}

void BrickCut::update(const BrickField& field, const vec3& lo, const vec3& hi) {
  if (!matches(field)) {
    rebuild(field);
    return;
  }
  if (uniformLevel_ >= 0) {
    chooseUniform(field, 0, std::min(uniformLevel_, field.brickDepth()));
    reason_.assign(level_.size(), u8(CutReason::Fixed));
    return;
  }
  forget(field, lo, hi);
  // Distance changes the answer everywhere at once, and with the shape test
  // cached a whole cut is cheap.
  if (view_) {
    recut(field);
    return;
  }
  // Re-choose the cut only where the edit landed, then rebalance globally --
  // balancing is a sweep over a small dense array, and a level change has to
  // be allowed to propagate out of the edited region.
  if (want_.size() != level_.size()) want_ = level_;
  level_ = want_;
  chooseCut(field, 0, &lo, &hi);
  want_ = level_;
  finishCut(field);
  markBalanced();
}

void BrickCut::recut(const BrickField& field) {
  ZoneScopedN("BrickCut recut");
  if (!matches(field) || uniformLevel_ >= 0) {
    rebuild(field);
    return;
  }
  chooseCut(field, 0, nullptr, nullptr);
  want_ = level_;
  finishCut(field);
  markBalanced();
}

void BrickCut::markBalanced() {
  reason_ = wantReason_;
  for (size_t i = 0; i < level_.size(); ++i)
    if (level_[i] > want_[i])
      reason_[i] = u8(stitched_[i] ? CutReason::SecondCrossing : CutReason::Balance);
}

void BrickCut::finishCut(const BrickField& field) {
  ZoneScopedN("BrickCut balance + stitch");
  stitched_.assign(level_.size(), 0);
  for (int pass = 0; pass < 64; ++pass) {
    balanceCut();
    if (!stitchCut(field)) return;
  }
}

// A coarse cell's face that borders a finer neighbour is contoured at the
// neighbour's stride and sees every crossing on its edges; the cell's other
// faces along those edges are contoured at the cell's own stride and keep one
// crossing per edge. If such an edge hides a second crossing the two disagree
// and the cell's loop cannot close. The shape test cannot rule this out: a
// block can reach its level by balancing, never having been tested at it, and
// which neighbours end up finer is only known now. Refine such blocks; the
// caller rebalances. Mirrors the faceStride choice in BrickMesher::meshBrick.
const std::array<u64, 6>& BrickCut::faceHidden(const BrickField& field, u32 node) {
  if (node >= faceHidden_.size()) {
    faceHidden_.resize(field.nodes().size(), {});
    faceHiddenKnown_.resize(field.nodes().size(), 0);
  }
  if (faceHiddenKnown_[node]) return faceHidden_[node];
  std::array<u64, 6>& out = faceHidden_[node];
  out = {};
  const FieldNode& n = field.nodes()[node];
  const int stride = field.brickStride(n.depth);
  const int cells = int(kBrickCells);
  const ivec3 base = n.index * (cells * stride);
  for (int axis = 0; axis < 3; ++axis) {
    const auto [b, c] = otherAxes(axis);
    for (int side = 0; side < 2; ++side) {
      for (int u = 0; u < cells; ++u) {
        for (int v = 0; v < cells; ++v) {
          ivec3 fi = base;
          fi[axis] += side == 0 ? cells * stride : 0;
          fi[b] += u * stride;
          fi[c] += v * stride;
          for (int k = 0; k < 4; ++k) {
            const int eAxis = k < 2 ? b : c;
            ivec3 e = fi;
            if (k == 1) e[c] += stride;
            if (k == 3) e[b] += stride;
            vec3 p, nrm;
            int extra = 0;
            field.crossingAtStride(eAxis, e, stride, p, nrm, &extra);
            if (extra > 1) {
              out[size_t(axis * 2 + side)] |= u64(1) << (u * cells + v);
              break;
            }
          }
        }
      }
    }
  }
  faceHiddenKnown_[node] = 1;
  return out;
}

// A coarse cell's face that borders a finer neighbour is contoured at the
// neighbour's stride and sees every crossing on its edges; the cell's other
// faces along those edges are contoured at the cell's own stride and keep one
// crossing per edge. If such an edge hides a second crossing the two disagree
// and the cell's loop cannot close. The shape test cannot rule this out: a
// block can reach its level by balancing, never having been tested at it, and
// which neighbours end up finer is only known now. Refine such blocks; the
// caller rebalances. Mirrors the faceStride choice in BrickMesher::meshBrick.
bool BrickCut::stitchCut(const BrickField& field) {
  bool changed = false;
  std::vector<std::pair<ivec3, int>> refine; // block origin, span
  forEachBlock(field, [&](u32 node, ivec3 origin) {
    const FieldNode& n = field.nodes()[node];
    if (n.bricksBelow == 0) return;
    const int stride = field.brickStride(n.depth);
    if (stride <= 1) return;
    const int span = 1 << (field.brickDepth() - int(n.depth));
    const int cells = int(kBrickCells);
    const ivec3 base = n.index * (span * cells);
    const std::array<u64, 6>* hidden = nullptr;
    for (int axis = 0; axis < 3; ++axis) {
      const auto [b, c] = otherAxes(axis);
      for (int side = 0; side < 2; ++side) {
        for (int u = 0; u < cells; ++u) {
          for (int v = 0; v < cells; ++v) {
            ivec3 nb = base;
            nb[axis] += side == 0 ? cells * stride : -1;
            nb[b] += u * stride;
            nb[c] += v * stride;
            if (nb[axis] < 0 || nb[axis] >= field.cellsPerSide()) continue;
            if (field.brickStride(levelOfCell(nb)) >= stride) continue;
            // Contoured finer: none of its coarse edges may hide a crossing.
            if (!hidden) hidden = &faceHidden(field, node);
            if (((*hidden)[size_t(axis * 2 + side)] >> (u * cells + v)) & 1u) {
              refine.emplace_back(origin, span);
              return;
            }
          }
        }
      }
    }
  });
  for (const auto& [origin, span] : refine) {
    const u8 lv = levelOfBrick(origin);
    fillBlock(origin, span, u8(lv + 1));
    for (int z = origin.z; z < int(origin.z) + span; ++z)
      for (int y = origin.y; y < int(origin.y) + span; ++y)
        for (int x = origin.x; x < int(origin.x) + span; ++x)
          stitched_[size_t((z * grid_ + y) * grid_ + x)] = 1;
    changed = true;
  }
  return changed;
}

void BrickCut::fillReason(ivec3 origin, int span, CutReason why) {
  for (int z = origin.z; z < int(origin.z) + span; ++z)
    for (int y = origin.y; y < int(origin.y) + span; ++y)
      for (int x = origin.x; x < int(origin.x) + span; ++x)
        wantReason_[size_t((z * grid_ + y) * grid_ + x)] = u8(why);
}

CutReason BrickCut::reasonOfBrick(ivec3 b) const {
  if (reason_.size() != level_.size()) return CutReason::Fixed;
  b = hlslpp::clamp(b, ivec3(0), ivec3(grid_ - 1));
  return CutReason(reason_[size_t((b.z * grid_ + b.y) * grid_ + b.x)]);
}

void BrickCut::forget(const BrickField& field, const vec3& lo, const vec3& hi) {
  shape_.resize(field.nodes().size(), -1);
  error_.resize(field.nodes().size(), -1.0f);
  faceHidden_.resize(field.nodes().size(), {});
  faceHiddenKnown_.resize(field.nodes().size(), 0);
  for (u32 i = 0; i < static_cast<u32>(shape_.size()); ++i) {
    if (shape_[i] < 0 && error_[i] < 0.0f && !faceHiddenKnown_[i]) continue;
    vec3 nlo, nhi;
    field.nodeBounds(i, nlo, nhi);
    if (hlslpp::any(nhi < lo) || hlslpp::any(nlo > hi)) continue;
    shape_[i] = -1;
    error_[i] = -1.0f;
    faceHiddenKnown_[i] = 0;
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
  if (node >= shape_.size()) {
    shape_.resize(field.nodes().size(), -1);
    error_.resize(field.nodes().size(), -1.0f);
  }
  why = CutReason::Fixed;
  if (view_) {
    if (error_[node] < 0.0f) error_[node] = geometricError(field, node);
    vec3 lo, hi;
    field.nodeBounds(node, lo, hi);
    const float dist = hlslpp::length(hlslpp::max(hlslpp::max(lo - view_->eye, view_->eye - hi), vec3(0.0f)));
    if (error_[node] * view_->focalPx <= view_->pixelError * dist) return true;
    why = CutReason::ViewError;
    return false;
  }
  if (!lod_) return false;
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
  const int stride = field.brickStride(n.depth);
  if (stride <= 1) return 0.0f;
  const int shift = field.cellDepth() - int(n.depth);
  const ivec3 base = n.index * (1 << shift);
  const float h = field.cellSize() * float(stride);

  float worst = 0.0f;
  for (u32 cz = 0; cz < kBrickCells; ++cz) {
    for (u32 cy = 0; cy < kBrickCells; ++cy) {
      for (u32 cx = 0; cx < kBrickCells; ++cx) {
        const ivec3 g = base + ivec3(int(cx), int(cy), int(cz)) * stride;
        if (!field.regionHasSurface(g, stride)) continue;
        vec3 normals[12];
        int count = 0;
        for (u32 axis = 0; axis < 3; ++axis) {
          const auto [b, c] = otherAxes(static_cast<int>(axis));
          for (int u = 0; u < 2; ++u) {
            for (int v = 0; v < 2; ++v) {
              ivec3 e = g;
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

// Every brick at `uniformLevel_`, or shallower where the tree already stops
// (a homogeneous node holds no surface, so meshing it at its own depth costs
// nothing and produces nothing).
void BrickCut::chooseUniform(const BrickField& field, u32 node, int want) {
  const FieldNode& n = field.nodes()[node];
  const int span = 1 << (field.brickDepth() - int(n.depth));
  if (n.isLeaf() || int(n.depth) >= want) {
    fillBlock(n.index * span, span, n.depth);
    return;
  }
  for (int k = 0; k < 8; ++k) chooseUniform(field, n.child0 + u32(k), want);
}

u8 BrickCut::levelOfBrick(ivec3 b) const {
  b = hlslpp::clamp(b, ivec3(0), ivec3(grid_ - 1));
  return level_[size_t((b.z * grid_ + b.y) * grid_ + b.x)];
}

void BrickCut::fillBlock(ivec3 origin, int span, u8 value) {
  for (int z = origin.z; z < int(origin.z) + span; ++z)
    for (int y = origin.y; y < int(origin.y) + span; ++y)
      for (int x = origin.x; x < int(origin.x) + span; ++x)
        level_[size_t((z * grid_ + y) * grid_ + x)] = value;
}

// Can this whole subtree be meshed at its own level? Two ways to fail: a
// coarse edge that spans more than one crossing (detail the level cannot
// hold), or crossings inside one cell whose normals disagree -- the same
// normal-angle criterion the octree used to split on.
CutReason BrickCut::representable(const BrickField& field, u32 node) const {
  const FieldNode& n = field.nodes()[node];
  const int stride = field.brickStride(n.depth);
  if (stride <= 1) return CutReason::Coarsest;
  const int shift = field.cellDepth() - int(n.depth);
  const ivec3 base = n.index * (1 << shift);
  const float cosLo = std::cos(float(hlslpp::radians(hlslpp::float1(lodAngleDeg_))));
  const float tol = kHiddenDetailCells * field.cellSize();

  for (u32 cz = 0; cz < kBrickCells; ++cz) {
    for (u32 cy = 0; cy < kBrickCells; ++cy) {
      for (u32 cx = 0; cx < kBrickCells; ++cx) {
        const ivec3 g = base + ivec3(int(cx), int(cy), int(cz)) * stride;
        // Every cell the octree cannot prove empty, not just the ones whose
        // coarse corners straddle -- see BrickMesher::meshBrick.
        if (!field.regionHasSurface(g, stride)) continue;
        vec3 normals[12];
        int count = 0;
        for (u32 axis = 0; axis < 3; ++axis) {
          const auto [b, c] = otherAxes(static_cast<int>(axis));
          for (int u = 0; u < 2; ++u) {
            for (int v = 0; v < 2; ++v) {
              ivec3 e = g;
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

void BrickCut::chooseCut(const BrickField& field, u32 node, const vec3* lo, const vec3* hi) {
  const FieldNode& n = field.nodes()[node];
  const int span = 1 << (field.brickDepth() - int(n.depth));
  if (lo && hi) { // region-limited refresh: leave the rest of the cut alone
    vec3 nlo, nhi;
    field.nodeBounds(node, nlo, nhi);
    if (hlslpp::any(nhi < *lo) || hlslpp::any(nlo > *hi)) return;
  }
  // The root has no coarser level; below it, the parent's refusal (written
  // over this block when it recursed) is the reason this block is not coarser.
  if (n.depth == 0) fillReason(ivec3(0), span, CutReason::Coarsest);
  CutReason why = CutReason::Fixed;
  if (n.isLeaf() || int(n.depth) >= field.brickDepth() || coarseEnough(field, node, why)) {
    fillBlock(n.index * span, span, n.depth);
    return;
  }
  fillReason(n.index * span, span, why);
  // If the old cut stopped at or above this node, it filled the whole block, so
  // children outside the edit would keep that coarse level. Decide them all,
  // as a rebuild would.
  if (lo && hi && levelOfBrick(n.index * span) <= n.depth) lo = hi = nullptr;
  for (int k = 0; k < 8; ++k) chooseCut(field, n.child0 + u32(k), lo, hi);
}

// A cell may only meet cells one level away, across faces AND edges: the face
// stitch assumes a 2:1 ratio, and an edge shared by cells two levels apart
// would break loop linking even where the faces look balanced.
void BrickCut::balanceCut() {
  const int gridLog = grid_ > 1 ? 31 - __builtin_clz(u32(grid_)) : 0;
  for (int pass = 0; pass < 32; ++pass) {
    bool changed = false;
    for (int z = 0; z < grid_; ++z) {
      for (int y = 0; y < grid_; ++y) {
        for (int x = 0; x < grid_; ++x) {
          const ivec3 b(x, y, z);
          const u8 lv = levelOfBrick(b);
          u8 worst = lv;
          for (int dz = -1; dz <= 1; ++dz)
            for (int dy = -1; dy <= 1; ++dy)
              for (int dx = -1; dx <= 1; ++dx) {
                if (std::abs(dx) + std::abs(dy) + std::abs(dz) > 2) continue; // faces + edges
                const ivec3 nb = b + ivec3(dx, dy, dz);
                if (hlslpp::any(nb < ivec3(0))
                 || hlslpp::any(nb >= ivec3(grid_))) continue;
                worst = std::max(worst, levelOfBrick(nb));
              }
          if (worst <= lv + 1) continue;
          const int span = 1 << (gridLog - int(lv));
          fillBlock((b / span) * span, span, static_cast<u8>(lv + 1));
          changed = true;
        }
      }
    }
    if (!changed) return;
  }
}

u32 BrickCut::nodeOfBrick(const BrickField& field, ivec3 b, u8 depth) const {
  u32 idx = 0;
  for (int d = 0; d < int(depth); ++d) {
    const FieldNode& n = field.nodes()[idx];
    if (n.isLeaf()) return idx;
    const int shift = field.brickDepth() - d - 1;
    idx = n.child0 + u32(((int(b.x) >> shift) & 1) + 2 * ((int(b.y) >> shift) & 1)
                       + 4 * ((int(b.z) >> shift) & 1));
  }
  return idx;
}

} // namespace cms
