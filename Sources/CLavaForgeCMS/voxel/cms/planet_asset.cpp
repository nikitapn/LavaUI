#include "voxel/cms/planet_asset.hpp"
#include "page_io.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ext/stdio_filebuf.h>
#include <fstream>
#include <limits>
#include <list>
#include <mutex>
#include <unordered_map>
#include <unistd.h>
#include <vector>
#include <xxhash.h>

namespace cms {
namespace {
constexpr u32 N = PlanetAsset::cells, side = N + 1;
constexpr u32 magic = 0x4e50464c; // LFPN
constexpr u32 version = 1;
constexpr size_t headerSize = 56, entrySize = 44, flowEntrySize = 20;
// The ID covers the header up to the ID itself, then every decoded tile.
constexpr size_t identityBytes = 32;
using Tile = std::array<float, side * side>;
using FlowTile = std::array<PlanetAsset::FlowSample, side * side>;
static_assert(sizeof(PlanetAsset::FlowSample) == 4 && sizeof(FlowTile) == PlanetAsset::tileBytes);

// A tile range beside the elevation: where its payload is and its hash.
struct FlowEntry {
  u64 offset;
  u32 bytes;
  u64 hash;
};

struct Entry {
  u64 offset;
  u32 bytes;
  u64 hash;
  float lo, hi;
  double slope, error;
};

void check(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(std::string("planet: ") + why);
}

u32 start(u32 level) { return 2 * ((1u << (2 * level)) - 1); }
u32 indexOf(u32 level, u32 face, u32 x, u32 y) {
  return start(level) + (((face << level) + y) << level) + x;
}

double interpolate(const Tile& tile, double x, double y, u32 step = 1) {
  const u32 i = std::min(u32(x) / step * step, N - step);
  const u32 j = std::min(u32(y) / step * step, N - step);
  const auto row = [&](u32 line) {
    const auto* p = tile.data() + line * side + i;
    return std::lerp(double(*p), double(p[step]), (x - i) / step);
  };
  return std::lerp(row(j), row(j + step), (y - j) / step);
}

// Difference of two bilinear patches is bilinear on each fine cell, so
// its maximum absolute value occurs at one of the four corners.
double measure(const Tile& tile, u32 level, Entry& entry) {
  double du = 0, dv = 0, delta = 0;
  entry.lo = entry.hi = tile[0];
  for (u32 y = 0; y <= N; ++y) for (u32 x = 0; x <= N; ++x) {
    const u32 i = y * side + x;
    const float h = tile[i];
    entry.lo = std::min(entry.lo, h);
    entry.hi = std::max(entry.hi, h);
    if (x) du = std::max(du, std::abs(double(h) - tile[i - 1]));
    if (y) dv = std::max(dv, std::abs(double(h) - tile[i - side]));
    if (level && ((x | y) & 1))
      delta = std::max(delta, std::abs(h - interpolate(tile, x, y, 2)));
  }
  entry.slope = std::hypot(du, dv) * double(N << level) / 2;
  return delta;
}

struct Location {
  u32 face;
  double u, v, radius;
};

Location locate(const vec3& p) {
  const double a[3] = {p.x, p.y, p.z};
  u32 axis = std::abs(a[1]) > std::abs(a[0]) ? 1 : 0;
  if (std::abs(a[2]) > std::abs(a[axis])) axis = 2;
  const double m = std::abs(a[axis]);
  if (!m) return {};
  return {2 * axis + (a[axis] < 0), a[(axis + 1) % 3] / m, a[(axis + 2) % 3] / m,
          std::sqrt(a[0]*a[0] + a[1]*a[1] + a[2]*a[2])};
}

// Corners decoded to quantities that interpolate linearly: the direction
// vector, log area and deposit.
PlanetAsset::Flow interpolateFlow(const FlowTile& tile, double x, double y) {
  const u32 i = std::min(u32(x), N - 1), j = std::min(u32(y), N - 1);
  const double fx = x - i, fy = y - j;
  double u = 0, v = 0, logArea = 0, deposit = 0;
  for (u32 k = 0; k < 4; ++k) {
    const double w = (k & 1 ? fx : 1 - fx) * (k & 2 ? fy : 1 - fy);
    const auto& s = tile[(j + (k >> 1)) * side + i + (k & 1)];
    u += w * (s.u / 127.0);
    v += w * (s.v / 127.0);
    logArea += w * s.area;
    deposit += w * s.decode().deposit;
  }
  const double slope = std::hypot(u, v);
  return {float(slope > 0 ? u / slope : 0), float(slope > 0 ? v / slope : 0),
          logArea > 0 ? float(std::exp2(logArea / 6)) : 0.0f, float(deposit), float(slope)};
}

} // namespace

PlanetAsset::FlowSample PlanetAsset::FlowSample::encode(const Flow& f) {
  const auto snorm = [](double x) { return i8(std::lround(std::clamp(x, -1.0, 1.0) * 127)); };
  FlowSample s;
  const double length = std::hypot(double(f.u), double(f.v));
  const double slope = std::clamp(double(f.slope), 0.0, 1.0);
  if (length > 0) {
    s.u = snorm(f.u / length * slope);
    s.v = snorm(f.v / length * slope);
  }
  s.area = f.area >= 1 ? u8(std::min<long>(255, std::lround(std::log2(double(f.area)) * 6))) : 0;
  const double d = std::min(1.0, std::abs(double(f.deposit)) / 16);
  s.deposit = snorm(std::copysign(std::sqrt(d), double(f.deposit)));
  return s;
}

PlanetAsset::Flow PlanetAsset::FlowSample::decode() const {
  const double d = deposit / 127.0, x = u / 127.0, y = v / 127.0, slope = std::hypot(x, y);
  return {float(slope > 0 ? x / slope : 0), float(slope > 0 ? y / slope : 0),
          area ? float(std::exp2(area / 6.0)) : 0.0f, float(std::copysign(16 * d * d, d)), float(slope)};
}

PlanetAsset::Direction PlanetAsset::direction(u32 face, double u, double v) {
  check(face < 6 && std::abs(u) <= 1 && std::abs(v) <= 1, "invalid cube coordinates");
  Direction d;
  d[face / 2] = face % 2 ? -1 : 1;
  d[(face / 2 + 1) % 3] = u;
  d[(face / 2 + 2) % 3] = v;
  const double length = std::sqrt(d[0]*d[0] + d[1]*d[1] + d[2]*d[2]);
  for (double& x : d) x /= length;
  return d;
}

double PlanetAsset::synthetic(Direction d) {
  const auto [x, y, z] = d;
  // A sinuous valley cuts the +X/+Z seam. Evaluate on the sphere so
  // neighbouring faces get identical heights without stitching.
  const double valley = y - 0.08 * std::sin(7 * (x - z));
  const double ridge = std::sin(6*x + 3*z) + 0.4 * std::sin(12*y - 4*z);
  return 160 * std::sin(4*y + x) + 320 * std::exp(-3*ridge*ridge)
       - 130 * std::exp(-600*valley*valley) + 12 * std::sin(73*x + 19*y) * std::cos(47*z);
}

ContentId PlanetAsset::bake(const std::string& path, double radius, u32 level, const Height& height,
                            const Channels& channels) {
  check(level <= maxLevel && std::isfinite(radius) && radius > 0 && height, "invalid bake parameters");
  std::string temp = path + ".XXXXXX";
  const int fd = mkstemp(temp.data());
  check(fd >= 0, "cannot create temporary asset");
  try {
    __gnu_cxx::stdio_filebuf<char> buffer(fd, std::ios::out | std::ios::binary);
    std::ostream out(&buffer);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    std::vector<Entry> entries(start(level + 1));
    std::vector<FlowEntry> flowEntries(channels ? entries.size() : 0);
    std::vector<double> delta(entries.size());
    u64 offset = headerSize + entrySize * entries.size() + flowEntrySize * flowEntries.size();
    out.seekp(offset);
    page::Writer meta;
    meta.put(magic);
    meta.put(version);
    meta.put(N);
    meta.put(level);
    meta.put(radius);
    meta.put(u32(channels ? 1 : 0));
    meta.put(u32(0));
    std::unique_ptr<XXH3_state_t, decltype(&XXH3_freeState)> state(XXH3_createState(), XXH3_freeState);
    check(state && XXH3_128bits_reset(state.get()) == XXH_OK, "cannot initialise hash");
    check(meta.bytes.size() == identityBytes, "header layout");
    XXH3_128bits_update(state.get(), meta.bytes.data(), meta.bytes.size());
    std::vector<u8> scratch;
    Tile tile;
    for (u32 l = 0; l <= level; ++l) {
      const u32 n = 1u << l;
      for (u32 face = 0; face < 6; ++face) for (u32 y = 0; y < n; ++y) for (u32 x = 0; x < n; ++x) {
        const u32 key = indexOf(l, face, x, y);
        auto& e = entries[key];
        for (u32 j = 0; j <= N; ++j) for (u32 i = 0; i <= N; ++i) {
          const double u = 2.0 * (x*N + i) / (n*N) - 1;
          const double v = 2.0 * (y*N + j) / (n*N) - 1;
          const float h = float(height(direction(face, u, v)));
          check(std::isfinite(h) && h > -radius, "invalid elevation");
          tile[j*side + i] = h;
        }
        delta[key] = measure(tile, l, e);
        XXH3_128bits_update(state.get(), tile.data(), tileBytes);
        auto payload = page::encode({reinterpret_cast<const u8*>(tile.data()), tileBytes}, scratch);
        e.offset = offset;
        e.bytes = u32(payload.size());
        e.hash = XXH3_64bits(payload.data(), payload.size());
        out.write(reinterpret_cast<const char*>(payload.data()), e.bytes);
        offset += e.bytes;
      }
    }
    // Channels follow every elevation tile, in the same order.
    FlowTile flow;
    for (u32 l = 0; channels && l <= level; ++l) {
      const u32 n = 1u << l;
      for (u32 face = 0; face < 6; ++face) for (u32 y = 0; y < n; ++y) for (u32 x = 0; x < n; ++x) {
        for (u32 j = 0; j <= N; ++j) for (u32 i = 0; i <= N; ++i)
          flow[j*side + i] = FlowSample::encode(channels(face, l, x*N + i, y*N + j));
        XXH3_128bits_update(state.get(), flow.data(), tileBytes);
        auto payload = page::encode({reinterpret_cast<const u8*>(flow.data()), tileBytes}, scratch);
        auto& e = flowEntries[indexOf(l, face, x, y)];
        e = {offset, u32(payload.size()), XXH3_64bits(payload.data(), payload.size())};
        out.write(reinterpret_cast<const char*>(payload.data()), e.bytes);
        offset += e.bytes;
      }
    }
    // Propagate subtree bounds and accumulate a conservative error to the
    // finest representation, including detail between coarse samples.
    for (u32 l = level; l > 0; --l) {
      const u32 n = 1u << l;
      for (u32 face = 0; face < 6; ++face) for (u32 y = 0; y < n; ++y) for (u32 x = 0; x < n; ++x) {
        const u32 key = indexOf(l, face, x, y);
        const auto& e = entries[key];
        auto& parent = entries[indexOf(l - 1, face, x / 2, y / 2)];
        parent.lo = std::min(parent.lo, e.lo);
        parent.hi = std::max(parent.hi, e.hi);
        parent.slope = std::max(parent.slope, e.slope);
        parent.error = std::max(parent.error, e.error + delta[key]);
      }
    }
    XXH128_canonical_t id;
    XXH128_canonicalFromHash(&id, XXH3_128bits_digest(state.get()));
    meta.put(id.digest, sizeof(id.digest));
    meta.put(u64(0));
    for (const auto& e : entries) {
      meta.put(e.offset);
      meta.put(e.bytes);
      meta.put(e.hash);
      meta.put(e.lo);
      meta.put(e.hi);
      meta.put(e.slope);
      meta.put(e.error);
    }
    for (const auto& e : flowEntries) {
      meta.put(e.offset);
      meta.put(e.bytes);
      meta.put(e.hash);
    }
    const u64 checksum = XXH3_64bits(meta.bytes.data(), meta.bytes.size());
    std::memcpy(meta.bytes.data() + headerSize - 8, &checksum, 8);
    out.seekp(0);
    out.write(reinterpret_cast<const char*>(meta.bytes.data()), meta.bytes.size());
    check(buffer.close(), "cannot close planet");
    check(std::rename(temp.c_str(), path.c_str()) == 0, "cannot publish planet");
    return std::to_array(id.digest);
  } catch (...) {
    std::remove(temp.c_str());
    throw;
  }
}

struct PlanetAsset::Store : std::enable_shared_from_this<PlanetAsset::Store> {
  page::File file;
  ContentId id;
  double radius, inner, outer, bound;
  u32 last;
  std::vector<Entry> entries;
  std::vector<FlowEntry> flowEntries; // empty without channels
  std::array<double, maxLevel + 1> errors{};
  std::array<std::shared_ptr<const Tile>, 6> roots;
  // Tile reads never hold the cache lock, so mesh workers that miss
  // different tiles read them concurrently.
  std::shared_ptr<page::Cache<Tile>> cache = std::make_shared<page::Cache<Tile>>();
  std::shared_ptr<page::Cache<FlowTile>> flowCache = std::make_shared<page::Cache<FlowTile>>();
  inline static std::atomic<u64> nextSerial{1};
  const u64 serial = nextSerial++;

