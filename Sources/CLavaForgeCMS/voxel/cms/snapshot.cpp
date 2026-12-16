// V5 edit overlays with persisted ancestors. Opening reads the header,
// directories and edit tree, which are proportional to the number of edits,
// never to their payloads. Page reads never sample the field.
#include "voxel/cms/snapshot.hpp"
#include "edit_pages.hpp"
#include "page_io.hpp"
#include "parallel.hpp"
#include "snapshot_io.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <istream>
#include <limits>
#include <ostream>
#include <xxhash.h>

namespace cms {
namespace {
using namespace snapshot;

constexpr u32 kHeaderBytes = 53, kEntryBytes = 28, kFooterBytes = 24;
constexpr u32 kPageBytes = 64 * 1024;
constexpr u32 kMinBrickBytes = 5 + kBrickVol + 3 * kBrickVol / 8 + 1;
enum : u8 { kHasTerrain = 1, kHasRecipe = 2 };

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

using page::readAt;

void encode(Writer& w, const Brick& b) {
  w.put(b.scale);
  w.put(b.flags);
  w.put(b.corner.data(), b.corner.size());
  w.put(b.edge.mask().data(), sizeof(b.edge.mask()));
  w.put(b.edge.records().data(), b.edge.size() * sizeof(HermiteEdge));
  writeMaterials(w, b.materials);
}

Brick decode(Reader& r, int depth, float extent) {
  Brick b;
  b.scale = r.get<float>();
  const float cell = 2.0f * extent / float(i64(1) << (depth + kBrickLogCells));
  check(b.scale == kValueCells * cell, "CMS edits: bad brick scale");
  b.flags = r.get<u8>();
  r.get(b.corner.data(), b.corner.size());
  std::array<u64, 3 * kBrickVol / 64> mask;
  r.get(mask.data(), sizeof(mask));
  for (u32 i = 0; i < mask.size(); ++i)
    for (u64 bits = mask[i]; bits; bits &= bits - 1)
      b.edge.append(i * 64 + std::countr_zero(bits), r.get<HermiteEdge>());
  b.edge.compact();
  readMaterials(r, b.materials);
  return b;
}

// A derived ancestor also records spans that change sign more than once.
void encodeDerived(Writer& w, const Brick& b) {
  encode(w, b);
  check(b.extraCrossings.size() <= 3 * kBrickVol, "CMS edits: bad derived brick");
  w.put(u16(b.extraCrossings.size()));
  for (const auto& [edge, count] : b.extraCrossings) {
    w.put(u16(edge));
    w.put(u32(count));
  }
}

Brick decodeDerived(Reader& r, int depth, float extent) {
  Brick b = decode(r, depth, extent);
  const u16 n = r.get<u16>();
  check(n <= 3 * kBrickVol, "CMS edits: bad derived brick");
  b.extraCrossings.reserve(n);
  for (u16 i = 0; i < n; ++i) {
    const u32 edge = r.get<u16>();
    const u32 count = r.get<u32>();
    check(edge < 3 * kBrickVol && count > 1 && count <= u32(std::numeric_limits<int>::max()) &&
          (b.extraCrossings.empty() || b.extraCrossings.back().first < edge), "CMS edits: bad derived brick");
    b.extraCrossings.emplace_back(edge, int(count));
  }
  return b;
}

void putHeader(Writer& w, const SourceIdentity& id) {
  constexpr ContentId none{};
  w.put(kMagic, sizeof(kMagic));
  w.put(kVersion);
  w.put(id.extent);
  w.put(i32(id.brickDepth));
  w.put(u8((id.terrain ? kHasTerrain : 0) | (id.procedural ? kHasRecipe : 0)));
  w.put(id.terrain.value_or(none));
  w.put(id.procedural.value_or(none));
  w.put(id.procedural ? id.evaluatorRevision : u32(0));
}

std::string hex(const ContentId& id) {
  std::string s;
  char digits[3];
  for (u8 b : id) {
    std::snprintf(digits, sizeof digits, "%02x", b);
    s += digits;
  }
  return s;
}

} // namespace

std::string describe(const SourceIdentity& id) {
  std::string s = "terrain ";
  s += id.terrain ? hex(*id.terrain) : "none";
  s += ", recipe ";
  s += id.procedural ? hex(*id.procedural) + " (evaluator " + std::to_string(id.evaluatorRevision) + ")" : "none";
  char domain[96];
  std::snprintf(domain, sizeof domain, ", extent %.9g, brick depth %d", double(id.extent), id.brickDepth);
  return s + domain;
}

u64 snapshot::checksum(std::span<const u8> bytes) { return XXH3_64bits(bytes.data(), bytes.size()); }


size_t snapshot::save(std::ostream& out, const BrickField& field) {
  const auto& id = field.sourceIdentity();
  if (!field.generated()) throw std::logic_error("CMS edits need a generated field; baked fields cannot be saved");
  if (!id) throw std::logic_error("CMS edits need identified sources; custom generators cannot be saved");
  u64 offset = 0;
  const auto emit = [&](std::span<const u8> bytes) {
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    check(bool(out), "CMS edits: write failed");
    offset += bytes.size();
  };
  Writer header;
  putHeader(header, *id);
  emit(header.bytes);

  Writer directory, derivedDirectory, page, record;
  std::vector<u8> tree, compressed;
  u32 count = 0, pages = 0, derivedPages = 0;
  Writer* target = &directory;
  u32* counter = &pages;
  const auto flush = [&] {
    if (!count) return;
    const auto payload = page::encode(page.bytes, compressed);
    target->put(offset);
    target->put(u32(payload.size()));
    target->put(u32(page.bytes.size()));
    target->put(count);
    target->put(checksum(payload));
    emit(payload);
    page.bytes.clear();
    count = 0;
    ++*counter;
  };
  const auto add = [&] {
    if (page.bytes.size() + record.bytes.size() > kPageBytes) flush();
    page.put(record.bytes.data(), record.bytes.size());
    ++count;
  };

  // One byte per node of the edit tree: the octants holding edits below,
  // or zero for an authored brick. Octant order keeps records in Morton order.
  std::vector<u32> branches;
  const auto visit = [&](auto&& self, u32 node) -> void {
    const auto& n = field.nodes()[node];
    if (!n.edited) {
      u8 mask = 0;
      for (u32 k = 0; k < 8; ++k)
        if (field.nodes()[n.child0 + k].editsBelow) mask |= u8(1u << k);
      tree.push_back(mask);
      branches.push_back(node);
      for (u32 k = 0; k < 8; ++k)
        if (mask & (1u << k)) self(self, n.child0 + k);
      return;
    }
    tree.push_back(0);
    record.bytes.clear();
    if (n.hasBrick()) encode(record, field.bricks()[n.brick]);
    else encode(record, field.copyEdit(node));
    add();
  };
  if (field.hasEdits()) visit(visit, 0);
  flush();

  // Then the ancestors, so a distant cut never needs the fine pages above.
  target = &derivedDirectory;
  counter = &derivedPages;
  // Deriving reads only the field, so batches run in parallel.
  constexpr size_t kBatch = 256;
  std::vector<Brick> batch;
  for (size_t at = 0; at < branches.size(); at += kBatch) {
    batch.assign(std::min(kBatch, branches.size() - at), Brick{});
    parallelFor(batch.size(), [&](size_t k) { batch[k] = field.derivedBrick(branches[at + k]); });
    for (const Brick& b : batch) {
      record.bytes.clear();
      encodeDerived(record, b);
      add();
    }
  }
  flush();

  Writer footer;
  footer.put(u64(tree.size()));
  footer.put(pages);
  footer.put(derivedPages);
  XXH3_state_t* state = XXH3_createState();
  check(state, "CMS edits: out of memory");
  XXH3_64bits_reset(state);
  XXH3_64bits_update(state, header.bytes.data(), header.bytes.size());
  XXH3_64bits_update(state, directory.bytes.data(), directory.bytes.size());
  XXH3_64bits_update(state, derivedDirectory.bytes.data(), derivedDirectory.bytes.size());
  XXH3_64bits_update(state, tree.data(), tree.size());
  XXH3_64bits_update(state, footer.bytes.data(), footer.bytes.size());
  footer.put(u64(XXH3_64bits_digest(state)));
  XXH3_freeState(state);
  emit(directory.bytes);
  emit(derivedDirectory.bytes);
  emit(tree);
  emit(footer.bytes);
  return offset;
}

SnapshotIndex::SnapshotIndex(std::istream& in) {
  in.seekg(0, std::ios::end);
  const std::streamoff size = in.tellg();
  check(size >= 8, "CMS edits: truncated header");
  u8 header[kHeaderBytes];
  readAt(in, 0, header, 8);
  Reader h{header, header + sizeof(header)};
  char magic[4];
  h.get(magic, sizeof magic);
  check(std::memcmp(magic, kMagic, 4) == 0, "CMS edits: not a .cms file");
  const u32 version = h.get<u32>();
  if (version != kVersion) {
    throw std::runtime_error("CMS edits: unsupported version " + std::to_string(version) + ", expected " +
                             std::to_string(kVersion));
  }
  check(size >= kHeaderBytes + kFooterBytes, "CMS edits: missing header or footer");
  readAt(in, 8, header + 8, kHeaderBytes - 8);
  identity_.extent = h.get<float>();
  identity_.brickDepth = h.get<i32>();
  const u8 present = h.get<u8>();
  const auto terrain = h.get<ContentId>();
  const auto recipe = h.get<ContentId>();
  identity_.evaluatorRevision = h.get<u32>();
  check(identity_.extent > 0 && std::isfinite(2 * identity_.extent) && identity_.brickDepth >= 0 &&
        identity_.brickDepth <= kMaxBrickDepth, "CMS edits: invalid domain");
  check(!(present & ~(kHasTerrain | kHasRecipe)) && present &&
        ((present & kHasTerrain) || terrain == ContentId{}) &&
        ((present & kHasRecipe) ? identity_.evaluatorRevision != 0
                                : recipe == ContentId{} && !identity_.evaluatorRevision),
        "CMS edits: invalid source identity");
  if (present & kHasTerrain) identity_.terrain = terrain;
  if (present & kHasRecipe) identity_.procedural = recipe;

  u8 footer[kFooterBytes];
  readAt(in, u64(size) - kFooterBytes, footer, sizeof(footer));
  Reader tail{footer, footer + sizeof(footer)};
  const u64 treeBytes = tail.get<u64>();
  const u32 count = tail.get<u32>();
  const u32 derivedCount = tail.get<u32>();
  const u64 stored = tail.get<u64>();
  const u64 room = u64(size) - kHeaderBytes - kFooterBytes;
  const u64 directoryBytes = (u64(count) + derivedCount) * kEntryBytes;
  check(directoryBytes <= room && treeBytes <= room - directoryBytes, "CMS edits: bad index size");
  const u64 directoryOffset = u64(size) - kFooterBytes - treeBytes - directoryBytes;
  std::vector<u8> index(directoryBytes + treeBytes);
  readAt(in, directoryOffset, index.data(), index.size());
  XXH3_state_t* state = XXH3_createState();
  check(state, "CMS edits: out of memory");
  XXH3_64bits_reset(state);
  XXH3_64bits_update(state, header, sizeof(header));
  XXH3_64bits_update(state, index.data(), index.size());
  XXH3_64bits_update(state, footer, kFooterBytes - sizeof(u64));
  const u64 digest = XXH3_64bits_digest(state);
  XXH3_freeState(state);
  check(digest == stored, "CMS edits: index checksum mismatch");

  Reader r{index.data(), index.data() + directoryBytes};
  u64 next = kHeaderBytes, bricks = 0, ancestors = 0;
  const auto readPages = [&](u32 n, std::vector<Page>& out, u64& total, u32 minBytes) {
    for (u32 i = 0; i < n; ++i) {
      Page p{r.get<u64>(), r.get<u32>(), r.get<u32>(), r.get<u32>(), r.get<u64>(), u32(total)};
      check(p.offset == next && p.storedBytes && p.storedBytes <= p.decodedBytes &&
            p.decodedBytes <= kPageBytes && p.brickCount && p.brickCount <= p.decodedBytes / minBytes,
            "CMS edits: invalid page descriptor");
      next += p.storedBytes;
      total += p.brickCount;
      out.push_back(p);
    }
  };
  readPages(count, pages_, bricks, kMinBrickBytes);
  readPages(derivedCount, derivedPages_, ancestors, kMinBrickBytes + 2);
  check(next == directoryOffset, "CMS edits: invalid payload size");

  // Walk the tree with an explicit stack. Every branch byte must have a
  // child below the maximum depth, and every byte must be consumed.
  const u8* t = index.data() + directoryBytes;
  const u8* end = t + treeBytes;
  struct Frame { LatticeIndex index; u8 depth; };
  std::vector<Frame> stack;
  if (treeBytes) stack.push_back({LatticeIndex(0), 0});
  edits_.reserve(bricks);
  u32 page = 0, slot = 0;
  while (!stack.empty()) {
    const Frame f = stack.back();
    stack.pop_back();
    check(t < end, "CMS edits: truncated edit tree");
    const u8 mask = *t++;
    if (mask) {
      check(f.depth < identity_.brickDepth, "CMS edits: edit tree deeper than the volume");
      derived_.push_back({f.index, f.depth, 0, 0});
      for (int k = 7; k >= 0; --k)
        if (mask & (1u << k)) stack.push_back({f.index * 2 + cornerOffset(k), u8(f.depth + 1)});
      continue;
    }
    check(page < pages_.size(), "CMS edits: more edits than page records");
    edits_.push_back({f.index, f.depth, page, slot});
    if (++slot == pages_[page].brickCount) {
      ++page;
      slot = 0;
    }
  }
  check(t == end && edits_.size() == bricks, "CMS edits: tree does not match the pages");
  // Ancestors are all or nothing: they must cover every branch.
  if (!derivedCount) {
    derived_.clear();
    return;
  }
  check(derived_.size() == ancestors, "CMS edits: derived pages do not match the tree");
  u32 at = 0;
  for (u32 i = 0; i < derivedPages_.size(); ++i)
    for (u32 k = 0; k < derivedPages_[i].brickCount; ++k) {
      derived_[at].page = i;
      derived_[at++].slot = k;
    }
}

std::optional<size_t> SnapshotIndex::find(LatticeIndex finestBrick) const {
  const int depth = identity_.brickDepth;
  if (!finestBrick.inside(i64(1) << depth)) return std::nullopt;
  const auto first = [&](const Edit& e) { return e.index * (i64(1) << (depth - e.depth)); };
  // The last edit whose first brick does not follow the query.
  const auto it = std::upper_bound(edits_.begin(), edits_.end(), finestBrick,
    [&](LatticeIndex pos, const Edit& e) { return mortonLess(pos, first(e)); });
  if (it == edits_.begin()) return std::nullopt;
  const auto& e = *std::prev(it);
  const int shift = depth - e.depth;
  for (int axis = 0; axis < 3; ++axis)
    if ((finestBrick[axis] >> shift) != e.index[axis]) return std::nullopt;
  return size_t(std::prev(it) - edits_.begin());
}

std::vector<SnapshotBrick> SnapshotIndex::decodePage(const std::vector<u8>& bytes, size_t page,
                                                     bool derived) const {
  const auto& p = (derived ? derivedPages_ : pages_)[page];
  const auto& entries = derived ? derived_ : edits_;
  Reader r{bytes.data(), bytes.data() + bytes.size()};
  std::vector<SnapshotBrick> result;
  result.reserve(p.brickCount);
  for (u32 i = 0; i < p.brickCount; ++i) {
    const auto& e = entries[p.firstEdit + i];
    result.push_back({e.depth, e.index, derived ? decodeDerived(r, e.depth, extent()) : decode(r, e.depth, extent())});
  }
  check(r.p == r.end, "CMS edits: page does not match index");
  return result;
}

std::vector<SnapshotBrick> SnapshotIndex::readPage(std::istream& in, size_t page) const {
  const auto& p = pages_.at(page);
  return decodePage(page::read(in, p.offset, p.storedBytes, p.decodedBytes,
    [&](const auto& data) { return checksum(data) == p.checksum; }), page, false);
}

std::vector<SnapshotBrick> SnapshotIndex::readPage(const page::File& file, size_t page) const {
  const auto& p = pages_.at(page);
  return decodePage(page::read(file, p.offset, p.storedBytes, p.decodedBytes,
    [&](const auto& data) { return checksum(data) == p.checksum; }), page, false);
}

std::vector<SnapshotBrick> SnapshotIndex::readDerivedPage(const page::File& file, size_t page) const {
  const auto& p = derivedPages_.at(page);
  return decodePage(page::read(file, p.offset, p.storedBytes, p.decodedBytes,
    [&](const auto& data) { return checksum(data) == p.checksum; }), page, true);
}

EditPages::EditPages() : cache_(std::make_shared<page::Cache<Page>>()) {}

EditPages::EditPages(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index)
    : file_(std::move(file)), index_(std::move(index)), cache_(std::make_shared<page::Cache<Page>>()) {}

void EditPages::bind(u32 node, u32 page, u32 slot) {
  addresses_[node] = {page, slot, 0, 0};
}

namespace {
size_t residentBytes(const std::vector<SnapshotBrick>& page) {
  size_t size = page.capacity() * sizeof(SnapshotBrick);
  for (const auto& b : page) size += b.data.bytes() - sizeof(Brick);
  return size;
}
} // namespace

page::Cache<EditPages::Page>::Load EditPages::loader(u64 key) const {
  return [file = file_, index = index_, counters = counters_, key] {
    std::shared_ptr<const Page> page;
    if (key >= kDerived) {
      page = std::make_shared<const Page>(index->readDerivedPage(*file, key - kDerived));
      ++counters->derivedReads;
    } else {
      page = std::make_shared<const Page>(index->readPage(*file, key));
      ++counters->pageReads;
    }
    return std::pair{page, residentBytes(*page)};
  };
}

void EditPages::forget(u32 node) {
  const auto it = addresses_.find(node);
  if (it == addresses_.end()) return;
  const u64 key = it->second.key;
  if (key >= kSpill) {
    cache_->erase(key);
    free_.push_back(u32(key - kSpill));
  }
  addresses_.erase(it);
}

bool EditPages::back(u32 node, const Brick& b) {
  if (addresses_.contains(node)) return true;
  // A stroke must not commit to the user's snapshot just to free memory.
  // One sparse slot holds even a brick with all 1536 edges and 512 materials.
  // On write failure leave the only good copy in the field.
  if (!scratch_) scratch_.reset(std::tmpfile());
  if (!scratch_) return false;
  Writer w;
  encode(w, b);
  const u32 slot = free_.empty() ? nextSlot_ : free_.back();
  FILE* file = scratch_.get();
  std::lock_guard lock(spillMutex_);
  if (w.bytes.size() > kSlotBytes || std::fseek(file, slot * kSlotBytes, SEEK_SET) ||
      std::fwrite(w.bytes.data(), 1, w.bytes.size(), file) != w.bytes.size() || std::fflush(file))
    return false;
  if (free_.empty()) ++nextSlot_;
  else free_.pop_back();
  addresses_[node] = {kSpill + slot, 0, u32(w.bytes.size()), checksum(w.bytes)};
  ++writes_;
  return true;
}

std::shared_ptr<const Brick> EditPages::read(u32 node, int depth, float extent) {
  // File pages take each depth from the index. A spill record has only the node's.
  const auto addr = std::as_const(addresses_).at(node);
  if (addr.key < kSpill) {
    const auto page = cache_->get(addr.key, loader(addr.key));
    return {page, &(*page)[addr.slot].data};
  }
  // Spill records are read synchronously, so the loader can borrow this.
  const auto page = cache_->get(addr.key, [&] {
    std::vector<u8> bytes(addr.bytes);
    {
      std::lock_guard lock(spillMutex_);
      FILE* file = scratch_.get();
      check(!std::fseek(file, (addr.key - kSpill) * kSlotBytes, SEEK_SET) &&
            std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size(), "CMS: cannot read spilled edit");
    }
    check(checksum(bytes) == addr.checksum, "CMS: cannot read spilled edit");
    Reader r{bytes.data(), bytes.data() + bytes.size()};
    auto spilled = std::make_shared<Page>();
    spilled->push_back({u8(depth), LatticeIndex(0), decode(r, depth, extent)});
    ++counters_->pageReads;
    return std::pair{std::shared_ptr<const Page>(spilled), residentBytes(*spilled)};
  });
  return {page, &(*page)[0].data};
}

std::shared_ptr<const Brick> EditPages::readDerived(u32 node) {
  const auto [page, slot] = std::as_const(derived_).at(node);
  const auto data = cache_->get(kDerived + page, loader(kDerived + page));
  return {data, &(*data)[slot].data};
}

void EditPages::prefetch(const std::vector<u32>& nodes, size_t budget, bool speculative) {
  if (!file_) return;
  std::vector<page::Cache<Page>::Request> requests;
  HashMap<u64, bool> seen;
  for (const u32 node : nodes) {
    u64 key;
    size_t stored;
    if (const auto d = derived_.find(node); d != derived_.end()) {
      key = kDerived + d->second.first;
      stored = index_->derivedPages()[d->second.first].storedBytes;
    } else if (onFile(node)) {
      key = addresses_.at(node).key;
      stored = index_->pages()[key].storedBytes;
    } else {
      continue;
    }
    if (seen.emplace(key, true).second) requests.push_back({key, stored, loader(key)});
  }
  cache_->prefetch(std::move(requests), budget, speculative);
}

void EditPages::addStats(BrickField::CacheStats& stats) const {
  const auto c = cache_->stats();
  stats.decodedPageBytes = c.bytes;
  stats.editedBytes += c.bytes;
  stats.derivedPageReads = counters_->derivedReads;
  stats.pageReads = counters_->pageReads;
  stats.pageEvictions = c.evictions;
  stats.spillWrites = writes_;
  stats.prefetchReads = c.prefetchReads;
  stats.prefetchHits = c.prefetchHits;
}

} // namespace cms
