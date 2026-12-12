#include "voxel/cms/stamp.hpp"

#include <cstdint>
#include <limits>

#include "tracy/Tracy.hpp"

namespace cms {

SdfGrid::SdfGrid(ivec3 dims, vec3 lo, float spacing, std::vector<float> values)
    : dims_(dims), lo_(lo), spacing_(spacing),
      invSpacing_(spacing > 0.0f ? 1.0f / spacing : 0.0f), values_(std::move(values)) {
  hi_ = lo_ + vec3(float(dims_.x - 1), float(dims_.y - 1), float(dims_.z - 1)) * spacing_;
}

void SdfGrid::setTriangles(std::vector<float> triangles, std::vector<int32_t> nearest) {
  triangles_ = std::move(triangles);
  nearest_ = std::move(nearest);
  faceNormals_.clear();
  faceNormals_.reserve(triangles_.size() / 9);
  for (size_t t = 0; t + 8 < triangles_.size(); t += 9) {
    const float* v = triangles_.data() + t;
    const vec3 a(v[0], v[1], v[2]), b(v[3], v[4], v[5]), c(v[6], v[7], v[8]);
    faceNormals_.push_back(hlslpp::normalize(hlslpp::cross(b - a, c - a)));
  }
}

namespace {

// Doubles throughout the bake: the parity test below must agree with itself
// exactly on triangles that share an edge, and the inputs are a few thousand
// to a few hundred thousand triangles, not a hot path.
struct D3 {
  double x = 0, y = 0, z = 0;
  double& operator[](int i) { return i == 0 ? x : i == 1 ? y : z; }
  double  operator[](int i) const { return i == 0 ? x : i == 1 ? y : z; }
};
D3 operator-(const D3& a, const D3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3 operator+(const D3& a, const D3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 operator*(const D3& a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(const D3& a, const D3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
D3 cross(const D3& a, const D3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

struct Tri {
  D3 a, b, c;
};

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection
// 5.1.5): which Voronoi region of the triangle p projects into.
D3 closestOnTriangle(const D3& p, const Tri& t) {
  const D3 ab = t.b - t.a, ac = t.c - t.a, ap = p - t.a;
  const double d1 = dot(ab, ap), d2 = dot(ac, ap);
  if (d1 <= 0 && d2 <= 0) return t.a;
  const D3 bp = p - t.b;
  const double d3 = dot(ab, bp), d4 = dot(ac, bp);
  if (d3 >= 0 && d4 <= d3) return t.b;
  const double vc = d1 * d4 - d3 * d2;
  if (vc <= 0 && d1 >= 0 && d3 <= 0) return t.a + ab * (d1 / (d1 - d3));
  const D3 cp = p - t.c;
  const double d5 = dot(ab, cp), d6 = dot(ac, cp);
  if (d6 >= 0 && d5 <= d6) return t.c;
  const double vb = d5 * d2 - d1 * d6;
  if (vb <= 0 && d2 >= 0 && d6 <= 0) return t.a + ac * (d2 / (d2 - d6));
  const double va = d3 * d6 - d5 * d4;
  if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0)
    return t.b + (t.c - t.b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
  const double denom = 1.0 / (va + vb + vc);
  return t.a + ab * (vb * denom) + ac * (vc * denom);
}

double distanceTo(const D3& p, const Tri& t) {
  const D3 d = p - closestOnTriangle(p, t);
  return std::sqrt(dot(d, d));
}

// Sign of the doubled area of (origin, p1, p2), with ties broken by a fixed
// rule on the coordinates rather than left at zero. A ray through a shared
// edge or vertex then lands in exactly one of the triangles that meet there,
// never in both and never in neither, so parity counts stay right on meshes
// whose vertices sit exactly on the grid lines (any box modelled on a grid).
int orientation(double x1, double y1, double x2, double y2, double& twiceArea) {
  twiceArea = y1 * x2 - x1 * y2;
  if (twiceArea > 0) return 1;
  if (twiceArea < 0) return -1;
  if (y2 > y1) return 1;
  if (y2 < y1) return -1;
  if (x1 > x2) return 1;
  if (x1 < x2) return -1;
  return 0; // p1 == p2: a degenerate edge
}

// Whether (x0, y0) is inside the 2D triangle, and its barycentric weights.
bool pointInTriangle2d(double x0, double y0,
                       double x1, double y1, double x2, double y2, double x3, double y3,
                       double& a, double& b, double& c) {
  x1 -= x0; x2 -= x0; x3 -= x0;
  y1 -= y0; y2 -= y0; y3 -= y0;
  const int sa = orientation(x2, y2, x3, y3, a);
  if (sa == 0) return false;
  const int sb = orientation(x3, y3, x1, y1, b);
  if (sb != sa) return false;
  const int sc = orientation(x1, y1, x2, y2, c);
  if (sc != sa) return false;
  const double sum = a + b + c;
  if (sum == 0) return false; // only for a triangle with no area
  a /= sum; b /= sum; c /= sum;
  return true;
}

void setError(std::string* error, const char* msg) {
  if (error) *error = msg;
}

} // namespace

vec3 SdfGrid::normal(const vec3& p) const {
  if (nearest_.size() != values_.size() || faceNormals_.empty()) return vec3(0.0f);
  const vec3 q = hlslpp::clamp(p, lo_, hi_);
  const vec3 g = (q - lo_) * invSpacing_;
  const int x0 = std::min(int(float(g.x)), int(dims_.x) - 2);
  const int y0 = std::min(int(float(g.y)), int(dims_.y) - 2);
  const int z0 = std::min(int(float(g.z)), int(dims_.z) - 2);
  const D3 dp{float(p.x), float(p.y), float(p.z)};
  int32_t best = -1;
  double bestDist = std::numeric_limits<double>::max();
  int32_t seen[8];
  int nseen = 0;
  for (int k = 0; k < 8; ++k) {
    const size_t i = (size_t(z0 + ((k >> 2) & 1)) * size_t(dims_.y) + size_t(y0 + ((k >> 1) & 1)))
                   * size_t(dims_.x) + size_t(x0 + (k & 1));
    const int32_t t = nearest_[i];
    if (t < 0 || std::find(seen, seen + nseen, t) != seen + nseen) continue;
    seen[nseen++] = t;
    const float* v = triangles_.data() + size_t(t) * 9;
    const Tri tri{{v[0], v[1], v[2]}, {v[3], v[4], v[5]}, {v[6], v[7], v[8]}};
    const double d = distanceTo(dp, tri);
    if (d < bestDist) {
      bestDist = d;
      best = t;
    }
  }
  if (best < 0) return vec3(0.0f);
  vec3 n = faceNormals_[size_t(best)];
  // The grid's gradient says which way is out, whatever the winding.
  const float h = 0.5f * spacing_;
  const vec3 grad(sample(p + vec3(h, 0, 0)) - sample(p - vec3(h, 0, 0)),
                  sample(p + vec3(0, h, 0)) - sample(p - vec3(0, h, 0)),
                  sample(p + vec3(0, 0, h)) - sample(p - vec3(0, 0, h)));
  if (float(hlslpp::dot(n, grad)) < 0.0f) n = -n;
  return n;
}

SdfGrid bakeStamp(const float* positions, size_t vertexCount,
                  const u32* indices, size_t indexCount,
                  int resolution, std::string* error) {
  ZoneScopedN("CMS stamp bake");
  if (!positions || !indices || vertexCount == 0 || indexCount < 3) {
    setError(error, "the mesh has no triangles");
    return {};
  }

  std::vector<Tri> tris;
  tris.reserve(indexCount / 3);
  const auto vertex = [&](u32 i) {
    return D3{positions[3 * size_t(i)], positions[3 * size_t(i) + 1], positions[3 * size_t(i) + 2]};
  };
  D3 lo{std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
        std::numeric_limits<double>::max()};
  D3 hi{std::numeric_limits<double>::lowest(), std::numeric_limits<double>::lowest(),
        std::numeric_limits<double>::lowest()};
  for (size_t k = 0; k + 2 < indexCount; k += 3) {
    const u32 i0 = indices[k], i1 = indices[k + 1], i2 = indices[k + 2];
    if (i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount) {
      setError(error, "a triangle index is past the end of the vertices");
      return {};
    }
    const Tri t{vertex(i0), vertex(i1), vertex(i2)};
    // A triangle with no area has no inside to vote with and no plane for the
    // closest-point regions; its neighbours cover the same surface.
    const D3 n = cross(t.b - t.a, t.c - t.a);
    if (dot(n, n) <= 0.0) continue;
    for (const D3& v : {t.a, t.b, t.c})
      for (int i = 0; i < 3; ++i) {
        lo[i] = std::min(lo[i], v[i]);
        hi[i] = std::max(hi[i], v[i]);
      }
    tris.push_back(t);
  }
  if (tris.empty()) {
    setError(error, "the mesh has no triangle with any area");
    return {};
  }

  // Padding on every side so the grid's own boundary reads positive (outside
  // the solid), which SdfGrid::sample's continuation past the box assumes, and
  // so a brush applied at full strength has room for its falloff.
  constexpr int kPad = 3;
  resolution = std::clamp(resolution, 8, 512);
  const double longest = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
  if (!(longest > 0.0)) {
    setError(error, "the mesh is flat in every direction");
    return {};
  }
  const double h = longest / double(resolution - 1);
  int dims[3];
  D3 origin;
  for (int i = 0; i < 3; ++i) {
    dims[i] = int(std::ceil((hi[i] - lo[i]) / h)) + 1 + 2 * kPad;
    // Centred: the slack from rounding up is split evenly.
    origin[i] = 0.5 * (lo[i] + hi[i]) - 0.5 * double(dims[i] - 1) * h;
  }
  const size_t nx = size_t(dims[0]), ny = size_t(dims[1]), nz = size_t(dims[2]);
  const size_t count = nx * ny * nz;
  const auto index = [&](int x, int y, int z) { return (size_t(z) * ny + size_t(y)) * nx + size_t(x); };
  const auto point = [&](int x, int y, int z) {
    return D3{origin.x + x * h, origin.y + y * h, origin.z + z * h};
  };

  // --- unsigned distance ------------------------------------------------------
  // Exact within a cell of every triangle; everywhere else, the distance to
  // whichever nearest triangle a neighbour already found, swept across the
  // grid from all eight corners twice. A point's true nearest triangle is
  // almost always one of its neighbours', so this lands on the exact distance
  // nearly everywhere at a fraction of testing every triangle.
  std::vector<double> dist(count, std::numeric_limits<double>::max());
  std::vector<int32_t> nearest(count, -1);
  {
    ZoneScopedN("CMS stamp near band");
    constexpr int kBand = 1;
    for (size_t t = 0; t < tris.size(); ++t) {
      const Tri& tri = tris[t];
      int a[3], b[3];
      for (int i = 0; i < 3; ++i) {
        const double mn = std::min({tri.a[i], tri.b[i], tri.c[i]});
        const double mx = std::max({tri.a[i], tri.b[i], tri.c[i]});
        a[i] = std::clamp(int(std::floor((mn - origin[i]) / h)) - kBand, 0, dims[i] - 1);
        b[i] = std::clamp(int(std::ceil((mx - origin[i]) / h)) + kBand, 0, dims[i] - 1);
      }
      for (int z = a[2]; z <= b[2]; ++z)
        for (int y = a[1]; y <= b[1]; ++y)
          for (int x = a[0]; x <= b[0]; ++x) {
            const size_t i = index(x, y, z);
            const double d = distanceTo(point(x, y, z), tri);
            if (d < dist[i]) {
              dist[i] = d;
              nearest[i] = int32_t(t);
            }
          }
    }
  }
  {
    ZoneScopedN("CMS stamp sweep");
    const auto check = [&](size_t i, const D3& p, int x, int y, int z) {
      const int32_t t = nearest[index(x, y, z)];
      if (t < 0 || t == nearest[i]) return;
      const double d = distanceTo(p, tris[size_t(t)]);
      if (d < dist[i]) {
        dist[i] = d;
        nearest[i] = t;
      }
    };
    for (int pass = 0; pass < 2; ++pass)
      for (int dir = 0; dir < 8; ++dir) {
        const int dx = (dir & 1) ? -1 : 1, dy = (dir & 2) ? -1 : 1, dz = (dir & 4) ? -1 : 1;
        const int x0 = dx > 0 ? 1 : dims[0] - 2, x1 = dx > 0 ? dims[0] : -1;
        const int y0 = dy > 0 ? 1 : dims[1] - 2, y1 = dy > 0 ? dims[1] : -1;
        const int z0 = dz > 0 ? 1 : dims[2] - 2, z1 = dz > 0 ? dims[2] : -1;
        for (int z = z0; z != z1; z += dz)
          for (int y = y0; y != y1; y += dy)
            for (int x = x0; x != x1; x += dx) {
              const size_t i = index(x, y, z);
              const D3 p = point(x, y, z);
              check(i, p, x - dx, y, z);
              check(i, p, x, y - dy, z);
              check(i, p, x, y, z - dz);
              check(i, p, x - dx, y - dy, z);
              check(i, p, x - dx, y, z - dz);
              check(i, p, x, y - dy, z - dz);
              check(i, p, x - dx, y - dy, z - dz);
            }
      }
  }

  // --- sign ---------------------------------------------------------------------
  // Six rays per point, one each way along every axis. Per axis, every grid
  // line's crossings with the mesh are counted into the bucket of the first
  // sample at or past them; a running sum along the line then gives each
  // point the crossings below it, and the line's total minus that the ones
  // above. Odd is inside.
  std::vector<u8> votes(count, 0);
  {
    ZoneScopedN("CMS stamp sign");
    for (int axis = 0; axis < 3; ++axis) {
      const int ub = (axis + 1) % 3, uc = (axis + 2) % 3;
      const int na = dims[axis], nb = dims[ub], nc = dims[uc];
      std::vector<u16> crossings(size_t(nb) * size_t(nc) * size_t(na + 1), 0);
      const auto line = [&](int ib, int ic) { return (size_t(ic) * size_t(nb) + size_t(ib)) * size_t(na + 1); };
      for (const Tri& tri : tris) {
        // Grid coordinates, so the lines sit on whole numbers.
        double g[3][3];
        const D3* v[3] = {&tri.a, &tri.b, &tri.c};
        for (int k = 0; k < 3; ++k)
          for (int i = 0; i < 3; ++i) g[k][i] = ((*v[k])[i] - origin[i]) / h;
        const int b0 = std::max(0, int(std::ceil(std::min({g[0][ub], g[1][ub], g[2][ub]}))));
        const int b1 = std::min(nb - 1, int(std::floor(std::max({g[0][ub], g[1][ub], g[2][ub]}))));
        const int c0 = std::max(0, int(std::ceil(std::min({g[0][uc], g[1][uc], g[2][uc]}))));
        const int c1 = std::min(nc - 1, int(std::floor(std::max({g[0][uc], g[1][uc], g[2][uc]}))));
        for (int ic = c0; ic <= c1; ++ic)
          for (int ib = b0; ib <= b1; ++ib) {
            double wa, wb, wc;
            if (!pointInTriangle2d(double(ib), double(ic),
                                   g[0][ub], g[0][uc], g[1][ub], g[1][uc], g[2][ub], g[2][uc],
                                   wa, wb, wc))
              continue;
            const double ga = wa * g[0][axis] + wb * g[1][axis] + wc * g[2][axis];
            const int bucket = std::clamp(int(std::ceil(ga)), 0, na);
            u16& n = crossings[line(ib, ic) + size_t(bucket)];
            if (n < 0xffff) ++n;
          }
      }
      for (int ic = 0; ic < nc; ++ic)
        for (int ib = 0; ib < nb; ++ib) {
          const u16* c = crossings.data() + line(ib, ic);
          u32 total = 0;
          for (int k = 0; k <= na; ++k) total += c[k];
          u32 below = 0;
          for (int k = 0; k < na; ++k) {
            below += c[k];
            int xyz[3];
            xyz[axis] = k;
            xyz[ub] = ib;
            xyz[uc] = ic;
            const size_t i = index(xyz[0], xyz[1], xyz[2]);
            votes[i] = u8(votes[i] + (below & 1u) + ((total - below) & 1u));
          }
        }
    }
  }

  std::vector<float> values(count);
  for (int z = 0; z < dims[2]; ++z)
    for (int y = 0; y < dims[1]; ++y)
      for (int x = 0; x < dims[0]; ++x) {
        const size_t i = index(x, y, z);
        bool inside = votes[i] > 3;
        if (votes[i] == 3) {
          // A tie: which side of the nearest triangle's plane the point is on.
          const Tri& t = tris[size_t(nearest[i])];
          const D3 p = point(x, y, z);
          inside = dot(p - closestOnTriangle(p, t), cross(t.b - t.a, t.c - t.a)) < 0.0;
        }
        values[i] = float(inside ? -dist[i] : dist[i]);
      }

  SdfGrid grid(ivec3(dims[0], dims[1], dims[2]),
               vec3(float(origin.x), float(origin.y), float(origin.z)), float(h),
               std::move(values));
  std::vector<float> flat;
  flat.reserve(tris.size() * 9);
  for (const Tri& t : tris)
    for (const D3* v : {&t.a, &t.b, &t.c})
      flat.insert(flat.end(), {float(v->x), float(v->y), float(v->z)});
  grid.setTriangles(std::move(flat), std::move(nearest));
  return grid;
}

} // namespace cms