  Store(const std::string& path, size_t budget) : file(open(path)) {
    const auto size = fileSize(path);
    check(size >= std::streamoff(headerSize), "truncated header");
    std::vector<u8> meta(headerSize);
    file.read(0, meta.data(), meta.size());
    page::Reader h{meta.data(), meta.data() + headerSize};
    check(h.get<u32>() == magic && h.get<u32>() == version && h.get<u32>() == N, "unsupported format");
    last = h.get<u32>();
    radius = h.get<double>();
    const u32 layers = h.get<u32>();
    check(h.get<u32>() == 0 && layers <= 1, "unsupported channels");
    check(last <= maxLevel && std::isfinite(radius) && radius > 0, "invalid domain");
    id = h.get<ContentId>();
    const auto checksum = h.get<u64>();
    const auto count = start(last + 1);
    const u32 flowCount = layers ? count : 0;
    u64 next = headerSize + entrySize * count + flowEntrySize * flowCount;
    check(next <= u64(size), "truncated directory");
    meta.resize(next);
    std::memset(meta.data() + headerSize - 8, 0, 8);
    file.read(headerSize, meta.data() + headerSize, next - headerSize);
    check(XXH3_64bits(meta.data(), meta.size()) == checksum, "directory checksum mismatch");
    page::Reader r{meta.data() + headerSize, meta.data() + meta.size()};
    entries.reserve(count);
    inner = std::numeric_limits<double>::max();
    outer = 0;
    double slope = 0;
    for (u32 l = 0; l <= last; ++l) {
      while (entries.size() < start(l + 1)) {
        Entry e{r.get<u64>(), r.get<u32>(), r.get<u64>(), r.get<float>(), r.get<float>(),
                r.get<double>(), r.get<double>()};
        check(e.offset == next && e.bytes && e.bytes <= tileBytes, "invalid payload range");
        check(std::isfinite(e.lo) && std::isfinite(e.hi) && e.lo <= e.hi && radius + e.lo > 0 &&
              e.error >= 0 && std::isfinite(e.error) && (l != last || e.error == 0) &&
              e.slope >= 0 && std::isfinite(e.slope), "invalid elevation bounds");
        inner = std::min(inner, radius + e.lo);
        outer = std::max(outer, radius + e.hi);
        slope = std::max(slope, e.slope);
        errors[l] = std::max(errors[l], e.error);
        entries.push_back(e);
        next += e.bytes;
      }
    }
    flowEntries.reserve(flowCount);
    for (u32 k = 0; k < flowCount; ++k) {
      FlowEntry e{r.get<u64>(), r.get<u32>(), r.get<u64>()};
      check(e.offset == next && e.bytes && e.bytes <= tileBytes, "invalid channel range");
      flowEntries.push_back(e);
      next += e.bytes;
    }
    check(next == u64(size), "invalid file size");
    // Cube projection has Jacobian norm <= 3 / |p|. Fade displacement
    // inside the inscribed sphere to remove its singularity at the centre.
    bound = 1 + (outer - inner + 3 * slope) / inner;
    check(std::isfinite(bound), "invalid slope");
    const size_t capacity = budget / tileBytes > 6 ? budget / tileBytes - 6 : 0;
    cache->setBudget(capacity * tileBytes);
    // Channels serve materials and surface detail near the camera; a
    // quarter of the elevation budget covers that view.
    flowCache->setBudget(budget / 4);
    for (u32 face = 0; face < 6; ++face) roots[face] = read(face);
  }

