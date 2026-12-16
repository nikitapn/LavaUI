#include "voxel/cms/erosion.hpp"
#include "parallel.hpp"
#include "page_io.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <queue>
#include <stdexcept>
#include <xxhash.h>
#include <zstd.h>

#include <ankerl/unordered_dense.h>

namespace cms::erosion {
namespace {

void check(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(std::string("erosion: ") + why);
}

// Pack a surface lattice point; each coordinate lies in [-n, n].
u64 key(const std::array<i32, 3>& c, u32 n) {
  return (u64(c[0] + i32(n)) << 42) | (u64(c[1] + i32(n)) << 21) | u64(c[2] + i32(n));
}

std::array<i32, 3> lattice(u32 face, u32 i, u32 j, u32 n) {
  std::array<i32, 3> c;
  const u32 axis = face / 2;
  c[axis] = face % 2 ? -i32(n) : i32(n);
  c[(axis + 1) % 3] = i32(2 * i) - i32(n);
  c[(axis + 2) % 3] = i32(2 * j) - i32(n);
  return c;
}

double chord(const Direction& a, const Direction& b) {
  const double x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
  return std::sqrt(x * x + y * y + z * z);
}

// Seeded 3D gradient noise. Hashing the lattice cell with the seed keeps
// every evaluation independent, so the result does not depend on threads.
u64 mix(u64 x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

double gradient(i64 x, i64 y, i64 z, u64 seed, double dx, double dy, double dz) {
  const u64 h = mix(seed ^ mix(u64(x) * 0x9e3779b97f4a7c15ull ^ mix(u64(y) + 0x632be59bd9b4e019ull) ^
                               mix(u64(z) + 0x85157af5ull)));
  static constexpr double g[12][3] = {{1, 1, 0}, {-1, 1, 0}, {1, -1, 0}, {-1, -1, 0}, {1, 0, 1}, {-1, 0, 1},
                                      {1, 0, -1}, {-1, 0, -1}, {0, 1, 1}, {0, -1, 1}, {0, 1, -1}, {0, -1, -1}};
  const auto& v = g[h % 12];
  return v[0] * dx + v[1] * dy + v[2] * dz;
}

double noise(double x, double y, double z, u64 seed) {
  const double fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
  const i64 ix = i64(fx), iy = i64(fy), iz = i64(fz);
  const double dx = x - fx, dy = y - fy, dz = z - fz;
  const auto fade = [](double t) { return t * t * t * (t * (t * 6 - 15) + 10); };
  const double u = fade(dx), v = fade(dy), w = fade(dz);
  double r[2][2][2];
  for (int k = 0; k < 8; ++k) {
    const int a = k & 1, b = (k >> 1) & 1, c = k >> 2;
    r[c][b][a] = gradient(ix + a, iy + b, iz + c, seed, dx - a, dy - b, dz - c);
  }
  const auto lerp = [](double a, double b, double t) { return a + (b - a) * t; };
  return lerp(lerp(lerp(r[0][0][0], r[0][0][1], u), lerp(r[0][1][0], r[0][1][1], u), v),
              lerp(lerp(r[1][0][0], r[1][0][1], u), lerp(r[1][1][0], r[1][1][1], u), v), w);
}

double fbm(const Direction& d, double frequency, int octaves, u64 seed) {
  double sum = 0, amplitude = 1, norm = 0;
  for (int o = 0; o < octaves; ++o) {
    sum += amplitude * noise(d[0] * frequency, d[1] * frequency, d[2] * frequency, mix(seed + u64(o)));
    norm += amplitude;
    amplitude *= 0.5;
    frequency *= 2;
  }
  return sum / norm;
}

double smoothstep(double a, double b, double x) {
  const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
  return t * t * (3 - 2 * t);
}

// Contiguous runs of whole basins in the stack, balanced for the pool.
std::vector<std::pair<size_t, size_t>> chunks(const std::vector<u32>& stack, const std::vector<u32>& receiver) {
  std::vector<std::pair<size_t, size_t>> out;
  size_t begin = 0;
  for (size_t i = 1; i <= stack.size(); ++i) {
    const bool basinStarts = i == stack.size() || receiver[stack[i]] == stack[i];
    if (basinStarts && i - begin >= 32768) {
      out.emplace_back(begin, i);
      begin = i;
    }
  }
  if (begin < stack.size()) out.emplace_back(begin, stack.size());
  return out;
}

} // namespace

SphereGrid::SphereGrid(u32 n, double radius) : n_(n), radius_(radius) {
  check(n >= 1 && n <= (1u << 20) && std::isfinite(radius) && radius > 0, "invalid grid");
  const size_t side = size_t(n) + 1;
  faces_.resize(6 * side * side);
  ankerl::unordered_dense::map<u64, u32> ids;
  ids.reserve(6 * size_t(n) * n + 2);
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j <= n; ++j)
      for (u32 i = 0; i <= n; ++i) {
        const auto c = lattice(face, i, j, n);
        const auto [it, fresh] = ids.try_emplace(key(c, n), u32(directions_.size()));
        if (fresh) {
          directions_.push_back(PlanetAsset::direction(face, 2.0 * i / n - 1, 2.0 * j / n - 1));
        }
        faces_[(size_t(face) * side + j) * side + i] = it->second;
      }

