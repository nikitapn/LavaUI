#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

#include "voxel/cms/types.hpp"

namespace cms {

// Truncated SVD of an N×3 system via Jacobi eigen-decomposition of AᵀA.
// Matches numpy.linalg.lstsq(..., rcond=kQefRcond) for the 3-column case,
// and exposes the numerical null-space so a runaway feature point can slide
// along the crease instead of being clamped to a cell wall.

struct SvdNx3 {
  mat3 V = mat3::identity();  // eigenvectors of AᵀA as rows; also right singular vectors of A
  vec3 S{0.0f};               // singular values of A, descending
  vec3 x{0.0f};               // minimizer of ||Ax - b|| in the shifted frame
};

inline void jacobiEigen3(float a[3][3], float d[3], float v[3][3]) {
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) v[i][j] = (i == j) ? 1.0f : 0.0f;
    d[i] = a[i][i];
  }

  for (int sweep = 0; sweep < 32; ++sweep) {
    const float off = std::abs(a[0][1]) + std::abs(a[0][2]) + std::abs(a[1][2]);
    if (off < 1e-20f) break;

    for (int p = 0; p < 3; ++p) {
      for (int q = p + 1; q < 3; ++q) {
        float apq = a[p][q];
        if (std::abs(apq) < 1e-20f) continue;

        float theta = 0.5f * (d[q] - d[p]) / apq;
        float t = 1.0f / (std::abs(theta) + std::sqrt(1.0f + theta * theta));
        if (theta < 0.0f) t = -t;
        const float c = 1.0f / std::sqrt(1.0f + t * t);
        const float s = t * c;
        const float tau = s / (1.0f + c);

        const float dp = d[p];
        d[p] -= t * apq;
        d[q] += t * apq;
        a[p][q] = a[q][p] = 0.0f;

        for (int r = 0; r < 3; ++r) {
          if (r == p || r == q) continue;
          const float arp = a[r][p];
          const float arq = a[r][q];
          a[r][p] = a[p][r] = arp - s * (arq + tau * arp);
          a[r][q] = a[q][r] = arq + s * (arp - tau * arq);
        }

        for (int r = 0; r < 3; ++r) {
          const float vrp = v[r][p];
          const float vrq = v[r][q];
          v[r][p] = vrp - s * (vrq + tau * vrp);
          v[r][q] = vrq + s * (vrp - tau * vrq);
        }

        (void)dp;
      }
    }
  }
}

inline SvdNx3 solveQefNx3(const vec3* nrm, const float* rhs, int n, float rcond = kQefRcond) {
  SvdNx3 out;
  if (n <= 0) return out;

  float ATA[3][3] = {};
  vec3 ATb(0.0f);
  for (int i = 0; i < n; ++i) {
    const vec3& a = nrm[i];
    ATA[0][0] += a.x * a.x; ATA[0][1] += a.x * a.y; ATA[0][2] += a.x * a.z;
    ATA[1][0] += a.y * a.x; ATA[1][1] += a.y * a.y; ATA[1][2] += a.y * a.z;
    ATA[2][0] += a.z * a.x; ATA[2][1] += a.z * a.y; ATA[2][2] += a.z * a.z;
    ATb += a * rhs[i];
  }
  ATA[1][0] = ATA[0][1];
  ATA[2][0] = ATA[0][2];
  ATA[2][1] = ATA[1][2];

  float eval[3], evec[3][3];
  jacobiEigen3(ATA, eval, evec);

  // Sort singular values of A (sqrt of |eigenvalues of AᵀA|) descending.
  int ord[3] = {0, 1, 2};
  if (std::abs(eval[ord[0]]) < std::abs(eval[ord[1]])) std::swap(ord[0], ord[1]);
  if (std::abs(eval[ord[1]]) < std::abs(eval[ord[2]])) std::swap(ord[1], ord[2]);
  if (std::abs(eval[ord[0]]) < std::abs(eval[ord[1]])) std::swap(ord[0], ord[1]);

  for (int c = 0; c < 3; ++c) {
    const int k = ord[c];
    out.S[c] = std::sqrt(std::max(eval[k], 0.0f));
    out.V[c] = vec3(evec[0][k], evec[1][k], evec[2][k]);
  }

  const float cutoff = rcond * out.S[0];
  vec3 tmp(0.0f);
  for (int c = 0; c < 3; ++c) {
    if (out.S[c] > cutoff && out.S[c] > 1e-12f) {
      const float s2 = out.S[c] * out.S[c];
      tmp[c] = float(hlslpp::dot(out.V[c], ATb)) / s2;
    }
  }
  out.x = hlslpp::mul(tmp, out.V);
  return out;
}

