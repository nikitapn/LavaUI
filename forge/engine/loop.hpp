#pragma once
// The engine's one thread, as somewhere others can have things done. The
// world, the camera and the renderer are touched from no other.
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace forge {

class Loop {
 public:
  using Work = std::function<void()>;

  /// Made on the thread that waits.
  Loop() : wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), thread_(std::this_thread::get_id()) {}
  ~Loop() { ::close(wake_); }
  Loop(const Loop&) = delete;
  Loop& operator=(const Loop&) = delete;

  bool here() const { return std::this_thread::get_id() == thread_; }

  /// From any thread. In the order they came.
  void post(Work work) {
    {
      std::lock_guard lock(mutex_);
      work_.push_back(std::move(work));
    }
    const uint64_t one = 1;
    [[maybe_unused]] const auto written = ::write(wake_, &one, sizeof one);
  }

  /// Until something is posted, one of `others` has something, or so long;
  /// then does what was posted.
  void wait(std::vector<pollfd>& others, int milliseconds) {
    others.push_back({wake_, POLLIN, 0});
    ::poll(others.data(), nfds_t(others.size()), milliseconds);
    others.pop_back();
    uint64_t sink;
    [[maybe_unused]] const auto drained = ::read(wake_, &sink, sizeof sink);
    std::vector<Work> now;
    {
      std::lock_guard lock(mutex_);
      now.swap(work_);
    }
    for (const Work& work : now) work();
  }

 private:
  int wake_;
  std::thread::id thread_;
  std::mutex mutex_;
  std::vector<Work> work_;
};

}  // namespace forge