  // Neighbours share a face quad: its edges and diagonals. A seam vertex
  // collects them from both faces, so routing crosses seams like any edge,
  // and no vertex links across a fold it does not lie on.
  std::vector<std::vector<u32>> links(directions_.size());
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j < n; ++j)
      for (u32 i = 0; i < n; ++i) {
        const u32 q[4] = {vertex(face, i, j), vertex(face, i + 1, j), vertex(face, i, j + 1), vertex(face, i + 1, j + 1)};
        for (u32 a = 0; a < 4; ++a)
          for (u32 b = 0; b < 4; ++b)
            if (a != b) links[q[a]].push_back(q[b]);
      }
  offsets_.reserve(directions_.size() + 1);
  offsets_.push_back(0);
  for (u32 v = 0; v < directions_.size(); ++v) {
    auto& local = links[v];
    std::sort(local.begin(), local.end());
    local.erase(std::unique(local.begin(), local.end()), local.end());
    for (u32 w : local) {
      adjacency_.push_back(w);
      spacing_.push_back(distance(v, w));
    }
    offsets_.push_back(u32(adjacency_.size()));
    std::vector<u32>().swap(local);
  }

  // Each face quad's solid angle, split among its four corners.
  areas_.assign(directions_.size(), 0.0);
  const double cell = 2.0 / n;
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j < n; ++j)
      for (u32 i = 0; i < n; ++i) {
        const double u = cell * (i + 0.5) - 1, w = cell * (j + 0.5) - 1;
        const double solid = cell * cell / std::pow(1 + u * u + w * w, 1.5);
        const double quarter = radius_ * radius_ * solid / 4;
        for (u32 c = 0; c < 4; ++c) areas_[vertex(face, i + (c & 1), j + (c >> 1))] += quarter;
      }
}

double SphereGrid::distance(u32 a, u32 b) const {
  return 2 * radius_ * std::asin(std::min(1.0, chord(directions_[a], directions_[b]) / 2));
}

double SphereGrid::sample(std::span<const double> values, Direction d) const {
  const double ax = std::abs(d[0]), ay = std::abs(d[1]), az = std::abs(d[2]);
  u32 axis = ay > ax ? 1 : 0;
  if (az > (axis ? ay : ax)) axis = 2;
  const double major = std::abs(d[axis]);
  check(major > 0, "invalid direction");
  const u32 face = 2 * axis + (d[axis] < 0);
  const double x = std::clamp((d[(axis + 1) % 3] / major + 1) * 0.5 * n_, 0.0, double(n_));
  const double y = std::clamp((d[(axis + 2) % 3] / major + 1) * 0.5 * n_, 0.0, double(n_));
  const u32 i = std::min(u32(x), n_ - 1), j = std::min(u32(y), n_ - 1);
  const double fx = x - i, fy = y - j;
  const auto at = [&](u32 a, u32 b) { return values[vertex(face, a, b)]; };
  return (at(i, j) * (1 - fx) + at(i + 1, j) * fx) * (1 - fy) + (at(i, j + 1) * (1 - fx) + at(i + 1, j + 1) * fx) * fy;
}

