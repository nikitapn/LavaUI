#pragma once

// Shared by terrain tiles and edit pages (docs/forge-voxel-paging.md, 7D).
//
// A File reads at an offset without seeking, so any number of threads can
// read one descriptor. A Cache never holds its lock across I/O: the first
// request for a key loads it and later requests for the same key wait for
// that load. Prefetches run the same loads on dedicated I/O threads, so a
// cut that follows the camera finds its pages already decoded.

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "util/types.hpp"

namespace cms::page {

class File {
public:
  explicit File(const std::string& path);
  ~File();
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  // Throws std::runtime_error on a short read.
  void read(u64 offset, void* data, size_t bytes) const;
  // Whether `path` currently names this open file (same device and inode).
  bool sameFile(const std::string& path) const;
  // Delays every read, to test streaming against a slow disk.
  static void setTestLatency(std::chrono::microseconds latency);

private:
  int fd_ = -1;
};

// Runs blocking reads off the compute pool. Tasks must own what they use.
void submitIo(std::function<void()> task);

template <class V>
class Cache : public std::enable_shared_from_this<Cache<V>> {
public:
  using Ptr = std::shared_ptr<const V>;
  // Returns the value and the bytes it keeps resident. May throw; the
  // exception reaches every request waiting for that key, and the next
  // request tries again.
  using Load = std::function<std::pair<Ptr, size_t>()>;
  struct Request {
    u64 key;
    size_t storedBytes; // counted against the read-ahead budget
    Load load;
  };
  struct Stats {
    size_t bytes = 0;
    u64 reads = 0;          // loads made by a request, including prefetch misses
    u64 evictions = 0;
    u64 prefetchReads = 0;  // loads made ahead of any request
    u64 prefetchHits = 0;   // requests served by one of those, ready or in flight
  };

  Ptr get(u64 key, const Load& load) {
    std::unique_lock lock(mutex_);
    if (const auto it = ready_.find(key); it != ready_.end()) {
      recent_.splice(recent_.begin(), recent_, it->second.position);
      if (it->second.prefetched) {
        it->second.prefetched = false;
        ++stats_.prefetchHits;
      }
      return it->second.value;
    }
    if (const auto it = inflight_.find(key); it != inflight_.end()) {
      auto future = it->second.future;
      if (it->second.prefetched) {
        it->second.prefetched = false;
        ++stats_.prefetchHits;
      }
      lock.unlock();
      return future.get();
    }
    return loadLocked(key, load, lock, false);
  }

  // Queues loads in the given order (put the most urgent first). Loads queued
  // by an earlier speculative call that have not started yet are dropped, so
  // the queue follows the latest prediction. Stops at `budget` stored bytes.
  // A non-speculative call only starts reads a caller is about to request:
  // it cancels nothing, cannot be cancelled and counts as ordinary reads.
  void prefetch(std::vector<Request> requests, size_t budget, bool speculative = true) {
    u64 generation = 0, epoch;
    {
      std::lock_guard lock(mutex_);
      if (speculative) generation = ++generation_;
      epoch = epoch_;
    }
    size_t queued = 0;
    std::weak_ptr<Cache> self = this->shared_from_this();
    for (auto& r : requests) {
      if (queued + r.storedBytes > budget) break;
      {
        std::lock_guard lock(mutex_);
        if (ready_.contains(r.key) || inflight_.contains(r.key)) continue;
      }
      queued += r.storedBytes;
      submitIo([self, generation, epoch, key = r.key, load = std::move(r.load)] {
        const auto cache = self.lock();
        if (!cache) return;
        std::unique_lock lock(cache->mutex_);
        if ((generation && generation != cache->generation_) || epoch != cache->epoch_ || cache->ready_.contains(key) ||
            cache->inflight_.contains(key))
          return;
        try {
          cache->loadLocked(key, load, lock, generation != 0);
        } catch (...) {
          // A request that needs this key reports the error itself.
        }
      });
    }
  }

  // Forget everything, including loads in flight, when keys change meaning
  // (another file). Queued speculative loads are cancelled.
  void clear() {
    std::lock_guard lock(mutex_);
    ++epoch_;
    ++generation_;
    inflight_.clear();
    ready_.clear();
    recent_.clear();
    stats_.bytes = 0;
  }

  void erase(u64 key) {
    std::lock_guard lock(mutex_);
    if (const auto it = ready_.find(key); it != ready_.end()) drop(it);
  }
  void setBudget(size_t bytes) {
    std::lock_guard lock(mutex_);
    budget_ = bytes;
    trim();
  }
  // Keep at least this many entries, one per worker reading in a batch.
  void setReaders(size_t readers) {
    std::lock_guard lock(mutex_);
    readers_ = readers;
    trim();
  }
  Stats stats() const {
    std::lock_guard lock(mutex_);
    return stats_;
  }
  size_t budget() const {
    std::lock_guard lock(mutex_);
    return budget_;
  }
  size_t size() const {
    std::lock_guard lock(mutex_);
    return ready_.size();
  }

private:
  struct Entry {
    Ptr value;
    size_t bytes;
    typename std::list<u64>::iterator position;
    bool prefetched;
  };
  struct Pending {
    std::shared_future<Ptr> future;
    bool prefetched;
    u64 epoch;
  };
  using Map = ankerl::unordered_dense::map<u64, Entry>;

  Ptr loadLocked(u64 key, const Load& load, std::unique_lock<std::mutex>& lock, bool prefetched) {
    std::promise<Ptr> promise;
    const u64 epoch = epoch_;
    inflight_[key] = {promise.get_future().share(), prefetched, epoch};
    lock.unlock();
    std::pair<Ptr, size_t> result;
    try {
      result = load();
    } catch (...) {
      lock.lock();
      if (epoch == epoch_) inflight_.erase(key);
      promise.set_exception(std::current_exception());
      throw;
    }
    lock.lock();
    // A clear() since the load began means the key now names other bytes.
    // Hand the value to whoever waited for it, but do not keep it.
    if (epoch != epoch_) {
      promise.set_value(result.first);
      return result.first;
    }
    const bool unclaimed = inflight_.at(key).prefetched;
    inflight_.erase(key);
    recent_.push_front(key);
    ready_[key] = {result.first, result.second, recent_.begin(), prefetched && unclaimed};
    stats_.bytes += result.second;
    ++(prefetched ? stats_.prefetchReads : stats_.reads);
    trim();
    promise.set_value(result.first);
    return result.first;
  }

  void drop(typename Map::iterator it) {
    stats_.bytes -= it->second.bytes;
    recent_.erase(it->second.position);
    ready_.erase(it);
    ++stats_.evictions;
  }

  void trim() {
    while (stats_.bytes > budget_ && ready_.size() > readers_) drop(ready_.find(recent_.back()));
  }

  mutable std::mutex mutex_;
  Map ready_;
  ankerl::unordered_dense::map<u64, Pending> inflight_;
  std::list<u64> recent_;
  size_t budget_ = 0, readers_ = 0;
  u64 generation_ = 0, epoch_ = 0;
  Stats stats_;
};

} // namespace cms::page