inline vec3 pullOntoSpan(const vec3& pt, const vec3& centroid, const vec3& lo, const vec3& hi) {
  const vec3 d = pt - centroid;
  float t = 1.0f;
  for (int a = 0; a < 3; ++a) {
    if (d[a] > 1e-15f) t = std::min(t, (hi[a] - centroid[a]) / d[a]);
    else if (d[a] < -1e-15f) t = std::min(t, (lo[a] - centroid[a]) / d[a]);
  }
  return centroid + std::clamp(t, 0.0f, 1.0f) * d;
}

// Parameter range [t0, t1] of the line o + t*v inside [lo, hi], widened by
// `eps` so a line lying in a flat span still counts as inside it.
inline bool clipLine(const vec3& o, const vec3& v, const vec3& lo, const vec3& hi,
                     float eps, float& t0, float& t1) {
  t0 = -1e30f;
  t1 = 1e30f;
  for (int a = 0; a < 3; ++a) {
    if (std::abs(v[a]) < 1e-9f) {
      if (o[a] < lo[a] - eps || o[a] > hi[a] + eps) return false;
      continue;
    }
    float ta = (lo[a] - eps - o[a]) / v[a];
    float tb = (hi[a] + eps - o[a]) / v[a];
    if (ta > tb) std::swap(ta, tb);
    t0 = std::max(t0, ta);
    t1 = std::min(t1, tb);
  }
  return t0 <= t1;
}

// Nearest point to `pt` in the QEF's null space through pt that also lies in
// [lo, hi]: the minimiser closest to the mass point, kept in the cell. The
// space is a line (an edge, nnull 1) or a plane (a flat patch, nnull 2), and
// both are solved exactly. Clamping and projecting in turn converges at
// cos^2 of the angle between the line and a cell face, so a crease a few
// degrees off a lattice plane -- an axis-aligned box sunk into gentle ground --
// never got there in 32 rounds, fell back to pullOntoSpan, and folded its fan.
inline bool nearestInSpan(const vec3& pt, const mat3& null, int nnull,
                          const vec3& lo, const vec3& hi, float eps, vec3& out) {
  float best = 1e30f;
  const auto onLine = [&](const vec3& o, const vec3& v) {
    float t0, t1;
    if (!clipLine(o, v, lo, hi, eps, t0, t1)) return;
    // o is the line's point nearest pt, so the answer is t = 0 clamped.
    const vec3 q = hlslpp::clamp(o + v * std::clamp(0.0f, t0, t1), lo, hi);
    const float d = hlslpp::length(q - pt);
    if (d < best) {
      best = d;
      out = q;
    }
  };
  if (nnull == 1) {
    onLine(pt, null[0]);
  } else if (nnull == 2) {
    // Outside the box, the nearest point of the plane-box polygon is on its
    // boundary: on some face, where the plane cuts that face in a line.
    for (int a = 0; a < 3; ++a) {
      const float w0 = null[0][a], w1 = null[1][a];
      const float m = w0 * w0 + w1 * w1;
      if (m < 1e-12f) continue; // plane parallel to these faces
      for (const float s : {lo[a], hi[a]}) {
        const float k = (s - pt[a]) / m;
        onLine(pt + null[0] * (k * w0) + null[1] * (k * w1), null[1] * w0 - null[0] * w1);
      }
    }
  }
  return best < 1e30f;
}

inline std::pair<vec3, vec3> loopSpan(const std::vector<FaceSample>& loop,
                                      const vec3& cellLo, const vec3& cellHi) {
  vec3 mn( 1e30f), mx(-1e30f);
  for (const auto& s : loop) {
    for (const vec3& p : {s.p1.p, s.p2.p, s.featP}) {
      mn = hlslpp::min(mn, p);
      mx = hlslpp::max(mx, p);
    }
  }
  return {hlslpp::max(mn, cellLo), hlslpp::min(mx, cellHi)};
}

