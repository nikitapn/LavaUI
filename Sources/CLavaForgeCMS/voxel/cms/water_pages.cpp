#include "voxel/cms/water_pages.hpp"
#include "voxel/cms/parallel.hpp"
#include "voxel/cms/snapshot_io.hpp"
#include <xxhash.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <cmath>

namespace cms {
namespace {
using page::Reader;
using page::Writer;
constexpr u64 magic = 0x013752455441574cULL;
constexpr u32 maxPage = 512u << 20;
constexpr u32 meta = 1, brick = 2, basins = 3, pipes = 4;
void require(bool ok) {
  if (!ok)
    throw std::runtime_error("invalid or incomplete water checkpoint");
}
struct Input : Reader {
  explicit Input(const std::vector<u8>& b) : Reader{b.data(), b.data() + b.size()} {}
  u32 count(size_t stride) {
    const u32 n = get<u32>();
    require(n <= size_t(end - p) / stride);
    return n;
  }
  double number() {
    const double v = get<double>();
    require(std::isfinite(v));
    return v;
  }
  void finish() const { require(p == end); }
};

u64 terrainHash(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("missing terrain checkpoint");
  std::unique_ptr<XXH3_state_t, decltype(&XXH3_freeState)> h(XXH3_createState(), XXH3_freeState);
  require(h && XXH3_64bits_reset(h.get()) == XXH_OK);
  char block[65536];
  do {
    in.read(block, sizeof block);
    XXH3_64bits_update(h.get(), block, in.gcount());
  } while (in);
  require(in.eof() && !in.bad());
  return XXH3_64bits_digest(h.get());
}

struct Entry {
  u32 kind;
  WaterPages::Key key;
  u32 raw, stored;
  u64 hash, offset;
};
static_assert(sizeof(Entry) == 40);
std::vector<Entry> index(std::istream& in, u64 end, const std::string* edits) {
  // Fixed footer: magic, terrain digest, directory length and checksum.
  require(end >= 32);
  u64 footer[4];
  page::readAt(in, end - 32, footer, 32);
  require(footer[0] == magic && footer[2] <= end - 32 && footer[2] <= maxPage && footer[2] % 40 == 0);
  const auto start = end - 32 - footer[2];
  std::vector<u8> data(footer[2] + 24);
  page::readAt(in, start, data.data(), data.size());
  require(snapshot::checksum(data) == footer[3]);
  if (edits && terrainHash(*edits) != footer[1])
    throw std::runtime_error("water checkpoint belongs to a different terrain revision");
  std::vector<Entry> entries(footer[2] / 40);
  require(!entries.empty());
  std::memcpy(entries.data(), data.data(), footer[2]);
  for (const auto& e : entries)
    require(e.kind <= WaterPages::kPipeState && e.raw <= maxPage && e.stored && e.stored <= e.raw &&
            e.offset <= start && e.stored <= start - e.offset);
  return entries;
}
struct Fd {
  int fd;
  ~Fd() {
    if (fd >= 0)
      ::close(fd);
  }
};
} // namespace

std::vector<u8> WaterPages::Page::read() const {
  if (!file)
    return bytes;
  std::vector<u8> data(stored);
  file->read(offset, data.data(), stored);
  if (snapshot::checksum(data) != hash)
    throw std::runtime_error("water page checksum mismatch");
  return data;
}

std::vector<u8> WaterPages::Page::decode() const { return page::decode(read(), raw); }

// An unlinked backing file for quiet water that hasn't been saved yet.
// Keep the original flow alive until every page was written successfully.
void WaterPages::park() {
  auto path = (std::filesystem::temp_directory_path() / "forge-water-XXXXXX").string();
  Fd tmp{::mkstemp(path.data())};
  require(tmp.fd >= 0);
  std::shared_ptr<page::File> backing;
  try {
    backing = std::make_shared<page::File>(path);
  } catch (...) {
    ::unlink(path.c_str());
    throw;
  }
  require(::unlink(path.c_str()) == 0);
  u64 cursor = 0;
  for (auto& p : pages) {
    p.offset = cursor;
    p.hash = snapshot::checksum(p.bytes);
    p.stored = u32(p.bytes.size());
    p.file = backing;
    for (size_t pos = 0; pos < p.bytes.size();) {
      auto n = ::write(tmp.fd, p.bytes.data() + pos, p.bytes.size() - pos);
      require(n > 0);
      pos += n;
      cursor += n;
    }
    std::vector<u8>().swap(p.bytes);
  }
}

void WaterPages::add(u32 kind, Key key, const Writer& data) {
  require(!data.bytes.empty() && data.bytes.size() <= maxPage);
  std::vector<u8> scratch;
  const auto stored = page::encode(data.bytes, scratch);
  pages.push_back({kind, key, u32(data.bytes.size()), {stored.begin(), stored.end()}});
}

u64 WaterPages::commit(const std::string& path, u64 previousEnd, const std::string& edits) const {
  const auto revision = terrainHash(edits);
  Fd file{::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC | (previousEnd ? 0 : O_CREAT | O_EXCL), 0644)};
  if (file.fd < 0 || ::flock(file.fd, LOCK_EX) != 0)
    throw std::runtime_error("cannot open water checkpoint");
  const auto start = ::lseek(file.fd, 0, SEEK_END);
  require(start >= 0 && u64(start) >= previousEnd && !pages.empty());
  u64 offset = start;
  std::map<std::pair<u32, Key>, Entry> old;
  std::ifstream in(path, std::ios::binary);
  if (previousEnd)
    for (auto e : index(in, previousEnd, nullptr))
      old[{e.kind, e.key}] = e;
  const auto append = [&](std::span<const u8> bytes) {
    while (!bytes.empty()) {
      const auto n = ::write(file.fd, bytes.data(), bytes.size());
      if (n <= 0)
        throw std::runtime_error("water checkpoint write failed");
      offset += n;
      bytes = bytes.subspan(n);
    }
  };
  Writer directory;
  for (const auto& p : pages) {
    const auto bytes = p.read();
    Entry e{p.kind, p.key, p.raw, u32(bytes.size()), snapshot::checksum(bytes), offset};
    const auto it = old.find({e.kind, e.key});
    if (it != old.end() && it->second.hash == e.hash && it->second.raw == e.raw &&
        it->second.stored == e.stored) {
      std::vector<u8> prior(e.stored);
      page::readAt(in, it->second.offset, prior.data(), prior.size());
      require(prior == bytes);
      e.offset = it->second.offset;
    } else
      append(bytes);
    directory.put(e);
  }
  const u64 size = directory.bytes.size();
  require(size <= maxPage);
  directory.put(magic);
  directory.put(revision);
  directory.put(size);
  directory.put(snapshot::checksum(directory.bytes));
  append(directory.bytes);
  require(::fsync(file.fd) == 0);
  auto parent = std::filesystem::path(path).parent_path();
  Fd dir{::open(parent.empty() ? "." : parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC)};
  require(dir.fd >= 0 && ::fsync(dir.fd) == 0);
  return offset;
}