  static page::File open(const std::string& path) try {
    return page::File(path);
  } catch (const std::runtime_error&) {
    throw std::runtime_error("planet: cannot open file");
  }
  static std::streamoff fileSize(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    check(bool(in), "cannot open file");
    return in.tellg();
  }

  mutable std::atomic<u64> diskReads{0};
  std::shared_ptr<const Tile> read(u32 key) const try {
    const auto& e = entries[key];
    auto bytes = page::read(file, e.offset, e.bytes, tileBytes, [&](const auto& payload) {
      return XXH3_64bits(payload.data(), payload.size()) == e.hash;
    });
    auto tile = std::make_shared<Tile>();
    std::memcpy(tile->data(), bytes.data(), tileBytes);
    ++diskReads;
    return tile;
  } catch (const std::runtime_error& e) {
    throw ReadError("planet tile " + std::to_string(key) + ": " + e.what());
  }

  mutable std::atomic<u64> flowReads{0};
  std::shared_ptr<const FlowTile> readFlow(u32 key) const try {
    const auto& e = flowEntries[key];
    auto bytes = page::read(file, e.offset, e.bytes, tileBytes, [&](const auto& payload) {
      return XXH3_64bits(payload.data(), payload.size()) == e.hash;
    });
    auto tile = std::make_shared<FlowTile>();
    std::memcpy(tile->data(), bytes.data(), tileBytes);
    ++flowReads;
    return tile;
  } catch (const std::runtime_error& e) {
    throw ReadError("planet channel tile " + std::to_string(key) + ": " + e.what());
  }