Terrain synthetic(const SphereGrid& grid, const Params& params) {
  Terrain t;
  t.elevation.resize(grid.size());
  t.uplift.resize(grid.size());
  parallelFor((grid.size() + 4095) / 4096, [&](size_t chunk) {
    const u32 end = std::min<u32>(grid.size(), u32(chunk + 1) * 4096);
    for (u32 v = u32(chunk) * 4096; v < end; ++v) {
      const auto& d = grid.direction(v);
      // Continents a little more than half the surface, with shelves.
      const double continent = fbm(d, 1.6, 5, params.seed);
      t.elevation[v] = params.relief * (1.8 * continent - 0.12) + 15 * fbm(d, 24, 3, params.seed + 7);
      // Uplift along ridged belts, strongest well inland.
      const double belt = 1 - std::abs(fbm(d, 3.2, 4, params.seed + 13));
      t.uplift[v] = params.uplift * belt * belt * belt * smoothstep(0.0, 0.25, continent);
    }
  });
  return t;
}

Drainage drain(const SphereGrid& grid, const std::vector<double>& h, double seaLevel) {
  const u32 n = grid.size();
  Drainage d;
  d.water.assign(n, std::numeric_limits<double>::infinity());
  d.receiver.resize(n);

  // Priority-Flood+epsilon from the coast inwards. A vertex below its
  // flood level is under a lake; nextafter keeps the filled surface
  // strictly descending, so every land vertex has a lower neighbour.
  using Item = std::pair<double, u32>;
  std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
  std::vector<u8> closed(n, 0);
  for (u32 v = 0; v < n; ++v)
    if (h[v] <= seaLevel) {
      d.water[v] = seaLevel;
      closed[v] = 1;
      open.emplace(seaLevel, v);
    }
  if (open.empty()) {
    // No ocean: the lowest vertex is the only outlet.
    const u32 low = u32(std::min_element(h.begin(), h.end()) - h.begin());
    d.water[low] = h[low];
    closed[low] = 1;
    open.emplace(h[low], low);
  }
  while (!open.empty()) {
    const auto [level, v] = open.top();
    open.pop();
    for (const u32 w : grid.neighbours(v)) {
      if (closed[w]) continue;
      closed[w] = 1;
      d.water[w] = std::max(h[w], std::nextafter(level, std::numeric_limits<double>::infinity()));
      open.emplace(d.water[w], w);
    }
  }

  // Steepest descent on the water surface. Ties go to the lower index.
  parallelFor((n + 4095) / 4096, [&](size_t chunk) {
    const u32 end = std::min<u32>(n, u32(chunk + 1) * 4096);
    for (u32 v = u32(chunk) * 4096; v < end; ++v) {
      u32 best = v;
      double steepest = 0;
      if (h[v] > seaLevel) {
        const auto nb = grid.neighbours(v);
        const auto dist = grid.spacing(v);
        for (size_t k = 0; k < nb.size(); ++k) {
          if (d.water[nb[k]] >= d.water[v]) continue;
          const double slope = (d.water[v] - d.water[nb[k]]) / dist[k];
          if (slope > steepest) {
            steepest = slope;
            best = nb[k];
          }
        }
      }
      d.receiver[v] = best;
    }
  });
  // The flood guarantees a lower neighbour, except for the outlet itself.

  // Donors, then a depth-first order from each outlet, so every basin is
  // one contiguous run of the stack with its outlet first.
  std::vector<u32> count(n + 1, 0);
  for (u32 v = 0; v < n; ++v)
    if (d.receiver[v] != v) ++count[d.receiver[v] + 1];
  for (u32 v = 0; v < n; ++v) count[v + 1] += count[v];
  std::vector<u32> donors(count[n]);
  {
    std::vector<u32> fill(count.begin(), count.end() - 1);
    for (u32 v = 0; v < n; ++v)
      if (d.receiver[v] != v) donors[fill[d.receiver[v]]++] = v;
  }
  d.stack.reserve(n);
  std::vector<u32> todo;
  for (u32 root = 0; root < n; ++root) {
    if (d.receiver[root] != root) continue;
    todo.push_back(root);
    while (!todo.empty()) {
      const u32 v = todo.back();
      todo.pop_back();
      d.stack.push_back(v);
      for (u32 k = count[v + 1]; k-- > count[v];) todo.push_back(donors[k]);
    }
  }
  check(d.stack.size() == n, "drainage graph has a cycle");

  d.area.resize(n);
  for (u32 v = 0; v < n; ++v) d.area[v] = grid.area(v);
  const auto runs = chunks(d.stack, d.receiver);
  parallelFor(runs.size(), [&](size_t r) {
    for (size_t i = runs[r].second; i-- > runs[r].first;) {
      const u32 v = d.stack[i];
      if (d.receiver[v] != v) d.area[d.receiver[v]] += d.area[v];
    }
  });
  return d;
}