WaterPages WaterPages::open(const std::string& path, u64 end, const std::string& edits) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("missing water checkpoint");
  WaterPages result;
  auto file = std::make_shared<page::File>(path);
  for (const auto& e : index(in, end, &edits)) {
    auto& p = result.pages.emplace_back(Page{e.kind, e.key, e.raw, {}, file, e.offset, e.hash, e.stored});
    // Validate all referenced payloads before replacing a live scene.
    // Only the directory and descriptor stay pinned until activation.
    p.read();
  }
  return result;
}

std::vector<WaterPages::Key> WaterPages::brickKeys() const {
  std::vector<Key> keys;
  for (const auto& p : pages)
    if (p.kind == brick) keys.push_back(p.key);
  return keys;
}

void WaterPages::capture(const VolumeFlow& f) {
  // Pages keep the format of level-0 bricks: refineAll() first.
  if (f.leveled()) throw std::logic_error("water pages: refine the flow before capturing it");
  f.syncCells();
  Writer head;
  head.put(f.set_.spacing);
  head.put(f.set_.quantum);
  head.put(f.set_.filmLifetime);
  head.put(f.dispersed_);
  head.put(f.added_);
  head.put(f.exchanged_);
  head.put(f.pending_);
  head.put(f.transportSpeed_);
  require(f.bricks_.size() <= 65535);
  head.put(u32(f.bricks_.size()));
  // Keep allocation order and dry halo keys, but no payload for dry air.
  for (const auto& b : f.bricks_)
    head.put(b.key);
  add(meta, {}, head);
  for (const auto& b : f.bricks_) {
    Writer w;
    for (u32 i = 0; i < VolumeFlow::cells; ++i) {
      const double v = b.boundary[i] ? 0 : b.water[i];
      if (!v && !b.u[0][i] && !b.u[1][i] && !b.u[2][i])
        continue;
      w.put(i);
      w.put(v);
      w.put(b.age[i]);
      for (auto& axis : b.u)
        w.put(axis[i]);
    }
    if (!w.bytes.empty())
      add(brick, b.key, w);
  }
}