  Flow flow(const Location& loc, u32 level) {
    const u32 n = 1u << level;
    const double x = (loc.u + 1) * (0.5 * n), y = (loc.v + 1) * (0.5 * n);
    const u32 i = std::min(u32(x), n - 1), j = std::min(u32(y), n - 1);
    const u32 key = indexOf(level, loc.face, i, j);
    const auto tile = flowCache->get(key, [self = shared_from_this(), key] {
      return std::pair{self->readFlow(key), tileBytes};
    });
    return interpolateFlow(*tile, (x - i) * N, (y - j) * N);
  }

  // Flow at a point in space, its direction as a tangent vector. The
  // lattice axes of the face are the cube axes after U and V, projected
  // onto the tangent plane, which is what the stored components follow.
  TerrainFlow terrainFlow(const vec3& p, float tolerance) {
    const auto loc = locate(p);
    if (!loc.radius) return {};
    u32 level = last;
    if (tolerance >= 0) {
      level = 0;
      while (level < last && errors[level] > tolerance) ++level;
    }
    const auto f = flow(loc, level);
    TerrainFlow out;
    out.slope = f.slope;
    out.area = f.area;
    out.deposit = f.deposit;
    out.densityPerHeight = float(1 / bound);
    if (f.slope <= 0) return out;
    const u32 axis = loc.face / 2;
    const vec3 n = p / float(loc.radius);
    vec3 eu(0, 0, 0), ev(0, 0, 0);
    eu[(axis + 1) % 3] = 1;
    ev[(axis + 2) % 3] = 1;
    eu = hlslpp::normalize(eu - n * hlslpp::dot(n, eu));
    ev = hlslpp::normalize(ev - n * hlslpp::dot(n, ev));
    const vec3 d = eu * f.u + ev * f.v;
    const float length = float(hlslpp::length(d));
    if (length > 0) out.direction = d / length;
    return out;
  }