// Folds in the fan around `fp`, counted two ways:
//  - a triangle facing against its own crossings' normals;
//  - two consecutive triangles facing more than 120 degrees apart. This one
//    needs no stored normal: a ring that is not star-shaped around fp -- a
//    cavity biting a small pocket off a cell's corner -- puts two thin
//    triangles back to back, both nearly edge-on to their normals, which the
//    first test has to ignore.
// Slivers under `eps2` (twice the area, squared) have no reliable facing, and
// neither does a triangle within about 6 degrees of edge-on to its normals,
// whose sign rounding decides, differently on the GPU.
inline int fanFolds(const vec3& fp, const std::vector<FaceSample>& loop, float eps2) {
  int folds = 0;
  vec3 first(0.0f), prev(0.0f);
  bool any = false;
  const auto tri = [&](const vec3& a, const vec3& b, const vec3& ref) {
    const vec3 g = hlslpp::cross(a - fp, b - fp);
    const float gg = hlslpp::dot(g, g);
    if (gg <= eps2) return;
    const float d = hlslpp::dot(g, ref);
    if (d < 0.0f && d * d > 0.01f * gg * float(hlslpp::dot(ref, ref))) ++folds;
    if (any) {
      const float t = hlslpp::dot(g, prev);
      if (t < 0.0f && t * t > 0.25f * gg * float(hlslpp::dot(prev, prev))) ++folds;
    } else {
      first = g;
      any = true;
    }
    prev = g;
  };
  for (const auto& s : loop) {
    const vec3 ref = s.p1.n + s.p2.n;
    if (s.isMiddle) {
      tri(s.p1.p, s.p2.p, ref);
    } else {
      tri(s.p1.p, s.featP, ref);
      tri(s.featP, s.p2.p, ref);
    }
  }
  if (any) {
    const float t = hlslpp::dot(first, prev);
    if (t < 0.0f && t * t > 0.25f * float(hlslpp::dot(first, first)) * float(hlslpp::dot(prev, prev))) ++folds;
  }
  return folds;
}

inline vec3 solveFeaturePoint(const std::vector<FaceSample>& loop,
                              const vec3& cellLo, const vec3& cellHi, vec3& centroid);

// The QEF point, unless its fan folds and the ring's mass point folds less.
// A cell can be asked for a corner it cannot hold: a box corner that meets the
// ground just below the cell's floor solves to a point outside it, the clamp
// pins that onto the floor on the solid side of the floor's contour, and the
// fan doubles back over the cell below -- a fin along the base of the box.
inline vec3 produceFeaturePoint(const std::vector<FaceSample>& loop,
                                const vec3& cellLo, const vec3& cellHi) {
  if (loop.empty()) return 0.5f * (cellLo + cellHi);
  vec3 centroid;
  const vec3 fp = solveFeaturePoint(loop, cellLo, cellHi, centroid);
  const vec3 ext = cellHi - cellLo;
  const float ext2 = hlslpp::dot(ext, ext);
  const float eps2 = 1e-12f * ext2 * ext2;
  int folds = fanFolds(fp, loop, eps2);
  if (folds == 0) return fp;
  vec3 best = fp;
  const auto consider = [&](const vec3& q) {
    const int f = fanFolds(q, loop, eps2);
    if (f < folds) { folds = f; best = q; }
  };
  consider(centroid);
  for (const auto& s : loop)
    if (!s.isMiddle) consider(s.featP);
  return best;
}

inline vec3 solveFeaturePoint(const std::vector<FaceSample>& loop,
                              const vec3& cellLo, const vec3& cellHi, vec3& centroid) {
  centroid = vec3(0.0f);
  for (const auto& s : loop) centroid += s.featP;
  centroid /= static_cast<float>(loop.size());

  std::vector<vec3> rows;
  std::vector<float> rhs;
  rows.reserve(loop.size() * 3);
  rhs.reserve(loop.size() * 3);
  for (const auto& s : loop) {
    const vec3 ns[3] = {s.p1.n, s.p2.n, s.featN};
    const vec3 ps[3] = {s.p1.p, s.p2.p, s.featP};
    for (int k = 0; k < 3; ++k) {
      rows.push_back(ns[k]);
      rhs.push_back(hlslpp::dot(ns[k], ps[k] - centroid));
    }
  }

  const SvdNx3 svd = solveQefNx3(rows.data(), rhs.data(), static_cast<int>(rows.size()));
  const vec3 pt = svd.x + centroid;
  const auto [lo, hi] = loopSpan(loop, cellLo, cellHi);

  // A point out by rounding is clamped, not re-solved. Re-solving moves it
  // along the null space, and a null line a hair off a span face -- crossings
  // that all sit on one box face -- slides a long way to undo a 1e-5 excursion,
  // differently on the GPU, whose rounding differs.
  const float slack = 1e-3f * float(hlslpp::length(cellHi - cellLo));
  if (hlslpp::all(pt >= lo - vec3(slack))
   && hlslpp::all(pt <= hi + vec3(slack)))
    return hlslpp::clamp(pt, lo, hi);

  const float cutoff = kQefRcond * svd.S[0];
  mat3 null(vec3(0.0f), vec3(0.0f), vec3(0.0f));
  int nnull = 0;
  for (int c = 0; c < 3; ++c) {
    if (!(svd.S[c] > cutoff && svd.S[c] > 1e-12f)) {
      null[nnull++] = svd.V[c];
    }
  }
  vec3 q;
  if (nearestInSpan(pt, null, nnull, lo, hi, 1e-5f * float(hlslpp::length(cellHi - cellLo)), q)) return q;
  return pullOntoSpan(pt, centroid, lo, hi);
}

