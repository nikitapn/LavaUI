#include "voxel/cms/page_cache.hpp"

#include <cerrno>
#include <condition_variable>
#include <deque>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace cms::page {
namespace {

std::atomic<long long> testLatencyUs{0};

// Leaked on purpose: detached readers may still be blocked in a read when
// static destructors run at exit. Every task owns the state it touches.
struct IoPool {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<std::function<void()>> queue;

  IoPool() {
    // A few readers keep an NVMe queue busy without competing with meshing.
    for (int i = 0; i < 4; ++i) std::thread([this] { run(); }).detach();
  }
  void run() {
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&] { return !queue.empty(); });
        task = std::move(queue.front());
        queue.pop_front();
      }
      task();
    }
  }
};

IoPool& pool() {
  static IoPool* p = new IoPool;
  return *p;
}

} // namespace

File::File(const std::string& path) : fd_(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
  if (fd_ < 0) throw std::runtime_error("could not open " + path);
}

File::~File() {
  if (fd_ >= 0) ::close(fd_);
}

void File::read(u64 offset, void* data, size_t bytes) const {
  if (const auto us = testLatencyUs.load(std::memory_order_relaxed))
    std::this_thread::sleep_for(std::chrono::microseconds(us));
  auto* p = static_cast<char*>(data);
  while (bytes) {
    const ssize_t n = ::pread(fd_, p, bytes, off_t(offset));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) throw std::runtime_error("voxel page: truncated or unreadable");
    p += n;
    offset += u64(n);
    bytes -= size_t(n);
  }
}

bool File::sameFile(const std::string& path) const {
  struct stat mine{}, other{};
  return ::fstat(fd_, &mine) == 0 && ::stat(path.c_str(), &other) == 0 && mine.st_dev == other.st_dev &&
         mine.st_ino == other.st_ino;
}

void File::setTestLatency(std::chrono::microseconds latency) {
  testLatencyUs.store(latency.count(), std::memory_order_relaxed);
}

void submitIo(std::function<void()> task) {
  auto& p = pool();
  {
    std::lock_guard lock(p.mutex);
    p.queue.push_back(std::move(task));
  }
  p.ready.notify_one();
}

} // namespace cms::page
