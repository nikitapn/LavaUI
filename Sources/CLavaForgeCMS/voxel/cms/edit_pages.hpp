#pragma once

#include "voxel/cms/snapshot.hpp"

#include <cstdio>
#include <list>
#include <mutex>

namespace cms {

// Immutable v5 records (edits and derived ancestors) and private spill
// records share an LRU. Only the serial field owner changes addresses.
// Parallel samplers lease the decoded page so another worker can evict it
// without invalidating their references.
class EditPages {
public:
  EditPages() = default;
  EditPages(std::shared_ptr<std::istream> file, std::shared_ptr<const SnapshotIndex> index)
    : file_(std::move(file)), index_(std::move(index)) {}

  // A zero retention budget must not decompress the same page for every
  // corner. Allow one temporary read buffer per active worker in a batch.
  // The field owner enters/exits only while no workers are running.
  class Batch {
  public:
    Batch(EditPages* pages, size_t readers) : pages_(pages) {
      if (pages_) pages_->readers_ = readers;
    }
    ~Batch() {
      if (pages_) {
        pages_->readers_ = 0;
        pages_->trim();
      }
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
  u64 derivedKey(u32 node) const { return kDerived + derived_.at(node).first; }
  std::shared_ptr<const Brick> readDerived(u32 node);
  u64 key(u32 node) const { return addresses_.at(node).key; }
  void forget(u32 node);
  bool back(u32 node, const Brick& b);
  std::shared_ptr<const Brick> read(u32 node, int depth, float extent);
  void setBudget(size_t bytes);
  void addStats(BrickField::CacheStats& stats) const;

private:
  using Page = std::vector<SnapshotBrick>;
  struct Address {
    u64 key; // snapshot page or private spill slot
    u32 slot; // within a snapshot page
    u32 bytes; // of a spill record
    u64 checksum; // of a spill record
  };
  struct Cached {
    u64 key;
    size_t bytes;
    std::shared_ptr<const Page> data;
  };
  static constexpr u64 kSpill = u64(1) << 32;
  static constexpr u64 kSlotBytes = 8192;
  static constexpr u64 kDerived = u64(1) << 40; // above every spill slot
  void drop(std::list<Cached>::iterator it);
  void trim();

  std::shared_ptr<std::istream> file_;
  std::shared_ptr<const SnapshotIndex> index_;
  std::unique_ptr<FILE, int(*)(FILE*)> scratch_{nullptr, std::fclose};
  u32 nextSlot_ = 0;
  std::vector<u32> free_;
  HashMap<u32, Address> addresses_;
  HashMap<u32, std::pair<u32, u32>> derived_; // node -> derived page, slot
  mutable std::mutex mutex_;
  std::list<Cached> lru_;
  HashMap<u64, std::list<Cached>::iterator> cached_;
  size_t budget_ = 0, bytes_ = 0, readers_ = 0;
  u64 reads_ = 0, evictions_ = 0, writes_ = 0, derivedReads_ = 0;
};

} // namespace cms