// Backward Euler for dh/dt = D ∇²h on land, with the sea as a fixed
// boundary. Weights 1/(2d²) over the 8 quad neighbours reproduce the
// Laplacian of any quadratic on a square grid, including the cross term.
// Jacobi iterations keep it parallel and deterministic; a few suffice
// because the step only needs to damp the shortest wavelengths.
static void diffuse(const SphereGrid& grid, std::vector<double>& h, double c, double sea) {
  const u32 n = grid.size();
  const std::vector<double> old = h;
  std::vector<double> next(n);
  for (int iteration = 0; iteration < 8; ++iteration) {
    parallelFor((n + 4095) / 4096, [&](size_t chunk) {
      const u32 end = std::min<u32>(n, u32(chunk + 1) * 4096);
      for (u32 v = u32(chunk) * 4096; v < end; ++v) {
        if (old[v] <= sea) {
          next[v] = old[v];
          continue;
        }
        const auto nb = grid.neighbours(v);
        const auto dist = grid.spacing(v);
        double sum = 0, weight = 0;
        for (size_t k = 0; k < nb.size(); ++k) {
          const double w = c / (2 * dist[k] * dist[k]);
          sum += w * h[nb[k]];
          weight += w;
        }
        next[v] = (old[v] + sum) / (1 + weight);
      }
    });
    h.swap(next);
  }
}

// Landslides: lower each land vertex to at most `slope` above its lowest
// neighbour path. Violations move one vertex per pass, and a step creates
// only small ones, so a few parallel passes keep every slope near the limit.
static void collapse(const SphereGrid& grid, std::vector<double>& h, double slope, double sea) {
  const u32 n = grid.size();
  std::vector<double> next(n);
  for (int pass = 0; pass < 4; ++pass) {
    parallelFor((n + 4095) / 4096, [&](size_t chunk) {
      const u32 end = std::min<u32>(n, u32(chunk + 1) * 4096);
      for (u32 v = u32(chunk) * 4096; v < end; ++v) {
        double limit = h[v];
        if (h[v] > sea) {
          const auto nb = grid.neighbours(v);
          const auto dist = grid.spacing(v);
          for (size_t k = 0; k < nb.size(); ++k) limit = std::min(limit, h[nb[k]] + slope * dist[k]);
        }
        next[v] = std::max(limit, std::min(h[v], sea));
      }
    });
    h.swap(next);
  }
}

Result erode(const SphereGrid& grid, Terrain terrain, const Params& params, const std::function<void(u32)>& progress) {
  check(terrain.elevation.size() == grid.size() && terrain.uplift.size() == grid.size(), "terrain size mismatch");
  check(params.dt > 0 && params.k >= 0 && params.m > 0, "invalid parameters");
  auto& h = terrain.elevation;
  const double sea = params.seaLevel;
  for (u32 step = 0; step < params.steps; ++step) {
    for (u32 v = 0; v < grid.size(); ++v) h[v] += terrain.uplift[v] * params.dt;
    const auto d = drain(grid, h, sea);
    // Downstream first, so each receiver already holds its new height.
    // Lakes and the sea do not incise; a river ends at their surface.
    const auto runs = chunks(d.stack, d.receiver);
    parallelFor(runs.size(), [&](size_t r) {
      for (size_t i = runs[r].first; i < runs[r].second; ++i) {
        const u32 v = d.stack[i];
        const u32 to = d.receiver[v];
        if (to == v || d.lake(v, h, sea)) continue;
        const bool wet = h[to] <= sea || d.water[to] > h[to];
        const double base = wet ? d.water[to] : h[to];
        if (h[v] <= base) continue;
        const double a = d.area[v];
        const double ramp = params.channelArea > 0 ? a * a / (a * a + params.channelArea * params.channelArea) : 1;
        const double f = ramp * params.k * params.dt * std::pow(a, params.m) / grid.distance(v, to);
        h[v] = (h[v] + f * base) / (1 + f);
      }
    });
    // Creep after failure rounds the creases a slope limit leaves.
    if (params.criticalSlope > 0) collapse(grid, h, params.criticalSlope, sea);
    if (params.diffusion > 0) diffuse(grid, h, params.diffusion * params.dt, sea);
    if (progress) progress(step + 1);
  }
  Result result;
  result.drainage = drain(grid, h, sea);
  result.elevation = std::move(h);
  return result;
}

