#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/parallel.hpp"

#include <bit>
#include <chrono>
#include <cmath>
#include <format>

#include "voxel/cms/qef.hpp"

#include "tracy/Tracy.hpp"

namespace cms {
namespace {

using Clock = std::chrono::high_resolution_clock;

float msSince(Clock::time_point t) {
  return std::chrono::duration<float, std::milli>(Clock::now() - t).count();
}

const vec4 kContourColour{0.0f, 1.0f, 0.53f, 1.0f};

struct Seg {
  Hermite a, b;
  vec3    feat{0.0f};
  bool    hasFeat = false;
  bool    ambiguous = false;
};

// One face of the uniform lattice, walked CCW in (b, c). The four boundary
// edges carry stored crossings; nothing is root-found here. Side k is read in
// spans of edgeStride[k] (a divisor of `stride`): an edge is sampled at the
// finest stride of the cells around it, never at the face's, so every face
// that meets the edge -- this cell's other face along it included -- sees the
// same crossings on it and the cell's loop can close. Up to 8 hits: 2:1
// balance across edges keeps a side to at most two spans.
void contourFace(const BrickField& f, u32 axis, LatticeIndex fi, i64 stride, const i64 edgeStride[4],
                 float cosLo, std::vector<Seg>& out, int* lostDetail) {
  const auto [b, c] = otherAxes(static_cast<int>(axis));
  LatticeIndex ib = fi; ib[c] += stride;
  LatticeIndex ic = fi; ic[b] += stride;
  const struct { int axis; LatticeIndex idx; bool fwd; } sides[4] = {
    {b, fi, true},
    {c, ic, true},
    {b, ib, false},
    {c, fi, false},
  };

  struct Hit { Hermite h; bool intoOutside; };
  Hit found[8];
  int n = 0;
  for (int k = 0; k < 4; ++k) {
    const auto& s = sides[k];
    const i64 es = std::clamp<i64>(edgeStride[k], 1, stride);
    const int spans = stride / es;
    for (int i = 0; i < spans && n < 8; ++i) {
      // Backward sides are walked from their far end, so their spans too.
      LatticeIndex idx = s.idx;
      idx[s.axis] += (s.fwd ? i : spans - 1 - i) * es;
      vec3 p, nrm;
      int extra = 0;
      i64 sub = 0;
      if (!f.crossingAtStride(s.axis, idx, es, p, nrm, &extra, &sub)) {
        if (lostDetail && extra > 0) *lostDetail += extra;
        continue;
      }
      if (lostDetail && extra > 1) *lostDetail += extra - 1;
      LatticeIndex enter = idx;
      if (!s.fwd) enter[s.axis] += es;
      // Keyed by the FINE sub-edge that actually carries the crossing, never by
      // the coarse span. A coarse walk and a fine walk then produce the same key
      // for the same crossing, which is what lets a loop close in a cell whose
      // faces were contoured at two different levels.
      LatticeIndex keyIdx = idx;
      keyIdx[s.axis] += sub;
      const i64 keyStride = f.generated() ? es : 1;
      const u32 level = f.cellDepth() - std::countr_zero(u64(keyStride));
      found[n].h = Hermite{p, nrm, {level, u32(s.axis), keyIdx / keyStride}};
      found[n].intoOutside = f.cornerValue(enter, keyStride) < 0.0f;
      ++n;
    }
  }
  if (n < 2) return;

  LatticeIndex hiIdx = fi + LatticeIndex(stride);
  hiIdx[axis] -= stride;
  const vec3 lo = f.cornerPoint(fi);
  const vec3 hi = f.cornerPoint(hiIdx);

  // Two crossings pair unambiguously; more need the face-centre sign to say
  // which way the arcs run. Signs alternate around the boundary, so pairing
  // every exit with its neighbour on one side never crosses two arcs.
  bool useNext = true;
  if (n != 2) useNext = f.faceSample((lo + hi) * 0.5f, stride) < 0.0f;

  for (int i = 0; i < n; ++i) {
    if (!found[i].intoOutside) continue;
    const int j = useNext ? (i + 1) % n : (i - 1 + n) % n;
    if (found[j].intoOutside) continue;
    Seg s;
    s.a = found[i].h;
    s.b = found[j].h;
    // At planetary distances cancellation in the tangent intersection
    // can change whether a face gets an extra vertex. Both incident cells
    // must use the same face origin, even across a level transition.
    const int slope = featureSlope(f.extent());
    const vec3 origin = slope ? lo : vec3(0.0f);
    s.hasFeat = faceFeature(static_cast<int>(axis), s.a.p - origin, s.a.n, s.b.p - origin, s.b.n,
                            lo - origin, hi - origin, cosLo, slope, s.feat);
    if (s.hasFeat) s.feat += origin;
    const bool escaped = !s.hasFeat && sharpInPlane(static_cast<int>(axis), s.a.n, s.b.n, cosLo, slope);
    s.ambiguous = n > 2 || escaped;
    out.push_back(s);
  }
}

} // namespace

std::string MeshStats::str() const {
  return std::format("Brick CMS: {} bricks ({} remeshed) at levels {}..{}, "
                     "{} surface cells, {} faces contoured, {} segments, "
                     "{} loops ({} open), {} triangles",
                     bricks, remeshed, minLevel, maxLevel, cells, faces, segs,
                     loops, openLoops, tris);
}

// The stride a lattice edge is read at: the finest of the (up to) four cells
// around it, so the faces that share the edge -- contoured at whatever stride
// their own two cells agree on -- all see the same crossings on it. Without
// this a coarse cell whose face borders a finer cell saw an extra crossing on
// that face's edges that its other faces missed, its loop stayed open, and the
// cut had to refine whole blocks around every such face to avoid it.
i64 BrickMesher::edgeStride(const BrickField& field, int eAxis, LatticeIndex e, i64 stride) const {
  const auto [b, c] = otherAxes(eAxis);
  const i64 n = field.cellsPerSide();
  i64 best = stride;
  for (int db = -1; db <= 0; ++db) {
    for (int dc = -1; dc <= 0; ++dc) {
      LatticeIndex cell = e;
      cell[b] += db;
      cell[c] += dc;
      if (cell[b] < 0 || cell[c] < 0 || cell[b] >= n || cell[c] >= n
       || cell[eAxis] < 0 || cell[eAxis] >= n) continue;
      best = std::min(best, field.brickStride(cut_.levelOfCell(cell)));
    }
  }
  return best;
}

void BrickMesher::meshBrick(const BrickField& field, u32 node, Cached& out) const {
  out = Cached{};
  const FieldNode& n = field.nodes()[node];
  // A generated node reads its own brick. A baked node reads the
  // underlying finest data with a stride.
  const i64 stride = field.brickStride(n.depth);
  if (stride < 1) return;
  if ((stride == 1 || field.generated()) && !n.hasBrick()) return;

  const float cosLo = std::cos(float(hlslpp::radians(hlslpp::float1(kFeatureMinAngleDeg))));
  const int shift = field.cellDepth() - int(n.depth);
  const LatticeIndex base = n.index * (i64(1) << shift);

  // On a transition a coarse cell's corners can agree while an edge
  // midpoint on a finer face changes sign. Contour the touching layer
  // conservatively, including cells meeting a finer block only at an edge.
  const auto touchesFiner = [&](LatticeIndex g) {
    if (!cut_.mixed() || stride == 1) return false;
    const auto local = (g - base) / stride;
    for (int z = -(local.z == 0); z <= (local.z == 7); ++z)
      for (int y = -(local.y == 0); y <= (local.y == 7); ++y)
        for (int x = -(local.x == 0); x <= (local.x == 7); ++x) {
          const int axes = std::abs(x) + std::abs(y) + std::abs(z);
          if (axes == 0 || axes == 3) continue;
          const auto q = g + LatticeIndex(x, y, z) * stride;
          if (q.inside(field.cellsPerSide()) && cut_.levelOfCell(q) > n.depth) return true;
        }
    return false;
  };

  std::vector<Seg> segs;
  std::vector<FaceSample> samples;
  std::vector<Triangle> tris;
  std::vector<vec3> normals;

  for (u32 cz = 0; cz < kBrickCells; ++cz) {
    for (u32 cy = 0; cy < kBrickCells; ++cy) {
      for (u32 cx = 0; cx < kBrickCells; ++cx) {
        const LatticeIndex g = base + LatticeIndex(int(cx), int(cy), int(cz)) * stride;

        // Skip solid and empty cells before touching a single face. At a
        // coarse stride the corner signs are not a safe test -- the surface can
        // graze through a cell whose eight coarse corners agree, and skipping
        // it opens a crack against a finer neighbour -- so ask the field's tree,
        // which can prove a span empty.
        if (stride > 1) {
          if (!field.regionHasSurface(g, stride) && !(field.generated() && touchesFiner(g))) continue;
        } else {
          const bool neg = field.cornerValue(g) < 0.0f;
          bool mixed = false;
          for (int k = 1; k < 8 && !mixed; ++k)
            mixed = (field.cornerValue(g + LatticeIndex(cornerOffset(k)) * stride) < 0.0f) != neg;
          if (!mixed) continue;
        }
        ++out.cells;

        samples.clear();
        for (u32 axis = 0; axis < 3; ++axis) {
          for (int side = 0; side < 2; ++side) {
            // side 0: the cell's high face, with the cell on the minus side.
            // side 1: its low face, cell on the plus side (see reverses()).
            LatticeIndex fi = g;
            if (side == 0) fi[axis] += stride;

            // A shared face is contoured at the FINER of the two cells and both
            // consume the result, so the two sides cannot disagree about where
            // the surface crosses it. Without this a level change is a crack.
            i64 faceStride = stride;
            if (cut_.mixed()) {
              LatticeIndex nb = g;
              nb[axis] += (side == 0) ? stride : -1;
              if (nb[axis] >= 0 && nb[axis] < field.cellsPerSide())
                faceStride = std::min(stride, field.brickStride(cut_.levelOfCell(nb)));
            }
            const int sub = int(stride / faceStride);

            segs.clear();
            const auto [fb, fc] = otherAxes(static_cast<int>(axis));
            for (int u = 0; u < sub; ++u) {
              for (int v = 0; v < sub; ++v) {
                LatticeIndex sfi = fi;
                sfi[fb] += u * faceStride;
                sfi[fc] += v * faceStride;
                // Sides in contourFace's order: b from sfi, c from sfi + b,
                // b from sfi + c, c from sfi.
                i64 es[4] = {faceStride, faceStride, faceStride, faceStride};
                if (cut_.mixed() && faceStride > 1) {
                  LatticeIndex ib = sfi; ib[fc] += faceStride;
                  LatticeIndex ic = sfi; ic[fb] += faceStride;
                  es[0] = edgeStride(field, fb, sfi, faceStride);
                  es[1] = edgeStride(field, fc, ic, faceStride);
                  es[2] = edgeStride(field, fb, ib, faceStride);
                  es[3] = edgeStride(field, fc, sfi, faceStride);
                }
                contourFace(field, axis, sfi, faceStride, es, cosLo, segs, &out.lostDetail);
              }
            }
            if (segs.empty()) continue;
            ++out.faces;
            out.segs += static_cast<u32>(segs.size());
            const bool rev = reverses(static_cast<int>(axis), side);
            for (const Seg& s : segs) {
              FaceSample fs;
              fs.p1 = rev ? s.b : s.a;
              fs.p2 = rev ? s.a : s.b;
              fs.featP = s.hasFeat ? s.feat : 0.5f * (s.a.p + s.b.p);
              // The feature point sits on the face's own crease, so its normal
              // is the one the two crossings agree on rather than a gradient
              // resampled from a trilinear reconstruction.
              fs.featN = hlslpp::normalize(s.a.n + s.b.n);
              if (!std::isfinite(fs.featN.x)) fs.featN = s.a.n;
              fs.isMiddle = !s.hasFeat;
              fs.isAmbiguous = s.ambiguous;
              samples.push_back(fs);
            }
          }
        }
        if (samples.empty()) continue;

        const vec3 lo = field.cornerPoint(g);
        const vec3 hi = field.cornerPoint(g + LatticeIndex(stride));
        for (const auto& ring : linkLoops(samples)) {
          ++out.loops;
          // A ring that does not come back to its first edge means the cell's
          // face samples failed to link; the fan would then have a boundary.
          if (ring.front().p1.edge != ring.back().p2.edge) ++out.openLoops;
          const vec3 fp = produceFeaturePoint(ring, lo, hi);
          const Fan fan = fanTriangles(fp, ring);
          tris.insert(tris.end(), fan.triangles.begin(), fan.triangles.end());
          normals.insert(normals.end(), fan.normals.begin(), fan.normals.end());
          if (collectContours_) {
            for (const FaceSample& fs : ring) {
              out.contours.push_back({fs.p1.p, fs.featP, kContourColour});
              out.contours.push_back({fs.featP, fs.p2.p, kContourColour});
            }
          }
        }
      }
    }
  }
  out.shaded = buildShadedMesh(tris, kMeshCreaseAngleDeg, false, normals);
}

// --------------------------------------------------------------------------
// LOD cut
// --------------------------------------------------------------------------

void BrickMesher::setUniformLevel(int level) {
  if (level == cut_.uniformLevel()) return;
  cut_.setUniformLevel(level);
  cache_.clear();
}

void BrickMesher::setLod(bool on, float normalAngleDeg) {
  if (on == cut_.lod() && normalAngleDeg == cut_.lodAngleDeg()) return;
  cut_.setLod(on, normalAngleDeg);
  cache_.clear();
}

void BrickMesher::refreshCache(const BrickField& field,
                               const vec3* lo, const vec3* hi) {
  ZoneScopedN("Brick CMS remesh");
  HashMap<u32, Cached> next;
  changed_.clear();
  next.reserve(cache_.size());
  u32 remeshed = 0;
  stats_.minLevel = 255;
  stats_.maxLevel = 0;

  // Full detail keeps the original walk: every leaf that carries storage, no
  // level array in play. LOD is strictly additive, so turning it off has to
  // land on exactly the code path that was verified without it.
  std::vector<u32> selected;
  if (cut_.uniformLevel() < 0 && !cut_.mixed()) {
    for (u32 i = 0; i < static_cast<u32>(field.nodes().size()); ++i)
      if (field.nodes()[i].depth == field.brickDepth() && field.nodes()[i].hasBrick()) selected.push_back(i);
  } else {
    cut_.forEachBlock(field, [&](u32 node, LatticeIndex) { selected.push_back(node); });
  }

  // Which blocks need meshing, decided in order; the meshing itself runs on
  // the worker pool (meshBrick reads the field and the cut and writes only
  // its own Cached); the results go in in the same order as before, so the
  // cache's order and every version number are what a serial loop gave.
  std::vector<u8> reuse(selected.size(), 0);
  std::vector<size_t> toMesh;
  for (size_t k = 0; k < selected.size(); ++k) {
    const u32 node = selected[k];
    const u8 lv = field.nodes()[node].depth;
    stats_.minLevel = std::min(stats_.minLevel, u32(lv));
    stats_.maxLevel = std::max(stats_.maxLevel, u32(lv));

    bool dirty = cut_.blockStale(node);
    if (!dirty && lo && hi) {
      vec3 nlo, nhi;
      field.nodeBounds(node, nlo, nhi);
      dirty = !(hlslpp::any(nhi < *lo) || hlslpp::any(nlo > *hi));
    }
    if (!dirty && cache_.find(node) != cache_.end()) {
      reuse[k] = 1;
      continue;
    }
    toMesh.push_back(k);
  }
  std::vector<Cached> meshed(toMesh.size());
  {
    ZoneScopedN("Brick CMS mesh bricks");
    ZoneValue(uint64_t(toMesh.size()));
    parallelFor(toMesh.size(), [&](size_t i) {
      meshBrick(field, selected[toMesh[i]], meshed[i]);
    });
  }
  size_t m = 0;
  for (size_t k = 0; k < selected.size(); ++k) {
    const u32 node = selected[k];
    if (reuse[k]) {
      next.emplace(node, std::move(cache_.find(node)->second));
      continue;
    }
    // Cached even when it comes out empty: a node with no surface would
    // otherwise miss the cache and be re-meshed on every single update.
    Cached& c = meshed[m++];
    c.version = nextVersion_++;
    ++remeshed;
    changed_.push_back(node);
    next.emplace(node, std::move(c));
  }
  // Blocks the new cut no longer meshes: their triangles are gone.
  for (const auto& [node, c] : cache_)
    if (next.find(node) == next.end()) changed_.push_back(node);
  cache_ = std::move(next);
  assemble();
  stats_.remeshed = remeshed;
  ZoneValue(remeshed);
  if (stats_.minLevel == 255) stats_.minLevel = 0;
}

void BrickMesher::assemble() {
  ZoneScopedN("Brick CMS assemble");
  const auto t0 = Clock::now();
  stats_.bricks = 0;
  stats_.cells = stats_.faces = stats_.segs = stats_.loops = stats_.openLoops = 0;
  size_t total = 0;
  for (const auto& [node, c] : cache_) total += c.shaded.positions.size();
  mesh_.positions.clear();
  mesh_.normals.clear();
  mesh_.indices.clear();
  contours_.clear();
  mesh_.positions.reserve(total);
  mesh_.normals.reserve(total);
  mesh_.indices.reserve(total);
  for (const auto& [node, c] : cache_) {
    if (!c.shaded.positions.empty()) ++stats_.bricks;
    mesh_.positions.insert(mesh_.positions.end(),
                           c.shaded.positions.begin(), c.shaded.positions.end());
    mesh_.normals.insert(mesh_.normals.end(),
                         c.shaded.normals.begin(), c.shaded.normals.end());
    contours_.insert(contours_.end(), c.contours.begin(), c.contours.end());
    stats_.cells += c.cells;
    stats_.faces += c.faces;
    stats_.segs  += c.segs;
    stats_.loops += c.loops;
    stats_.openLoops += c.openLoops;
  }
  for (u32 i = 0; i < static_cast<u32>(mesh_.positions.size()); ++i)
    mesh_.indices.push_back(i);
  stats_.tris = static_cast<u32>(mesh_.positions.size() / 3);
  lastAssembleMs_ = msSince(t0);
}

void BrickMesher::rebuild(const BrickField& field) {
  ZoneScopedN("Brick CMS rebuild");
  const auto t0 = Clock::now();
  cache_.clear();
  cut_.rebuild(field);
  refreshCache(field, nullptr, nullptr);
  lastRemeshMs_ = msSince(t0) - lastAssembleMs_;
}

void BrickMesher::refreshView(const BrickField& field) {
  ZoneScopedN("Brick CMS view");
  if (!cut_.matches(field)) {
    rebuild(field);
    return;
  }
  const auto t0 = Clock::now();
  cut_.recut(field);
  refreshCache(field, nullptr, nullptr);
  lastRemeshMs_ = msSince(t0) - lastAssembleMs_;
}

void BrickMesher::update(const BrickField& field, const vec3& lo, const vec3& hi) {
  ZoneScopedN("Brick CMS update");
  if (!cut_.matches(field)) {
    rebuild(field);
    return;
  }
  const auto t0 = Clock::now();
  const float cell = field.cellSize();
  const auto [a, b] = field.updateBounds(lo - vec3(cell), hi + vec3(cell));
  cut_.update(field, a, b);
  refreshCache(field, &a, &b);
  lastRemeshMs_ = msSince(t0) - lastAssembleMs_;
}

} // namespace cms
