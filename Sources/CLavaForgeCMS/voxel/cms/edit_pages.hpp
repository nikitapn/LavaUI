#pragma once

#include "voxel/cms/snapshot.hpp"

#include <cstdio>
#include <atomic>
#include <mutex>

namespace cms {

// Immutable v5 records (edits and derived ancestors) and private spill
// records share one page::Cache. Only the serial field owner changes
// addresses. Parallel samplers lease the decoded page so another worker can
// evict it without invalidating their references. File and derived pages
// can also be prefetched on the I/O threads.
class EditPages {
public:
  EditPages();
  EditPages(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index);

  // A zero retention budget must not decompress the same page for every
  // corner. Allow one temporary read buffer per active worker in a batch.
  // The field owner enters/exits only while no workers are running.
  class Batch {
  public:
    Batch(EditPages* pages, size_t readers) : pages_(pages) {
      if (pages_) pages_->cache_->setReaders(readers);
    }
    ~Batch() {
      if (pages_) pages_->cache_->setReaders(0);
    }
    Batch(const Batch&) = delete;
    Batch& operator=(const Batch&) = delete;
  private:
    EditPages* pages_;
  };

  void bind(u32 node, u32 page, u32 slot);
  // Persisted ancestors are a cache of the edits. An edit or undo forgets
  // every one it could affect, and nothing is ever written back.
  void bindDerived(u32 node, u32 page, u32 slot) { derived_[node] = {page, slot}; }
  bool hasDerived(u32 node) const { return derived_.contains(node); }
  void forgetDerived(u32 node) { derived_.erase(node); }
  // Cache keys are file offsets, so pages an append reuses stay cached.
  u64 derivedKey(u32 node) const { return index_->derivedPages()[derived_.at(node).first].offset; }
  std::shared_ptr<const Brick> readDerived(u32 node);
  // A file page (not a spill record) backs this node.
  bool onFile(u32 node) const {
    const auto it = addresses_.find(node);
    return it != addresses_.end() && it->second.key < kSpill;
  }
  u64 key(u32 node) const {
    const auto& a = addresses_.at(node);
    return a.key < kSpill ? index_->pages()[a.key].offset : a.key;
  }
  // The clean file copy of an edit or ancestor: page and slot in index().
  std::optional<std::pair<u32, u32>> fileAddress(u32 node) const {
    const auto it = addresses_.find(node);
    if (it == addresses_.end() || it->second.key >= kSpill) return std::nullopt;
    return std::pair{u32(it->second.key), it->second.slot};
  }
  std::optional<std::pair<u32, u32>> derivedAddress(u32 node) const {
    const auto it = derived_.find(node);
    return it == derived_.end() ? std::nullopt : std::optional(it->second);
  }
  const std::shared_ptr<const page::File>& file() const { return file_; }
  const std::shared_ptr<const SnapshotIndex>& index() const { return index_; }
  // Switch to another generation of the same file, or to another file.
  // File addresses are dropped (rebind them with bind and bindDerived);
  // spill records stay until a bind replaces them.
  void rebind(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index, bool sameFile);
  void forget(u32 node);
  bool back(u32 node, const Brick& b);
  std::shared_ptr<const Brick> read(u32 node, int depth, float extent);
  void setBudget(size_t bytes) { cache_->setBudget(bytes); }
  size_t budget() const { return cache_->budget(); }
  void addStats(BrickField::CacheStats& stats) const;

  // Queue reads for these file-backed edits and persisted ancestors, most
  // urgent first, within `budget` compressed bytes. Replaces the previous
  // queue. Nodes without a file copy are skipped.
  void prefetch(const std::vector<u32>& nodes, size_t budget, bool speculative = true);

private:
  using Page = std::vector<SnapshotBrick>;
  struct Address {
    u64 key; // snapshot page or private spill slot
    u32 slot; // within a snapshot page
    u32 bytes; // of a spill record
    u64 checksum; // of a spill record
  };
  // Prefetches can finish after the field is gone. They own this.
  struct Counters {
    std::atomic<u64> pageReads{0}, derivedReads{0};
  };
  static constexpr u64 kSpill = u64(1) << 62; // above every file offset
  static constexpr u64 kSlotBytes = 8192;
  page::Cache<Page>::Load loader(bool derived, u32 page) const;

  std::shared_ptr<const page::File> file_;
  std::shared_ptr<const SnapshotIndex> index_;
  std::shared_ptr<page::Cache<Page>> cache_;
  std::shared_ptr<Counters> counters_ = std::make_shared<Counters>();
  std::unique_ptr<FILE, int(*)(FILE*)> scratch_{nullptr, std::fclose};
  std::mutex spillMutex_; // concurrent samplers can read spill records
  u32 nextSlot_ = 0;
  std::vector<u32> free_;
  HashMap<u32, Address> addresses_;
  HashMap<u32, std::pair<u32, u32>> derived_; // node -> derived page, slot
  u64 writes_ = 0;
};

} // namespace cms