// Intersection of two tangent lines in a face plane. Returns false if the
// solve is ill-conditioned or the answer lands outside [lo, hi] in (b, c).
//
// The bounds test has slack, and an accepted point is clamped onto the face.
// A feature exactly on the face's edge is common, not a corner case: a
// quantised normal with a zero component makes its tangent line run along the
// lattice plane through its crossing. Tested exactly, the last bit of rounding
// decides whether such a feature exists at all, and the CPU and GPU meshers
// disagree about it (CmsGpuBrickMesh.TerrainCoarseLevelsMatchTheCpuMesher).
// With the slack, such a feature can also land on one of its own crossings,
// which only adds a zero-area triangle to the fan; that is rejected too.
constexpr float kFaceFeatureSlack = 1e-4f; // fraction of the face's extent
// A crossing whose surface lies within 30 degrees of the face plane has no
// usable tangent line in it: the in-plane part of its normal is short, so the
// quantisation noise in the normal swings the line, and the two lines then meet
// well off the curve. On gently sloped ground that is most horizontal faces,
// and the misplaced features folded thousands of fans -- folds a box sunk into
// the ground made visible as fins along its base. The face segment stays
// straight instead; the cell's own QEF still finds a 3D crease through it.
constexpr float kFaceFeatureMinInPlane = 0.5f; // sin(30 deg)
// Octahedral i8 normals have integer components with L1 norm 127
// before normalisation. Recover them to compare |cross| / |dot| exactly
// against the fixed-point slope, including almost parallel tangents.
inline bool sharpProjected(const vec3& n1, const vec3& n2, int b, int c, int slope) {
  const auto component = [](const vec3& n, int axis) -> i64 {
    const vec3 a = hlslpp::abs(n);
    return std::lround(127.f * n[axis] / float(a.x + a.y + a.z));
  };
  const i64 x = component(n1, b), y = component(n1, c);
  const i64 u = component(n2, b), v = component(n2, c);
  return std::abs(x*v - y*u) * 10000000 > std::abs(x*u + y*v) * slope;
}

inline bool faceFeature(int axis, const vec3& p1, const vec3& n1,
                        const vec3& p2, const vec3& n2,
                        const vec3& lo, const vec3& hi,
                        float cosLo, int slope, vec3& out) {
  const auto [b, c] = otherAxes(axis);
  vec2 u1{n1[b], n1[c]};
  vec2 u2{n2[b], n2[c]};
  const float m1 = hlslpp::length(u1);
  const float m2 = hlslpp::length(u2);
  if (m1 < 1e-9f || m2 < 1e-9f || std::max(m1, m2) < kFaceFeatureMinInPlane) return false;
  u1 /= m1;
  u2 /= m2;
  const float d = std::clamp(float(hlslpp::dot(u1, u2)), -1.0f, 1.0f);
  if (slope ? !sharpProjected(n1, n2, b, c, slope) : std::abs(d) >= cosLo) return false;

  const vec2 q1{p1[b], p1[c]};
  const vec2 q2{p2[b], p2[c]};
  const vec2 rhs{float(hlslpp::dot(u1, q1)), float(hlslpp::dot(u2, q2))};
  const float det = u1.x * u2.y - u1.y * u2.x;
  if (std::abs(det) < 1e-12f) return false;
  const vec2 x{
    (rhs.x * u2.y - u1.y * rhs.y) / det,
    (u1.x * rhs.y - rhs.x * u2.x) / det
  };
  const float sb = kFaceFeatureSlack * (hi[b] - lo[b]);
  const float sc = kFaceFeatureSlack * (hi[c] - lo[c]);
  if (x.x < lo[b] - sb || x.y < lo[c] - sc || x.x > hi[b] + sb || x.y > hi[c] + sc) return false;
  const float s = std::max(sb, sc);
  if (float(hlslpp::length(x - q1)) <= s || float(hlslpp::length(x - q2)) <= s) return false;

  out[axis] = lo[axis];
  out[b] = std::clamp(float(x.x), lo[b], hi[b]);
  out[c] = std::clamp(float(x.y), lo[c], hi[c]);
  return true;
}

inline bool sharpInPlane(int axis, const vec3& n1, const vec3& n2, float cosLo, int slope) {
  const auto [b, c] = otherAxes(axis);
  vec2 u1{n1[b], n1[c]};
  vec2 u2{n2[b], n2[c]};
  const float m1 = hlslpp::length(u1);
  const float m2 = hlslpp::length(u2);
  if (m1 < 1e-9f || m2 < 1e-9f || std::max(m1, m2) < kFaceFeatureMinInPlane) return false;
  if (slope) return sharpProjected(n1, n2, b, c, slope);
  return std::abs(float(hlslpp::dot(u1 / m1, u2 / m2))) < cosLo;
}

} // namespace cms