void WaterPages::checkVolume(double spacing, double quantum, double lifetime) const {
  const auto it = std::find_if(pages.begin(), pages.end(), [](const Page& p) { return p.kind == meta; });
  require(it != pages.end());
  const auto raw = it->decode();
  Input in(raw);
  if (in.number() != spacing || in.number() != quantum || in.number() != lifetime)
    throw std::runtime_error("water spacing, solver precision or film lifetime mismatch");
}

void WaterPages::restore(VolumeFlow& f) const {
  const auto it = std::find_if(pages.begin(), pages.end(), [](const Page& p) { return p.kind == meta; });
  require(it != pages.end() && f.bricks_.empty());
  const auto raw = it->decode();
  Input in(raw);
  if (in.number() != f.set_.spacing || in.number() != f.set_.quantum)
    throw std::runtime_error("water spacing or solver precision changed");
  require(in.number() == f.set_.filmLifetime);
  f.dispersed_ = in.number();
  f.added_ = in.number();
  f.exchanged_ = in.number();
  f.pending_ = in.number();
  f.transportSpeed_ = in.number();
  const auto count = in.count(sizeof(Key));
  require(count <= 65535);
  for (u32 k = 0; k < count; ++k) {
    const auto key = in.get<Key>();
    for (int x : key)
      require(x >= -(1 << 20) && x < (1 << 20));
    require(f.ensure(key, false) == k);
  }
  in.finish();
  parallelFor(count, [&](size_t i) { f.sample(f.bricks_[i]); });
  std::vector<bool> seen(count);
  for (const auto& p : pages) {
    if (p.kind != brick)
      continue;
    const auto id = f.find(p.key);
    require(id < count && !seen[id]);
    seen[id] = true;
    auto& b = f.bricks_[id];
    const auto bytes = p.decode();
    Input r(bytes);
    u32 next = 0;
    while (r.p != r.end) {
      const auto c = r.get<u32>();
      require(c >= next && c < VolumeFlow::cells);
      next = c + 1;
      b.water[c] = r.number();
      b.age[c] = r.get<float>();
      require(b.water[c] >= 0 && std::isfinite(b.age[c]) && b.age[c] >= 0);
      for (auto& axis : b.u)
        axis[c] = r.number();
    }
  }
  f.coldPressure_ = true;
  f.stats_.bricks = count;
}

void WaterPages::capture(const WaterState& s, const std::optional<SurfaceFlow>& surface) {
  Writer w;
  if (surface) {
    const auto& f = *surface;
    w.put(f.lat_.n);
    w.put(f.radius_);
    w.put(f.sea_);
    w.put(f.initial_);
    w.put(f.oceanIn_);
    w.put(f.oceanOut_);
    w.put(f.volumetric_);
    w.put(u8(f.moving_));
    w.put(u32(f.cells_.size()));
    w.put(u32(f.edges_.size()));
    add(pipes, {-1, 0, 0}, w);
    std::map<u32, Writer> tiles;
    for (u32 i = 0; i < f.cells_.size(); ++i) {
      const auto& c = f.cells_[i];
      auto& t = tiles[f.address(c.slot).first];
      t.put(u8(0));
      t.put(i);
      t.put(c.slot);
      t.put(c.area);
      t.put(c.bed);
      t.put(c.volume);
      t.put(u8(c.sea));
      t.put(u8(c.expanded));
    }
    for (u32 i = 0; i < f.edges_.size(); ++i) {
      const auto& e = f.edges_[i];
      auto& t = tiles[f.address(f.cells_[e.a].slot).first];
      t.put(u8(1));
      t.put(i);
      t.put(e.a);
      t.put(e.b);
      t.put(e.width);
      t.put(e.length);
      t.put(e.flow);
    }
    for (const auto& [tile, data] : tiles)
      add(pipes, {i32(tile), 0, 0}, data);
    return;
  }
  w.put(s.cells);
  w.put(s.seaLevel);
  w.put(s.radius);
  w.put(s.initial);
  w.put(s.oceanIn);
  w.put(s.oceanOut);
  w.put(s.runoff);
  w.put(s.volumetric);
  w.put(u32(s.oceanDepth.size()));
  for (auto [slot, depth] : s.oceanDepth) {
    w.put(slot);
    w.put(depth);
  }
  w.put(u32(s.basins.size()));
  add(basins, {-1, 0, 0}, w);
  u32 id = 0;
  for (const auto& b : s.basins) {
    Writer data;
    data.put(b.outlet);
    data.put(b.downstream);
    data.put(b.spill);
    data.put(b.volume);
    data.put(b.overflow);
    data.put(u32(b.columns.size()));
    for (const auto& c : b.columns) {
      data.put(c.slot);
      data.put(c.bed);
      data.put(c.area);
      data.put(c.volume);
      data.put(c.pool);
    }
    add(basins, {i32(id++), 0, 0}, data);
  }
}

