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

namespace {

// Balance guarantees that a split neighbour has exactly half our stride
// everywhere it touches our face or edge. Query those 18 neighbours once
// per block, instead of walking the cut up to four times per contour edge.
struct Transitions {
  bool finer[3][3][3]{};
  bool any = false;

  Transitions(const BrickCut& cut, const FieldNode& node, LatticeIndex base, i64 width, i64 side) {
    if (!cut.mixed() || width == kBrickCells) return;
    for (int z = -1; z <= 1; ++z)
      for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
          const int axes = std::abs(x) + std::abs(y) + std::abs(z);
          if (axes == 0 || axes == 3) continue;
          const auto q = base + LatticeIndex(x, y, z) * width;
          if (q.inside(side) && cut.levelOfCell(q) > node.depth) {
            finer[z + 1][y + 1][x + 1] = true;
            any = true;
          }
        }
  }

  bool at(LatticeIndex offset) const {
    return finer[offset.z + 1][offset.y + 1][offset.x + 1];
  }

  bool face(int axis, i64 direction) const {
    LatticeIndex offset;
    offset[axis] = direction;
    return at(offset);
  }

  // A boundary cell also sees each face and edge incident on its corner.
  bool touches(LatticeIndex d) const {
    return face(0, d.x) || face(1, d.y) || face(2, d.z)
        || at({d.x, d.y, 0}) || at({d.x, 0, d.z}) || at({0, d.y, d.z});
  }
};

} // namespace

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

  const i64 width = stride * kBrickCells;
  const Transitions transitions(cut_, n, base, width, field.cellsPerSide());
  // A face already split in two cannot touch anything even finer along
  // an edge, because that would violate edge balance with this block.
  const auto edgeStride = [&](int axis, LatticeIndex e) {
    const auto [b, c] = otherAxes(axis);
    const auto local = e - base;
    LatticeIndex d;
    for (int a : {b, c}) d[a] = (local[a] == width) - (local[a] == 0);
    return transitions.at(d) || transitions.face(b, d[b]) || transitions.face(c, d[c])
      ? stride / 2 : stride;
  };

  // Generated bricks and finest baked leaves have a native lattice.
  // Read its shared corner signs once, including the neighbours' shell.
  const bool native = field.generated() || stride == 1;
  BrickField::CornerSigns signs;
  if (native) {
    if (!transitions.any && !field.bricks()[n.brick].occupied) return;
    signs = field.cornerSigns(node);
  }
  const auto boundary = [](u32 i) { return int(i == kBrickCells - 1) - int(i == 0); };

  std::vector<Seg> segs;
  std::vector<FaceSample> samples;
  std::vector<Triangle> tris;
  std::vector<vec3> normals;

  for (u32 cz = 0; cz < kBrickCells; ++cz) {
    for (u32 cy = 0; cy < kBrickCells; ++cy) {
      for (u32 cx = 0; cx < kBrickCells; ++cx) {
        const LatticeIndex g = base + LatticeIndex(int(cx), int(cy), int(cz)) * stride;

        if (native) {
          constexpr int w = BrickField::kSide;
          const auto* p = signs.data() + (cz * w + cy) * w + cx;
          const bool mixed = p[0] != p[1] || p[0] != p[w] || p[0] != p[w+1]
            || p[0] != p[w*w] || p[0] != p[w*w+1] || p[0] != p[w*w+w] || p[0] != p[w*w+w+1];
          // A finer neighbour can introduce a midpoint crossing even
          // when this cell's own corners agree.
          if (!mixed && !(transitions.any &&
              transitions.touches({boundary(cx), boundary(cy), boundary(cz)}))) continue;
        } else if (!field.regionHasSurface(g, stride)) {
          continue;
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
            if (transitions.any) {
              const auto offset = fi[axis] - base[axis];
              if (transitions.face(axis, (offset == width) - (offset == 0))) faceStride /= 2;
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
                if (transitions.any && faceStride == stride) {
                  LatticeIndex ib = sfi; ib[fc] += faceStride;
                  LatticeIndex ic = sfi; ic[fb] += faceStride;
                  es[0] = edgeStride(fb, sfi);
                  es[1] = edgeStride(fc, ic);
                  es[2] = edgeStride(fb, ib);
                  es[3] = edgeStride(fc, sfi);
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

void BrickMesher::meshBrickDC(const BrickField& field, u32 node, Cached& out) const {
  out = Cached{};
  const FieldNode& n = field.nodes()[node];
  const int d = int(n.depth);
  const i64 S = field.brickStride(n.depth);
  const LatticeIndex base = n.index * int(kBrickCells); // level-d cell origin
  const i64 total = field.cellsPerSide();
  const bool mixed = cut_.mixed();

  struct DcCellKey {
    i64 x, y, z, stride;
    bool operator==(const DcCellKey& o) const = default;
  };
  struct DcCellKeyHash {
    size_t operator()(const DcCellKey& k) const {
      u64 h = 1469598103934665603ull;
      auto mix = [&](u64 v) { h ^= v; h *= 1099511628211ull; };
      mix(u64(k.x)); mix(u64(k.y)); mix(u64(k.z)); mix(u64(k.stride));
      return size_t(h);
    }
  };
  struct DcVertex {
    vec3 pos{0.0f};
    vec3 normal{0.0f, 1.0f, 0.0f};
  };
  HashMap<DcCellKey, DcVertex, DcCellKeyHash> cellCache;

  const auto solveCell = [&](LatticeIndex origin, i64 stride) -> DcVertex {
    const DcCellKey key{origin.x, origin.y, origin.z, stride};
    if (auto it = cellCache.find(key); it != cellCache.end()) return it->second;

    vec3 pts[12];
    vec3 nrms[12];
    int count = 0;
    vec3 centroid(0.0f);
    vec3 avgN(0.0f);
    for (int a = 0; a < 3; ++a) {
      const auto [eb, ec] = otherAxes(a);
      for (int u = 0; u < 2; ++u) {
        for (int v = 0; v < 2; ++v) {
          LatticeIndex e = origin;
          e[eb] += u * stride;
          e[ec] += v * stride;
          vec3 p, nm;
          if (!field.crossingAtStride(a, e, stride, p, nm)) continue;
          pts[count] = p;
          nrms[count] = nm;
          centroid += p;
          avgN += nm;
          ++count;
        }
      }
    }

    const vec3 lo = field.cornerPoint(origin);
    const vec3 hi = field.cornerPoint(origin + LatticeIndex(stride));
    DcVertex vert;
    if (count == 0) {
      vert.pos = (lo + hi) * 0.5f;
      vert.normal = vec3(0.0f, 1.0f, 0.0f);
    } else {
      centroid /= float(count);
      const float nLen = float(hlslpp::length(avgN));
      vert.normal = nLen > 1e-12f ? avgN / nLen : vec3(0.0f, 1.0f, 0.0f);

      float rhs[12];
      for (int i = 0; i < count; ++i)
        rhs[i] = float(hlslpp::dot(nrms[i], pts[i] - centroid));
      const SvdNx3 svd = solveQefNx3(nrms, rhs, count);
      const vec3 pt = svd.x + centroid;
      const float diag = float(hlslpp::length(hi - lo));
      const float slack = 1e-3f * diag;
      if (hlslpp::all(pt >= lo - vec3(slack)) && hlslpp::all(pt <= hi + vec3(slack))) {
        vert.pos = hlslpp::clamp(pt, lo, hi);
      } else {
        const float cutoff = kQefRcond * svd.S[0];
        mat3 null(vec3(0.0f), vec3(0.0f), vec3(0.0f));
        int nnull = 0;
        for (int c = 0; c < 3; ++c)
          if (!(svd.S[c] > cutoff && svd.S[c] > 1e-12f)) null[nnull++] = svd.V[c];
        vec3 q;
        if (nearestInSpan(pt, null, nnull, lo, hi, 1e-5f * diag, q)) vert.pos = q;
        else vert.pos = pullOntoSpan(pt, centroid, lo, hi);
      }
    }
    cellCache.emplace(key, vert);
    return vert;
  };

  const float cosCrease = std::cos(float(hlslpp::radians(hlslpp::float1(kMeshCreaseAngleDeg))));
  std::vector<Triangle> tris;
  std::vector<vec3> normals;
  u32 activeEdges = 0;

  auto emitTri = [&](const DcVertex& a, const DcVertex& b, const DcVertex& c) {
    const vec3 fn = hlslpp::cross(b.pos - a.pos, c.pos - a.pos);
    const float len = float(hlslpp::length(fn));
    if (len < 1e-12f) return;
    const vec3 fnu = fn / len;
    tris.push_back({a.pos, b.pos, c.pos});
    for (const DcVertex* v : {&a, &b, &c}) {
      normals.push_back(float(hlslpp::dot(v->normal, fnu)) >= cosCrease ? v->normal : fnu);
    }
  };

  // Right-handed cyclic axes (axis, b, c) so b x c == +axis.
  // Each minimal edge at depth d is owned by the first incident quadrant in
  // {(1,1), (0,1), (1,0), (0,0)} whose cut depth equals d.
  for (int axis = 0; axis < 3; ++axis) {
    const int b = (axis + 1) % 3;
    const int c = (axis + 2) % 3;
    const int bMax = mixed ? int(kBrickCells) + 1 : int(kBrickCells);
    const int cMax = mixed ? int(kBrickCells) + 1 : int(kBrickCells);
    for (int ia = 0; ia < int(kBrickCells); ++ia) {
      for (int ic = 0; ic < cMax; ++ic) {
        for (int ib = 0; ib < bMax; ++ib) {
          LatticeIndex local(0);
          local[axis] = ia;
          local[b] = ib;
          local[c] = ic;
          const LatticeIndex g = (base + local) * S;
          LatticeIndex g1 = g;
          g1[axis] += S;
          if (!g.inside(total) || !g1.inside(total)) continue;
          if (g[b] < S || g[c] < S) continue;

          const bool neg0 = field.cornerValue(g, S) < 0.0f;
          const bool neg1 = field.cornerValue(g1, S) < 0.0f;
          if (neg0 == neg1) continue;

          // 4 incident quadrants around the edge in CCW order looking from +axis:
          // q0 = (-1,-1), q1 = (0,-1), q2 = (0,0), q3 = (-1,0) in (b, c).
          static constexpr int kQuadOff[4][2] = {{-1, -1}, {0, -1}, {0, 0}, {-1, 0}};
          LatticeIndex qCell[4];
          int qDepth[4];
          int maxD = 0;
          bool inBounds = true;
          for (int q = 0; q < 4; ++q) {
            LatticeIndex p = g;
            p[b] += kQuadOff[q][0] * S;
            p[c] += kQuadOff[q][1] * S;
            if (!p.inside(total)) { inBounds = false; break; }
            qCell[q] = p;
            qDepth[q] = mixed ? int(cut_.levelOfCell(p)) : d;
            maxD = std::max(maxD, qDepth[q]);
          }
          if (!inBounds || maxD != d) continue;

          // Canonical owner quadrant priority: (0,0)=q2, (-1,0)=q3, (0,-1)=q1, (-1,-1)=q0.
          static constexpr int kOwnerOrder[4] = {2, 3, 1, 0};
          int ownerQ = -1;
          for (int q : kOwnerOrder) {
            if (qDepth[q] == d) { ownerQ = q; break; }
          }
          if (ownerQ < 0) continue;
          const LatticeIndex ownerLocal = qCell[ownerQ] / S - base;
          if (!ownerLocal.inside(int(kBrickCells))) continue;

          LatticeIndex origin[4];
          DcVertex v[4];
          for (int q = 0; q < 4; ++q) {
            const i64 qs = field.brickStride(u8(qDepth[q]));
            origin[q] = (qCell[q] / qs) * qs;
            v[q] = solveCell(origin[q], qs);
          }

          // Emit 1 or 2 triangles; shared origins across 2:1 transitions collapse
          // cleanly into a single triangle.
          ++activeEdges;
          const bool flip = !neg0 && neg1;
          if (origin[0] != origin[1] && origin[1] != origin[2] && origin[0] != origin[2]) {
            if (!flip) emitTri(v[0], v[1], v[2]);
            else       emitTri(v[0], v[2], v[1]);
          }
          if (origin[0] != origin[2] && origin[2] != origin[3] && origin[0] != origin[3]) {
            if (!flip) emitTri(v[0], v[2], v[3]);
            else       emitTri(v[0], v[3], v[2]);
          }
        }
      }
    }
  }

  out.cells = activeEdges;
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
      if (dualContour_) meshBrickDC(field, selected[toMesh[i]], meshed[i]);
      else              meshBrick(field, selected[toMesh[i]], meshed[i]);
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
  mesh_.reset();
  size_t total = 0;
  contours_.clear();
  for (const auto& [node, c] : cache_) {
    if (!c.shaded.positions.empty()) ++stats_.bricks;
    total += c.shaded.positions.size();
    contours_.insert(contours_.end(), c.contours.begin(), c.contours.end());
    stats_.cells += c.cells;
    stats_.faces += c.faces;
    stats_.segs  += c.segs;
    stats_.loops += c.loops;
    stats_.openLoops += c.openLoops;
  }
  stats_.tris = static_cast<u32>(total / 3);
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