namespace {
constexpr u32 kMagic = 0x5245464c; // LFER
constexpr u32 kVersion = 1;
} // namespace

void saveCheckpoint(const std::string& path, const SphereGrid& grid, const Params& params, const Result& result) {
  page::Writer raw;
  const u32 n = grid.size();
  for (double x : result.elevation) raw.put(float(x));
  for (double x : result.drainage.water) raw.put(float(x));
  for (double x : result.drainage.area) raw.put(float(x));
  raw.put(result.drainage.receiver.data(), size_t(n) * sizeof(u32));
  std::vector<u8> packed(ZSTD_compressBound(raw.bytes.size()));
  const size_t size = ZSTD_compress(packed.data(), packed.size(), raw.bytes.data(), raw.bytes.size(), 3);
  check(!ZSTD_isError(size), "compression failed");
  packed.resize(size);
  page::Writer w;
  w.put(kMagic);
  w.put(kVersion);
  w.put(grid.intervals());
  w.put(grid.radius());
  w.put(params.seed);
  w.put(params.steps);
  w.put(params.dt);
  w.put(params.k);
  w.put(params.m);
  w.put(params.uplift);
  w.put(params.seaLevel);
  w.put(params.relief);
  w.put(params.channelArea);
  w.put(params.diffusion);
  w.put(params.criticalSlope);
  w.put(n);
  w.put(u64(raw.bytes.size()));
  w.put(u64(packed.size()));
  w.put(packed.data(), packed.size());
  w.put(u64(XXH3_64bits(w.bytes.data(), w.bytes.size())));
  // Write beside the target and rename, like every other asset.
  const std::string temp = path + ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(w.bytes.data()), std::streamsize(w.bytes.size()));
    check(bool(out), "cannot write checkpoint");
  }
  check(std::rename(temp.c_str(), path.c_str()) == 0, "cannot publish checkpoint");
}

Checkpoint loadCheckpoint(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  check(bool(in), "cannot open checkpoint");
  const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
  check(bytes.size() > 8, "truncated checkpoint");
  u64 stored;
  std::memcpy(&stored, bytes.data() + bytes.size() - 8, 8);
  check(stored == XXH3_64bits(bytes.data(), bytes.size() - 8), "checkpoint checksum mismatch");
  page::Reader r{bytes.data(), bytes.data() + bytes.size() - 8};
  check(r.get<u32>() == kMagic && r.get<u32>() == kVersion, "unsupported checkpoint");
  Checkpoint c;
  c.intervals = r.get<u32>();
  c.radius = r.get<double>();
  c.params.seed = r.get<u64>();
  c.params.steps = r.get<u32>();
  c.params.dt = r.get<double>();
  c.params.k = r.get<double>();
  c.params.m = r.get<double>();
  c.params.uplift = r.get<double>();
  c.params.seaLevel = r.get<double>();
  c.params.relief = r.get<double>();
  c.params.channelArea = r.get<double>();
  c.params.diffusion = r.get<double>();
  c.params.criticalSlope = r.get<double>();
  const u32 n = r.get<u32>();
  const u64 rawBytes = r.get<u64>(), packedBytes = r.get<u64>();
  check(rawBytes == u64(n) * 16 && packedBytes == u64(r.end - r.p), "invalid checkpoint sizes");
  std::vector<u8> raw(rawBytes);
  check(ZSTD_decompress(raw.data(), raw.size(), r.p, packedBytes) == rawBytes, "checkpoint decompression failed");
  page::Reader body{raw.data(), raw.data() + raw.size()};
  const auto floats = [&](std::vector<float>& out) {
    out.resize(n);
    body.get(out.data(), size_t(n) * sizeof(float));
  };
  floats(c.elevation);
  floats(c.water);
  floats(c.area);
  c.receiver.resize(n);
  body.get(c.receiver.data(), size_t(n) * sizeof(u32));
  return c;
}

} // namespace cms::erosion
