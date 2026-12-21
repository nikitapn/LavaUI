#include "voxel/cms/erosion_refine.hpp"
#include "voxel/cms/erosion_noise.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <tuple>

namespace cms::erosion {
namespace {

void check(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(std::string("erosion refine: ") + why);
}

// The cube projection continued past the face's square: a halo that crosses
// a seam keeps the lattice of its own face and lands on the next face.
Direction extended(u32 face, double u, double v) {
  Direction d;
  d[face / 2] = face % 2 ? -1 : 1;
  d[(face / 2 + 1) % 3] = u;
  d[(face / 2 + 2) % 3] = v;
  const double length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  for (double& x : d) x /= length;
  return d;
}

// Inverse of extended(); false on the far half of the sphere.
bool project(const Direction& d, u32 face, double& u, double& v) {
  const u32 axis = face / 2;
  const double major = face % 2 ? -d[axis] : d[axis];
  if (major < 0.1) return false;
  u = d[(axis + 1) % 3] / major;
  v = d[(axis + 2) % 3] / major;
  return true;
}

// The face sampling prefers and the lattice coordinates on it, in [0, n].
u32 locate(const Direction& d, u32 n, double& x, double& y) {
  const double ax = std::abs(d[0]), ay = std::abs(d[1]), az = std::abs(d[2]);
  u32 axis = ay > ax ? 1 : 0;
  if (az > (axis ? ay : ax)) axis = 2;
  const double major = std::abs(d[axis]);
  check(major > 0, "invalid direction");
  x = std::clamp((d[(axis + 1) % 3] / major + 1) * 0.5 * n, 0.0, double(n));
  y = std::clamp((d[(axis + 2) % 3] / major + 1) * 0.5 * n, 0.0, double(n));
  return 2 * axis + (d[axis] < 0);
}

double arc(const Direction& a, const Direction& b) {
  const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
  return 2 * std::asin(std::min(1.0, std::sqrt(x * x + y * y + z * z) / 2));
}

// Components of a tangent vector along two unit lattice axes. Near cube
// corners the axes are far from orthogonal, so solve rather than project.
std::pair<double, double> alongAxes(const std::array<double, 3>& q, const std::array<double, 3>& ex,
                                    const std::array<double, 3>& ey) {
  const auto dot = [](const auto& a, const auto& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
  const double xx = dot(ex, ex), xy = dot(ex, ey), yy = dot(ey, ey), qx = dot(q, ex), qy = dot(q, ey);
  const double det = xx * yy - xy * xy;
  return {(qx * yy - qy * xy) / det, (qy * xx - qx * xy) / det};
}

std::array<double, 3> unitAxis(const Direction& from, const Direction& to) {
  std::array<double, 3> e{to[0] - from[0], to[1] - from[1], to[2] - from[2]};
  const double length = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
  for (double& c : e) c /= length;
  return e;
}

double smoothstep(double a, double b, double x) {
  const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
  return t * t * (3 - 2 * t);
}

// Level 1 as a continuous field.
struct Coarse {
  SphereGrid grid;
  std::vector<double> elevation, water;

  Coarse(const Checkpoint& c, u32 smoothing)
      : grid(c.intervals, c.radius), elevation(c.elevation.begin(), c.elevation.end()),
        water(c.water.begin(), c.water.end()) {
    // Level 1 routes along eight lattice directions, which leaves diagonal
    // hatching one or two cells wide. Halfway Jacobi steps of the quad
    // Laplacian damp that most and keep anything wider.
    const double sea = c.params.seaLevel;
    std::vector<double> next(elevation.size());
    for (u32 pass = 0; pass < smoothing; ++pass) {
      parallelFor((grid.size() + 4095) / 4096, [&](size_t chunk) {
        const u32 end = std::min<u32>(grid.size(), u32(chunk + 1) * 4096);
        for (u32 v = u32(chunk) * 4096; v < end; ++v) {
          if (elevation[v] <= sea) {
            next[v] = elevation[v];
            continue;
          }
          const auto nb = grid.neighbours(v);
          const auto dist = grid.spacing(v);
          double sum = 0, weight = 0;
          for (size_t k = 0; k < nb.size(); ++k) {
            const double w = 1 / (dist[k] * dist[k]);
            sum += w * elevation[nb[k]];
            weight += w;
          }
          // Land stays land, so the coast does not move.
          next[v] = std::max(0.5 * (elevation[v] + sum / weight), std::nextafter(sea, elevation[v]));
        }
      });
      elevation.swap(next);
    }
  }

  // A lattice value, continued across seams by sampling the next face.
  double tap(const std::vector<double>& f, u32 face, i64 i, i64 j) const {
    const i64 n = grid.intervals();
    if (i >= 0 && i <= n && j >= 0 && j <= n) return f[grid.vertex(face, u32(i), u32(j))];
    return grid.sample(f, extended(face, 2.0 * double(i) / double(n) - 1, 2.0 * double(j) / double(n) - 1));
  }

  // Catmull-Rom: bilinear would leave a crease along every coarse edge.
  double cubic(const std::vector<double>& f, const Direction& d) const {
    const u32 n = grid.intervals();
    double x, y;
    const u32 face = locate(d, n, x, y);
    const i64 i = std::min<i64>(i64(x), n - 1), j = std::min<i64>(i64(y), n - 1);
    const double tx = x - double(i), ty = y - double(j);
    const auto weights = [](double t, double w[4]) {
      const double t2 = t * t, t3 = t2 * t;
      w[0] = 0.5 * (-t + 2 * t2 - t3);
      w[1] = 0.5 * (2 - 5 * t2 + 3 * t3);
      w[2] = 0.5 * (t + 4 * t2 - 3 * t3);
      w[3] = 0.5 * (-t2 + t3);
    };
    double wx[4], wy[4];
    weights(tx, wx);
    weights(ty, wy);
    double sum = 0;
    for (int b = 0; b < 4; ++b) {
      if (wy[b] == 0) continue;
      double row = 0;
      for (int a = 0; a < 4; ++a)
        if (wx[a] != 0) row += wx[a] * tap(f, face, i - 1 + a, j - 1 + b);
      sum += wy[b] * row;
    }
    return sum;
  }
};

struct Layout {
  u32 n;       // fine intervals per face edge
  u32 core;    // intervals per tile core
  u32 halo;
  u32 side;    // vertices per tile edge
  u32 perFace; // tiles per face edge
  double blend; // the weight falls from 1 to 0 over this many vertices outside the core

  u32 count() const { return 6 * perFace * perFace; }
  // Lattice coordinates of a tile's first vertex on its face.
  i64 x0(u32 t) const { return i64((t % (perFace * perFace)) % perFace) * core - halo; }
  i64 y0(u32 t) const { return i64((t % (perFace * perFace)) / perFace) * core - halo; }
  u32 face(u32 t) const { return t / (perFace * perFace); }
};

} // namespace

FaceGrid::FaceGrid(u32 n) : n_(n), values_(6 * size_t(n + 1) * (n + 1), 0.0f) {}

FlowGrid::FlowGrid(u32 level) : levels_(level + 1) {
  check(level <= PlanetAsset::maxLevel, "invalid flow level");
  const size_t side = (size_t(PlanetAsset::cells) << level) + 1;
  levels_.back().resize(6 * side * side);
}

void FlowGrid::summarise() {
  for (u32 l = level(); l-- > 0;) {
    const u32 n = PlanetAsset::cells << l, fine = 2 * n;
    auto& coarse = levels_[l];
    coarse.resize(6 * size_t(n + 1) * (n + 1));
    const auto& from = levels_[l + 1];
    parallelFor(6 * size_t(n + 1), [&](size_t row) {
      const u32 face = u32(row / (n + 1)), j = u32(row % (n + 1));
      for (u32 i = 0; i <= n; ++i) {
        // The fine vertices nearer this one than any other coarse vertex.
        u8 area = 0;
        double u = 0, v = 0, deposit = 0, slope = 0;
        u32 count = 0;
        for (u32 y = j > 0 ? 2 * j - 1 : 0; y <= std::min(2 * j + 1, fine); ++y)
          for (u32 x = i > 0 ? 2 * i - 1 : 0; x <= std::min(2 * i + 1, fine); ++x) {
            const auto& s = from[index(l + 1, face, x, y)];
            const auto f = s.decode();
            area = std::max(area, s.area);
            u += f.area * f.u;
            v += f.area * f.v;
            deposit += f.deposit;
            slope += f.slope;
            ++count;
          }
        auto summary =
          PlanetAsset::FlowSample::encode({float(u), float(v), 0, float(deposit / count), float(slope / count)});
        summary.area = area;
        coarse[index(l, face, i, j)] = summary;
      }
    });
  }
}

FlowGrid flowOf(const SphereGrid& grid, const Checkpoint& level1, u32 level) {
  const u32 n = PlanetAsset::cells << level;
  check(grid.intervals() == n && level1.intervals == n, "level 1 must be on the planet's finest lattice");
  FlowGrid out(level);
  parallelFor(6 * size_t(n + 1), [&](size_t row) {
    const u32 face = u32(row / (n + 1)), j = u32(row % (n + 1));
    for (u32 i = 0; i <= n; ++i) {
      const u32 v = grid.vertex(face, i, j), r = level1.receiver[v];
      const auto& d = grid.direction(v);
      double du = 0, dv = 0, slope = 0;
      if (r != v) {
        slope = std::max(0.0, double(level1.elevation[v] - level1.elevation[r])) / grid.distance(v, r);
        const auto ex = unitAxis(d, extended(face, 2.0 * (i + 1) / n - 1, 2.0 * j / n - 1));
        const auto ey = unitAxis(d, extended(face, 2.0 * i / n - 1, 2.0 * (j + 1) / n - 1));
        std::tie(du, dv) = alongAxes(unitAxis(d, grid.direction(r)), ex, ey);
      }
      out.at(face, i, j) = PlanetAsset::FlowSample::encode({float(du), float(dv), level1.area[v], 0, float(slope)});
    }
  });
  out.summarise();
  return out;
}

double FaceGrid::sample(const Direction& d) const {
  double x, y;
  const u32 face = locate(d, n_, x, y);
  const u32 i = std::min(u32(x), n_ - 1), j = std::min(u32(y), n_ - 1);
  const double fx = x - i, fy = y - j;
  return (at(face, i, j) * (1 - fx) + at(face, i + 1, j) * fx) * (1 - fy) +
         (at(face, i, j + 1) * (1 - fx) + at(face, i + 1, j + 1) * fx) * fy;
}

Refined refine(const Checkpoint& level1, const RefineParams& params, const Simulator& simulate,
               RefineStats* stats, const std::function<void(u32, u32)>& progress) {
  check(params.level <= PlanetAsset::maxLevel && params.halo >= 4 && params.batch >= 1 && simulate, "invalid parameters");
  const u32 n = PlanetAsset::cells << params.level;
  check(level1.intervals <= n, "level 1 is finer than the target");
  const Coarse coarse(level1, params.smoothing);
  const double radius = level1.radius, sea = level1.params.seaLevel;

  Layout lay;
  lay.n = n;
  lay.core = std::min(params.core, n);
  check(n % lay.core == 0, "tile core must divide the face");
  lay.halo = params.halo;
  lay.side = lay.core + 2 * lay.halo + 1;
  lay.perFace = n / lay.core;
  lay.blend = lay.halo / 2.0;

  const auto base = [&](const Direction& d) {
    double h = coarse.cubic(coarse.elevation, d);
    if (params.detail > 0) h += params.detail * noise::fbm(d, radius / 40, 4, params.seed + 101);
    return h;
  };
  const auto direction = [&](u32 face, double x, double y) {
    return extended(face, 2 * x / n - 1, 2 * y / n - 1);
  };
  // Lattice coordinates of d in tile t, if the tile's square holds it.
  const auto inTile = [&](u32 t, const Direction& d, double& x, double& y) {
    double u, v;
    if (!project(d, lay.face(t), u, v)) return false;
    x = (u + 1) * 0.5 * n - double(lay.x0(t));
    y = (v + 1) * 0.5 * n - double(lay.y0(t));
    return x >= 0 && y >= 0 && x <= lay.side - 1 && y <= lay.side - 1;
  };

  // Donors of every level 1 vertex, for the inflow at tile boundaries.
  const u32 coarseSize = coarse.grid.size();
  std::vector<u32> first(coarseSize + 1, 0), donors;
  for (u32 v = 0; v < coarseSize; ++v)
    if (level1.receiver[v] != v) ++first[level1.receiver[v] + 1];
  for (u32 v = 0; v < coarseSize; ++v) first[v + 1] += first[v];
  donors.resize(first[coarseSize]);
  {
    std::vector<u32> fill(first.begin(), first.end() - 1);
    for (u32 v = 0; v < coarseSize; ++v)
      if (level1.receiver[v] != v) donors[fill[level1.receiver[v]]++] = v;
  }

  RefineStats local;
  // Per tile vertex: the change in ground, then the mean unit discharge
  // along the tile's +x and +y.
  std::vector<std::vector<float>> change(lay.count());
  std::vector<u32> seen(coarseSize, ~0u);
  const size_t perTile = size_t(lay.side) * lay.side;
  TileParams tp = params.erosion;
  tp.seaLevel = float(sea);

  // Tiles to simulate, in order; the batch slot k holds tile order[start + k].
  std::vector<u32> order;
  for (u32 t = 0; t < lay.count(); ++t)
    if (params.only.empty() || std::find(params.only.begin(), params.only.end(), t) != params.only.end())
      order.push_back(t);
  const u32 total = u32(order.size());
  for (auto& delta : change) delta.assign(perTile * 3, 0.0f);

  for (u32 start = 0; start < total; start += params.batch) {
    const u32 count = std::min(params.batch, total - start);
    TileBatch batch;
    batch.resize(lay.side, count);

    // Ground, lakes and metric, row by row.
    parallelFor(size_t(count) * lay.side, [&](size_t row) {
      const u32 k = u32(row / lay.side), t = order[start + k], b = u32(row % lay.side);
      const u32 face = lay.face(t);
      const double y = double(lay.y0(t) + b);
      for (u32 a = 0; a < lay.side; ++a) {
        const double x = double(lay.x0(t) + a);
        const Direction d = direction(face, x, y);
        const Direction dx = direction(face, x + 1, y), dy = direction(face, x, y + 1);
        const size_t c = k * perTile + size_t(b) * lay.side + a;
        const double h = base(d);
        batch.terrain[c] = float(h);
        const double surface = coarse.grid.sample(coarse.water, d), bed = coarse.grid.sample(coarse.elevation, d);
        if (bed > sea && surface - bed > 0.1) batch.water[c] = float(std::max(0.0, surface - h));
        const double mx = radius * arc(d, dx), my = radius * arc(d, dy);
        // Parallelogram area from the two edges; the lattice is sheared near corners.
        const double ex[3] = {dx[0] - d[0], dx[1] - d[1], dx[2] - d[2]};
        const double ey[3] = {dy[0] - d[0], dy[1] - d[1], dy[2] - d[2]};
        const double cx = ex[1] * ey[2] - ex[2] * ey[1], cy = ex[2] * ey[0] - ex[0] * ey[2],
                     cz = ex[0] * ey[1] - ex[1] * ey[0];
        batch.metric[c * 4] = float(mx);
        batch.metric[c * 4 + 1] = float(my);
        batch.metric[c * 4 + 2] = float(radius * radius * std::sqrt(cx * cx + cy * cy + cz * cz));
      }
    });

    // Inflow: a level 1 vertex in the tile whose donor lies outside it
    // receives the donor's upstream area as discharge. The tile's level 1
    // vertices are found by walking the coarse graph from its centre; the
    // tile is convex in its projection, so the walk reaches all of them.
    for (u32 k = 0; k < count; ++k) {
      const u32 t = order[start + k], face = lay.face(t);
      const u32 nc = coarse.grid.intervals();
      const auto centre = [&](i64 x0) {
        return u32(std::clamp<i64>(std::llround(double(x0 + lay.halo + lay.core / 2) * nc / n), 0, nc));
      };
      std::vector<u32> todo{coarse.grid.vertex(face, centre(lay.x0(t)), centre(lay.y0(t)))};
      seen[todo[0]] = t;
      while (!todo.empty()) {
        const u32 r = todo.back();
        todo.pop_back();
        double x, y;
        if (!inTile(t, coarse.grid.direction(r), x, y)) continue;
        for (u32 w : coarse.grid.neighbours(r))
          if (seen[w] != t) {
            seen[w] = t;
            todo.push_back(w);
          }
        double discharge = 0;
        for (u32 i = first[r]; i < first[r + 1]; ++i) {
          double dx, dy;
          if (!inTile(t, coarse.grid.direction(donors[i]), dx, dy)) discharge += level1.area[donors[i]];
        }
        if (discharge <= 0) continue;
        const u32 a = u32(std::clamp<double>(std::round(x), 0, lay.side - 1));
        const u32 b = u32(std::clamp<double>(std::round(y), 0, lay.side - 1));
        batch.inflow[k * perTile + size_t(b) * lay.side + a] += float(discharge * tp.rain);
        ++local.inflowSites;
      }
    }

    const std::vector<float> before = batch.terrain;
    simulate(batch, tp, params.steps);
    for (u32 k = 0; k < count; ++k) {
      auto& delta = change[order[start + k]];
      for (size_t c = 0; c < perTile; ++c) {
        const float dh = batch.terrain[k * perTile + c] - before[k * perTile + c];
        delta[c * 3] = dh;
        delta[c * 3 + 1] = batch.discharge[(k * perTile + c) * 2];
        delta[c * 3 + 2] = batch.discharge[(k * perTile + c) * 2 + 1];
        local.maxLowered = std::max(local.maxLowered, double(-dh));
        local.maxRaised = std::max(local.maxRaised, double(dh));
      }
    }
    if (progress) progress(start + count, total);
  }

  // Unit vector along a face's lattice +x or +y at lattice point (x, y).
  const auto axis = [&](u32 face, double x, double y, bool alongY, const Direction& at) {
    const Direction next = alongY ? direction(face, x, y + 1) : direction(face, x + 1, y);
    std::array<double, 3> e{next[0] - at[0], next[1] - at[1], next[2] - at[2]};
    const double length = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
    for (double& c : e) c /= length;
    return std::pair{e, length};
  };

  // Blend: each vertex takes the change of every tile whose weight reaches
  // it, on any face whose projection holds it. Discharge blends as a vector
  // in space, because tiles from another face measure it along other axes.
  Refined out{FaceGrid(n), FlowGrid(params.level)};
  parallelFor(6 * size_t(n + 1), [&](size_t row) {
    const u32 face = u32(row / (n + 1)), j = u32(row % (n + 1));
    for (u32 i = 0; i <= n; ++i) {
      const Direction d = direction(face, i, j);
      double sum = 0, weight = 0;
      std::array<double, 3> flow{};
      for (u32 f = 0; f < 6; ++f) {
        double u, v;
        if (!project(d, f, u, v)) continue;
        const double x = (u + 1) * 0.5 * n, y = (v + 1) * 0.5 * n;
        if (x < -lay.blend || y < -lay.blend || x > n + lay.blend || y > n + lay.blend) continue;
        const auto range = [&](double c, i64& lo, i64& hi) {
          lo = std::max<i64>(0, i64(std::floor((c - lay.blend) / lay.core)));
          hi = std::min<i64>(lay.perFace - 1, i64(std::floor((c + lay.blend) / lay.core)));
        };
        i64 txLo, txHi, tyLo, tyHi;
        range(x, txLo, txHi);
        range(y, tyLo, tyHi);
        for (i64 ty = tyLo; ty <= tyHi; ++ty)
          for (i64 tx = txLo; tx <= txHi; ++tx) {
            const double cx = double(tx * lay.core), cy = double(ty * lay.core);
            const double outside = std::max({cx - x, x - (cx + lay.core), cy - y, y - (cy + lay.core), 0.0});
            if (outside >= lay.blend) continue;
            const double w = 1 - smoothstep(0, lay.blend, outside);
            const u32 t = f * lay.perFace * lay.perFace + u32(ty) * lay.perFace + u32(tx);
            const double lx = x - (cx - lay.halo), ly = y - (cy - lay.halo);
            const u32 a = std::min(u32(lx), lay.side - 2), b = std::min(u32(ly), lay.side - 2);
            const double fx = lx - a, fy = ly - b;
            const auto& delta = change[t];
            const auto at = [&](u32 p, u32 q, u32 k) { return double(delta[(size_t(q) * lay.side + p) * 3 + k]); };
            const auto lerp = [&](u32 k) {
              return (at(a, b, k) * (1 - fx) + at(a + 1, b, k) * fx) * (1 - fy) +
                     (at(a, b + 1, k) * (1 - fx) + at(a + 1, b + 1, k) * fx) * fy;
            };
            sum += w * lerp(0);
            weight += w;
            const double qx = lerp(1), qy = lerp(2);
            if (qx != 0 || qy != 0) {
              const Direction p = direction(f, x, y);
              const auto [ex, lx0] = axis(f, x, y, false, p);
              const auto [ey, ly0] = axis(f, x, y, true, p);
              for (u32 c = 0; c < 3; ++c) flow[c] += w * (qx * ex[c] + qy * ey[c]);
            }
          }
      }
      const double change = weight > 0 ? sum / weight : 0;
      out.elevation.at(face, i, j) = float(base(d) + change);
      // Back on this face's axes. Unit discharge across the cell's width,
      // over the rain rate, is the area draining through it once the storm
      // is steady.
      const auto [ex, sx] = axis(face, i, j, false, d);
      const auto [ey, sy] = axis(face, i, j, true, d);
      for (double& c : flow) c = weight > 0 ? c / weight : 0;
      const auto [qu, qv] = alongAxes(flow, ex, ey);
      const double q = std::sqrt(flow[0] * flow[0] + flow[1] * flow[1] + flow[2] * flow[2]);
      const double width = radius * 0.5 * (sx + sy);
      out.flow.at(face, i, j) =
        PlanetAsset::FlowSample::encode({float(qu), float(qv), float(q * width / tp.rain), float(change), 1});
    }
  });
  // The storm ends long before a trunk river runs full, so its discharge
  // says where streams are but not how much drains through them. Rain routed
  // over the final ground does, through lakes to the sea. The routing graph
  // takes about 180 bytes a vertex, 18 GB at level 6; finer planets keep
  // the storm's areas.
  std::optional<SphereGrid> grid;
  std::vector<double> drained;
  std::vector<u32> receiver;
  std::vector<u8> reroute; // the direction comes from the routing
  if (n <= PlanetAsset::cells << 6) {
    grid.emplace(n, radius);
    std::vector<double> ground(grid->size());
    for (u32 face = 0; face < 6; ++face)
      for (u32 j = 0; j <= n; ++j)
        for (u32 i = 0; i <= n; ++i) ground[grid->vertex(face, i, j)] = out.elevation.at(face, i, j);
    auto routed = drain(*grid, ground, level1.params.seaLevel);
    drained = std::move(routed.area);
    receiver = std::move(routed.receiver);
    // The storm's direction is smooth, the routed one a lattice step. The
    // latter fills in where the storm left the ground dry or ran more than
    // 60° away from where the rain drains. One face at a time, so that a
    // vertex on a seam gets one answer.
    reroute.assign(grid->size(), 0);
    for (u32 face = 0; face < 6; ++face)
      parallelFor(n + 1, [&](size_t j) {
        for (u32 i = 0; i <= n; ++i) {
          const u32 v = grid->vertex(face, i, u32(j)), r = receiver[v];
          if (r == v) continue;
          const auto flow = out.flow.at(face, i, u32(j)).decode();
          const Direction& d = grid->direction(v);
          const auto ex = axis(face, i, double(j), false, d).first, ey = axis(face, i, double(j), true, d).first;
          const auto to = unitAxis(d, grid->direction(r));
          double along = 0;
          for (u32 c = 0; c < 3; ++c) along += (flow.u * ex[c] + flow.v * ey[c]) * to[c];
          reroute[v] = along < 0.5;
        }
      });
  }
  // Slope of the final ground, now that every face is complete: central
  // differences along each lattice axis, one-sided on the face's edge.
  parallelFor(6 * size_t(n + 1), [&](size_t row) {
    const u32 face = u32(row / (n + 1)), j = u32(row % (n + 1));
    const auto& h = out.elevation;
    for (u32 i = 0; i <= n; ++i) {
      const u32 i0 = i ? i - 1 : 0, i1 = std::min(i + 1, n), j0 = j ? j - 1 : 0, j1 = std::min(j + 1, n);
      const double gx = (h.at(face, i1, j) - h.at(face, i0, j)) /
                        (radius * arc(direction(face, i0, j), direction(face, i1, j)));
      const double gy = (h.at(face, i, j1) - h.at(face, i, j0)) /
                        (radius * arc(direction(face, i, j0), direction(face, i, j1)));
      auto flow = out.flow.at(face, i, j).decode();
      flow.slope = float(std::hypot(gx, gy));
      if (const u32 v = grid ? grid->vertex(face, i, j) : 0; grid && receiver[v] != v) {
        flow.area = float(drained[v]);
        if (reroute[v]) {
          const Direction& d = grid->direction(v);
          const auto [u, w] = alongAxes(unitAxis(d, grid->direction(receiver[v])), axis(face, i, j, false, d).first,
                                        axis(face, i, j, true, d).first);
          flow.u = float(u);
          flow.v = float(w);
        }
      }
      out.flow.at(face, i, j) = PlanetAsset::FlowSample::encode(flow);
    }
  });
  out.flow.summarise();
  local.tiles = total;
  if (stats) *stats = local;
  return out;
}

} // namespace cms::erosion
