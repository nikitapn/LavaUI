// Generated v4 snapshots. The only work proportional to the file at open
// is reading its sparse directory. Page reads never sample the field.
#include "voxel/cms/snapshot.hpp"
#include "snapshot_io.hpp"

#include <algorithm>
#include <cmath>
#include <istream>
#include <ostream>
#include <zstd.h>

namespace cms {
namespace {
using namespace snapshot;

constexpr u32 kGeneratorRevision = 1;
constexpr u32 kHeaderBytes = 24, kEntryBytes = 72, kFooterBytes = 8;
constexpr u32 kPageBytes = 64 * 1024;
constexpr u32 kMinBrickBytes = 25 + 5 + kBrickVol + 3 * kBrickVol / 8 + 1;

void check(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(why);
}

// The most significant differing octant decides the order. On a tie
// z beats y beats x. Interleaving 59 bits per axis would overflow u64.
bool mortonLess(LatticeIndex a, LatticeIndex b) {
  int bit = -1, axis = 0;
  for (int i = 0; i < 3; ++i) {
    const int width = int(std::bit_width(u64(a[i] ^ b[i])));
    if (width >= bit) { bit = width; axis = i; }
  }
  return a[axis] < b[axis];
}

void putIndex(Writer& w, LatticeIndex p) {
  w.put(p.x);
  w.put(p.y);
  w.put(p.z);
}

LatticeIndex getIndex(Reader& r) {
  return {r.get<i64>(), r.get<i64>(), r.get<i64>()};
}

void readAt(std::istream& in, u64 offset, void* data, size_t bytes) {
  in.seekg(std::streamoff(offset), std::ios::beg);
  if (!in.read(static_cast<char*>(data), std::streamsize(bytes)))
    throw std::runtime_error("CMS snapshot: truncated or not seekable");
}

void encode(Writer& w, const FieldNode& n, const Brick& b) {
  w.put(n.depth);
  putIndex(w, n.index);
  w.put(b.scale);
  w.put(b.flags);
  w.put(b.corner.data(), b.corner.size());
  w.put(b.edge.mask().data(), sizeof(b.edge.mask()));
  w.put(b.edge.records().data(), b.edge.size() * sizeof(HermiteEdge));
  writeMaterials(w, b.materials);
}

SnapshotBrick decode(Reader& r, int maxDepth, float extent) {
  SnapshotBrick edit{r.get<u8>(), getIndex(r), {}};
  check(edit.depth <= maxDepth && edit.index.inside(i64(1) << edit.depth),
        "CMS snapshot: invalid brick address");
  Brick& b = edit.data;
  b.scale = r.get<float>();
  const float cell = 2.0f * extent / float(i64(1) << (edit.depth + kBrickLogCells));
  check(b.scale == kValueCells * cell, "CMS snapshot: bad edit scale");
  b.flags = r.get<u8>();
  r.get(b.corner.data(), b.corner.size());
  std::array<u64, 3 * kBrickVol / 64> mask;
  r.get(mask.data(), sizeof(mask));
  for (u32 i = 0; i < mask.size(); ++i)
    for (u64 bits = mask[i]; bits; bits &= bits - 1)
      b.edge.append(i * 64 + std::countr_zero(bits), r.get<HermiteEdge>());
  b.edge.compact();
  readMaterials(r, b.materials);
  return edit;
}

} // namespace

size_t snapshot::savePaged(std::ostream& out, const BrickField& field, Scene scene) {
  u64 offset = 0;
  const auto emit = [&](const std::vector<u8>& bytes) {
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    check(bool(out), "CMS snapshot: write failed");
    offset += bytes.size();
  };
  Writer header;
  header.put(kMagic, sizeof(kMagic));
  header.put(kPagedVersion);
  header.put(field.extent());
  header.put(i32(field.brickDepth()));
  header.put(u32(scene));
  header.put(kGeneratorRevision);
  emit(header.bytes);

  Writer directory, page, record;
  std::vector<u8> compressed;
  LatticeIndex first, last;
  u32 count = 0, pages = 0;
  const auto flush = [&] {
    if (!count) return;
    compressed.resize(ZSTD_compressBound(page.bytes.size()));
    const size_t n = ZSTD_compress(compressed.data(), compressed.size(), page.bytes.data(), page.bytes.size(), 1);
    check(!ZSTD_isError(n), "CMS snapshot: compression failed");
    compressed.resize(n);
    const auto& payload = n < page.bytes.size() ? compressed : page.bytes;
    putIndex(directory, first);
    putIndex(directory, last);
    directory.put(offset);
    directory.put(u32(payload.size()));
    directory.put(u32(page.bytes.size()));
    directory.put(count);
    directory.put(fnv1a(payload.data(), payload.size()));
    emit(payload);
    page.bytes.clear();
    count = 0;
    ++pages;
  };

  // Octant order produces non-overlapping Morton intervals even when
  // neighbouring authored leaves have different depths.
  const auto visit = [&](auto&& self, u32 node) -> void {
    const auto& n = field.nodes()[node];
    if (!n.editsBelow) return;
    if (!n.edited) {
      for (u32 k = 0; k < 8; ++k) self(self, n.child0 + k);
      return;
    }
    record.bytes.clear();
    encode(record, n, field.bricks()[n.brick]);
    if (page.bytes.size() + record.bytes.size() > kPageBytes) flush();
    const i64 span = i64(1) << (field.brickDepth() - n.depth);
    if (!count) first = n.index * span;
    last = n.index * span + LatticeIndex(span - 1);
    page.put(record.bytes.data(), record.bytes.size());
    ++count;
  };
  visit(visit, 0);
  flush();
  directory.put(pages);
  directory.put(fnv1a(directory.bytes.data(), directory.bytes.size(),
                      fnv1a(header.bytes.data(), header.bytes.size())));
  emit(directory.bytes);
  return offset;
}

SnapshotIndex::SnapshotIndex(std::istream& in) {
  in.seekg(0, std::ios::end);
  const std::streamoff size = in.tellg();
  check(size >= kHeaderBytes + kFooterBytes, "CMS snapshot: missing header or footer");
  u8 header[kHeaderBytes], footer[kFooterBytes];
  readAt(in, 0, header, sizeof(header));
  readAt(in, size - kFooterBytes, footer, sizeof(footer));
  Reader h{header + 4, header + sizeof(header)};
  check(std::memcmp(header, kMagic, 4) == 0 && h.get<u32>() == kPagedVersion,
        "CMS snapshot: expected v4");
  extent_ = h.get<float>();
  depth_ = h.get<i32>();
  scene_ = Scene(h.get<u32>());
  check(extent_ > 0 && std::isfinite(2 * extent_) && depth_ >= 0 && depth_ <= kMaxBrickDepth &&
        scene_ < Scene::Count && h.get<u32>() == kGeneratorRevision, "CMS snapshot: invalid generator");

  Reader tail{footer, footer + sizeof(footer)};
  const u32 count = tail.get<u32>();
  const u64 directoryBytes = u64(count) * kEntryBytes;
  check(directoryBytes <= u64(size) - kHeaderBytes - kFooterBytes, "CMS snapshot: bad directory size");
  const u64 directoryOffset = u64(size) - kFooterBytes - directoryBytes;
  std::vector<u8> directory(directoryBytes + sizeof(count));
  readAt(in, directoryOffset, directory.data(), directory.size());
  check(fnv1a(directory.data(), directory.size(), fnv1a(header, sizeof(header))) == tail.get<u32>(),
        "CMS snapshot: index checksum mismatch");

  Reader r{directory.data(), directory.data() + directoryBytes};
  u64 next = kHeaderBytes;
  const i64 side = i64(1) << depth_;
  for (u32 i = 0; i < count; ++i) {
    Page p{getIndex(r), getIndex(r), r.get<u64>(), r.get<u32>(), r.get<u32>(), r.get<u32>(), r.get<u32>()};
    check(p.first.inside(side) && p.last.inside(side) && !mortonLess(p.last, p.first) &&
          (!i || mortonLess(pages_.back().last, p.first)), "CMS snapshot: overlapping or invalid ranges");
    check(p.offset == next && p.storedBytes && p.storedBytes <= p.decodedBytes &&
          p.decodedBytes <= kPageBytes && p.brickCount && p.brickCount <= p.decodedBytes / kMinBrickBytes,
          "CMS snapshot: invalid page descriptor");
    next += p.storedBytes;
    pages_.push_back(p);
  }
  check(next == directoryOffset, "CMS snapshot: invalid payload size");
}

std::optional<size_t> SnapshotIndex::pageFor(LatticeIndex finestBrick) const {
  if (!finestBrick.inside(i64(1) << depth_)) return std::nullopt;
  const auto it = std::lower_bound(pages_.begin(), pages_.end(), finestBrick,
    [](const Page& page, LatticeIndex pos) { return mortonLess(page.last, pos); });
  if (it == pages_.end() || mortonLess(finestBrick, it->first)) return std::nullopt;
  return size_t(it - pages_.begin());
}

std::vector<SnapshotBrick> SnapshotIndex::readPage(std::istream& in, size_t page) const {
  const auto& p = pages_.at(page);
  std::vector<u8> bytes(p.storedBytes);
  readAt(in, p.offset, bytes.data(), bytes.size());
  check(fnv1a(bytes.data(), bytes.size()) == p.checksum, "CMS snapshot: page checksum mismatch");
  if (p.storedBytes != p.decodedBytes) {
    std::vector<u8> raw(p.decodedBytes);
    check(ZSTD_decompress(raw.data(), raw.size(), bytes.data(), bytes.size()) == raw.size(),
          "CMS snapshot: page decompression failed");
    bytes.swap(raw);
  }
  Reader r{bytes.data(), bytes.data() + bytes.size()};
  std::vector<SnapshotBrick> result;
  result.reserve(p.brickCount);
  LatticeIndex last;
  for (u32 i = 0; i < p.brickCount; ++i) {
    auto& b = result.emplace_back(decode(r, depth_, extent_));
    const i64 span = i64(1) << (depth_ - b.depth);
    const auto first = b.index * span;
    check(i ? mortonLess(last, first) : p.first == first, "CMS snapshot: invalid brick order");
    last = first + LatticeIndex(span - 1);
  }
  check(r.p == r.end && last == p.last, "CMS snapshot: page does not match index");
  return result;
}

} // namespace cms