  page::Cache<Tile>::Load loader(u32 key) const {
    return [self = shared_from_this(), key] { return std::pair{self->read(key), tileBytes}; };
  }

  std::shared_ptr<const Tile> lookup(u32 key, u32 level) {
    // Most probes in a brick hit the same tile. Weak references avoid
    // prolonging residency across eviction or a reload at the same path.
    struct Hint { u64 serial; u32 key; std::weak_ptr<const Tile> data; };
    thread_local Hint hints[maxLevel + 1]{};
    auto& hint = hints[level];
    if (hint.serial == serial && hint.key == key)
      if (auto tile = hint.data.lock()) return tile;
    auto tile = cache->get(key, loader(key));
    hint = {serial, key, tile};
    return tile;
  }

  void prefetch(const vec3& eye, double focal, double pixelError, double cell, size_t budget) const {
    struct Want { double dist; u32 key; };
    std::vector<Want> wants;
    const auto visit = [&](auto&& self, u32 level, u32 face, u32 i, u32 j) -> void {
      const double n = double(1u << level);
      const auto dir = direction(face, (i + 0.5) / n * 2 - 1, (j + 0.5) / n * 2 - 1);
      const vec3 p(float(dir[0] * radius), float(dir[1] * radius), float(dir[2] * radius));
      // A tile spans at most about 2r/n of arc; take the closest it can get.
      const double dist = std::max(0.0, double(hlslpp::length(eye - p)) - 1.5 * radius / n);
      const double h = std::max(cell, pixelError * dist / focal);
      u32 need = 0;
      while (need < last && errors[need] > h / 32) ++need;
      if (level < need) {
        for (u32 k = 0; k < 4; ++k) self(self, level + 1, face, 2 * i + (k & 1), 2 * j + (k >> 1));
      } else if (level) {
        wants.push_back({dist, indexOf(level, face, i, j)});
      }
    };
    for (u32 face = 0; face < 6; ++face) visit(visit, 0, face, 0, 0);
    std::stable_sort(wants.begin(), wants.end(), [](const Want& a, const Want& b) { return a.dist < b.dist; });
    std::vector<page::Cache<Tile>::Request> requests;
    requests.reserve(wants.size());
    for (const auto& w : wants) requests.push_back({w.key, entries[w.key].bytes, loader(w.key)});
    cache->prefetch(std::move(requests), budget);
  }