void WaterPages::restore(WaterState& s, std::optional<SurfaceFlow>& surface) const {
  const auto it = std::find_if(pages.begin(), pages.end(), [](const Page& p) {
    return (p.kind == basins || p.kind == pipes) && p.key[0] == -1;
  });
  require(it != pages.end());
  const auto raw = it->decode();
  Input in(raw);
  const auto n = in.get<u32>();
  require(n && n <= 16384);
  const water::Lattice lat{n, n + 1};
  if (it->kind == pipes) {
    SurfaceFlow f;
    f.lat_ = lat;
    f.radius_ = in.number();
    f.sea_ = in.number();
    f.initial_ = in.number();
    f.oceanIn_ = in.number();
    f.oceanOut_ = in.number();
    f.volumetric_ = in.number();
    f.moving_ = in.get<u8>();
    const auto nc = in.get<u32>(), ne = in.get<u32>();
    in.finish();
    size_t available = 0;
    for (const auto& p : pages)
      if (p.kind == pipes)
        available += p.raw;
    require(f.radius_ > 0 && nc <= lat.slots() && ne <= 4ull * nc && 35ull * nc + 37ull * ne <= available);
    f.cells_.resize(nc);
    f.edges_.resize(ne);
    for (const auto& p : pages) {
      if (p.kind != pipes || p.key[0] < 0)
        continue;
      const auto data = p.decode();
      Input r(data);
      while (r.p != r.end) {
        const auto tag = r.get<u8>();
        const auto i = r.get<u32>();
        if (!tag) {
          require(i < nc);
          auto& c = f.cells_[i];
          c.slot = r.get<u32>();
          c.area = r.number();
          c.bed = r.number();
          c.volume = r.number();
          c.sea = r.get<u8>();
          c.expanded = r.get<u8>();
          require(c.slot < lat.slots() && c.area > 0 && c.volume >= 0);
          const auto [tile, off] = f.address(c.slot);
          require(tile == u32(p.key[0]) && !f.tiles_[tile][off]);
          f.tiles_[tile][off] = i + 1;
        } else {
          require(tag == 1 && i < ne);
          auto& e = f.edges_[i];
          e.a = r.get<u32>();
          e.b = r.get<u32>();
          e.width = r.number();
          e.length = r.number();
          e.flow = r.number();
          require(e.a < nc && e.b < nc && e.width > 0 && e.length > 0);
        }
      }
    }
    for (const auto& c : f.cells_)
      require(c.area > 0);
    for (const auto& e : f.edges_)
      require(e.length > 0);
    surface = std::move(f);
    return;
  }
  s.cells = n;
  s.seaLevel = in.get<float>();
  s.radius = in.number();
  s.initial = in.number();
  s.oceanIn = in.number();
  s.oceanOut = in.number();
  s.runoff = in.number();
  s.volumetric = in.number();
  for (u32 i = in.count(8); i; --i) {
    const auto slot = in.get<u32>();
    require(slot < lat.slots());
    s.oceanDepth.emplace(slot, in.get<float>());
  }
  const auto count = in.get<u32>();
  in.finish();
  require(count <= pages.size());
  for (const auto& p : pages) {
    if (p.kind != basins || p.key[0] < 0)
      continue;
    require(u32(p.key[0]) == s.basins.size());
    const auto data = p.decode();
    Input r(data);
    auto& b = s.basins.emplace_back();
    b.outlet = r.get<u32>();
    b.downstream = r.get<u32>();
    b.spill = r.get<float>();
    b.volume = r.number();
    b.overflow = r.number();
    b.columns.resize(r.count(28));
    for (auto& c : b.columns) {
      c.slot = r.get<u32>();
      c.bed = r.get<float>();
      c.area = r.number();
      c.volume = r.number();
      c.pool = r.get<u32>();
      require(c.slot < lat.slots() && c.area > 0);
    }
    r.finish();
  }
  require(s.basins.size() == count);
}

bool WaterPages::hasHybrid() const {
  for (const auto& p : pages)
    if (p.kind == kHybridMeta) return true;
  return false;
}

void WaterPages::checkHybrid(double spacing, bool planet) const {
  const Page* header = nullptr;
  for (const auto& p : pages)
    if (p.kind == kHybridMeta) {
      header = &p;
      break;
    }
  require(header != nullptr);
  const auto data = header->decode();
  Input in(data);
  const u32 version = in.get<u32>();
  require(version == 1u);
  const double savedSpacing = in.number();
  const bool savedPlanet = in.get<u8>() != 0;
  require(std::abs(savedSpacing - spacing) <= 1e-6 && (savedPlanet || !planet));
}
} // namespace cms
