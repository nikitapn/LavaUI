#include "voxel/cms/field.hpp"
#include "edit_pages.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <format>
#include <stdexcept>

#include "voxel/cms/parallel.hpp"

#include "tracy/Tracy.hpp"

namespace cms {

// Filled ground (LF_CMS_MAT_FILLED_ROCK, LF_CMS_MAT_FILLED) stays that, or a
// vein would come back in a hole that was dug and filled.
static constexpr bool isFilled(u8 material) { return material == 6 || material == 7; }
static constexpr u8 overFilled(u8 was, u8 to) { return isFilled(was) && to <= 1 ? u8(7 - to) : to; }
namespace {

// Root of f along [p0, p1] by bisection, given the two end values. The brushes
// and the seed scenes are true distance fields, so this converges fast; a
// straight lerp of the end values is only first order and this is meant to be
// the "exact" intersection.
template <class Fn>
float refineRoot(const Fn& f, const vec3& p0, const vec3& p1,
                 float v0, float v1, int steps = 12) {
  float lo = 0.0f, hi = 1.0f;
  if ((v0 < 0.0f) == (v1 < 0.0f)) return 0.5f;
  const bool negAtLo = v0 < 0.0f;
  for (int i = 0; i < steps; ++i) {
    const float mid = 0.5f * (lo + hi);
    const bool neg = f(hlslpp::lerp(p0, p1, mid)) < 0.0f;
    if (neg == negAtLo) lo = mid;
    else                hi = mid;
  }
  return 0.5f * (lo + hi);
}

template <class Fn>
vec3 gradientOf(const Fn& f, const vec3& p, float h) {
  // At kilometre scales a fixed epsilon can round both probes to p.
  // Choose an exactly representable step covering multiple float ULPs.
  const float magnitude = std::max({std::abs(float(p.x)), std::abs(float(p.y)), std::abs(float(p.z))});
  if (magnitude >= 1024.0f) h = std::max(h, std::ldexp(1.0f, std::ilogb(magnitude) - 19));
  vec3 g{
    f(p + vec3(h, 0, 0)) - f(p - vec3(h, 0, 0)),
    f(p + vec3(0, h, 0)) - f(p - vec3(0, h, 0)),
    f(p + vec3(0, 0, h)) - f(p - vec3(0, 0, h)),
  };
  const float m = hlslpp::length(g);
  return m > 1e-20f ? g / m : vec3(0.0f, 1.0f, 0.0f);
}

u16 packT(float t) {
  return static_cast<u16>(std::lround(std::clamp(t, 0.0f, 1.0f) * 65535.0f));
}

float unpackT(u16 t) { return static_cast<float>(t) / 65535.0f; }

template<class Fn>
HermiteEdge solveEdge(const Fn& sdf, const vec3& p0, const vec3& p1, float a, float b) {
  const float t = refineRoot(sdf, p0, p1, a, b);
  const vec3 hit = hlslpp::lerp(p0, p1, t);
  return {packT(t), packNormal(gradientOf(sdf, hit, kNormalEps))};
}

HermiteEdge generateEdge(const DensityFn& sdf, const vec3& p0, const vec3& p1) {
  return solveEdge(sdf, p0, p1, sdf(p0), sdf(p1));
}

} // namespace

BrickField::BrickField() = default;
BrickField::~BrickField() = default;
BrickField::BrickField(BrickField&&) noexcept = default;
BrickField& BrickField::operator=(BrickField&&) noexcept = default;

PackedNormal packNormal(const vec3& n) {
  const float m = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
  vec3 v = m > 1e-20f ? n / m : vec3(0.0f, 1.0f, 0.0f);
  float ox = v.x, oy = v.y;
  if (v.z < 0.0f) {
    const float ax = (1.0f - std::abs(v.y)) * (v.x >= 0.0f ? 1.0f : -1.0f);
    const float ay = (1.0f - std::abs(v.x)) * (v.y >= 0.0f ? 1.0f : -1.0f);
    ox = ax;
    oy = ay;
  }
  PackedNormal q;
  q.x = static_cast<i8>(std::lround(std::clamp(ox, -1.0f, 1.0f) * 127.0f));
  q.y = static_cast<i8>(std::lround(std::clamp(oy, -1.0f, 1.0f) * 127.0f));
  return q;
}

vec3 unpackNormal(PackedNormal q) {
  vec3 v(static_cast<float>(q.x) / 127.0f, static_cast<float>(q.y) / 127.0f, 0.0f);
  v.z = 1.0f - std::abs(v.x) - std::abs(v.y);
  if (v.z < 0.0f) {
    const float ax = (1.0f - std::abs(v.y)) * (v.x >= 0.0f ? 1.0f : -1.0f);
    const float ay = (1.0f - std::abs(v.x)) * (v.y >= 0.0f ? 1.0f : -1.0f);
    v.x = ax;
    v.y = ay;
  }
  const float m = hlslpp::length(v);
  return m > 1e-20f ? v / m : vec3(0.0f, 1.0f, 0.0f);
}

i8 packValue(float v, float scale) {
  const float n = std::clamp(v / scale, -1.0f, 1.0f);
  int q = static_cast<int>(std::lround(n * 127.0f));
  q = std::clamp(q, -127, 127);
  // 0 reads as outside, so a negative value must never round into it.
  if (q == 0 && v < 0.0f) q = -1;
  return static_cast<i8>(q);
}

float unpackValue(i8 q, float scale) {
  return static_cast<float>(q) / 127.0f * scale;
}

std::string EditStats::str() const {
  return std::format("{} bricks ({} new, {} collapsed), {} corners, edges: {} kept {} brush {} lerp {} ambiguous",
                         bricksVisited, bricksMaterialised, bricksCollapsed,
                         cornersChanged, edgesKept, edgesFromBrush,
                         edgesInterpolated, edgesAmbiguous);
}

float BrickField::nodeScale(u8 depth) const {
  // Cell size at this node's level times the range we care to resolve.
  const float cell = 2.0f * extent_ / static_cast<float>(i64(1) << (int(depth) + int(kBrickLogCells)));
  return kValueCells * cell;
}

u32 BrickField::allocBrick() const {
  if (!freeBricks_.empty()) {
    const u32 idx = freeBricks_.back();
    freeBricks_.pop_back();
    bricks_[idx] = Brick{};
    return idx;
  }
  bricks_.emplace_back();
  return static_cast<u32>(bricks_.size() - 1);
}

u32 BrickField::attachBrick(u32 node) const {
  const u32 brick = allocBrick();
  nodes_[node].brick = brick;
  bricks_[brick].owner = node;
  for (u32 i = node; i != ~0u; i = nodes_[i].parent) ++nodes_[i].bricksBelow;
  return brick;
}

void BrickField::detachBrick(u32 node) const {
  if (!nodes_[node].hasBrick()) return;
  const u32 slot = nodes_[node].brick;
  if (generated()) {
    // Only nodes are stable handles. Moving the tail into the hole releases
    // storage and keeps versions attached to their original contents.
    if (slot != bricks_.size() - 1) {
      bricks_[slot] = std::move(bricks_.back());
      nodes_[bricks_[slot].owner].brick = slot;
    }
    bricks_.pop_back();
  } else {
    // Baked Vulkan uploads address slots directly across incremental edits.
    bricks_[slot] = Brick{};
    freeBricks_.push_back(slot);
  }
  nodes_[node].brick = ~0u;
  for (u32 i = node; i != ~0u; i = nodes_[i].parent) --nodes_[i].bricksBelow;
}

void BrickField::fillUniform(Brick& b, i8 value, float scale) const {
  b.scale = scale;
  b.flags = 0;
  b.occupied = 0;
  b.corner.fill(value);
  b.edge = {};
}

// A brick can go back to a saturated byte once nothing in it carries surface.
// The test is over every corner ANY cell of the brick touches, which is the
// closed range [0, B] -- not the half-open [0, B) the brick owns.
//
// That distinction is the whole point. A cell at the far corner of the brick
// reaches corners owned by the neighbour along each axis AND by the diagonal
// neighbour, and those are not constrained by anything inside this brick. Test
// only the owned corners plus the outgoing axis edges, and a cell sitting on
// two boundaries at once can still straddle: the neighbouring brick contours
// their shared face, this one is collapsed and contours nothing, and the face
// ends up claimed by a single side. That is a pinhole, and it is what this
// used to produce -- 0 to 29 unmatched edges after ten strokes.
//
// Magnitudes below saturation only mean anything within kValueCells of a
// surface, and the stored Hermite of neighbouring bricks is untouched, so
// re-saturating is invisible. Without collapsing at all, every subtract would
// leave a permanent scar of near-zero values holding a brick open in empty
// space.
BrickField::CornerSigns BrickField::cornerSigns(u32 node) const {
  const FieldNode& n = nodes_[node];
  Brick& b = bricks_[n.brick];
  const i64 stride = brickStride(n.depth);
  const LatticeIndex base = n.index * int(kBrickCells);
  constexpr int side = int(kBrickCells) + 1;
  // Signs of the closed range read once: owned corners straight from the
  // brick, the far layer from the neighbours.
  CornerSigns neg;
  for (int z = 0; z < side; ++z)
    for (int y = 0; y < side; ++y)
      for (int x = 0; x < side; ++x) {
        const bool owned = x < int(kBrickCells) && y < int(kBrickCells) && z < int(kBrickCells);
        neg[size_t((z * side + y) * side + x)] = owned
          ? b.corner[Brick::cornerAt(u32(x), u32(y), u32(z))] < 0
          : cornerValue((base + LatticeIndex(x, y, z)) * stride, stride) < 0.0f;
      }
  return neg;
}

void BrickField::refreshOccupancy(u32 node) const {
  auto& b = bricks_[nodes_[node].brick];
  const auto neg = cornerSigns(node);
  constexpr int side = kSide;
  u64 mask = 0;
  for (u32 bz = 0; bz < kOccSide; ++bz)
    for (u32 by = 0; by < kOccSide; ++by)
      for (u32 bx = 0; bx < kOccSide; ++bx) {
        const ivec3 o = ivec3(int(bx), int(by), int(bz)) * int(kOccCells);
        const bool first = neg[size_t((o.z * side + o.y) * side + o.x)];
        bool mixed = false;
        for (int z = 0; z <= int(kOccCells) && !mixed; ++z)
          for (int y = 0; y <= int(kOccCells) && !mixed; ++y)
            for (int x = 0; x <= int(kOccCells) && !mixed; ++x)
              mixed = neg[size_t(((o.z + z) * side + o.y + y) * side + o.x + x)] != first;
        if (mixed) mask |= u64(1) << ((bz * kOccSide + by) * kOccSide + bx);
      }
  b.occupied = mask;
}

// The blocks overlap at their shared corners, so an empty mask means the whole
// closed range agrees. Requires refreshOccupancy() after the corners settled.
bool BrickField::canCollapse(u32 node, bool& solid) const {
  const Brick& b = bricks_[nodes_[node].brick];
  if (b.occupied != 0) return false;
  solid = b.corner[0] < 0;
  return true;
}

vec3 BrickField::cornerPoint(LatticeIndex g) const {
  return latticePoint(domainLo(), domainHi(), cellDepth(), g);
}

u32 BrickField::findNode(LatticeIndex cell, i64 stride) const {
  if (nodes_.empty()) return ~0u;
  const i64 total = cellsPerSide();
  cell = cell.clamped(total - 1);
  u32 idx = 0;
  const int depth = brickDepth_ - std::countr_zero(u64(stride));
  for (int d = 0; d < depth; ++d) {
    const FieldNode& n = nodes_[idx];
    if (n.isLeaf()) return idx;
    const int shift = cellDepth() - d - 1;
    idx = n.child0 + cell.octant(shift);
  }
  return idx;
}

float BrickField::cornerValue(LatticeIndex g, i64 stride) const {
  if (nodes_.empty()) return 1.0f;
  // The far wall of the domain has no owning brick; clamp onto the last owned
  // plane. Prototype boundary condition -- the surface must stay off the wall.
  if (!generated()) stride = 1;
  const i64 total = cellsPerSide();
  const LatticeIndex c = g.clamped(total - stride);
  const FieldNode& n = nodes_[findNode(c, stride)];
  if (generated() && !n.uniform && (!n.hasBrick() || brickStride(n.depth) != stride)) {
    // Point queries outside the prepared cut must not grow it.
    const float scale = kValueCells * cellSize() * float(stride);
    return unpackValue(packValue(overlayValue(c), scale), scale);
  }
  if (!n.hasBrick()) return unpackValue(n.uniform, nodeScale(n.depth));
  const Brick& b = bricks_[n.brick];
  const LatticeIndex l = (stride == 1 ? c : c / stride) - n.index * kBrickCells;
  return unpackValue(b.corner[Brick::cornerAt(u32(l.x), u32(l.y), u32(l.z))], b.scale);
}

bool BrickField::crossing(int axis, LatticeIndex g, vec3& p, vec3& n) const {
  if (generated()) return crossingAtStride(axis, g, 1, p, n);
  // No brick owns an edge starting on the far wall of the domain, and a coarse
  // walk reaches it. cornerValue() clamps there by design; an edge record
  // cannot, so report no crossing and leave the mesh open at the wall.
  const i64 total = cellsPerSide();
  if (!g.inside(total)) return false;
  LatticeIndex g1 = g;
  g1[axis] += 1;
  const float v0 = cornerValue(g);
  const float v1 = cornerValue(g1);
  if ((v0 < 0.0f) == (v1 < 0.0f)) return false;
  const u32 leaf = findNode(g);
  if (leaf == ~0u) return false;
  const FieldNode& nd = nodes_[leaf];
  if (!nd.hasBrick()) return false;
  const Brick& b = bricks_[nd.brick];
  const int shift = cellDepth() - int(nd.depth);
  const LatticeIndex base = nd.index * (i64(1) << shift);
  const LatticeIndex l = g - base;
  const HermiteEdge e = b.edge[Brick::edgeAt(u32(axis), u32(l.x), u32(l.y), u32(l.z))];
  p = hlslpp::lerp(cornerPoint(g), cornerPoint(g1), unpackT(e.t));
  n = unpackNormal(e.n);
  return true;
}

bool BrickField::crossingAtStride(int axis, LatticeIndex g, i64 stride, vec3& p, vec3& n,
                                  int* extra, i64* sub) const {
  if (extra) *extra = 0;
  if (sub) *sub = 0;
  if (generated()) {
    if (!g.inside(cellsPerSide())) return false;
    LatticeIndex end = g;
    end[axis] += stride;
    const FieldNode& owner = nodes_[findNode(g, stride)];
    const bool derived = owner.editsBelow && !owner.edited;
    if (extra && derived) {
      if (owner.hasBrick()) {
        const auto l = g / stride - owner.index * kBrickCells;
        const u32 e = Brick::edgeAt(axis, l.x, l.y, l.z);
        const auto& counts = bricks_[owner.brick].extraCrossings;
        const auto it = std::lower_bound(counts.begin(), counts.end(), e,
          [](auto pair, u32 edge) { return pair.first < edge; });
        if (it != counts.end() && it->first == e) *extra = it->second;
      } else {
        overlayEdge(axis, g, stride, extra);
      }
    }
    HermiteEdge edge;
    if (owner.hasBrick() && brickStride(owner.depth) == stride) {
      // The packed edge bit already records a sign change at this level,
      // including edges ending in the next brick. Avoid two tree walks.
      const auto l = g / stride - owner.index * kBrickCells;
      const auto* hit = bricks_[owner.brick].edge.find(Brick::edgeAt(axis, l.x, l.y, l.z));
      if (!hit) return false;
      edge = *hit;
    } else {
      if (owner.uniform || (cornerValue(g, stride) < 0) == (cornerValue(end, stride) < 0)) return false;
      edge = overlayEdge(axis, g, stride);
    }
    p = hlslpp::lerp(cornerPoint(g), cornerPoint(end), unpackT(edge.t));
    n = unpackNormal(edge.n);
    if (extra && !*extra) *extra = 1;
    return true;
  }
  if (stride <= 1) {
    const bool hit = crossing(axis, g, p, n);
    if (extra) *extra = hit ? 1 : 0;
    return hit;
  }
  if (nodes_.empty() || !g.inside(cellsPerSide())) return false;
  LatticeIndex far = g;
  far[axis] += stride;
  const bool straddles = (cornerValue(g) < 0.0f) != (cornerValue(far) < 0.0f);

  // Walk the fine sub-edges. An odd count means the span really does change
  // sign; the first sub-crossing is the one the coarse edge stands for.
  bool found = false;
  int count = 0;
  for (i64 k = 0; k < stride; ++k) {
    LatticeIndex fine = g;
    fine[axis] += k;
    // A homogeneous node owns no crossings, including the last outgoing
    // edge. Jump to the next owner instead of scanning a planet-sized gap.
    if (stride > kBrickCells && (k == 0 || fine[axis] % kBrickCells == 0)) {
      const FieldNode& owner = nodes_[findNode(fine)];
      if (!owner.hasBrick()) {
        const i64 span = brickStride(owner.depth) * kBrickCells;
        k += span - (fine[axis] & (span - 1)) - 1;
        continue;
      }
    }
    vec3 sp, sn;
    if (!crossing(axis, fine, sp, sn)) continue;
    ++count;
    if (!found) {
      p = sp;
      n = sn;
      if (sub) *sub = k;
      found = true;
    }
  }
  if (extra) *extra = count;
  return straddles && found;
}

float BrickField::hiddenDetail(int axis, LatticeIndex g, i64 stride) const {
  if (generated()) {
    // Sample the edited lattice at its own depth. Scanning a fixed number
    // of finest cells can miss the entire feature in a deep field.
    std::vector<float> values;
    const auto visit = [&](auto&& self, LatticeIndex p, i64 step) -> void {
      const auto& n = nodes_[findNode(p, step)];
      if (step > 1 && n.editsBelow && !n.edited) {
        self(self, p, step / 2);
        p[axis] += step / 2;
        self(self, p, step / 2);
      } else {
        values.push_back(overlayValue(p));
      }
    };
    visit(visit, g, stride);
    g[axis] += stride;
    values.push_back(overlayValue(g));
    // Best single split: minimise the worst wrong-side distance.
    std::vector<float> suffix(values.size() + 1);
    const bool last = values.back() < 0;
    for (size_t i = values.size(); i-- > 0;)
      suffix[i] = std::max(suffix[i+1], (values[i] < 0) == last ? 0.f : std::abs(values[i]));
    float prefix = 0, best = suffix[0];
    for (size_t i = 0; i < values.size(); ++i) {
      if ((values[i] < 0) != (values.front() < 0)) prefix = std::max(prefix, std::abs(values[i]));
      best = std::min(best, std::max(prefix, suffix[i+1]));
    }
    return best;
  }
  float v[65];
  stride = std::min<i64>(stride, 64);
  int changes = 0;
  for (int k = 0; k <= stride; ++k) {
    LatticeIndex c = g;
    c[axis] += k;
    v[k] = cornerValue(c);
    if (k > 0 && (v[k] < 0.0f) != (v[k - 1] < 0.0f)) ++changes;
  }
  if (changes <= 1) return 0.0f;
  // Split j: corners before it read as v[0]'s side, from it on as v[stride]'s.
  const bool first = v[0] < 0.0f, last = v[stride] < 0.0f;
  float best = 1e30f;
  for (int j = 0; j <= stride + 1; ++j) {
    float lost = 0.0f;
    for (int k = 0; k <= stride; ++k)
      if ((v[k] < 0.0f) != (k < j ? first : last)) lost = std::max(lost, std::abs(v[k]));
    best = std::min(best, lost);
  }
  return best;
}

float BrickField::sample(const vec3& p) const {
  if (generated()) {
    if (!hasEdits()) return generator_.density(p);
    const u32 i = overlayOwner(cellIndexOf(p));
    if (i == ~0u) return generator_.density(p);
    return faceSample(p, brickStride(nodes_[i].depth));
  }
  return faceSample(p, 1);
}

float BrickField::faceSample(const vec3& p, i64 stride) const {
  if (!generated()) stride = 1;
  if (nodes_.empty()) return 1.0f;
  // There is no data outside the stored domain. Report the distance to the
  // domain box instead, which under-estimates the distance to the surface and
  // so still lets a sphere-tracing brush ray converge onto it.
  const float outside = sdf::box(p, vec3(0.0f), vec3(extent_));
  if (outside > 0.0f) return outside;
  const i64 total = cellsPerSide() / stride;
  const float span = domainHi() - domainLo();
  const vec3 u = (p - vec3(domainLo())) / span * static_cast<float>(total);
  const LatticeIndex c = LatticeIndex::floorClamped(u, total - 1);
  const vec3 w = hlslpp::clamp(u - c.asFloat(), vec3(0.0f), vec3(1.0f));
  float v[8];
  if (generated()) {
    for (int k = 0; k < 8; ++k) v[k] = cornerValue((c + cornerOffset(k)) * stride, stride);
  } else {
    // Baked fast path: one descent, then eight local reads.
    const u32 leaf = findNode(c);
    const FieldNode& nd = nodes_[leaf];
    const int shift = cellDepth() - int(nd.depth);
    const LatticeIndex l = c - nd.index * (i64(1) << shift);
    const i64 brickSpan = i64(1) << shift;
    if (nd.hasBrick() && l.x + 1 < brickSpan && l.y + 1 < brickSpan && l.z + 1 < brickSpan) {
      const Brick& b = bricks_[nd.brick];
      for (int k = 0; k < 8; ++k) {
        const LatticeIndex o = l + cornerOffset(k);
        v[k] = unpackValue(b.corner[Brick::cornerAt(u32(o.x), u32(o.y), u32(o.z))], b.scale);
      }
    } else if (!nd.hasBrick()) {
      return unpackValue(nd.uniform, nodeScale(nd.depth));
    } else {
      for (int k = 0; k < 8; ++k) v[k] = cornerValue(c + cornerOffset(k));
    }
  }
  const float x00 = std::lerp(v[0], v[1], float(w.x));
  const float x10 = std::lerp(v[2], v[3], float(w.x));
  const float x01 = std::lerp(v[4], v[5], float(w.x));
  const float x11 = std::lerp(v[6], v[7], float(w.x));
  return std::lerp(std::lerp(x00, x10, float(w.y)), std::lerp(x01, x11, float(w.y)), float(w.z));
}

LatticeIndex BrickField::cellIndexOf(const vec3& p) const {
  const i64 total = cellsPerSide();
  const float span = domainHi() - domainLo();
  const vec3 u = (p - vec3(domainLo())) / span * static_cast<float>(total);
  return LatticeIndex::floorClamped(u, total - 1);
}

bool BrickField::regionHasSurface(LatticeIndex g, i64 stride) const {
  if (nodes_.empty()) return false;
  if (generated()) {
    const bool sign = cornerValue(g, stride) < 0;
    for (int k = 1; k < 8; ++k)
      if ((cornerValue(g + LatticeIndex(cornerOffset(k)) * stride, stride) < 0) != sign)
        return true;
    return false;
  }
  const LatticeIndex end = g + LatticeIndex(stride);
  // Over the nodes whose cells overlap [g, end). A span aligned to its own
  // stride -- every caller's -- is one node, so this is a single descent.
  const auto visit = [&](auto&& self, u32 idx) -> bool {
    const FieldNode& n = nodes_[idx];
    if (n.bricksBelow == 0) return false;
    const i64 span = i64(1) << (cellDepth() - int(n.depth));
    const LatticeIndex base = n.index * span;
    for (int a = 0; a < 3; ++a)
      if (end[a] <= base[a] || g[a] >= base[a] + span) return false;
    if (n.isLeaf()) {
      // Only a leaf at brickDepth can carry a brick, so span == kBrickCells.
      const u64 occ = bricks_[n.brick].occupied;
      ivec3 lo, hi;
      for (int a = 0; a < 3; ++a) {
        lo[a] = int((std::max(g[a], base[a]) - base[a]) >> kOccLog);
        hi[a] = int((std::min(end[a], base[a] + span) - base[a] - 1) >> kOccLog);
      }
      for (int z = lo.z; z <= hi.z; ++z)
        for (int y = lo.y; y <= hi.y; ++y)
          for (int x = lo.x; x <= hi.x; ++x)
            if (occ >> ((z * int(kOccSide) + y) * int(kOccSide) + x) & 1u) return true;
      return false;
    }
    for (int k = 0; k < 8; ++k)
      if (self(self, n.child0 + u32(k))) return true;
    return false;
  };
  return visit(visit, 0);
}

std::optional<vec3> BrickField::raycast(vec3 o, vec3 d, float tmax, int steps) const {
  const float len = hlslpp::length(d);
  if (nodes_.empty() || len < 1e-12f) return std::nullopt;
  d /= len;

  // Slab clip against the domain: the field only exists in here.
  float t0 = 0.0f, t1 = tmax;
  for (int a = 0; a < 3; ++a) {
    if (std::abs(d[a]) < 1e-12f) {
      if (o[a] < domainLo() || o[a] > domainHi()) return std::nullopt;
      continue;
    }
    float ta = (domainLo() - o[a]) / d[a];
    float tb = (domainHi() - o[a]) / d[a];
    if (ta > tb) std::swap(ta, tb);
    t0 = std::max(t0, ta);
    t1 = std::min(t1, tb);
  }
  if (t0 > t1) return std::nullopt;

  const float cell = cellSize();
  const float eps = 0.01f * cell;
  float t = t0 + eps;

  const auto exitT = [&](const vec3& lo, const vec3& hi) {
    float e = t1;
    for (int a = 0; a < 3; ++a) {
      if (std::abs(d[a]) < 1e-12f) continue;
      const float f = ((d[a] > 0.0f ? hi[a] : lo[a]) - o[a]) / d[a];
      if (f > t) e = std::min(e, f);
    }
    return e;
  };

  // The generator cannot bound distance to a sculpted surface in a
  // different subtree. Stop at the next storage boundary in either direction.
  const auto advance = [&](float step) {
    float next = t + step;
    if (hasEdits()) {
      const auto c = cellIndexOf(o + d * t);
      u32 i = 0;
      while (nodes_[i].editsBelow && !nodes_[i].edited)
        i = nodes_[i].child0 + c.octant(cellDepth() - nodes_[i].depth - 1);
      vec3 lo, hi;
      nodeBounds(i, lo, hi);
      next = std::min(next, exitT(lo, hi) + eps);
    }
    return next;
  };

  // Started buried in the model: walk out before looking for a surface, or the
  // very first sample reports a hit at the camera.
  if (t <= t1 && sample(o + d * t) < 0.0f) {
    while (t <= t1) {
      const float v = sample(o + d * t);
      if (v >= 0) break;
      const float step = generated() ? std::max(-v * 0.8f, cell * 0.5f) : cell * 0.5f;
      const float next = advance(step);
      if (next <= t) return std::nullopt;
      t = next;
    }
  }

  for (int i = 0; i < steps && t <= t1; ++i) {
    const vec3 p = o + d * t;
    if (generated()) {
      const float v = sample(p);
      if (v < eps) return p;
      t = advance(std::max(v * 0.8f, eps));
      continue;
    }
    const u32 leaf = findNode(cellIndexOf(p));
    const FieldNode& n = nodes_[leaf];
    if (!n.hasBrick()) {
      // Empty or solid all the way through: skip the node in one step. This is
      // what makes a large domain traceable at all -- the stored value
      // saturates a couple of cells from the surface and cannot say "nothing
      // for the next hundred cells".
      vec3 nlo, nhi;
      nodeBounds(leaf, nlo, nhi);
      if (n.uniform < 0) return p; // entered solid across the node wall
      t = exitT(nlo, nhi) + eps;
      continue;
    }
    const float v = sample(p);
    if (v < eps) return p;
    t += std::max(v * 0.8f, eps);
  }
  return std::nullopt;
}

DensityFn BrickField::function() const {
  return [this](const vec3& p) { return sample(p); };
}

i8 BrickField::uniformSign(const DensityFn& sdf, u32 node) const {
  vec3 lo, hi;
  nodeBounds(node, lo, hi);
  const float halfDiag = 0.5f * float(hlslpp::length(hi - lo));

  // A 1-Lipschitz field cannot reach the surface inside this node if its
  // centre is farther out than the half diagonal, so the whole subtree is
  // homogeneous and costs nothing but a saturated byte. min/max of Lipschitz
  // fields stay Lipschitz, so edits preserve this. The corners are checked too
  // because a seed that is merely an implicit function rather than a distance
  // field (Scene::Hyperbola) breaks the distance bound on its own.
  const float d = sdf(0.5f * (lo + hi));
  if (std::abs(d) > halfDiag * 1.05f) {
    bool uniform = true;
    for (int k = 0; k < 8 && uniform; ++k) {
      const vec3 c = hlslpp::lerp(lo, hi, vec3(cornerOffset(k)));
      uniform = (sdf(c) < 0.0f) == (d < 0.0f);
    }
    if (uniform) return d < 0.0f ? i8(-127) : i8(127);
  }
  return 0;
}

u32 BrickField::splitNode(u32 node) const {
  u32 child0;
  if (freeChildGroups_.empty()) {
    child0 = u32(nodes_.size());
    nodes_.resize(child0 + 8);
  } else {
    child0 = freeChildGroups_.back();
    freeChildGroups_.pop_back();
    std::fill_n(nodes_.begin() + child0, 8, FieldNode{});
  }
  nodes_[node].child0 = child0;
  for (int k = 0; k < 8; ++k) {
    FieldNode& child = nodes_[child0 + k];
    child.index = nodes_[node].index * 2 + cornerOffset(k);
    child.depth = nodes_[node].depth + 1;
    child.parent = node;
  }
  return child0;
}

void BrickField::buildNode(const DensityFn& sdf, u32 self) {
  nodes_[self].uniform = uniformSign(sdf, self);
  if (nodes_[self].uniform) return;
  if (nodes_[self].depth < brickDepth_) {
    const u32 child0 = splitNode(self);
    for (u32 k = 0; k < 8; ++k) buildNode(sdf, child0 + k);
    return;
  }
  attachBrick(self);
  fillCorners(sdf, self);
}

void BrickField::fillCorners(const DensityFn& sdf, u32 node) const {
  fillCorners(sdf, node, bricks_[nodes_[node].brick]);
}

void BrickField::fillCorners(const DensityFn& sdf, u32 node, Brick& b) const {
  const FieldNode& n = nodes_[node];
  b.scale = nodeScale(n.depth);
  const i64 stride = brickStride(n.depth);
  const LatticeIndex base = n.index * kBrickCells;
  for (u32 z = 0; z < kBrickCells; ++z) {
    for (u32 y = 0; y < kBrickCells; ++y) {
      for (u32 x = 0; x < kBrickCells; ++x) {
        const LatticeIndex g = base + LatticeIndex(int(x), int(y), int(z));
        const vec3 p = cornerPoint(g * stride);
        const u32 at = Brick::cornerAt(x, y, z);
        b.corner[at] = packValue(hasEdits() ? overlayValue(g * stride) : sdf(p), b.scale);
        if (generator_.material || hasEdits()) b.setMaterial(at, overlayMaterial(g * stride));
      }
    }
  }
}

HermiteEdge BrickField::sourceEdge(const DensityFn& sdf, LatticeIndex g, LatticeIndex end, i64 stride) const {
  const auto a = cornerPoint(g), b = cornerPoint(end);
  if (!generator_.edgeDensity) return generateEdge(sdf, a, b);
  // One continuous surface for the entire bisection and its normal probes.
  // Refine when the approximate surface moves a crossing past either end.
  const bool negative = sdf(a) < 0;
  float tolerance = cellSize() * float(stride) * 0.125f;
  const auto probe = [&](const vec3& p) { return generator_.edgeDensity(p, tolerance); };
  for (;;) {
    const float da = probe(a), db = probe(b);
    if (!tolerance || ((da < 0) == negative && (db < 0) != negative))
      return solveEdge(probe, a, b, da, db);
    tolerance = 0; // the finest level always agrees with the resolved signs
  }
}

void BrickField::bakeEdges(const DensityFn& sdf, u32 node, bool materialising) const {
  bakeEdges(sdf, node, bricks_[nodes_[node].brick], materialising);
}

void BrickField::bakeEdges(const DensityFn& sdf, u32 node, Brick& b, bool materialising) const {
  const FieldNode& n = nodes_[node];
  const i64 stride = brickStride(n.depth);
  const LatticeIndex base = n.index * kBrickCells;
  for (u32 axis = 0; axis < 3; ++axis)
    for (u32 z = 0; z < kBrickCells; ++z)
      for (u32 y = 0; y < kBrickCells; ++y)
        for (u32 x = 0; x < kBrickCells; ++x) {
          const auto g = (base + LatticeIndex(x, y, z)) * stride;
          auto end = g;
          end[axis] += stride;
          const auto e = Brick::edgeAt(axis, x, y, z);
          if (n.editsBelow && !n.edited) {
            int count = 0;
            const auto first = overlayEdge(axis, g, stride, &count);
            if (count & 1) b.edge.append(e, first);
            if (count > 1) b.extraCrossings.emplace_back(e, count);
            continue;
          }
          const bool neg = b.corner[Brick::cornerAt(x, y, z)] < 0;
          // The corner pass has already computed every interior endpoint.
          // Only the positive wall can require an unmaterialised neighbour.
          auto local = LatticeIndex(x, y, z);
          ++local[axis];
          const bool farNeg = local[axis] < kBrickCells
            ? b.corner[Brick::cornerAt(local.x, local.y, local.z)] < 0
            : (hasEdits() || materialising ? overlayValue(end.clamped(cellsPerSide() - stride))
                                           : cornerValue(end, stride)) < 0;
          if (neg == farNeg) continue;
          b.edge.append(e, hasEdits() ? overlayEdge(axis, g, stride)
                                      : sourceEdge(sdf, g, end, stride));
        }
  b.edge.compact();
}

void BrickField::generate(Generator generator, float extent, int maxDepth) {
  if (!generator.density) throw std::invalid_argument("missing voxel generator");
  if (!std::isfinite(extent) || extent <= 0) throw std::invalid_argument("invalid voxel extent");
  if (!std::isfinite(generator.planetRadius) || generator.planetRadius < 0)
    throw std::invalid_argument("invalid planet radius");
  const size_t budget = budgetBytes_, edits = editBudgetBytes_;
  *this = BrickField{};
  budgetBytes_ = budget;
  editBudgetBytes_ = edits;
  generator_ = std::move(generator);
  extent_ = extent;
  brickDepth_ = std::clamp(maxDepth, 0, kMaxBrickDepth);
  nodes_.emplace_back();
  nodes_[0].uniform = uniformSign(generator_.density, 0);
}

void BrickField::splitGenerated(u32 node) const {
  if (!nodes_[node].isLeaf() || nodes_[node].uniform || nodes_[node].depth == brickDepth_) return;
  expandGenerated(node);
}

void BrickField::requestBlock(LatticeIndex origin, u8 depth, std::vector<u32>& pending) const {
  // A homogeneous fine leaf can still force a split edge on its coarse
  // neighbour. Include its boundary owners even though it emits no job.
  const auto block = origin / brickStride(depth);
  // The +1 layer belongs to the adjacent bricks. Request it at this
  // level too, even where the neighbour itself will mesh at another level.
  for (int k = 0; k < 8; ++k) {
    const auto index = block + cornerOffset(k);
    if (!index.inside(i64(1) << depth)) continue;
    u32 i = 0;
    bool inherited = false;
    for (int bit = depth - 1; bit >= 0 && !nodes_[i].uniform; --bit) {
      inherited |= nodes_[i].edited;
      splitGenerated(i);
      i = nodes_[i].child0 + index.octant(bit);
      if (inherited) nodes_[i].uniform = 0;
    }
    if (nodes_[i].uniform) {
      nodes_[i].lastRequest = u32(epoch_);
      continue;
    }
    if (!nodes_[i].hasBrick()) {
      if (nodes_[i].edited) {
        // The shared positive shell can request the same cold owner up to
        // eight times. Queue it once and read all owners in disk order.
        if (nodes_[i].lastRequest != u32(epoch_)) pending.push_back(i);
        nodes_[i].lastRequest = u32(epoch_);
        continue;
      }
      attachBrick(i);
      markChanged(i);
      pending.push_back(i);
    }
    bricks_[nodes_[i].brick].lastUse = epoch_;
  }
}

void BrickField::pinNeighbours(LatticeIndex origin, u8 depth) const {
  const auto block = origin / brickStride(depth);
  // The other 19 neighbours do not own samples in this closed block.
  // Keep any resident ones warm without generating extra bricks.
  const i64 stride = brickStride(depth);
  for (int z = -1; z <= 1; ++z)
    for (int y = -1; y <= 1; ++y)
      for (int x = -1; x <= 1; ++x) {
        if (x >= 0 && y >= 0 && z >= 0) continue;
        const auto q = block + LatticeIndex(x, y, z);
        if (!q.inside(i64(1) << depth)) continue;
        const auto& n = nodes_[findNode(q * (stride * kBrickCells), stride)];
        // Several leaves can touch the same slot. All topology changes
        // finish before this parallel pass and eviction runs after it.
        if (n.depth == depth && n.hasBrick())
          std::atomic_ref(bricks_[n.brick].lastUse).store(epoch_, std::memory_order_relaxed);
      }
}

// Only descend below a selected leaf. The cut and every authored path
// (including ancestors referenced by undo) keep their node IDs. Keep the
// bounds of dropped nodes until the next cut so chunk invalidation can
// still find geometry removed during this refresh.
void BrickField::pruneBelowCut(u32 node) const {
  auto& n = nodes_[node];
  if (n.isLeaf()) return;
  bool keep = n.bricksBelow != u32(n.hasBrick()) || n.editsBelow > u32(n.edited);
  for (u32 k = 0; k < 8; ++k) {
    const u32 child = n.child0 + k;
    pruneBelowCut(child);
    const auto& c = nodes_[child];
    keep |= !c.isLeaf() || c.lastRequest == u32(epoch_);
  }
  if (keep) return;
  for (u32 k = 0; k < 8; ++k) nodes_[n.child0 + k].parent = ~0u;
  freeChildGroups_.push_back(n.child0);
  n.child0 = ~0u;
}

void BrickField::setCacheBudget(size_t bytes) {
  budgetBytes_ = bytes;
  if (generated()) trimCache();
}

BrickField::CacheStats BrickField::cacheStats() const {
  CacheStats result{budgetBytes_, 0, 0, 0, evictions_};
  result.editBudgetBytes = editBudgetBytes_;
  if (pages_) pages_->addStats(result);
  if (!generated()) return result;
  for (const auto& b : bricks_) {
    if (nodes_[b.owner].edited) {
      result.editedBytes += b.bytes();
      if (pinned(b)) result.pinnedEditBytes += b.bytes();
    } else {
      result.residentBytes += b.bytes();
      if (pinned(b)) result.pinnedBytes += b.bytes();
    }
  }
  return result;
}

void BrickField::setEditCacheBudget(size_t bytes) {
  editBudgetBytes_ = bytes;
  trimEdits();
}

Brick BrickField::copyEdit(u32 node) const { return *authoredBrick(node); }

// The same projected-error test as BrickCut, applied to the edit tree alone:
// an ancestor fine enough for the view needs its derived page, and an edit
// the cut reaches needs its own page. Balance can refine one ring further;
// a page the plan misses is still read on demand.
void BrickField::prefetch(vec3 eye, float focalPx, float pixelError, size_t budget) const {
  if (!pages_ || !hasEdits() || !budget) return;
  std::vector<std::pair<float, u32>> wanted;
  const auto visit = [&](auto&& self, u32 node) -> void {
    const FieldNode& n = nodes_[node];
    if (!n.editsBelow) return;
    vec3 lo, hi;
    nodeBounds(node, lo, hi);
    const float dist = hlslpp::length(hlslpp::max(hlslpp::max(lo - eye, eye - hi), vec3(0.0f)));
    if (n.edited) {
      if (!n.hasBrick() && pages_->onFile(node)) wanted.emplace_back(dist, node);
      return;
    }
    const float error = cellSize() * float(brickStride(n.depth));
    if (error * focalPx <= pixelError * dist) {
      if (!n.hasBrick() && pages_->hasDerived(node)) wanted.emplace_back(dist, node);
      return;
    }
    for (u32 k = 0; k < 8; ++k) self(self, n.child0 + k);
  };
  visit(visit, 0);
  std::stable_sort(wanted.begin(), wanted.end(),
                   [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<u32> nodes;
  nodes.reserve(wanted.size());
  for (const auto& w : wanted) nodes.push_back(w.second);
  pages_->prefetch(nodes, budget);
}

Brick BrickField::derivedBrick(u32 node) const {
  const FieldNode& n = nodes_[node];
  assert(n.editsBelow && !n.edited);
  // Invalidation detaches every resident ancestor an edit could affect and
  // forgets its persisted copy, so either one is current.
  if (n.hasBrick()) return bricks_[n.brick];
  if (pages_ && pages_->hasDerived(node)) return *pages_->readDerived(node);
  Brick b;
  fillCorners(generator_.density, node, b);
  bakeEdges(generator_.density, node, b, false);
  return b;
}

std::shared_ptr<const Brick> BrickField::authoredBrick(u32 node) const {
  const FieldNode& n = nodes_[node];
  assert(n.edited);
  if (n.hasBrick()) return {std::shared_ptr<const Brick>{}, &bricks_[n.brick]};
  return pages_->read(node, n.depth, extent_);
}

void BrickField::restoreBrick(u32 node) const {
  const auto data = authoredBrick(node);
  const u32 slot = attachBrick(node);
  bricks_[slot] = *data;
  bricks_[slot].owner = node;
  markChanged(node);
}

void BrickField::forgetBacking(u32 node) {
  if (pages_) pages_->forget(node);
}

// Only the serial owner can move slots. The selected cut and shared boundary
// keep ordinary bricks so parallel meshing and GPU uploads need no disk access.
void BrickField::trimEdits() const {
  if (!generated() || (!hasEdits() && !pages_)) return;
  size_t working = 0;
  for (const auto& b : bricks_)
    if (nodes_[b.owner].edited) working += b.bytes();
  if (working > editBudgetBytes_) {
    if (!pages_) pages_ = std::make_unique<EditPages>();
    std::vector<std::pair<u64, u32>> cold;
    for (const auto& b : bricks_)
      if (nodes_[b.owner].edited && !pinned(b)) cold.emplace_back(b.lastUse, b.owner);
    std::sort(cold.begin(), cold.end());
    for (auto [_, node] : cold) {
      const auto& n = nodes_[node];
      const auto& b = bricks_[n.brick];
      if (!pages_->back(node, b)) continue;
      working -= b.bytes();
      detachBrick(node);
      if (working <= editBudgetBytes_) break;
    }
  }
  if (pages_) pages_->setBudget(editBudgetBytes_ - std::min(working, editBudgetBytes_));
}

void BrickField::trimCache() const {
  ZoneScopedN("BrickField trim");
  auto stats = cacheStats();
  if (stats.residentBytes <= budgetBytes_ || stats.residentBytes == stats.pinnedBytes) return;
  // All requests in one cut have equal recency. Break ties by node ID.
  // Collect node IDs, since retiring a slot can move other bricks.
  std::vector<std::pair<u64, u32>> cold;
  for (const auto& b : bricks_)
    if (!pinned(b) && !nodes_[b.owner].edited) cold.emplace_back(b.lastUse, b.owner);
  std::sort(cold.begin(), cold.end());
  for (const auto& candidate : cold) {
    const u32 i = candidate.second;
    stats.residentBytes -= bricks_[nodes_[i].brick].bytes();
    detachBrick(i);
    ++evictions_;
    if (stats.residentBytes <= budgetBytes_) break;
  }
}

void BrickField::finishGeneration(const std::vector<u32>& pending) const {
  EditPages::Batch batch(pages_.get(), pages_ ? std::min(pending.size(), workerCount()) : 0);
  // Edits and persisted ancestors come from disk. Only the rest is derived.
  std::vector<u8> loaded(pending.size());
  // A failed read must never leave a slot that looks like generated data.
  // Every pending node was cold or new, and cold edits keep their backing,
  // so retiring all of this request's slots restores the previous field.
  try {
  if (pages_) {
    std::vector<std::pair<u64, size_t>> reads;
    for (size_t k = 0; k < pending.size(); ++k) {
      const u32 i = pending[k];
      if (nodes_[i].edited) reads.emplace_back(pages_->key(i), k);
      else if (pages_->hasDerived(i)) reads.emplace_back(pages_->derivedKey(i), k);
    }
    std::sort(reads.begin(), reads.end());
    // Start every read at once on the I/O threads when the decoded pages
    // fit the budget; otherwise they could evict each other before use.
    if (reads.size() > 1 && pages_->budget() >= reads.size() * (64u << 10)) {
      std::vector<u32> nodes;
      nodes.reserve(reads.size());
      for (const auto& [_, k] : reads) nodes.push_back(pending[k]);
      pages_->prefetch(nodes, SIZE_MAX, false);
    }
    for (const auto& [_, k] : reads) {
      const u32 node = pending[k];
      loaded[k] = 1;
      if (nodes_[node].edited) {
        restoreBrick(node);
      } else {
        // requestBlock attached the slot and gave it a fresh version.
        Brick& b = bricks_[nodes_[node].brick];
        const u64 version = b.version;
        b = *pages_->readDerived(node);
        b.owner = node;
        b.version = version;
      }
      bricks_[nodes_[node].brick].lastUse = epoch_;
    }
  }
  const DensityFn& sdf = generator_.density;
  parallelFor(pending.size(), [&](size_t k) {
    if (!loaded[k]) fillCorners(sdf, pending[k]);
  });
  // Boundary edges read neighbouring corners, so finish the corner pass first.
  parallelFor(pending.size(), [&](size_t k) {
    refreshOccupancy(pending[k]);
    if (!loaded[k]) bakeEdges(sdf, pending[k]);
  });
  } catch (...) {
    for (const u32 node : pending) detachBrick(node);
    throw;
  }
  // Edge counts are now known and all workers have released their slots.
  trimEdits();
  trimCache();
}

void BrickField::bake(Scene scene, float extent, int brickDepth) {
  ZoneScopedN("BrickField bake");
  const size_t budget = budgetBytes_, edits = editBudgetBytes_;
  *this = BrickField{};
  budgetBytes_ = budget;
  editBudgetBytes_ = edits;
  extent_ = extent;
  brickDepth_ = std::clamp(brickDepth, 0, kMaxBrickDepth);

  const DensityFn sdf = sceneFunction(scene, extent);
  nodes_.emplace_back();
  buildNode(sdf, 0);
  for (u32 i = 0; i < static_cast<u32>(nodes_.size()); ++i)
    if (nodes_[i].hasBrick()) refreshOccupancy(i);
  // Corners for every brick land first; edges then read across brick
  // boundaries with every neighbour already populated.
  for (u32 i = 0; i < nodes_.size(); ++i)
    if (nodes_[i].hasBrick()) bakeEdges(sdf, i);
}

// An edited node owns its samples even if an earlier view cached descendants.
// Only the edit tree participates in reconstruction, so the result is
// independent of camera history, cache residency and snapshot load order.
void BrickField::setEdited(u32 node, bool edited) {
  if (nodes_[node].edited == edited) return;
  if (!edited) forgetBacking(node);
  else if (pages_) pages_->forgetDerived(node);
  nodes_[node].edited = edited;
  for (u32 i = node; i != ~0u; i = nodes_[i].parent) {
    if (edited) ++nodes_[i].editsBelow;
    else --nodes_[i].editsBelow;
  }
}

u32 BrickField::overlayOwner(LatticeIndex g, const EditRecord* before) const {
  if (!before && !hasEdits()) return ~0u;
  u32 i = 0;
  for (;;) {
    const FieldNode& n = nodes_[i];
    if (before && before->at.contains(i)) return before->at.at(i) == ~0u ? ~0u : i;
    if (n.edited) return i;
    if (n.isLeaf() || (!before && !n.editsBelow)) return ~0u;
    i = n.child0 + g.octant(cellDepth() - n.depth - 1);
  }
}

float BrickField::overlayValue(LatticeIndex g, const EditRecord* before) const {
  g = g.clamped(cellsPerSide() - 1);
  const u32 owner = overlayOwner(g, before);
  if (owner == ~0u) return generator_.density(cornerPoint(g));
  const FieldNode& n = nodes_[owner];
  const bool saved = before && before->at.contains(owner);
  const auto lease = !saved && !n.hasBrick() ? authoredBrick(owner) : nullptr;
  const Brick& b = saved ? before->saved[before->at.at(owner)].data : lease ? *lease : bricks_[n.brick];
  const i64 stride = brickStride(n.depth);
  const auto base = g / stride;
  const auto local = base - n.index * kBrickCells;
  const auto delta = g - base * stride;
  if (delta == LatticeIndex(0))
    return unpackValue(b.corner[Brick::cornerAt(local.x, local.y, local.z)], b.scale);

  // The positive shell belongs to neighbouring bricks. A shell query can
  // itself fall between coarser samples, always advancing to a new owner.
  const auto w = delta.asFloat() / float(stride);
  float result = 0;
  for (int k = 0; k < 8; ++k) {
    auto l = local + cornerOffset(k);
    float weight = 1;
    for (int a = 0; a < 3; ++a) {
      weight *= (k & (1 << a)) ? float(w[a]) : 1.0f - float(w[a]);
      if (n.index[a] * kBrickCells + l[a] == cellsPerSide() / stride) --l[a];
    }
    if (weight == 0) continue;
    result += weight * (l.inside(kBrickCells)
      ? unpackValue(b.corner[Brick::cornerAt(l.x, l.y, l.z)], b.scale)
      : overlayValue((n.index * kBrickCells + l) * stride, before));
  }
  return result;
}

u8 BrickField::overlayMaterial(LatticeIndex g) const {
  const u32 owner = overlayOwner(g);
  if (owner == ~0u) return generator_.material ? generator_.material(cornerPoint(g)) : 0;
  const FieldNode& n = nodes_[owner];
  const auto l = g / brickStride(n.depth) - n.index * kBrickCells;
  return authoredBrick(owner)->material(Brick::cornerAt(l.x, l.y, l.z));
}

// Descend only through spans with finer authored samples. Re-map the
// first stored intersection onto the coarse edge, retaining its normal.
// Counting also visits spans with an even number of sign changes.
HermiteEdge BrickField::overlayEdge(int axis, LatticeIndex g, i64 stride, int* count) const {
  auto end = g;
  end[axis] += stride;
  const u32 node = findNode(g, stride);
  const FieldNode& n = nodes_[node];
  if (stride > 1 && n.editsBelow && !n.edited) {
    auto mid = g;
    mid[axis] += stride / 2;
    int a = 0, b = 0;
    auto first = overlayEdge(axis, g, stride / 2, &a);
    const auto second = overlayEdge(axis, mid, stride / 2, &b);
    if (count) *count = a + b;
    if (!a) first = second;
    first.t = packT((unpackT(first.t) + (a ? 0.f : 1.f)) * 0.5f);
    return first;
  }
  if (count) {
    const auto far = end.clamped(cellsPerSide() - stride);
    *count = (overlayValue(g) < 0) != (overlayValue(far) < 0);
    if (!*count) return {};
  }
  if (n.edited && brickStride(n.depth) == stride) {
    const auto l = g / stride - n.index * kBrickCells;
    return authoredBrick(node)->edge[Brick::edgeAt(axis, l.x, l.y, l.z)];
  }
  const auto far = end.clamped(cellsPerSide() - stride);
  if (overlayOwner(g) != ~0u || overlayOwner(far) != ~0u) {
    // A finer brush or transition is interpolating a coarser stored brick, or
    // an unedited brick's outgoing edge crosses into an edited neighbour.
    return generateEdge(function(), cornerPoint(g), cornerPoint(end));
  }
  return sourceEdge(generator_.density, g, end, stride);
}

void BrickField::expandGenerated(u32 node) const {
  if (!nodes_[node].isLeaf()) return;
  const u32 child0 = splitNode(node);
  for (u32 k = 0; k < 8; ++k)
    nodes_[child0 + k].uniform = uniformSign(generator_.density, child0 + k);
}

void BrickField::markChanged(u32 node) const {
  Brick& b = bricks_[nodes_[node].brick];
  b.extraCrossings.clear();
  b.version = ++revision_;
}

BrickField::Bounds BrickField::updateBounds(vec3 lo, vec3 hi) const {
  if (changed_) {
    lo = hlslpp::min(lo, changed_->lo);
    hi = hlslpp::max(hi, changed_->hi);
  }
  return {lo, hi};
}

// Retire dependent samples in the changed subtree and its shared boundary.
// Ancestors are derived lazily when requested by the cut. Versioned slots
// can be reused even when the next request comes from a camera move.
void BrickField::invalidateOverlay(const Bounds& bounds) {
  changed_ = bounds;
  const auto visit = [&](auto&& self, u32 i, bool inherited) -> void {
    auto& n = nodes_[i];
    vec3 lo, hi;
    nodeBounds(i, lo, hi);
    if (hlslpp::any(hi < bounds.lo) || hlslpp::any(lo > bounds.hi)) return;
    if (pages_) pages_->forgetDerived(i);
    n.uniform = inherited || n.editsBelow ? 0 : uniformSign(generator_.density, i);
    if (n.hasBrick()) {
      // A neighbour touching this brick's low faces reads its stored edges;
      // include this brick's full bounds so mesh caches remesh that neighbour.
      changed_->lo = hlslpp::min(changed_->lo, lo);
      changed_->hi = hlslpp::max(changed_->hi, hi);
    }
    if (!n.edited) detachBrick(i);
    else if (n.hasBrick()) markChanged(i);
    if (!n.isLeaf())
      for (u32 k = 0; k < 8; ++k) self(self, n.child0 + k, inherited || n.edited);
  };
  visit(visit, 0, false);
}

void BrickField::prepareEdit(const Stroke& s, EditRecord& rec, std::vector<u32>& touched,
                             EditStats& st) {
  const vec3 half = (s.aabbHi() - s.aabbLo()) * 0.5f;
  const float radius = std::max({float(half.x), float(half.y), float(half.z), cellSize()});
  int autoDepth = int(std::round(std::log2(extent_ / radius)));
  if (s.isStamp && s.stamp.grid && s.stamp.scale > 0.0f) {
    // A stamp carries a baked SDF grid whose detail lives at its own cell
    // spacing, not one coarse 8-cell brick across the whole model. Match the
    // stamp's world-space sample spacing, capped at 256 cells along the
    // longest side so a very dense bake cannot explode brick counts.
    constexpr float kMaxStampAutoCells = 256.0f;
    const float stampCell = std::max(s.stamp.grid->spacing() * s.stamp.scale,
                                     (2.0f * radius) / kMaxStampAutoCells);
    const float targetBrick = float(kBrickCells) * stampCell;
    autoDepth = std::max(autoDepth, int(std::round(std::log2((2.0f * extent_) / targetBrick))));
  }
  const int depth = std::clamp(s.targetDepth < 0 ? autoDepth : s.targetDepth, 0, brickDepth_);
  const float targetScale = nodeScale(u8(depth));
  const float margin = targetScale / kValueCells;
  const vec3 lo = s.aabbLo() - vec3(margin);
  const vec3 hi = s.aabbHi() + vec3(margin);
  rec.bounds = {lo, hi};

  // Collect disjoint replacement leaves before installing any of them.
  // When splitting an edit, retain all eight children, even those outside
  // the stroke. Their source remains the old parent until the pass finishes.
  const auto visit = [&](auto&& self, u32 i, bool inherited) -> void {
    const auto n = nodes_[i];
    vec3 a, b;
    nodeBounds(i, a, b);
    bool hit = !(hlslpp::any(b < lo) || hlslpp::any(a > hi));
    if (hit) {
      // The brush SDF is 1-Lipschitz; skip subtrees whose closed box clears
      // the brush's influence band, and skip unedited uniform subtrees where
      // the CSG op is a no-op. This leaves air and untouched ground unedited
      // so view LOD stays full-resolution right up to the stamp's surface.
      const vec3 c = (a + b) * 0.5f;
      const float halfDiag = float(hlslpp::length(b - c));
      const float reach = n.edited ? nodeScale(n.depth) : targetScale;
      if (s.distance(c) > halfDiag + margin + reach) hit = false;
      else if (!n.edited && !n.editsBelow && n.uniform != 0 && !s.paintOnly) {
        if (s.add && n.uniform < 0 && (s.material == 0 || isFilled(s.material))) hit = false;
        else if (!s.add && n.uniform > 0) hit = false;
      }
    }
    if (!hit && !inherited) return;
    if (n.edited) {
      rec.at.emplace(i, u32(rec.saved.size()));
      if (!n.hasBrick()) restoreBrick(i);
      rec.saved.push_back({i, bricks_[nodes_[i].brick]});
      forgetBacking(i);
    }
    if (hit && (n.depth < depth || (n.editsBelow && !n.edited))) {
      expandGenerated(i);
      const u32 first = nodes_[i].child0;
      for (u32 k = 0; k < 8; ++k) self(self, first + k, inherited || n.edited);
      return;
    }
    rec.bounds.lo = hlslpp::min(rec.bounds.lo, a);
    rec.bounds.hi = hlslpp::max(rec.bounds.hi, b);
    if (!n.edited) {
      rec.at.emplace(i, ~0u);
      rec.created.push_back(i);
      if (!n.hasBrick()) attachBrick(i);
      ++st.bricksMaterialised;
    }
    if (hit) touched.push_back(i);
  };
  visit(visit, 0, false);
  st.bricksVisited = u32(touched.size());
  for (u32 i : rec.created) {
    auto& n = nodes_[i];
    bricks_[n.brick] = Brick{};
    bricks_[n.brick].owner = i;
  }
  parallelFor(rec.created.size(), [&](size_t k) {
    const u32 i = rec.created[k];
    fillCorners(generator_.density, i);
    bakeEdges(generator_.density, i, true);
  });
  for (const auto& saved : rec.saved)
    if (nodes_[saved.node].depth < depth) setEdited(saved.node, false);
  for (u32 i : rec.created) setEdited(i, true);
  invalidateOverlay(rec.bounds);
}

float BrickField::oldCornerValue(const EditRecord& rec, LatticeIndex g) const {
  if (generated()) return overlayValue(g, &rec);
  const i64 total = cellsPerSide();
  const LatticeIndex c = g.clamped(total - 1);
  const u32 leaf = findNode(c);
  if (leaf == ~0u) return 1.0f;
  const auto it = rec.at.find(leaf);
  if (it == rec.at.end()) return cornerValue(c); // untouched by this stroke
  const Saved& s = rec.saved[it->second];
  if (s.wasHomogeneous) return unpackValue(s.uniform, nodeScale(nodes_[leaf].depth));
  const FieldNode& n = nodes_[leaf];
  const int shift = cellDepth() - int(n.depth);
  const LatticeIndex base = n.index * (i64(1) << shift);
  const LatticeIndex l = c - base;
  return unpackValue(s.data.corner[Brick::cornerAt(u32(l.x), u32(l.y), u32(l.z))],
                     s.data.scale);
}

void BrickField::resolveEdges(const Stroke& s, const EditRecord& rec, u32 node,
                              EditStats& st) {
  FieldNode& n = nodes_[node];
  Brick& b = bricks_[n.brick];
  const LatticeIndex base = n.index * int(kBrickCells);
  const i64 stride = brickStride(n.depth);
  // Rebuild the live list in order. Surviving crossings retain the exact
  // old record, and edges that stopped straddling need no tombstones.
  const auto oldEdges = std::exchange(b.edge, LiveEdges{});
  const auto brush = [&s](const vec3& p) { return s.distance(p); };
  // The field's normal on the brush's surface. A subtract leaves
  // max(d, -brush), whose gradient there is -grad(brush): the brush's own
  // gradient points into the solid that is left. Storing it unflipped gave
  // every carved surface inward normals -- invisible to the QEF, which only
  // sees planes, but not to shading, crease detection or the fold guard,
  // which put fins on cavity rims.
  const float sign = s.add ? 1.0f : -1.0f;
  const auto brushNormal = [&](const vec3& p) {
    vec3 n = s.exactNormal(p);
    if (float(hlslpp::dot(n, n)) < 0.5f) n = gradientOf(brush, p, kNormalEps);
    return packNormal(sign * n);
  };

  for (u32 axis = 0; axis < 3; ++axis) {
    for (u32 z = 0; z < kBrickCells; ++z) {
      for (u32 y = 0; y < kBrickCells; ++y) {
        for (u32 x = 0; x < kBrickCells; ++x) {
          const LatticeIndex g = (base + LatticeIndex(x, y, z)) * stride;
          LatticeIndex g1 = g;
          g1[axis] += stride;

          const float v0 = cornerValue(g, stride);
          const float v1 = cornerValue(g1, stride);
          // No sign change: the record is never read, so there is nothing to
          // clear and nothing to compute.
          if ((v0 < 0.0f) == (v1 < 0.0f)) continue;

          const vec3 p0 = cornerPoint(g);
          const vec3 p1 = cornerPoint(g1);
          const float o0 = oldCornerValue(rec, g);
          const float o1 = oldCornerValue(rec, g1);
          const bool hadCrossing = (o0 < 0.0f) != (o1 < 0.0f);

          const float b0 = s.distance(p0);
          const float b1 = s.distance(p1);
          // Zero is outside the resulting solid. On a subtraction an
          // endpoint exactly on the brush therefore belongs to the cut.
          const bool brushCuts = generated() && !s.add
            ? (b0 <= 0.0f) != (b1 <= 0.0f)
            : (b0 < 0.0f) != (b1 < 0.0f);

          const u32 e = Brick::edgeAt(axis, x, y, z);
          HermiteEdge& rec_e = b.edge.append(e, oldEdges[e]);

          if (hadCrossing && !brushCuts) {
            // The brush never reached this edge: the stored crossing is still
            // the truth, down to the byte. This is the case that keeps sculpted
            // detail from decaying every time you touch the model.
            ++st.edgesKept;
            continue;
          }

          float tBrush = -1.0f;
          if (brushCuts) {
            if (generated() && b0 == 0) tBrush = 0;
            else if (generated() && b1 == 0) tBrush = 1;
            else tBrush = refineRoot(brush, p0, p1, b0, b1);
          }

          if (!hadCrossing) {
            // The only surface that can be new here is the brush's own.
            if (brushCuts) {
              rec_e.t = packT(tBrush);
              rec_e.n = brushNormal(hlslpp::lerp(p0, p1, tBrush));
              ++st.edgesFromBrush;
              continue;
            }
          } else {
            // Both the old surface and the brush cut this edge. The old
            // crossing survives only outside the brush; the brush's crossing
            // survives only where the old field was on the side CSG keeps.
            const float tOld = unpackT(rec_e.t);
            const bool oldSurvives = s.distance(hlslpp::lerp(p0, p1, tOld)) > 0.0f;
            const bool solidLow = o0 < 0.0f;
            const bool oldSolidAtBrush = (tBrush < tOld) ? solidLow : !solidLow;
            const bool brushSurvives = s.add ? !oldSolidAtBrush : oldSolidAtBrush;

            if (oldSurvives && brushSurvives) {
              // Two crossings, and one record per edge cannot hold both. Flag
              // it: this is SplitReason::EdgeAmbiguity, and the fix is to
              // refine the brick, not to pick better here.
              b.flags |= kBrickEdgeAmbiguity;
              ++st.edgesAmbiguous;
            }
            if (brushSurvives) {
              rec_e.t = packT(tBrush);
              rec_e.n = brushNormal(hlslpp::lerp(p0, p1, tBrush));
              ++st.edgesFromBrush;
              continue;
            }
            if (oldSurvives) {
              ++st.edgesKept;
              continue;
            }
          }

          // Neither candidate localised it. Fall back to the corner values,
          // which at least lands between the right pair of samples.
          const float t = std::abs(v0 - v1) < 1e-20f
            ? 0.5f
            : std::clamp(v0 / (v0 - v1), 0.0f, 1.0f);
          rec_e.t = packT(t);
          if (brushCuts) rec_e.n = brushNormal(hlslpp::lerp(p0, p1, t));
          ++st.edgesInterpolated;
        }
      }
    }
  }
  b.edge.compact();
}

EditStats BrickField::applyStroke(const Stroke& s) {
  ZoneScopedN("BrickField stroke");
  EditPages::Batch batch(pages_.get(), workerCount());
  EditStats st;
  if (nodes_.empty()) return st;

  // One cell of margin on each side: an edge's upper corner can live in the
  // next brick, so a brick just outside the brush can still change state.
  const float cell = cellSize();
  const vec3 lo = s.aabbLo() - vec3(cell);
  const vec3 hi = s.aabbHi() + vec3(cell);

  if (journal_.size() >= kUndoDepth) journal_.erase(journal_.begin());
  journal_.emplace_back();
  EditRecord& rec = journal_.back();
  rec.bounds = Bounds{lo, hi};

  // --- select and snapshot -------------------------------------------------
  std::vector<u32> touched;
  const auto visit = [&](auto&& self, u32 idx) -> void {
    FieldNode& n = nodes_[idx];
    const int shift = cellDepth() - int(n.depth);
    const vec3 a = cornerPoint(n.index * (i64(1) << shift));
    const vec3 c = cornerPoint((n.index + LatticeIndex(1)) * (i64(1) << shift));
    if (hlslpp::any(c < lo) || hlslpp::any(a > hi)) return;
    if (!n.isLeaf()) {
      // A descendant split can reallocate nodes_ while visiting siblings.
      const u32 child0 = n.child0;
      for (int k = 0; k < 8; ++k) self(self, child0 + u32(k));
      return;
    }
    if (s.paintOnly && !n.hasBrick()) return;
    if (!n.hasBrick() && int(n.depth) < brickDepth_) {
      // A brick is 8^3 cells at full detail, so it can only be hung on a node
      // at brickDepth. A homogeneous leaf higher up spans more cells than that;
      // split it into homogeneous children first and let the walk materialise
      // only the ones the brush reaches. Uniform bytes are saturated, so the
      // children hold the same field, and undo can leave the split in place.
      const u32 child0 = static_cast<u32>(nodes_.size());
      const LatticeIndex index = n.index;
      const u8 depth = n.depth;
      const i8 uniform = n.uniform;
      nodes_.resize(child0 + 8); // invalidates n
      nodes_[idx].child0 = child0;
      for (int k = 0; k < 8; ++k) {
        FieldNode& c = nodes_[child0 + u32(k)];
        c.index = index * 2 + cornerOffset(k);
        c.depth = u8(depth + 1);
        c.parent = idx;
        c.uniform = uniform;
      }
      for (int k = 0; k < 8; ++k) self(self, child0 + u32(k));
      return;
    }
    const bool wasHomogeneous = !n.hasBrick();
    const i8 uniform = n.uniform;
    if (wasHomogeneous) {
      // Materialise: a homogeneous subtree the brush reaches into needs real
      // storage before it can hold the new surface.
      attachBrick(idx);
      fillUniform(bricks_[n.brick], uniform, nodeScale(n.depth));
      ++st.bricksMaterialised;
    }
    rec.at.emplace(idx, static_cast<u32>(rec.saved.size()));
    rec.saved.push_back(Saved{idx, bricks_[n.brick], wasHomogeneous, uniform});
    touched.push_back(idx);
    ++st.bricksVisited;
  };
  if (generated()) prepareEdit(s, rec, touched, st);
  else visit(visit, 0);

  // Resolve every corner before edges read across brick boundaries.
  std::atomic<u32> cornersChanged{0};
  parallelFor(touched.size(), [&](size_t k) {
    const u32 idx = touched[k];
    FieldNode& n = nodes_[idx];
    Brick& b = bricks_[n.brick];
    const i64 stride = brickStride(n.depth);
    const float spacing = cell * float(stride);
    const LatticeIndex base = n.index * int(kBrickCells);
    u32 changed = 0;
    for (u32 z = 0; z < kBrickCells; ++z) {
      for (u32 y = 0; y < kBrickCells; ++y) {
        for (u32 x = 0; x < kBrickCells; ++x) {
          const u32 ci = Brick::cornerAt(x, y, z);
          const vec3 p = cornerPoint((base + LatticeIndex(x, y, z)) * stride);
          const float v = unpackValue(b.corner[ci], b.scale);
          const float d = s.distance(p);
          if (s.paintOnly) {
            if (const u8 to = overFilled(b.material(ci), s.material); d <= spacing && b.material(ci) != to) {
              b.setMaterial(ci, to);
              ++changed;
            }
            continue;
          }
          const float nv = s.add ? std::min(v, d) : std::max(v, -d);
          const i8 q = packValue(nv, b.scale);
          if (q != b.corner[ci]) {
            b.corner[ci] = q;
            ++changed;
          }
          // What was there already is not filled.
          if (s.material != 0 && d <= spacing && !(isFilled(s.material) && v < 0.0f)) {
            b.setMaterial(ci, overFilled(b.material(ci), s.material));
          }
        }
      }
    }
    if (changed) cornersChanged.fetch_add(changed, std::memory_order_relaxed);
  });
  st.cornersChanged += cornersChanged.load(std::memory_order_relaxed);

  // --- phase B: edges ------------------------------------------------------
  if (!s.paintOnly) {
    std::atomic<u32> edgesKept{0}, edgesFromBrush{0}, edgesInterpolated{0}, edgesAmbiguous{0};
    parallelFor(touched.size(), [&](size_t k) {
      EditStats local;
      resolveEdges(s, rec, touched[k], local);
      if (local.edgesKept)         edgesKept.fetch_add(local.edgesKept, std::memory_order_relaxed);
      if (local.edgesFromBrush)    edgesFromBrush.fetch_add(local.edgesFromBrush, std::memory_order_relaxed);
      if (local.edgesInterpolated) edgesInterpolated.fetch_add(local.edgesInterpolated, std::memory_order_relaxed);
      if (local.edgesAmbiguous)    edgesAmbiguous.fetch_add(local.edgesAmbiguous, std::memory_order_relaxed);
    });
    st.edgesKept         += edgesKept.load(std::memory_order_relaxed);
    st.edgesFromBrush    += edgesFromBrush.load(std::memory_order_relaxed);
    st.edgesInterpolated += edgesInterpolated.load(std::memory_order_relaxed);
    st.edgesAmbiguous    += edgesAmbiguous.load(std::memory_order_relaxed);
  }
  if (generated()) {
    parallelFor(rec.created.size(), [&](size_t k) { refreshOccupancy(rec.created[k]); });
    parallelFor(touched.size(), [&](size_t k) { refreshOccupancy(touched[k]); });
    trimEdits();
    return st;
  }
  if (s.paintOnly) return st;

  // --- collapse ------------------------------------------------------------
  // Every corner of every touched brick has settled, and an untouched brick's
  // closed range cannot have changed: a corner the brush moved lies on the
  // closed box of each brick whose cells read it, so all of those were visited.
  for (u32 idx : touched) refreshOccupancy(idx);
  for (u32 idx : touched) {
    FieldNode& n = nodes_[idx];
    bool solid = false;
    if (!canCollapse(idx, solid)) continue;
    detachBrick(idx);
    n.uniform = solid ? i8(-127) : i8(127);
    ++st.bricksCollapsed;
  }
  return st;
}

std::optional<BrickField::Bounds> BrickField::undo() {
  if (journal_.empty()) return std::nullopt;
  EditPages::Batch batch(pages_.get(), 1);
  EditRecord& rec = journal_.back();
  const Bounds bounds = rec.bounds;
  for (u32 i : rec.created) setEdited(i, false);
  for (const Saved& s : rec.saved) {
    if (generated()) {
      forgetBacking(s.node);
      setEdited(s.node, true);
    }
    FieldNode& n = nodes_[s.node];
    if (s.wasHomogeneous) {
      detachBrick(s.node);
      n.uniform = s.uniform;
      continue;
    }
    if (!n.hasBrick()) attachBrick(s.node); // it was collapsed after the edit
    bricks_[n.brick] = s.data;
  }
  if (generated()) {
    invalidateOverlay(bounds);
    for (const auto& s : rec.saved) refreshOccupancy(s.node);
    trimEdits();
  }
  journal_.pop_back();
  return bounds;
}

u8 BrickField::cornerMaterial(LatticeIndex g, i64 stride) const {
  if (nodes_.empty() || (generated() && !hasEdits() && !generator_.material)) return 0;
  if (!generated()) stride = 1;
  g = g.clamped(cellsPerSide() - stride);
  const FieldNode& fn = nodes_[findNode(g, stride)];
  if (generated() && (!fn.hasBrick() || brickStride(fn.depth) != stride))
    return overlayMaterial(g);
  if (!fn.hasBrick()) return 0;
  const LatticeIndex local = (stride == 1 ? g : g / stride) - fn.index * kBrickCells;
  return bricks_[fn.brick].material(Brick::cornerAt(u32(local.x), u32(local.y), u32(local.z)));
}

std::vector<BrickField::Bounds> BrickField::editedRegions() const {
  std::vector<Bounds> out;
  if (!hasEdits()) return out;
  std::vector<u32> stack{0};
  while (!stack.empty()) {
    const u32 i = stack.back();
    stack.pop_back();
    const FieldNode& n = nodes_[i];
    if (n.edited) {
      Bounds b;
      nodeBounds(i, b.lo, b.hi);
      out.push_back(b);
    } else if (n.editsBelow && !n.isLeaf()) {
      for (u32 c = 0; c < 8; ++c) stack.push_back(n.child0 + c);
    }
  }
  return out;
}

bool BrickField::editedIn(const vec3& lo, const vec3& hi) const {
  if (!generated() || !hasEdits()) return false;
  // In whole cells: a scan of water columns asks this at every step.
  const LatticeIndex a = cellIndexOf(lo), b = cellIndexOf(hi);
  const auto look = [&](auto&& self, u32 i) -> bool {
    const FieldNode& n = nodes_[i];
    if (!n.edited && !n.editsBelow) return false;
    const int shift = cellDepth() - int(n.depth);
    for (int k = 0; k < 3; ++k)
      if ((b[k] >> shift) < n.index[k] || (a[k] >> shift) > n.index[k]) return false;
    if (n.edited || n.isLeaf()) return true;
    for (u32 c = 0; c < 8; ++c)
      if (self(self, n.child0 + c)) return true;
    return false;
  };
  return look(look, 0);
}

void BrickField::nodeBounds(u32 node, vec3& lo, vec3& hi) const {
  const FieldNode& n = nodes_[node];
  const int shift = cellDepth() - int(n.depth);
  lo = cornerPoint(n.index * (i64(1) << shift));
  hi = cornerPoint((n.index + LatticeIndex(1)) * (i64(1) << shift));
}

size_t BrickField::bytes() const {
  size_t total = nodes_.size() * sizeof(FieldNode);
  for (const Brick& b : bricks_) total += b.bytes();
  if (pages_) total += cacheStats().decodedPageBytes;
  return total;
}

std::string BrickField::stats() const {
  u32 homogeneous = 0, leaves = 0, ambiguous = 0;
  for (const FieldNode& n : nodes_) {
    if (!n.isLeaf()) continue;
    ++leaves;
    if (!n.hasBrick() && n.uniform) ++homogeneous;
    else if (n.hasBrick() && bricks_[n.brick].flags & kBrickEdgeAmbiguity) ++ambiguous;
  }
  std::string result = std::format("BrickField: {} nodes, {} leaves ({} homogeneous), {} bricks of {}^3, {}^3 cells, {} KiB",
                                   nodes_.size(), leaves, homogeneous, liveBricks(), kBrickCells,
                                   cellsPerSide(), (bytes() / 1024));
  if (ambiguous) result += std::format(", {} bricks want refining", ambiguous);
  result += "\n";
  return result;
}

} // namespace cms