  double elevation(const Location& loc, u32 level, double& error) {
    const u32 n = 1u << level;
    const double x = (loc.u + 1) * (0.5 * n), y = (loc.v + 1) * (0.5 * n);
    const u32 i = std::min(u32(x), n - 1), j = std::min(u32(y), n - 1);
    const u32 key = indexOf(level, loc.face, i, j);
    error = entries[key].error;
    if (!level) return interpolate(*roots[loc.face], x*N, y*N);
    return interpolate(*lookup(key, level), (x-i)*N, (y-j)*N);
  }

  double density(const vec3& p, double tolerance) {
    const auto loc = locate(p);
    const double scale = std::min(1.0, loc.radius / inner);
    const bool resolve = tolerance < 0;
    // A single level for all probes on an edge keeps interpolation
    // continuous across tile and face boundaries, including the normal.
    u32 level = 0;
    if (!resolve) while (level < last && errors[level] > tolerance) ++level;
    for (;;) {
      double error;
      const double height = elevation(loc, level, error);
      const double d = loc.radius - inner - (radius + height - inner) * scale;
      if (!resolve || !error) return d / bound;
      // Subtract the uncertainty from the step. Near a possible surface
      // refine rather than rounding a sign differently at another LOD.
      if (std::abs(d) > 2 * error) return (d - std::copysign(error, d)) / bound;
      ++level;
    }
  }
};

PlanetAsset::PlanetAsset(const std::string& path, size_t budget)
    : store_(std::make_shared<Store>(path, budget)) {}

double PlanetAsset::radius() const { return store_->radius; }

TerrainSource PlanetAsset::source() const {
  TerrainSource source{store_->id, store_->radius,
                       [s = store_](const vec3& p) { return s->density(p, -1); }, {},
                       [s = store_](const vec3& p, float error) { return s->density(p, error); }};
  if (hasChannels()) source.flow = [s = store_](const vec3& p, float tolerance) { return s->terrainFlow(p, tolerance); };
  return source;
}

double PlanetAsset::outerRadius() const { return store_->outer; }
u32 PlanetAsset::levels() const { return store_->last + 1; }

double PlanetAsset::elevation(u32 face, double u, double v, u32 level) const {
  check(face < 6 && std::abs(u) <= 1 && std::abs(v) <= 1 && level < levels(), "invalid tile coordinates");
  double error;
  return store_->elevation({face, u, v, 0}, level, error);
}

PlanetAsset::Stats PlanetAsset::stats() const {
  const auto c = store_->cache->stats();
  return {(6 + store_->cache->size()) * tileBytes, 6 * tileBytes, store_->diskReads.load(), c.evictions,
          c.prefetchReads, c.prefetchHits, store_->flowReads.load()};
}

bool PlanetAsset::hasChannels() const { return !store_->flowEntries.empty(); }

PlanetAsset::Flow PlanetAsset::flow(u32 face, double u, double v, u32 level) const {
  check(hasChannels(), "no flow channels");
  check(face < 6 && std::abs(u) <= 1 && std::abs(v) <= 1 && level < levels(), "invalid tile coordinates");
  return store_->flow({face, u, v, 0}, level);
}

std::shared_ptr<const PlanetAsset::FlowTile> PlanetAsset::flowTile(u32 face, u32 level, u32 i, u32 j) const {
  check(hasChannels(), "no flow channels");
  check(face < 6 && level < levels() && i < 1u << level && j < 1u << level, "invalid tile coordinates");
  return store_->readFlow(indexOf(level, face, i, j));
}

void PlanetAsset::prefetch(const vec3& eye, float focalPx, float pixelError, float cellSize, size_t budget) const {
  if (budget && focalPx > 0) store_->prefetch(eye, focalPx, pixelError, cellSize, budget);
}

} // namespace cms
