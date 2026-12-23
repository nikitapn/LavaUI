#include "control_plane.hpp"

#include <nprpc/session_context.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <optional>
#include <mutex>
#include <thread>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <wayland-server-core.h>

#include "config.hpp"
#include "gen/lava.hpp"
#include "ipc/pixel_arena.hpp"
#include "render/draw_command.hpp"
#include "wlr.hpp"

namespace lava {
namespace {

/// The compositor's Wayland event loop, as somewhere work can be sent.
///
/// Nothing the compositor owns is thread-safe — wlroots least of all, and the
/// Vulkan device behind canvas not much more — so anything arriving on an RPC
/// thread has to reach the loop before it touches any of it. An eventfd
/// registered as a loop source is how: enqueue, write a byte, and the loop
/// wakes and drains.
///
/// The same shape as LavaUI's `MainQueue`, which
/// is not a coincidence — every one of those exists because a renderer's state
/// belongs to one thread and its inputs do not.
class LoopQueue {
 public:
  bool start(wl_event_loop *loop) {
    loopThread_ = std::this_thread::get_id();
    fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd_ < 0) return false;
    source_ = wl_event_loop_add_fd(loop, fd_, WL_EVENT_READABLE, on_readable,
                                   this);
    return source_ != nullptr;
  }

  ~LoopQueue() {
    if (source_) wl_event_source_remove(source_);
    if (fd_ >= 0) ::close(fd_);
  }

  /// Safe from any thread.
  void post(std::function<void()> work) {
    {
      std::lock_guard lock(mutex_);
      pending_.push_back(std::move(work));
    }
    // Outside the lock: the write wakes the loop, and holding a lock across it
    // would let an RPC thread block on the loop's own use of the same lock.
    const uint64_t one = 1;
    [[maybe_unused]] ssize_t ignored = ::write(fd_, &one, sizeof(one));
  }

  bool onLoopThread() const {
    return std::this_thread::get_id() == loopThread_;
  }

  /// Runs `work` on the loop and waits for its answer. For a worker that has
  /// something to do there in the middle of something it does not — `Images`
  /// decoding between two visits. Inline when already on the loop, which
  /// would otherwise wait for itself. Exceptions come back with the answer.
  ///
  /// Never from the loop to a worker and back: the loop does not wait on
  /// anyone, which is what makes waiting on it safe.
  template <typename F>
  auto call(F &&work) -> decltype(work()) {
    using Result = decltype(work());
    if (onLoopThread()) return work();
    auto done = std::make_shared<std::promise<Result>>();
    auto answer = done->get_future();
    post([done, &work] {
      try {
        if constexpr (std::is_void_v<Result>) {
          work();
          done->set_value();
        } else {
          done->set_value(work());
        }
      } catch (...) {
        done->set_exception(std::current_exception());
      }
    });
    return answer.get();
  }

 private:
  static int on_readable(int fd, uint32_t, void *data) {
    uint64_t count = 0;
    [[maybe_unused]] ssize_t ignored = ::read(fd, &count, sizeof(count));
    static_cast<LoopQueue *>(data)->drain();
    return 0;
  }

  void drain() {
    std::vector<std::function<void()>> work;
    {
      std::lock_guard lock(mutex_);
      work.swap(pending_);
    }
    // Outside the lock, so work that posts more work does not deadlock.
    for (auto &item : work) item();
  }

  int fd_ = -1;
  wl_event_source *source_ = nullptr;
  std::mutex mutex_;
  std::vector<std::function<void()>> pending_;
  std::thread::id loopThread_{};
};

/// One subscriber's outbound stream, with a thread of its own.
///
/// The rule this exists to enforce: **a client can only ever hurt itself**. A
/// write into a shared-memory ring waits when the ring is full, and a client
/// that has stopped reading — usually because it crashed a moment ago and its
/// session has not been reaped yet — never drains one. Anywhere that write
/// happens on a thread somebody else depends on, one dead shell stops the
/// desktop: on the Wayland loop it stops every client's calls, and on a broker
/// thread shared between subscribers it stops the *other* shells from being
/// told anything.
///
/// So every subscription owns a thread and a queue. `post` is what the rest of
/// the compositor calls, and it takes a lock, appends, and returns.
///
/// `Coalesce` says what to do when the queue is not empty: state messages —
/// the focused window, the window list — keep only the newest, because an
/// older one is simply wrong. Events do not merge, because each is a fact and
/// dropping one loses a keystroke.
template <typename T, bool Coalesce>
class StreamPump {
 public:
  explicit StreamPump(nprpc::StreamWriter<T> &&writer)
      : writer_(std::move(writer)), worker_([this] { run(); }) {}

  ~StreamPump() {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_all();
    worker_.join();
  }

  StreamPump(const StreamPump &) = delete;
  StreamPump &operator=(const StreamPump &) = delete;

  /// Queues one message. Never writes, and therefore never blocks.
  void post(T value) {
    {
      std::lock_guard lock(mutex_);
      if (closed_) return;
      if constexpr (Coalesce) {
        queue_.clear();
      } else if (queue_.size() >= kMaxQueued) {
        // Deep enough that a busy frame never trims, shallow enough that a
        // client which stopped reading cannot cost real memory. The oldest
        // goes, because the newest events are the ones still worth having.
        queue_.pop_front();
      }
      queue_.push_back(std::move(value));
    }
    wake_.notify_one();
  }

  /// Ends the stream. Safe to call twice — a surface can end from either side.
  void close() {
    {
      std::lock_guard lock(mutex_);
      if (closed_) return;
      closed_ = true;
      queue_.clear();
    }
    wake_.notify_all();
  }

  bool done() {
    std::lock_guard lock(mutex_);
    return closed_ || writer_.is_done();
  }

 private:
  void run() {
    for (;;) {
      T value;
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [this] { return stop_ || closed_ || !queue_.empty(); });
        if (stop_) return;
        if (closed_) {
          // The writer is this thread's to touch, so the stream is finished
          // here rather than by whoever asked for it.
          writer_.close();
          return;
        }
        value = std::move(queue_.front());
        queue_.pop_front();
      }
      // Outside the lock and on nobody else's thread: a write that blocks here
      // delays this one subscriber and nothing else in the compositor.
      if (!writer_.write(value)) {
        // The transport refused it — a shared memory ring the client stopped
        // draining, or a session already gone. Either way this subscription
        // is over; carrying on would serialise frames into a wall and hold a
        // thread doing it. The broker notices via done() and drops us.
        std::lock_guard lock(mutex_);
        closed_ = true;
        queue_.clear();
        return;
      }
    }
  }

  static constexpr size_t kMaxQueued = 4096;

  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<T> queue_;
  bool closed_ = false;
  bool stop_ = false;
  nprpc::StreamWriter<T> writer_;
  std::thread worker_;
};

/// One client's input subscription.
struct Subscriber {
  explicit Subscriber(nprpc::StreamWriter<InputEvent> &&w)
      : pump(std::move(w)) {}

  void send(const InputEvent &event) { pump.post(event); }
  void close() { pump.close(); }
  bool done() { return pump.done(); }

  StreamPump<InputEvent, false> pump;
};

using SubscriberPtr = std::shared_ptr<Subscriber>;

/// Fans one surface's input out to whoever is subscribed to it.
///
/// Per surface rather than one global broker: coordinates are surface-relative,
/// so an event only means anything alongside the surface it came from. A shared
/// one would have to stamp every event with a surface id and make every client
/// unpick it — paying on every client to undo a mixing that never needed to
/// happen.
class InputBroker {
 public:
  SubscriberPtr subscribe(uint32_t surfaceId, SubscriberPtr sub) {
    std::lock_guard lock(mutex_);
    subscribers_[surfaceId].push_back(sub);
    return sub;
  }

  void unsubscribe(uint32_t surfaceId, const SubscriberPtr &sub) {
    std::lock_guard lock(mutex_);
    auto it = subscribers_.find(surfaceId);
    if (it == subscribers_.end()) return;
    std::erase(it->second, sub);
    if (it->second.empty()) subscribers_.erase(it);
  }

  uint32_t broadcast(uint32_t surfaceId, InputEvent event) {
    std::vector<SubscriberPtr> targets;
    {
      std::lock_guard lock(mutex_);
      auto it = subscribers_.find(surfaceId);
      if (it == subscribers_.end()) return 0;
      event.serial = ++serial_;
      targets = it->second;
    }
    // This runs on the Wayland loop for every pointer motion, and every one of
    // these is a queue append — see `StreamPump`, which is where the promise
    // that it cannot block lives.
    for (const auto &sub : targets) sub->send(event);
    return event.serial;
  }

  /// A serial for an event sent straight to one subscriber rather than
  /// through `broadcast` — the opening `Resize`. It has to come from the same
  /// sequence, because the client acks the newest serial it has seen and the
  /// compositor compares that against this one.
  uint32_t nextSerial() {
    std::lock_guard lock(mutex_);
    return ++serial_;
  }

  void closeAll(uint32_t surfaceId) {
    std::vector<SubscriberPtr> targets;
    {
      std::lock_guard lock(mutex_);
      auto it = subscribers_.find(surfaceId);
      if (it == subscribers_.end()) return;
      targets = std::move(it->second);
      subscribers_.erase(it);
    }
    for (const auto &sub : targets) sub->close();
  }

 private:
  std::mutex mutex_;
  std::unordered_map<uint32_t, std::vector<SubscriberPtr>> subscribers_;
  /// Monotonic per compositor rather than per subscription. The client only
  /// uses it to say how far it has got, and a number that never repeats
  /// answers that just as well as one that restarts.
  uint32_t serial_ = 0;
};

/// One panel's "is anything in the way of me" subscription.
///
/// Remembers what it was last told, which is what turns a recompute on every
/// window move into a message only when the answer changes. The state lives
/// per subscriber rather than per panel because two subscribers to the same
/// panel may have joined at different times, and the one that joined second
/// has been told nothing yet.
struct AreaWatcher {
  explicit AreaWatcher(nprpc::StreamWriter<PanelArea> &&w)
      : pump(std::move(w)) {}

  /// Sends only what is news. True when something went out.
  bool sendIfChanged(bool covered) {
    if (sent && lastCovered == covered) return false;
    sent = true;
    lastCovered = covered;
    PanelArea area{};
    area.serial = ++serial;
    area.covered = covered;
    pump.post(area);
    return true;
  }

  void close() { pump.close(); }
  bool done() { return pump.done(); }

  // Coalescing, like every other state stream: if a client is slow, the
  // newest answer is the only one worth having.
  StreamPump<PanelArea, true> pump;
  uint32_t serial = 0;
  bool sent = false;
  bool lastCovered = false;
};

using AreaWatcherPtr = std::shared_ptr<AreaWatcher>;

/// Panel-area subscriptions, keyed by the panel they are about.
///
/// The same shape as `InputBroker` and for the same reason: this is the other
/// per-surface stream, and both are torn down by the surface going away.
class AreaBroker {
 public:
  void subscribe(uint32_t surfaceId, const AreaWatcherPtr &sub) {
    std::lock_guard lock(mutex_);
    subscribers_[surfaceId].push_back(sub);
  }

  void unsubscribe(uint32_t surfaceId, const AreaWatcherPtr &sub) {
    std::lock_guard lock(mutex_);
    auto it = subscribers_.find(surfaceId);
    if (it == subscribers_.end()) return;
    std::erase(it->second, sub);
    if (it->second.empty()) subscribers_.erase(it);
  }

  void closeAll(uint32_t surfaceId) {
    std::vector<AreaWatcherPtr> targets;
    {
      std::lock_guard lock(mutex_);
      auto it = subscribers_.find(surfaceId);
      if (it == subscribers_.end()) return;
      targets = std::move(it->second);
      subscribers_.erase(it);
    }
    for (const auto &sub : targets) sub->close();
  }

  /// Every subscribed panel, once each. The copy is what lets `answer` run
  /// outside the lock — it computes against the scene, and the scene is the
  /// loop's.
  std::vector<uint32_t> panels() {
    std::lock_guard lock(mutex_);
    std::vector<uint32_t> ids;
    ids.reserve(subscribers_.size());
    for (const auto &entry : subscribers_) ids.push_back(entry.first);
    return ids;
  }

  void tell(uint32_t surfaceId, bool covered) {
    std::vector<AreaWatcherPtr> targets;
    {
      std::lock_guard lock(mutex_);
      auto it = subscribers_.find(surfaceId);
      if (it == subscribers_.end()) return;
      targets = it->second;
    }
    for (const auto &sub : targets) sub->sendIfChanged(covered);
  }

 private:
  std::mutex mutex_;
  std::unordered_map<uint32_t, std::vector<AreaWatcherPtr>> subscribers_;
};

/// One panel's focus subscription.
struct FocusWatcher {
  explicit FocusWatcher(nprpc::StreamWriter<ActiveWindow> &&w)
      : pump(std::move(w)) {}

  void send(const ActiveWindow &window) { pump.post(window); }
  void close() { pump.close(); }
  bool done() { return pump.done(); }

  StreamPump<ActiveWindow, true> pump;
};

using FocusWatcherPtr = std::shared_ptr<FocusWatcher>;

/// One shell's window-list subscription.
struct ListWatcher {
  explicit ListWatcher(nprpc::StreamWriter<WindowList> &&w)
      : pump(std::move(w)) {}

  void send(const WindowList &list) { pump.post(list); }
  void close() { pump.close(); }
  bool done() { return pump.done(); }

  StreamPump<WindowList, true> pump;
};

using ListWatcherPtr = std::shared_ptr<ListWatcher>;

/// Everyone watching one fact about the whole desktop.
///
/// Focus and the window list are the same shape — one value, every subscriber
/// gets it, the newest wins — so they are the same class twice rather than two
/// classes that drift.
template <typename Watcher, typename Message>
class StateBroker {
 public:
  void subscribe(const std::shared_ptr<Watcher> &watcher) {
    std::lock_guard lock(mutex_);
    watchers_.push_back(watcher);
  }

  void unsubscribe(const std::shared_ptr<Watcher> &watcher) {
    std::lock_guard lock(mutex_);
    std::erase(watchers_, watcher);
  }

  void broadcast(const Message &message) {
    std::vector<std::shared_ptr<Watcher>> targets;
    {
      std::lock_guard lock(mutex_);
      std::erase_if(watchers_, [](const std::shared_ptr<Watcher> &w) {
        return w->done();
      });
      targets = watchers_;
    }
    for (const auto &watcher : targets) watcher->send(message);
  }

  bool empty() {
    std::lock_guard lock(mutex_);
    return watchers_.empty();
  }

 private:
  std::mutex mutex_;
  std::vector<std::shared_ptr<Watcher>> watchers_;
};

using FocusBroker = StateBroker<FocusWatcher, ActiveWindow>;
using ListBroker = StateBroker<ListWatcher, WindowList>;

struct ThemeWatcher {
  explicit ThemeWatcher(nprpc::StreamWriter<SystemTheme> &&w)
      : pump(std::move(w)) {}

  void send(const SystemTheme &theme) { pump.post(theme); }
  void close() { pump.close(); }
  bool done() { return pump.done(); }

  StreamPump<SystemTheme, true> pump;
};

using ThemeWatcherPtr = std::shared_ptr<ThemeWatcher>;
using ThemeBroker = StateBroker<ThemeWatcher, SystemTheme>;


struct MenuWatcher {
  explicit MenuWatcher(nprpc::StreamWriter<MenuRequest> &&w)
      : pump(std::move(w)) {}

  void send(const MenuRequest &request) { pump.post(request); }
  void close() { pump.close(); }
  bool done() { return pump.done(); }

  // Coalescing, like the state streams and for a sharper reason: two menus
  // cannot be open at once. A client far enough behind to have two queued has
  // already had the first one superseded on the compositor's side, and
  // drawing it would put a menu on screen that answers for a click the user
  // made twice ago.
  StreamPump<MenuRequest, true> pump;
};

using MenuWatcherPtr = std::shared_ptr<MenuWatcher>;


struct ChoiceWatcher {
  explicit ChoiceWatcher(nprpc::StreamWriter<MenuChoice> &&w)
      : pump(std::move(w)) {}

  void send(uint32_t serial, uint32_t chosen) {
    MenuChoice choice{};
    choice.serial = serial;
    choice.chosen = chosen;
    pump.post(choice);
  }

  void close() { pump.close(); }
  bool done() { return pump.done(); }

  // Not coalescing, unlike every other stream in this file. These are not
  // state: two menus answered in quick succession are two answers, and
  // merging them would drop a command the user gave.
  StreamPump<MenuChoice, false> pump;
};

using ChoiceWatcherPtr = std::shared_ptr<ChoiceWatcher>;

/// Where a client's own menu answers go, keyed by the surface that asked.
///
/// `AreaBroker`'s shape, and per-surface for the reason `MenuBroker` is not:
/// that one is the desktop's single menu *renderer*, and this is every panel
/// that has menus of its own. Two docks would each get their own answers.
class ChoiceBroker {
 public:
  void subscribe(uint32_t surfaceId, const ChoiceWatcherPtr &sub) {
    std::lock_guard lock(mutex_);
    subscribers_[surfaceId].push_back(sub);
  }

  void unsubscribe(uint32_t surfaceId, const ChoiceWatcherPtr &sub) {
    std::lock_guard lock(mutex_);
    auto it = subscribers_.find(surfaceId);
    if (it == subscribers_.end()) return;
    std::erase(it->second, sub);
    if (it->second.empty()) subscribers_.erase(it);
  }

  /// Whether anybody is listening for this surface — what `OpenMenu` refuses
  /// on, so a menu is never opened for an answer that would go nowhere.
  bool subscribed(uint32_t surfaceId) {
    std::lock_guard lock(mutex_);
    auto it = subscribers_.find(surfaceId);
    if (it == subscribers_.end()) return false;
    for (const auto &sub : it->second) {
      if (!sub->done()) return true;
    }
    return false;
  }

  /// True when the answer went to somebody.
  bool send(uint32_t surfaceId, uint32_t serial, uint32_t chosen) {
    std::vector<ChoiceWatcherPtr> targets;
    {
      std::lock_guard lock(mutex_);
      auto it = subscribers_.find(surfaceId);
      if (it == subscribers_.end()) return false;
      for (const auto &sub : it->second) {
        if (!sub->done()) targets.push_back(sub);
      }
    }
    for (const auto &target : targets) target->send(serial, chosen);
    return !targets.empty();
  }

  void closeAll(uint32_t surfaceId) {
    std::vector<ChoiceWatcherPtr> closing;
    {
      std::lock_guard lock(mutex_);
      auto it = subscribers_.find(surfaceId);
      if (it == subscribers_.end()) return;
      closing = std::move(it->second);
      subscribers_.erase(it);
    }
    for (const auto &sub : closing) sub->close();
  }

 private:
  std::mutex mutex_;
  std::unordered_map<uint32_t, std::vector<ChoiceWatcherPtr>> subscribers_;
};

/// The one context-menu client.
///
/// Not a `StateBroker`: this is the single subscription on this interface
/// where a second subscriber would be *wrong* rather than merely redundant.
/// Two processes drawing the desktop's context menu is not a configuration
/// with a right answer — the compositor holds one grab and expects one reply
/// — so the second one is refused at `SubscribeMenu` and finds out
/// immediately, instead of both of them drawing and one of them being
/// ignored.
class MenuBroker {
 public:
  /// False when somebody already has it.
  bool claim(uint32_t surfaceId, const MenuWatcherPtr &watcher) {
    std::lock_guard lock(mutex_);
    if (watcher_ != nullptr && !watcher_->done()) return false;
    watcher_ = watcher;
    surfaceId_ = surfaceId;
    return true;
  }

  void release(const MenuWatcherPtr &watcher) {
    std::lock_guard lock(mutex_);
    if (watcher_ != watcher) return;
    watcher_ = nullptr;
    surfaceId_ = 0;
  }

  /// The menu surface of whoever holds it, or 0.
  uint32_t surfaceId() {
    std::lock_guard lock(mutex_);
    return watcher_ != nullptr ? surfaceId_ : 0;
  }

  /// Queues a menu. False when nobody is subscribed.
  bool send(const MenuRequest &request) {
    MenuWatcherPtr target;
    {
      std::lock_guard lock(mutex_);
      if (watcher_ == nullptr || watcher_->done()) return false;
      target = watcher_;
    }
    target->send(request);
    return true;
  }

 private:
  std::mutex mutex_;
  MenuWatcherPtr watcher_;
  uint32_t surfaceId_ = 0;
};

struct LockWatcher {
  explicit LockWatcher(nprpc::StreamWriter<LockState> &&w)
      : pump(std::move(w)) {}

  void send(const LockState &state) { pump.post(state); }
  void close() { pump.close(); }
  bool done() { return pump.done(); }

  // Coalescing: this is state, and a lock screen behind by two answers wants
  // the newer one.
  StreamPump<LockState, true> pump;
};

using LockWatcherPtr = std::shared_ptr<LockWatcher>;

/// The one lock screen listening, if any.
///
/// `MenuBroker`'s shape, except that a newcomer replaces whoever was there
/// rather than being refused. Only the process holding the lock's token can
/// make a lock surface at all, so a second subscriber is that process again —
/// restarted after a crash, with the old stream not yet noticed as dead.
class LockBroker {
 public:
  void claim(uint32_t surfaceId, const LockWatcherPtr &watcher) {
    LockWatcherPtr previous;
    {
      std::lock_guard lock(mutex_);
      previous = std::move(watcher_);
      watcher_ = watcher;
      surfaceId_ = surfaceId;
    }
    if (previous != nullptr && previous != watcher) previous->close();
  }

  void release(const LockWatcherPtr &watcher) {
    std::lock_guard lock(mutex_);
    if (watcher_ != watcher) return;
    watcher_ = nullptr;
    surfaceId_ = 0;
  }

  bool send(const LockState &state) {
    LockWatcherPtr target;
    {
      std::lock_guard lock(mutex_);
      if (watcher_ == nullptr || watcher_->done()) return false;
      target = watcher_;
    }
    target->send(state);
    return true;
  }

 private:
  std::mutex mutex_;
  LockWatcherPtr watcher_;
  uint32_t surfaceId_ = 0;
};

/// How the renderer names a file decoded at a given cap — and *which version*
/// of that file it is.
///
/// The first half is the spelling `ImageStore.key` uses on the client, so a
/// stall in one cache can be read against the other without translating. The
/// `#size-mtime` suffix is this side only, and it is not cosmetic: the
/// compositor outlives every client, so a path it decoded once would otherwise
/// name those pixels for the rest of the session. A client that writes the
/// file and reopens it — an image viewer saving a rotation, which is where
/// this was found — got the picture back the way it used to be, as did every
/// *other* client naming the same path, and restarting the app did not help
/// because the stale copy was never in the app.
///
/// Size and modification time rather than a hash of the contents: hashing
/// means reading the whole file on every registration, which is the exact cost
/// the cache exists to avoid. This is what build systems key on, for the same
/// reason. Nanosecond mtime, so two writes within one second are still two
/// different images.
///
/// Rewriting a file repeatedly therefore leaves the superseded textures
/// resident. That is correct rather than leaked: they age out against the byte
/// budget like any other standalone image, and dropping one on sight would
/// pull it out from under whichever client is still drawing it.
///
/// A file that cannot be stat'd keeps the bare key. There is nothing to
/// version, and the decode below is about to fail and raise `ImageNotFound`.
/// The wire's word for a turn, in the engine's.
///
/// Two enums with the same four cases rather than one shared type, because the
/// IDL owns what crosses the connection and the engine owns what it can do to
/// a buffer; they are the same today and a `static_cast` would work today, and
/// that is exactly the kind of agreement that stops being true silently.
canvas::ImageTurn asEngineTurn(ImageTurn turn) {
  switch (turn) {
    case ImageTurn::clockwise: return canvas::ImageTurn::clockwise;
    case ImageTurn::half: return canvas::ImageTurn::half;
    case ImageTurn::anticlockwise: return canvas::ImageTurn::anticlockwise;
    case ImageTurn::none: break;
  }
  return canvas::ImageTurn::none;
}

std::string image_key(const std::string &path, uint32_t maxPixelSize,
                      canvas::ImageTurn turn) {
  // 0 is the native decode and adds no cap segment, so a caller that never
  // caps anything gets the path plus the version suffix and nothing else.
  std::string key = maxPixelSize == 0
                        ? path
                        : path + "@" + std::to_string(maxPixelSize);
  // Likewise the turn: no segment when there is none, so every existing key
  // spells the same as it did and two clients that both want a picture the
  // right way up still share one texture. A turned one is a *different*
  // texture, which is the whole reason this is in the name.
  switch (turn) {
    case canvas::ImageTurn::clockwise: key += "+90"; break;
    case canvas::ImageTurn::half: key += "+180"; break;
    case canvas::ImageTurn::anticlockwise: key += "+270"; break;
    case canvas::ImageTurn::none: break;
  }
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return key;
  key += "#";
  key += std::to_string(static_cast<long long>(st.st_size));
  key += "-";
  key += std::to_string(static_cast<long long>(st.st_mtim.tv_sec));
  key += ".";
  key += std::to_string(static_cast<long>(st.st_mtim.tv_nsec));
  return key;
}

/// How bytes with no path are named: a hash of the content.
///
/// Derived from the bytes that arrived rather than taken from the caller. A
/// name is a claim about a namespace the compositor does not own — two clients
/// that both call their icon "logo" must not be handed each other's texture —
/// and the bytes are the one part of that claim it can check.
///
/// FNV-1a with the length mixed in, matching `ImageStore.contentKey` exactly,
/// so both sides of the same image agree on what it is called. A collision
/// means two unrelated images share a texture; it takes on the order of 2³²
/// distinct images in one session to become likely, which is why 64 bits is
/// enough for a desktop and would not be for an untrusted store.
std::string image_content_key(const uint8_t *bytes, size_t count,
                              uint32_t maxPixelSize) {
  uint64_t hash = 0xcbf2'9ce4'8422'2325ull;
  for (size_t i = 0; i < count; ++i) {
    hash ^= bytes[i];
    hash *= 0x0000'0100'0000'01b3ull;
  }
  char hex[17];
  std::snprintf(hex, sizeof(hex), "%llx",
                static_cast<unsigned long long>(hash));
  return "mem:" + std::string(hex) + "-" + std::to_string(count) + "-" +
         std::to_string(maxPixelSize);
}

/// How a raw-pixel upload is named: a counter, never content.
///
/// No other key starts this way, and `dropImageUser` reads the prefix to
/// *discard* such a texture rather than park it: nothing can ever name it
/// again, so a dormant copy would only be memory the budget has to notice.
constexpr std::string_view kPixelKeyPrefix = "pixels:";

std::string pixel_key() {
  static std::atomic<uint64_t> next{1};
  return std::string(kPixelKeyPrefix) + std::to_string(next.fetch_add(1));
}

canvas::ipc::PixelFormat asArenaFormat(PixelFormat format) {
  // Value for value, but spelled out: an unknown wire value has to fail the
  // layout check rather than become a valid format by accident.
  switch (format) {
    case PixelFormat::rgba8: return canvas::ipc::PixelFormat::Rgba8;
    case PixelFormat::bgra8: return canvas::ipc::PixelFormat::Bgra8;
    case PixelFormat::rgbx8: return canvas::ipc::PixelFormat::Rgbx8;
    case PixelFormat::bgrx8: return canvas::ipc::PixelFormat::Bgrx8;
  }
  return static_cast<canvas::ipc::PixelFormat>(~0u);
}

/// The pixel arenas clients attached, by handle.
///
/// Locked rather than loop-only like the image tables, because almost all of
/// its traffic is on RPC workers: attach, detach and every read come through
/// `Images`, and only a session ending arrives from the loop. A reader is
/// shared out for the length of one read, so a detach racing an upload closes
/// the file after the read rather than under it.
class PixelArenas {
 public:
  /// Each is an open file in the compositor, and a client needs one, or two
  /// for the moment it moves to a bigger one.
  static constexpr size_t kPerSession = 4;

  /// The handle, or 0 if the name would not open or the session has its fill.
  uint32_t attach(const void *session, const std::string &name) {
    canvas::ipc::PixelArenaReader reader;
    if (!reader.open(name)) return 0;
    std::lock_guard lock(mutex_);
    size_t held = 0;
    for (const auto &[handle, entry] : arenas_) held += entry.session == session;
    if (held >= kPerSession) {
      wlr_log(WLR_ERROR, "pixel arena %s refused: a client may hold %zu",
              name.c_str(), kPerSession);
      return 0;
    }
    if (next_ == 0) next_ = 1;
    const uint32_t handle = next_++;
    arenas_.emplace(handle,
                    Entry{session, std::make_shared<const canvas::ipc::PixelArenaReader>(
                                       std::move(reader))});
    return handle;
  }

  /// Only the session's own: a handle is a small integer, and guessing
  /// another client's must not close it.
  void detach(const void *session, uint32_t handle) {
    std::lock_guard lock(mutex_);
    auto it = arenas_.find(handle);
    if (it != arenas_.end() && it->second.session == session) arenas_.erase(it);
  }

  /// Null unless `handle` is one `session` attached. Reading another
  /// client's pixels by guessing its handle is the thing this refuses.
  std::shared_ptr<const canvas::ipc::PixelArenaReader>
  find(const void *session, uint32_t handle) const {
    std::lock_guard lock(mutex_);
    auto it = arenas_.find(handle);
    if (it == arenas_.end() || it->second.session != session) return nullptr;
    return it->second.reader;
  }

  /// Closes everything `session` still had attached.
  size_t dropSession(const void *session) {
    std::lock_guard lock(mutex_);
    return std::erase_if(arenas_, [session](const auto &item) {
      return item.second.session == session;
    });
  }

 private:
  struct Entry {
    const void *session = nullptr;
    std::shared_ptr<const canvas::ipc::PixelArenaReader> reader;
  };
  mutable std::mutex mutex_;
  std::unordered_map<uint32_t, Entry> arenas_;
  uint32_t next_ = 1;
};

/// Which connection attached which video buffer.
///
/// The imports themselves live in the renderer and are touched on the loop
/// only; this is the part RPC workers need — "is this handle yours" — so it
/// is locked, like `PixelArenas`. A handle is a small integer, and naming
/// another client's must neither show nor drop its frames.
class VideoLeases {
 public:
  /// Forge can have two targets with three buffers each. Replacing its
  /// Vulkan device requires one new set per target before retiring either.
  static constexpr size_t kPerSession = 12;

  bool full(const void *session) const {
    std::lock_guard lock(mutex_);
    size_t held = 0;
    for (const auto &[handle, owner] : owners_) held += owner == session;
    return held >= kPerSession;
  }

  void add(const void *session, uint32_t handle) {
    std::lock_guard lock(mutex_);
    owners_[handle] = session;
  }

  bool owns(const void *session, uint32_t handle) const {
    std::lock_guard lock(mutex_);
    auto it = owners_.find(handle);
    return it != owners_.end() && it->second == session;
  }

  /// Forgets `handle` if `session` holds it; true if it did.
  bool remove(const void *session, uint32_t handle) {
    std::lock_guard lock(mutex_);
    auto it = owners_.find(handle);
    if (it == owners_.end() || it->second != session) return false;
    owners_.erase(it);
    return true;
  }

  /// Everything `session` held, forgotten.
  std::vector<uint32_t> dropSession(const void *session) {
    std::lock_guard lock(mutex_);
    std::vector<uint32_t> dropped;
    std::erase_if(owners_, [&](const auto &item) {
      if (item.second != session) return false;
      dropped.push_back(item.first);
      return true;
    });
    return dropped;
  }

 private:
  mutable std::mutex mutex_;
  std::unordered_map<uint32_t, const void *> owners_;
};

InputEvent make_event(uint32_t kind, float x, float y, int32_t button,
                      int32_t mods) {
  InputEvent event{};
  event.kind = kind;
  event.x = x;
  event.y = y;
  event.button = button;
  event.mods = mods;
  return event;
}

class CompositorImpl final : public ICompositor_Servant {
 public:
  CompositorImpl(CompositorHost &host, LoopQueue &loop, InputBroker &broker,
                 FocusBroker &focus, ListBroker &windows, ThemeBroker &theme,
                 AreaBroker &areas, MenuBroker &menu, ChoiceBroker &choices,
                 LockBroker &lock)
      : host_(host), loop_(loop), broker_(broker), focus_(focus),
        windows_(windows), theme_(theme), areas_(areas), menu_(menu),
        choices_(choices), lock_(lock) {}

  // ─── Resources ───────────────────────────────────────────────────────────

  uint32_t RegisterFont(nprpc::flat::Span<char> path, uint32_t pixelSize26_6,
                        uint32_t faceIndex, uint32_t rasterFlags) override {
    const std::string file{path};
    const int id =
        host_.registerFont(file, pixelSize26_6, faceIndex, rasterFlags);
    if (id < 0) throw FontNotFound(file);
    wlr_log(WLR_INFO, "font %d: %.2fpx face %u flags 0x%x '%s'", id,
            static_cast<double>(pixelSize26_6) / 64.0, faceIndex, rasterFlags,
            file.c_str());
    return static_cast<uint32_t>(id);
  }

  ImageInfo RegisterImage(nprpc::flat::Span<char> path, uint32_t maxPixelSize,
                          ImageTurn turn) override {
    const std::string file{path};
    const canvas::ImageTurn quarter = asEngineTurn(turn);
    const std::string key = image_key(file, maxPixelSize, quarter);
    const void *session = callingSession();
    if (const ImageInfo *known = sharedImage(key, session)) return *known;

    uint32_t width = 0, height = 0;
    const int id =
        host_.registerImage(key, file, maxPixelSize, quarter, width, height);
    if (id <= 0) throw ImageNotFound(file);
    return keepImage(key, static_cast<uint32_t>(id), width, height, session);
  }

  ImageInfo RegisterImageData(nprpc::flat::Span<uint8_t> bytes,
                              uint32_t maxPixelSize) override {
    const auto *data = static_cast<const uint8_t *>(bytes.data());
    const std::string key = image_content_key(data, bytes.size(), maxPixelSize);
    const void *session = callingSession();
    if (const ImageInfo *known = sharedImage(key, session)) return *known;

    uint32_t width = 0, height = 0;
    const int id = host_.registerImageData(key, data, bytes.size(),
                                           maxPixelSize, width, height);
    // No path to name, so name what there is: the client knows which call it
    // made, but not that the bytes rather than the transfer were the problem.
    if (id <= 0) {
      throw ImageNotFound("<" + std::to_string(bytes.size()) +
                          " bytes in memory>");
    }
    return keepImage(key, static_cast<uint32_t>(id), width, height, session);
  }

  void ReleaseImage(uint32_t id) override {
    // An id this compositor never handed out, or has already released, is a
    // client that lost track rather than an error — see the IDL.
    auto keyIt = imageKeys_.find(id);
    if (keyIt == imageKeys_.end()) return;
    // Copied, not referenced: `dropImageUser` may erase the entry under it.
    const std::string key = keyIt->second;

    // The polite path. Struck off this session's lease first, so the release
    // that comes when the session ends does not charge for it twice.
    forgetSessionImage(callingSession(), key);
    dropImageUser(key);
  }

  void GetImages(nprpc::detail::flat::ObjectId_Direct images) override {
    nprpc::ObjectId::assign_to_direct(imagesRef_, images);
  }

  /// The `Images` object `GetImages` hands out. Set once, before any client
  /// can have connected.
  void setImagesReference(const nprpc::ObjectId &ref) { imagesRef_ = ref; }

  // The loop's two parts of an `Images` registration. Loop only — `Images`
  // reaches them through `LoopQueue::call` — and each takes the session its
  // caller read during its own dispatch.

  /// Already registered, or still resident on the device: the answer, and
  /// one more user for it. Nullopt means there is a decode to do.
  std::optional<ImageInfo> findImage(const std::string &key,
                                     const void *session) {
    if (const ImageInfo *known = sharedImage(key, session)) return *known;
    uint32_t width = 0, height = 0;
    const int id = host_.reviveImage(key, width, height);
    if (id <= 0) return std::nullopt;
    return keepImage(key, static_cast<uint32_t>(id), width, height, session);
  }

  /// Uploads what a worker decoded. Nullopt if the upload failed.
  ///
  /// Asks again first: two clients — or one, twice — can decode the same key
  /// at once, and the second to arrive is a user of the first one's texture,
  /// not a second texture under the same name.
  std::optional<ImageInfo> storeImage(const std::string &key,
                                      const canvas::DecodedImage &decoded,
                                      const void *session) {
    if (const ImageInfo *known = sharedImage(key, session)) return *known;
    uint32_t width = 0, height = 0;
    const int id = host_.uploadImage(key, decoded, width, height);
    if (id <= 0) return std::nullopt;
    return keepImage(key, static_cast<uint32_t>(id), width, height, session);
  }

  /// The connection the current dispatch is for. Public for `Images`, which
  /// reads it the same way and must read it at the same moment.
  static const void *sessionOfCall() { return callingSession(); }

  /// The pixel arenas `Images` attaches. Kept here so a session ending —
  /// which only this side hears about — closes them with its images.
  PixelArenas &pixelArenas() { return pixelArenas_; }

  /// Video buffers `Images` attached, by connection, for the same reason.
  VideoLeases &videoLeases() { return videoLeases_; }

  /// The renderer, for `Images`' video calls. Loop only, like every use of it.
  CompositorHost &host() { return host_; }

  // ─── Surfaces ────────────────────────────────────────────────────────────

  uint32_t CreateSurface(nprpc::flat::Span<char> arenaId, uint32_t width,
                         uint32_t height, nprpc::flat::Span<char> title,
                         WindowFrame frame,
                         nprpc::flat::Span<char> appId) override {
    const std::string arena{arenaId};
    const uint32_t id = host_.createSurface(arena, width, height,
                                            std::string{title},
                                            frame == WindowFrame::server,
                                            std::string{appId});
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }

  uint32_t CreateDialogSurface(nprpc::flat::Span<char> arenaId, uint32_t width,
                               uint32_t height, nprpc::flat::Span<char> title,
                               WindowFrame frame, nprpc::flat::Span<char> appId,
                               uint32_t parentId) override {
    const std::string arena{arenaId};
    const uint32_t id = host_.createSurface(
        arena, width, height, std::string{title}, frame == WindowFrame::server,
        std::string{appId}, /*dialog=*/true, parentId);
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }

  uint32_t CreatePopupSurface(nprpc::flat::Span<char> arenaId, uint32_t width,
                              uint32_t height, nprpc::flat::Span<char> title,
                              uint32_t parentId, int32_t anchorX,
                              int32_t anchorY, uint32_t anchorW,
                              uint32_t anchorH) override {
    const std::string arena{arenaId};
    const uint32_t id = host_.createPopupSurface(
        arena, width, height, std::string{title}, parentId, anchorX, anchorY,
        anchorW, anchorH);
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }

  uint32_t CreatePanel(nprpc::flat::Span<char> arenaId, PanelEdge edge,
                       uint32_t thickness, nprpc::flat::Boolean reserve,
                       nprpc::flat::Span<char> title,
                       nprpc::flat::Span<char> appId) override {
    const std::string arena{arenaId};
    const uint32_t id =
        host_.createPanel(arena, static_cast<uint32_t>(edge), thickness,
                          static_cast<bool>(reserve), std::string{title},
                          std::string{appId});
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }


  // ─── Context menu ────────────────────────────────────────────────────────

  uint32_t CreateMenuSurface(nprpc::flat::Span<char> arenaId, uint32_t width,
                             uint32_t height,
                             nprpc::flat::Span<char> appId) override {
    const std::string arena{arenaId};
    const uint32_t id =
        host_.createMenuSurface(arena, width, height, std::string{appId});
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }

  nprpc::Task<> SubscribeMenu(
      uint32_t surfaceId,
      nprpc::BidiStream<MenuReply, MenuRequest> stream) override {
    // Not merely "does this exist". A menu subscription is what makes the
    // compositor place a surface under the pointer and grab for it, and doing
    // that to an ordinary window because a client passed the wrong id is a
    // desktop that eats clicks.
    if (!host_.isMenuSurface(surfaceId)) throw SurfaceNotFound(surfaceId);

    auto watcher = std::make_shared<MenuWatcher>(std::move(stream.writer));
    if (!menu_.claim(surfaceId, watcher)) {
      watcher->close();
      wlr_log(WLR_ERROR,
              "menu: surface %u asked to subscribe, but another client "
              "already serves the context menu",
              surfaceId);
      throw SurfaceNotFound(surfaceId);
    }
    wlr_log(WLR_INFO, "menu: surface %u is serving the context menu",
            surfaceId);

    try {
      // The whole reverse half is news here, unlike every other subscription
      // on this interface: the reply *is* the result of the menu. Hopped to
      // the loop rather than acted on here — this resumes on a stream thread,
      // and what a menu item does is window management.
      while (auto reply = co_await stream.reader) {
        const uint32_t serial = reply->serial;
        const uint32_t chosen = reply->chosen;
        loop_.post([this, serial, chosen] { host_.menuChosen(serial, chosen); });
      }
    } catch (...) {
      menu_.release(watcher);
      watcher->close();
      loop_.post([this, surfaceId] { host_.menuClientLeft(surfaceId); });
      throw;
    }
    menu_.release(watcher);
    watcher->close();
    loop_.post([this, surfaceId] { host_.menuClientLeft(surfaceId); });
    co_return;
  }

  uint32_t OpenMenu(
      uint32_t surfaceId, int32_t x, int32_t y,
      nprpc::flat::Span<char> title,
      nprpc::flat::Span_ref<flat::MenuItem, flat::MenuItem_Direct> items)
      override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    // Refused rather than opened blind. A menu for a client that is not
    // listening is a grab the user has to click their way out of, for an
    // answer nobody receives — see `OpenMenu` in the IDL.
    if (!choices_.subscribed(surfaceId)) {
      wlr_log(WLR_ERROR,
              "menu: surface %u asked for a menu without subscribing to the "
              "answers",
              surfaceId);
      return 0;
    }

    std::vector<CompositorHost::MenuEntry> entries;
    entries.reserve(items.size());
    for (auto item : items) {
      CompositorHost::MenuEntry entry;
      // The client's own id, carried and never read: what it means is the
      // client's business, and this compositor's job is to hand it back.
      entry.id = item.id();
      entry.title = std::string{item.title()};
      entry.kind = static_cast<uint32_t>(item.kind());
      entry.checked = item.checked();
      entry.enabled = item.enabled();
      entry.shortcut = std::string{item.shortcut()};
      entry.parent = item.parent();
      entry.icon = std::string{item.icon()};
      entries.push_back(std::move(entry));
    }
    return host_.openClientMenu(surfaceId, x, y, std::string{title}, entries);
  }

  nprpc::Task<> SubscribeMenuChoice(
      uint32_t surfaceId,
      nprpc::BidiStream<MenuChoiceAck, MenuChoice> stream) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);

    auto watcher = std::make_shared<ChoiceWatcher>(std::move(stream.writer));
    choices_.subscribe(surfaceId, watcher);
    // Nothing at subscription: unlike every state stream here there is no
    // "current" menu answer, and the first message is the first menu.
    try {
      while (auto ack = co_await stream.reader) {
        (void)ack;
      }
    } catch (...) {
      choices_.unsubscribe(surfaceId, watcher);
      watcher->close();
      throw;
    }
    choices_.unsubscribe(surfaceId, watcher);
    watcher->close();
    co_return;
  }

  void ShowMenu(uint32_t surfaceId, uint32_t serial, uint32_t width,
                uint32_t height) override {
    if (!host_.showMenu(surfaceId, serial, width, height)) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  uint32_t CreateSubmenuSurface(nprpc::flat::Span<char> arenaId, uint32_t width,
                                uint32_t height) override {
    const std::string arena{arenaId};
    const uint32_t id = host_.createSubmenuSurface(arena, width, height);
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }

  void ShowSubmenu(uint32_t surfaceId, uint32_t parentId, uint32_t serial,
                   int32_t rowX, int32_t rowY, uint32_t rowW, uint32_t rowH,
                   uint32_t width, uint32_t height) override {
    if (!host_.showSubmenu(surfaceId, parentId, serial, rowX, rowY, rowW, rowH,
                           width, height)) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void DestroySurface(uint32_t surfaceId) override {
    if (!host_.destroySurface(surfaceId)) throw SurfaceNotFound(surfaceId);
    broker_.closeAll(surfaceId);
  }

  void BeginMove(uint32_t surfaceId) override {
    if (!host_.beginMove(surfaceId)) throw SurfaceNotFound(surfaceId);
  }

  bool ToggleMaximize(uint32_t surfaceId) override {
    bool maximized = false;
    if (!host_.toggleMaximize(surfaceId, maximized)) {
      throw SurfaceNotFound(surfaceId);
    }
    return maximized;
  }

  void SetMaximized(uint32_t surfaceId, nprpc::flat::Boolean on) override {
    if (!host_.setMaximized(surfaceId, static_cast<bool>(on))) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void Minimize(uint32_t surfaceId) override {
    if (!host_.minimize(surfaceId)) throw SurfaceNotFound(surfaceId);
  }

  void SetAlwaysOnTop(uint32_t surfaceId, nprpc::flat::Boolean on) override {
    if (!host_.setAlwaysOnTop(surfaceId, static_cast<bool>(on))) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void CenterWindow(uint32_t surfaceId) override {
    if (!host_.centerWindow(surfaceId)) throw SurfaceNotFound(surfaceId);
  }

  void CloseWindow(uint32_t surfaceId) override {
    if (!host_.closeWindow(surfaceId)) throw SurfaceNotFound(surfaceId);
  }

  void ForgetWindowPoster(uint32_t surfaceId) override {
    host_.forgetWindowPoster(surfaceId);
  }

  void SetMinSize(uint32_t surfaceId, uint32_t minWidth,
                  uint32_t minHeight) override {
    if (!host_.setMinSize(surfaceId, minWidth, minHeight)) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void SetResizable(uint32_t surfaceId,
                    nprpc::flat::Boolean resizable) override {
    if (!host_.setResizable(surfaceId, resizable.get())) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void ResizeSurface(uint32_t surfaceId, uint32_t width,
                     uint32_t height) override {
    if (!host_.resizeSurfaceById(surfaceId, width, height)) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void SetPanelThickness(uint32_t surfaceId, uint32_t thickness,
                         uint32_t reserved) override {
    if (!host_.setPanelThickness(surfaceId, thickness, reserved)) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  Appearance GetAppearance() override {
    Appearance out{};
    host_.appearance(out.cornerRadius, out.shadowBlur, out.shadowOpacity,
                     out.shadowOffsetY);
    return out;
  }

  // ─── Settings ────────────────────────────────────────────────────────────
  //
  // Every setter applies first and saves second, and raises only if the save
  // failed — so a client that catches `SettingsWriteFailed` knows the change
  // is on screen and will not be next time, which is a different sentence
  // from "nothing happened".

  void SetAppearance(flat::Appearance_Direct appearance) override {
    std::string error;
    host_.updateAppearance(appearance.cornerRadius(), appearance.shadowBlur(),
                        appearance.shadowOpacity(), appearance.shadowOffsetY(),
                        error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  Wallpaper GetWallpaper() override {
    Wallpaper out{};
    host_.background(out.mode, out.color, out.path, out.fit);
    return out;
  }

  GpuReport GetGpuReport() override {
    const canvas::GpuReport source = host_.gpuReport();
    GpuReport out{};
    out.deviceName        = source.deviceName;
    out.samples           = source.samples;
    out.maxSamples        = source.maxSamples;
    out.heapUsageBytes    = source.heapUsageBytes;
    out.heapBudgetBytes   = source.heapBudgetBytes;
    out.heapSizeBytes     = source.heapSizeBytes;
    out.vmaAllocatedBytes = source.vmaAllocatedBytes;
    out.vmaBlockBytes     = source.vmaBlockBytes;
    out.ownBytes          = source.totals.bytes;
    out.foreignBytes      = source.totals.foreignBytes;
    out.retiringBytes     = source.totals.retiringBytes;

    for (const canvas::GpuWindowReport &window : source.windows) {
      GpuWindow entry{};
      entry.id         = window.id;
      entry.title      = window.title;
      entry.width      = window.width;
      entry.height     = window.height;
      entry.samples    = window.samples;
      entry.bytes      = window.bytes;
      entry.presenting = window.windowed;
      out.windows.push_back(std::move(entry));
    }

    for (const canvas::GpuAllocation &alloc : source.allocations) {
      GpuAllocation entry{};
      entry.kind      = static_cast<uint32_t>(alloc.category);
      entry.category  = canvas::gpuCategoryName(alloc.category);
      entry.windowId  = alloc.windowId;
      entry.detail    = alloc.detail;
      entry.bytes     = alloc.bytes;
      entry.isImage   = alloc.isImage;
      entry.width     = alloc.width;
      entry.height    = alloc.height;
      entry.samples   = alloc.samples;
      entry.mipLevels = alloc.mips;
      entry.retiring  = alloc.retiring;
      entry.foreign   = canvas::gpuCategoryIsForeign(alloc.category);
      out.allocations.push_back(std::move(entry));
    }

    for (const canvas::GpuAtlasPage &page : source.atlases) {
      GpuAtlas entry{};
      entry.kind        = static_cast<uint32_t>(page.kind);
      entry.page        = page.page;
      entry.width       = page.width;
      entry.height      = page.height;
      entry.bytes       = page.bytes;
      entry.fillPercent = page.fillPercent;
      entry.generation  = page.generation;
      entry.glyphs      = page.glyphs;
      entry.faces       = page.faces;
      entry.slotsUsed   = page.slotsUsed;
      entry.slotsTotal  = page.slotsTotal;
      entry.cellSize    = page.cellSize;
      entry.pngPath     = page.pngPath;
      out.atlases.push_back(std::move(entry));
    }

    // Largest first already; the cap is what keeps a cache of thousands from
    // making this reply the next thing worth reporting. The totals below are
    // the whole cache regardless, so nothing is silently lost — only listed.
    constexpr size_t kMaxTextures = 64;
    for (const canvas::GpuTextureReport &texture : source.textures) {
      if (out.textures.size() >= kMaxTextures) break;
      GpuTexture entry{};
      entry.key        = texture.key;
      entry.bytes      = texture.bytes;
      entry.width      = texture.width;
      entry.height     = texture.height;
      entry.refCount   = texture.refCount;
      entry.windowPins = texture.windowPins;
      entry.atlased    = texture.atlased;
      entry.dormant    = texture.dormant;
      out.textures.push_back(std::move(entry));
    }
    out.textureCount       = source.cache.textures;
    out.textureBytes       = source.cache.imageBytes + source.cache.atlasBytes;
    out.liveBytes          = source.cache.liveBytes;
    out.imageBudgetBytes   = source.cache.imageBudgetBytes;
    out.dormantBytes       = source.cache.dormantBytes;
    out.dormantBudgetBytes = source.cache.dormantBudgetBytes;
    out.dormantAllowanceBytes = source.cache.dormantAllowanceBytes;
    out.speculating        = source.cache.speculating;
    out.cacheHits          = source.cache.cacheHits;
    out.cacheEvictions     = source.cache.evictions;
    return out;
  }

  std::vector<std::string> DumpAtlasImages(
      ::nprpc::flat::Span<char> directory) override {
    const std::string dir{directory.begin(), directory.end()};
    std::string       error;
    std::vector<std::string> paths = host_.dumpAtlasImages(dir, error);
    if (!error.empty()) throw AtlasDumpFailed(dir, error);
    return paths;
  }

  void SetWallpaper(flat::Wallpaper_Direct wallpaper) override {
    std::string pictureError;
    std::string error;
    host_.updateBackground(std::string{wallpaper.mode()}, wallpaper.color(),
                           std::string{wallpaper.path()},
                           std::string{wallpaper.fit()}, pictureError, error);
    // Order matters. A picture that could not be read means nothing happened
    // at all, so that is the report — raising the save failure instead would
    // tell the user their new wallpaper is up and merely unsaved, which is
    // the opposite of what is on screen.
    if (!pictureError.empty()) {
      throw WallpaperUnreadable(std::string{wallpaper.path()}, pictureError);
    }
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  SystemTheme GetSystemTheme() override { return currentTheme(); }

  void SetSystemTheme(flat::SystemTheme_Direct theme) override {
    const std::string name = canonicalThemeName(std::string{theme.name()});
    std::string error;
    host_.updateSystemTheme(name, error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  nprpc::Task<> SubscribeSystemTheme(
      nprpc::BidiStream<ThemeAck, SystemTheme> stream) override {
    auto watcher = std::make_shared<ThemeWatcher>(std::move(stream.writer));
    theme_.subscribe(watcher);
    watcher->send(currentTheme());
    try {
      while (auto ack = co_await stream.reader) {
        (void)ack;
      }
    } catch (...) {
      theme_.unsubscribe(watcher);
      watcher->close();
      throw;
    }
    theme_.unsubscribe(watcher);
    watcher->close();
    co_return;
  }

  SystemTheme currentTheme() const {
    SystemTheme out{};
    std::string name;
    host_.systemTheme(name);
    out.name = canonicalThemeName(name);
    return out;
  }

  KeyboardSettings GetKeyboard() override {
    CompositorHost::KeyboardState state;
    host_.keyboardSettings(state);
    KeyboardSettings out{};
    out.layout = state.layout;
    out.variant = state.variant;
    out.options = state.options;
    out.model = state.model;
    out.rules = state.rules;
    out.repeatRate = state.repeatRate;
    out.repeatDelay = state.repeatDelay;
    out.modKey = state.modKey;
    return out;
  }

  void SetKeyboard(flat::KeyboardSettings_Direct settings) override {
    CompositorHost::KeyboardState state;
    state.layout = std::string{settings.layout()};
    state.variant = std::string{settings.variant()};
    state.options = std::string{settings.options()};
    state.model = std::string{settings.model()};
    state.rules = std::string{settings.rules()};
    state.repeatRate = settings.repeatRate();
    state.repeatDelay = settings.repeatDelay();
    state.modKey = std::string{settings.modKey()};

    std::string error;
    host_.setKeyboardSettings(state, error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  std::vector<KeyboardLayout> ListKeyboardLayouts() override {
    std::vector<CompositorHost::LayoutEntry> entries;
    host_.keyboardLayouts(entries);

    std::vector<KeyboardLayout> out;
    out.reserve(entries.size());
    for (const auto &entry : entries) {
      KeyboardLayout layout{};
      layout.code = entry.code;
      layout.variant = entry.variant;
      layout.description = entry.description;
      out.push_back(std::move(layout));
    }
    return out;
  }

  std::vector<KeyBinding> ListKeyBindings() override {
    std::vector<CompositorHost::BindingEntry> entries;
    host_.keyBindings(entries);

    std::vector<KeyBinding> out;
    out.reserve(entries.size());
    for (const auto &entry : entries) {
      KeyBinding binding{};
      binding.modifiers = entry.modifiers;
      binding.key = entry.key;
      binding.action = entry.action;
      binding.description = entry.description;
      out.push_back(std::move(binding));
    }
    return out;
  }

  std::vector<OutputInfo> ListOutputs() override {
    std::vector<CompositorHost::OutputEntry> entries;
    host_.outputList(entries);

    std::vector<OutputInfo> out;
    out.reserve(entries.size());
    for (const auto &entry : entries) {
      OutputInfo info{};
      info.name = entry.name;
      info.description = entry.description;
      info.enabled = entry.enabled;
      info.x = entry.x;
      info.y = entry.y;
      info.width = entry.width;
      info.height = entry.height;
      info.refresh = entry.refresh;
      info.scale = entry.scale;
      info.transform = entry.transform;
      info.primary = entry.primary;
      out.push_back(std::move(info));
    }
    return out;
  }

  std::vector<OutputMode> ListOutputModes(
      nprpc::flat::Span<char> name) override {
    const std::string connector{name};
    std::vector<CompositorHost::ModeEntry> entries;
    if (!host_.outputModes(connector, entries)) {
      throw OutputNotFound(connector);
    }

    std::vector<OutputMode> out;
    out.reserve(entries.size());
    for (const auto &entry : entries) {
      OutputMode mode{};
      mode.width = entry.width;
      mode.height = entry.height;
      mode.refresh = entry.refresh;
      mode.current = entry.current;
      mode.preferred = entry.preferred;
      out.push_back(mode);
    }
    return out;
  }

  void SetOutput(flat::OutputRequest_Direct request) override {
    CompositorHost::OutputChange change;
    change.name = std::string{request.name()};
    change.enabled = static_cast<bool>(request.enabled());
    change.width = request.width();
    change.height = request.height();
    change.refresh = request.refresh();
    change.scale = request.scale();
    change.x = request.x();
    change.y = request.y();
    change.transform = request.transform();

    std::string error;
    if (!host_.setOutput(change, error)) throw OutputNotFound(change.name);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  void SetPrimaryOutput(nprpc::flat::Span<char> name) override {
    const std::string connector{name};
    std::string error;
    if (!host_.setPrimaryOutput(connector, error)) {
      throw OutputNotFound(connector);
    }
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  std::string GetArrangement() override { return host_.arrangement(); }

  void SetArrangement(nprpc::flat::Span<char> mode) override {
    std::string error;
    host_.setArrangement(std::string{mode}, error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  void ActivateWindow(uint32_t surfaceId) override {
    if (!host_.activateWindow(surfaceId)) throw SurfaceNotFound(surfaceId);
  }

  void SetInputRegion(
      uint32_t surfaceId,
      nprpc::flat::Span_ref<flat::InputRect, flat::InputRect_Direct> rects)
      override {
    std::vector<CompositorHost::InputRect> region;
    region.reserve(rects.size());
    for (auto rect : rects) {
      region.push_back({rect.x(), rect.y(), rect.w(), rect.h()});
    }
    if (!host_.setInputRegion(surfaceId, std::move(region))) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  void SetCursor(uint32_t surfaceId, CursorShape shape) override {
    // Unreliable: there is no reply, so nothing to raise into. A surface that
    // has gone is a client whose window closed while the pointer was on it,
    // which is ordinary rather than exceptional.
    host_.setCursor(surfaceId, static_cast<uint32_t>(shape));
  }

  void LockPointer(uint32_t surfaceId, nprpc::flat::Boolean locked) override {
    if (!host_.lockPointer(surfaceId, static_cast<bool>(locked))) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  nprpc::Task<> SubscribePanelArea(
      uint32_t surfaceId,
      nprpc::BidiStream<PanelAreaAck, PanelArea> stream) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);

    auto watcher = std::make_shared<AreaWatcher>(std::move(stream.writer));
    areas_.subscribe(surfaceId, watcher);
    // The answer at subscription, so a dock that starts on an empty desktop
    // shows itself on its first frame rather than after the first window
    // happens to move.
    watcher->sendIfChanged(host_.panelCovered(surfaceId));

    try {
      while (auto ack = co_await stream.reader) {
        (void)ack;
      }
    } catch (...) {
      areas_.unsubscribe(surfaceId, watcher);
      watcher->close();
      throw;
    }
    areas_.unsubscribe(surfaceId, watcher);
    watcher->close();
    co_return;
  }

  nprpc::Task<> SubscribeWindows(
      nprpc::BidiStream<WindowListAck, WindowList> stream) override {
    auto watcher = std::make_shared<ListWatcher>(std::move(stream.writer));
    windows_.subscribe(watcher);

    // The state at subscription: a dock that started after the windows did
    // would otherwise be empty until somebody opened or closed one.
    watcher->send(currentList());

    try {
      while (auto ack = co_await stream.reader) {
        (void)ack;
      }
    } catch (...) {
      windows_.unsubscribe(watcher);
      watcher->close();
      throw;
    }
    windows_.unsubscribe(watcher);
    watcher->close();
    co_return;
  }

  /// The window list as it is right now, in wire form.
  WindowList currentList() const {
    WindowList out{};
    std::vector<CompositorHost::WindowEntry> entries;
    host_.windowList(out.currentWorkspace, entries);
    out.windows.reserve(entries.size());
    for (const auto &entry : entries) {
      WindowInfo info{};
      info.surfaceId = entry.surfaceId;
      info.title = entry.title;
      info.appId = entry.appId;
      info.workspace = entry.workspace;
      info.minimized = entry.minimized;
      info.focused = entry.focused;
      info.width = entry.width;
      info.height = entry.height;
      out.windows.push_back(std::move(info));
    }
    return out;
  }

  nprpc::Task<> SubscribeActiveWindow(
      nprpc::BidiStream<FocusAck, ActiveWindow> stream) override {
    auto watcher = std::make_shared<FocusWatcher>(std::move(stream.writer));
    focus_.subscribe(watcher);

    // The state at subscription, before any change. A panel that started after
    // the windows did would otherwise show nothing until the user next clicked
    // something — which, on a desktop that is already sitting still, is a
    // global menu that appears to be broken.
    ActiveWindow current{};
    host_.activeWindow(current.surfaceId, current.title, current.menuService,
                       current.menuObjectPath, current.pid,
                       current.registrarId, current.alwaysOnTop,
                       current.appId);
    watcher->send(current);

    try {
      // The panel saying which window it is showing. Nothing here needs the
      // number yet; reading is what keeps flow control moving and what ends
      // this loop when the panel goes away.
      while (auto ack = co_await stream.reader) {
        (void)ack;
      }
    } catch (...) {
      focus_.unsubscribe(watcher);
      watcher->close();
      throw;
    }
    focus_.unsubscribe(watcher);
    watcher->close();
    co_return;
  }

  void Present(uint32_t surfaceId, uint32_t serial) override {
    host_.present(surfaceId, serial);
  }

  void Heartbeat(uint32_t surfaceId) override { host_.heartbeat(surfaceId); }

  void ScrollUnclaimed(uint32_t surfaceId, float dx, float dy) override {
    host_.scrollUnclaimed(surfaceId, dx, dy);
  }

  // ─── Input ───────────────────────────────────────────────────────────────

  nprpc::Task<> SubscribeInput(
      uint32_t surfaceId,
      nprpc::BidiStream<InputAck, InputEvent> stream) override {
    // Before touching the stream, so an unknown surface is a typed exception
    // at the call rather than an abort one chunk later — by which point the
    // caller has built a subscription around something that never existed.
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);

    // Read here and nowhere below, because everything above the first
    // `co_await` still runs inside the dispatch that started this coroutine,
    // and the context exists only there. After the first suspension this
    // function is resumed by whichever thread delivered a chunk, with no
    // caller of its own.
    const void *session = callingSession();
    if (session != nullptr) ++sessionSubscriptions_[session];

    auto sub = std::make_shared<Subscriber>(std::move(stream.writer));
    broker_.subscribe(surfaceId, sub);

    // The opening `Resize`. Without it a client can only learn its size by
    // waiting for the user to drag a border, and draws at a guessed size until
    // then — which is the black margin this interface exists to remove.
    //
    // It is also the one event the window's first frame depends on: placement
    // has usually already resized the surface away from the size the client
    // asked for. So it is serialised, and the window stays off screen until a
    // `Present` arrives carrying that serial — see `CompositorHost::holdReveal`.
    //
    // Preceded by the opening `Scale` on a scaled output, for the same reason
    // the `Resize` exists: whatever the surface queued before this stream was
    // here has gone nowhere, and a client that lays out its first frame
    // without knowing the scale rasterises it for the wrong screen.
    if (const float scale = host_.surfaceScale(surfaceId); scale != 1.f) {
      InputEvent scaleEvent = make_event(
          static_cast<uint32_t>(canvas::InputEventKind::scale), scale, 0.f, 0,
          0);
      scaleEvent.serial = broker_.nextSerial();
      sub->send(scaleEvent);
    }
    float width = 0.f, height = 0.f;
    host_.surfaceSize(surfaceId, width, height);
    InputEvent opening =
        make_event(static_cast<uint32_t>(canvas::InputEventKind::resize), width,
                   height, 0, 0);
    const uint32_t openingSerial = broker_.nextSerial();
    opening.serial = openingSerial;
    sub->send(opening);
    host_.holdReveal(surfaceId, openingSerial);

    try {
      // Acks are the client saying how far it has *read*. Nothing here waits
      // on the number — the reveal wants a frame drawn with an event, not an
      // event received, and `Present` carries that. Reading the stream is
      // what keeps flow control moving and what makes the loop end when the
      // client goes away.
      while (auto ack = co_await stream.reader) {
        (void)ack;
      }
    } catch (...) {
      finish(surfaceId, sub, session);
      throw;
    }
    finish(surfaceId, sub, session);
    co_return;
  }

  std::vector<std::string> TakeDroppedPaths(uint32_t surfaceId) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    return host_.takeDroppedPaths(surfaceId);
  }

  /// How much drag chip the compositor will draw. A chip names what is being
  /// dragged — the client caps its own at 480 px — so these are far past
  /// anything real and exist only so a bad list cannot ask for a huge
  /// surface or a long render.
  static constexpr uint32_t kMaxDragChipSide = 1024;
  static constexpr size_t kMaxDragChipCommands = 4096;
  static constexpr size_t kMaxDragChipGlyphs = 16384;
  static constexpr size_t kMaxDragChipVertices = 16384;
  static constexpr size_t kMaxDragChipGradients = 256;

  /// `bytes` as whole `T`s, copied out of the message. False when the length
  /// is not a whole number of them, or is more than `limit`.
  template <typename T>
  static bool copy_structs(nprpc::flat::Span<uint8_t> bytes, size_t limit,
                           std::vector<T> &out) {
    if (bytes.size() % sizeof(T) != 0) return false;
    const size_t count = bytes.size() / sizeof(T);
    if (count > limit) return false;
    out.resize(count);
    if (count > 0) std::memcpy(out.data(), bytes.data(), bytes.size());
    return true;
  }

  void StartDrag(
      uint32_t surfaceId,
      nprpc::flat::Span_ref<nprpc::flat::String, nprpc::flat::String_Direct1>
          paths,
      flat::DragImage_Direct chip) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    std::vector<std::string> files;
    files.reserve(paths.size());
    for (auto path : paths) {
      files.emplace_back(std::string_view(path()));
    }

    // The chip is a client's draw list, and the renderer trusts a list's
    // counts only as far as the arrays it was handed — so the arrays are
    // checked here, where they stop being bytes. One that fails costs the
    // chip, never the drag: the cursor alone still shows what is happening.
    CompositorHost::DragChip image;
    image.width = chip.width();
    image.height = chip.height();
    image.offsetX = chip.offsetX();
    image.offsetY = chip.offsetY();
    const bool sane =
        image.width > 0 && image.height > 0 &&
        image.width <= kMaxDragChipSide && image.height <= kMaxDragChipSide &&
        std::abs(image.offsetX) <= kMaxDragChipSide &&
        std::abs(image.offsetY) <= kMaxDragChipSide &&
        copy_structs(chip.commands(), kMaxDragChipCommands, image.commands) &&
        copy_structs(chip.glyphs(), kMaxDragChipGlyphs, image.glyphs) &&
        copy_structs(chip.meshVertices(), kMaxDragChipVertices,
                     image.meshVertices) &&
        copy_structs(chip.gradients(), kMaxDragChipGradients, image.gradients);
    if (!sane) {
      if (chip.commands().size() != 0) {
        wlr_log(WLR_ERROR,
                "drag: surface %u sent a %ux%u chip that does not hold "
                "together; dragging without it",
                surfaceId, image.width, image.height);
      }
      image = {};
    }
    if (!host_.startDrag(surfaceId, files, image)) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  Capture CaptureSurface(uint32_t surfaceId, int32_t x, int32_t y, int32_t w,
                         int32_t h, int32_t maxSide) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    Capture out{};
    if (!host_.captureSurface(surfaceId, x, y, w, h, maxSide, out.png,
                              out.width, out.height)) {
      throw CaptureFailed(surfaceId);
    }
    return out;
  }

  std::string CaptureScreen(uint32_t surfaceId,
                            nprpc::flat::Boolean includeSelf, int32_t x,
                            int32_t y, int32_t w, int32_t h,
                            int32_t maxSide) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    std::string path = host_.captureScreen(
        surfaceId, static_cast<bool>(includeSelf), x, y, w, h, maxSide);
    if (path.empty()) throw CaptureFailed(surfaceId);
    return path;
  }

  void SetFullscreen(uint32_t surfaceId, nprpc::flat::Boolean on) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    host_.setSurfaceFullscreen(surfaceId, static_cast<bool>(on));
  }

  // ─── Clipboard ───────────────────────────────────────────────────────────

  std::string GetClipboard(uint32_t surfaceId) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    return host_.clipboardText();
  }

  void SetClipboard(uint32_t surfaceId, nprpc::flat::Span<char> text) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    host_.setClipboardText(std::string(text.begin(), text.end()));
  }

  void SetClipboardImageFile(uint32_t surfaceId,
                             nprpc::flat::Span<char> path) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    host_.setClipboardImageFile(std::string(path.begin(), path.end()));
  }

  std::string GetPrimarySelection(uint32_t surfaceId) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    return host_.primarySelectionText();
  }

  void SetPrimarySelection(uint32_t surfaceId,
                           nprpc::flat::Span<char> text) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    host_.setPrimarySelectionText(std::string(text.begin(), text.end()));
  }

  std::vector<uint8_t> GetClipboardPng(uint32_t surfaceId) override {
    if (!host_.surfaceExists(surfaceId)) throw SurfaceNotFound(surfaceId);
    return host_.clipboardPng();
  }

  void EndSession() override { host_.endSession(); }

  // ─── Session lock ────────────────────────────────────────────────────────

  uint32_t CreateLockSurface(nprpc::flat::Span<char> arenaId, uint32_t width,
                             uint32_t height,
                             nprpc::flat::Span<char> token) override {
    std::string reason;
    const uint32_t id = host_.createLockSurface(
        std::string{arenaId}, width, height, std::string{token}, reason);
    if (id == 0) throw LockRefused(reason);
    return id;
  }

  IdleSettings GetIdle() override {
    IdleSettings out{};
    bool lockOnSuspend = true;
    host_.idleSettings(out.lockAfter, out.screenOffAfter, out.screenOffLocked,
                       lockOnSuspend);
    out.lockOnSuspend = lockOnSuspend;
    return out;
  }

  void SetIdle(flat::IdleSettings_Direct idle) override {
    std::string error;
    host_.updateIdle(idle.lockAfter(), idle.screenOffAfter(),
                     idle.screenOffLocked(),
                     static_cast<bool>(idle.lockOnSuspend()), error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  void LockSession() override { host_.lockSession(); }

  void SwitchWorkspace(uint32_t index) override { host_.switchWorkspace(index); }

  void ToggleShowDesktop() override { host_.toggleShowDesktop(); }

  WorkspaceNames GetWorkspaces() override {
    WorkspaceNames out{};
    host_.workspaceNames(out.current, out.names);
    return out;
  }

  void SetWorkspaceNames(
      nprpc::flat::Span_ref<nprpc::flat::String, nprpc::flat::String_Direct1>
          names) override {
    std::vector<std::string> wanted;
    wanted.reserve(names.size());
    for (auto name : names) wanted.emplace_back(std::string_view(name()));
    std::string error;
    host_.setWorkspaceNames(wanted, error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  void ResizePopup(uint32_t surfaceId, uint32_t width,
                   uint32_t height) override {
    // A popup closed while the call was on its way: nothing to resize, and
    // nothing the client could do about it either.
    host_.resizePopup(surfaceId, width, height);
  }

  uint32_t CreateWindow(nprpc::flat::Span<char> arenaId, uint32_t width,
                        uint32_t height, nprpc::flat::Span<char> title,
                        WindowFrame frame, nprpc::flat::Span<char> appId,
                        uint32_t parentId,
                        flat::WindowTraits_Direct traits) override {
    const std::string arena{arenaId};
    const std::string app{appId};
    if (traits.singleInstance()) {
      if (const uint32_t running = host_.bringInstanceHere(app)) {
        throw AlreadyRunning(running);
      }
    }
    const uint32_t id = host_.createSurface(
        arena, width, height, std::string{title}, frame == WindowFrame::server,
        app, /*dialog=*/parentId != 0, parentId, traits.alwaysOnTop(),
        traits.fixedFrame());
    if (id == 0) throw ArenaNotFound(arena);
    return id;
  }

  void SetBackdrop(
      uint32_t surfaceId,
      nprpc::flat::Span_ref<flat::BackdropPlate, flat::BackdropPlate_Direct>
          plates) override {
    std::vector<CompositorHost::FrostRect> rects;
    rects.reserve(plates.size());
    for (auto plate : plates) {
      CompositorHost::FrostRect rect{plate.x(), plate.y(), plate.w(),
                                     plate.h(), plate.cornerRadius()};
      for (auto effect : plate.effects()) {
        switch (static_cast<BackdropEffect::Kind>(effect.kind())) {
        case BackdropEffect::Kind::blur:
          rect.radius = effect.value_blur().radius();
          break;
        case BackdropEffect::Kind::glass: {
          auto glass = effect.value_glass();
          rect.refraction = glass.refraction();
          rect.rim = glass.rim();
          rect.magnification = glass.magnification();
          break;
        }
        case BackdropEffect::Kind::frost:
          rect.frost = effect.value_frost().grain();
          break;
        case BackdropEffect::Kind::saturation:
          rect.saturation = effect.value_saturation().amount();
          break;
        default:
          // An effect from a newer client. Skipped rather than refused: the
          // plate is still worth drawing with the effects this side knows,
          // which is the reason effects are a list of arms at all.
          break;
        }
      }
      // A plate is a blurred capture; one without a blur is not drawn yet.
      if (rect.radius > 0.f) rects.push_back(rect);
    }
    if (!host_.setBackdrop(surfaceId, std::move(rects))) {
      throw SurfaceNotFound(surfaceId);
    }
  }

  PointerSettings GetPointer() override {
    CompositorHost::PointerState state;
    host_.pointerSettings(state);
    PointerSettings out{};
    out.mouseSpeed = static_cast<float>(state.mouse.speed);
    out.mouseAccel = state.mouse.accel;
    out.mouseNaturalScroll = state.mouse.naturalScroll;
    out.touchpadSpeed = static_cast<float>(state.touchpad.speed);
    out.touchpadAccel = state.touchpad.accel;
    out.touchpadNaturalScroll = state.touchpad.naturalScroll;
    out.tapToClick = state.touchpad.tapToClick;
    out.disableWhileTyping = state.touchpad.disableWhileTyping;
    out.touchpadScroll = state.touchpad.scroll;
    out.touchpadClick = state.touchpad.click;
    out.scrollEasingMs = state.scrollEasingMs;
    out.hasMouse = state.hasMouse;
    out.hasTouchpad = state.hasTouchpad;
    out.scrollEasingOverridden = state.scrollEasingOverridden;
    return out;
  }

  void SetPointer(flat::PointerSettings_Direct settings) override {
    CompositorHost::PointerState state;
    // Through the parser, so a value the file could not hold is clamped or
    // dropped the same way here as there.
    auto set = [](lava::PointerConfig &c, const char *key, std::string value) {
      lava::parsePointerKey(c, key, value);
    };
    state.mouse.speed = std::clamp(static_cast<double>(settings.mouseSpeed()), -1.0, 1.0);
    set(state.mouse, "acceleration", std::string{settings.mouseAccel()});
    state.mouse.naturalScroll = static_cast<bool>(settings.mouseNaturalScroll());
    state.touchpad.speed =
        std::clamp(static_cast<double>(settings.touchpadSpeed()), -1.0, 1.0);
    set(state.touchpad, "acceleration", std::string{settings.touchpadAccel()});
    state.touchpad.naturalScroll = static_cast<bool>(settings.touchpadNaturalScroll());
    state.touchpad.tapToClick = static_cast<bool>(settings.tapToClick());
    state.touchpad.disableWhileTyping = static_cast<bool>(settings.disableWhileTyping());
    set(state.touchpad, "scroll", std::string{settings.touchpadScroll()});
    set(state.touchpad, "click", std::string{settings.touchpadClick()});
    state.scrollEasingMs = std::clamp<int32_t>(settings.scrollEasingMs(), 0, 2000);

    std::string error;
    host_.setPointerSettings(state, error);
    if (!error.empty()) throw SettingsWriteFailed(host_.configPath(), error);
  }

  nprpc::Task<> SubscribeLock(
      uint32_t surfaceId,
      nprpc::BidiStream<LockAttempt, LockState> stream) override {
    // The lock surface and nothing else: this is the stream passwords travel
    // on, and only the process the compositor started for the lock could
    // have made that surface.
    if (!host_.isLockSurface(surfaceId)) throw SurfaceNotFound(surfaceId);

    auto watcher = std::make_shared<LockWatcher>(std::move(stream.writer));
    lock_.claim(surfaceId, watcher);
    // Still inside the dispatch, so still on the loop.
    host_.lockClientJoined(surfaceId);

    try {
      // Attempts are hopped to the loop like menu replies. Checking one does
      // not happen there — PAM blocks for seconds on a wrong password — but
      // deciding whether to start a check, and what the lock is now, does.
      while (auto attempt = co_await stream.reader) {
        loop_.post([this, surfaceId,
                    password = std::move(attempt->password)]() mutable {
          host_.lockAttempt(surfaceId, std::move(password));
        });
      }
    } catch (...) {
      lock_.release(watcher);
      watcher->close();
      throw;
    }
    lock_.release(watcher);
    watcher->close();
    co_return;
  }

 private:
  /// The subscription is the surface's lease.
  ///
  /// When the stream ends — the client closed it, the client died, the user
  /// closed the window — the surface goes with it. Tying the two together is
  /// what stops a crashed client from leaving a window on screen that nothing
  /// will ever draw into again.
  ///
  /// It is also the lease on everything else the client asked for. A client
  /// that crashes, is killed, or simply forgets never sends `ReleaseImage`,
  /// and its textures would otherwise sit in the cache for the life of the
  /// compositor — which is a real leak, because the whole point of that cache
  /// is that a texture outlives the frame that used it.
  ///
  /// Posted rather than called: a coroutine resumes on whichever thread
  /// delivered the chunk that ended it, and destroying a surface touches the
  /// scene graph. The image tables are loop-only for the same reason, so the
  /// release goes in the same lambda rather than beside the call.
  void finish(uint32_t surfaceId, const SubscriberPtr &sub,
              const void *session) {
    broker_.unsubscribe(surfaceId, sub);
    sub->close();
    loop_.post([this, surfaceId, session] {
      host_.destroySurface(surfaceId);
      endSessionLease(session);
    });
  }

  /// Who is on the other end of the call being dispatched, or null.
  ///
  /// The address of the connection's own `SessionContext`, which lives as long
  /// as the connection does and is the only per-client identity nprpc offers —
  /// there is no session id, and no callback when one dies. It is used as a
  /// name and never dereferenced.
  ///
  /// Null when there is no call in progress, which is why this throws-and-
  /// catches rather than asking: `get_context` has no "is there one" form, and
  /// a servant method reached from somewhere other than a dispatch would
  /// otherwise take the compositor down.
  static const void *callingSession() {
    try {
      return &nprpc::get_context();
    } catch (...) {
      return nullptr;
    }
  }

  /// The last subscription of a session ending: everything it still holds
  /// goes back.
  ///
  /// Counted rather than a flag because a client may have several surfaces,
  /// and the images belong to the process, not to any one window. A LavaUI
  /// client cannot outlive its surfaces — `LavaClientApp` exits when its input
  /// stream closes — which is what makes the last subscription a sound moment
  /// to call the process gone.
  void endSessionLease(const void *session) {
    if (session == nullptr) return;
    auto it = sessionSubscriptions_.find(session);
    if (it == sessionSubscriptions_.end()) return;
    if (--it->second > 0) return;
    sessionSubscriptions_.erase(it);
    releaseSessionImages(session);
    if (const size_t closed = pixelArenas_.dropSession(session)) {
      wlr_log(WLR_INFO, "session gone: %zu pixel arena(s) closed", closed);
    }
    const std::vector<uint32_t> videos = videoLeases_.dropSession(session);
    for (uint32_t handle : videos) host_.detachVideoBuffer(handle);
    if (!videos.empty()) {
      wlr_log(WLR_INFO, "session gone: %zu video buffer(s) detached",
              videos.size());
    }
  }

  /// Hands back every registration the session never released.
  ///
  /// Once each, as many times as it registered, so a client that asked for the
  /// same picture twice gives up two users and one that shares a texture with
  /// a client still running takes nothing from it.
  void releaseSessionImages(const void *session) {
    auto it = imagesBySession_.find(session);
    if (it == imagesBySession_.end()) return;
    const auto held = std::move(it->second);
    imagesBySession_.erase(it);

    uint32_t handed = 0;
    for (const auto &[key, count] : held) {
      for (uint32_t i = 0; i < count; ++i) dropImageUser(key);
      handed += count;
    }
    if (handed != 0) {
      wlr_log(WLR_INFO, "session gone: %u image registration(s) reclaimed",
              handed);
    }
  }

  /// Notes that `session` holds one more user of `key`.
  void noteImageUser(const void *session, const std::string &key) {
    ++imageUsers_[key];
    if (session != nullptr) ++imagesBySession_[session][key];
  }

  /// The reverse, without touching the global count: the caller is about to
  /// drop that itself, and a lease struck off twice would release a texture
  /// somebody else is drawing.
  void forgetSessionImage(const void *session, const std::string &key) {
    if (session == nullptr) return;
    auto sessionIt = imagesBySession_.find(session);
    if (sessionIt == imagesBySession_.end()) return;
    auto keyIt = sessionIt->second.find(key);
    if (keyIt == sessionIt->second.end()) return;
    if (--keyIt->second == 0) sessionIt->second.erase(keyIt);
    if (sessionIt->second.empty()) imagesBySession_.erase(sessionIt);
  }

  /// One user of `key` gone, and the texture with it if it was the last.
  ///
  /// Counted here, because registration hands two clients the same id without
  /// uploading twice — so the engine's own refcount saw one user where there
  /// are two, and the first release would free a texture the second is still
  /// drawing. Sharing between clients is the compositor's business, not the
  /// engine's, so the count belongs on this side.
  void dropImageUser(const std::string &key) {
    auto userIt = imageUsers_.find(key);
    if (userIt == imageUsers_.end()) return;
    if (--userIt->second > 0) return;

    imageUsers_.erase(userIt);
    auto idIt = imageIds_.find(key);
    if (idIt != imageIds_.end()) {
      imageKeys_.erase(idIt->second.id);
      imageIds_.erase(idIt);
    }
    if (key.starts_with(kPixelKeyPrefix)) {
      host_.discardImage(key);
    } else {
      host_.releaseImage(key);
    }
  }

  /// What `key` was registered as, if anything, counting one more user.
  ///
  /// Idempotent per key, answered without a decode and without leaving the
  /// loop. Not just an optimisation: a desktop's second client asking for an
  /// asset the first already has is the normal case, and it should cost a
  /// lookup.
  /// `session` is passed rather than read: `Images` calls this from a job it
  /// posted to the loop, where no dispatch is running and `get_context()`
  /// names nobody — the caller read it while its own dispatch was.
  const ImageInfo *sharedImage(const std::string &key, const void *session) {
    auto it = imageIds_.find(key);
    if (it == imageIds_.end()) return nullptr;
    noteImageUser(session, key);
    return &it->second;
  }

  /// Records a freshly uploaded texture and returns what the client is told.
  ImageInfo keepImage(const std::string &key, uint32_t id, uint32_t width,
                      uint32_t height, const void *session) {
    ImageInfo info;
    info.id = id;
    info.width = width;
    info.height = height;
    imageIds_[key] = info;
    noteImageUser(session, key);
    // Keyed by the id the client will use, so `ReleaseImage` needs no
    // agreement between the two sides about how a cache key is spelled.
    imageKeys_[id] = key;
    // A raw upload is a tile, and a reader makes hundreds of them, so those go
    // to debug. A registration names a file someone may be looking for.
    wlr_log(key.starts_with(kPixelKeyPrefix) ? WLR_DEBUG : WLR_INFO,
            "image %u: %ux%u '%s'", id, width, height, key.c_str());
    return info;
  }

  CompositorHost &host_;
  LoopQueue &loop_;
  InputBroker &broker_;
  FocusBroker &focus_;
  ListBroker &windows_;
  ThemeBroker &theme_;
  AreaBroker &areas_;
  MenuBroker &menu_;
  ChoiceBroker &choices_;
  LockBroker &lock_;

  /// Registered images, three ways round: what a key resolves to, how many
  /// clients hold it, and which key an id came from. No lock, unlike
  /// `InputBroker` — every method that touches these is dispatched onto the
  /// loop by the POA, and a lock would suggest otherwise.
  std::unordered_map<std::string, ImageInfo> imageIds_;
  nprpc::ObjectId imagesRef_;
  std::unordered_map<std::string, uint32_t> imageUsers_;
  std::unordered_map<uint32_t, std::string> imageKeys_;

  /// The same registrations again, per client, so a client that dies owes
  /// nothing. A session appears here from its first registration and leaves
  /// when its last subscription ends.
  ///
  /// Keyed by an address, with the one hazard that implies: a session that
  /// registers images and never subscribes leaves an entry no `finish` will
  /// ever clear, and a later connection allocated at the same address would
  /// inherit it. Harmless in the only direction it can go wrong — what it
  /// inherits is exactly the set of registrations the dead session leaked, so
  /// the worst case is that a leak is collected late rather than never.
  std::unordered_map<const void *, std::unordered_map<std::string, uint32_t>>
      imagesBySession_;
  std::unordered_map<const void *, uint32_t> sessionSubscriptions_;
  PixelArenas pixelArenas_;
  VideoLeases videoLeases_;
};


/// `Images`: registration that decodes on an RPC worker, not on the loop.
///
/// Activated on a POA of its own with no dispatch executor, so nprpc runs each
/// call on its thread pool. The loop is visited twice per miss, through
/// `LoopQueue::call` — once to find the image already registered or still
/// resident, once to upload — and the decode, which is nearly all of the
/// time, happens between the two with the loop free to draw.
///
/// Everything it records goes through `CompositorImpl`, on the loop, so an
/// image registered here and one registered through `Compositor` are the same
/// texture with the same lease, released the same way.
class ImagesImpl final : public IImages_Servant {
 public:
  ImagesImpl(CompositorImpl &compositor, LoopQueue &loop)
      : compositor_(compositor), loop_(loop) {}

  /// Uploads on this worker, then files the texture on the loop.
  ///
  /// The decode was already here; the upload — staging copy, GPU copy, mip
  /// chain — was on the loop, which is every window's frame and every input
  /// event. A 12-megapixel photo held the desktop for 30–65 ms and a large
  /// SVG for 300, and a viewer reading its neighbours ahead did that twice
  /// more behind every picture. Now the loop's share is a map insert.
  ///
  /// `dropPreparedTexture` after, whatever happened: the loop may have found
  /// the key already resident — another client, or the same one twice — and
  /// then what was built here is nobody's.
  std::optional<ImageInfo> store(const std::string &key,
                                 const canvas::DecodedImage &decoded,
                                 const void *session) {
    canvas::Engine::prepareTexture(key, decoded);
    auto stored =
        loop_.call([&] { return compositor_.storeImage(key, decoded, session); });
    canvas::Engine::dropPreparedTexture(key);
    return stored;
  }

  ImageInfo RegisterImage(nprpc::flat::Span<char> path, uint32_t maxPixelSize,
                          ImageTurn turn) override {
    const std::string file{path};
    const canvas::ImageTurn quarter = asEngineTurn(turn);
    const std::string key = image_key(file, maxPixelSize, quarter);
    // Read here, during this dispatch: on the loop there is none.
    const void *session = CompositorImpl::sessionOfCall();
    if (auto known = loop_.call([&] { return compositor_.findImage(key, session); }))
      return *known;
    const canvas::DecodedImage decoded =
        canvas::Engine::decodeImage(file, maxPixelSize, quarter);
    if (!decoded.valid()) throw ImageNotFound(file);
    if (auto stored = store(key, decoded, session)) return *stored;
    throw ImageNotFound(file);
  }

  ImageInfo RegisterImageData(nprpc::flat::Span<uint8_t> bytes,
                              uint32_t maxPixelSize) override {
    const auto *data = static_cast<const uint8_t *>(bytes.data());
    const std::string key = image_content_key(data, bytes.size(), maxPixelSize);
    const void *session = CompositorImpl::sessionOfCall();
    if (auto known = loop_.call([&] { return compositor_.findImage(key, session); }))
      return *known;
    const canvas::DecodedImage decoded =
        canvas::Engine::decodeImageData(data, bytes.size(), maxPixelSize);
    const std::string what = "<" + std::to_string(bytes.size()) + " bytes in memory>";
    if (!decoded.valid()) throw ImageNotFound(what);
    if (auto stored = store(key, decoded, session)) return *stored;
    throw ImageNotFound(what);
  }

  uint32_t AttachPixelArena(nprpc::flat::Span<char> name) override {
    const std::string arena{name};
    const uint32_t handle =
        compositor_.pixelArenas().attach(CompositorImpl::sessionOfCall(), arena);
    if (handle == 0) throw PixelArenaNotFound(arena);
    return handle;
  }

  void DetachPixelArena(uint32_t arena) override {
    compositor_.pixelArenas().detach(CompositorImpl::sessionOfCall(), arena);
  }

  /// Read on this worker, uploaded on the loop, like a decode with the
  /// decode replaced by a `pread`. The reply is what tells the client the
  /// region is free again, so it must not be sent before the read is done —
  /// which, with the read on this thread, it cannot be.
  ImageInfo UploadPixels(flat::PixelRegion_Direct region) override {
    const void *session = CompositorImpl::sessionOfCall();
    const auto reader = compositor_.pixelArenas().find(session, region.arena());
    if (!reader) {
      throw PixelArenaNotFound("pixel arena " + std::to_string(region.arena()));
    }
    canvas::ipc::PixelLayout layout;
    layout.offset = region.byteOffset();
    layout.width = region.width();
    layout.height = region.height();
    layout.stride = region.stride();
    layout.format = asArenaFormat(region.format());

    canvas::DecodedImage pixels;
    if (const char *why = reader->read(layout, pixels.pixels)) {
      throw PixelRegionInvalid(why);
    }
    pixels.width = layout.width;
    pixels.height = layout.height;
    const std::string key = pixel_key();
    if (auto stored = store(key, pixels, session)) return *stored;
    // Not the region's fault, but the only refusal the call declares; the
    // reason says which it was.
    throw PixelRegionInvalid("the renderer could not upload it");
  }

  VideoTarget GetVideoTarget() override {
    VideoTarget target;
    loop_.call([&] {
      compositor_.host().videoTarget(target.renderNode, target.modifiers);
    });
    return target;
  }

  /// The import is on the loop — it creates a VkImage — but it is one
  /// `vkAllocateMemory` against memory that already exists, not a decode.
  uint32_t AttachVideoBuffer(::nprpc::UniqueFd dmabuf,
                             flat::VideoBufferLayout_Direct layout) override {
    const void *session = CompositorImpl::sessionOfCall();
    if (!dmabuf) throw VideoBufferInvalid("no descriptor arrived with the call");
    if (compositor_.videoLeases().full(session)) {
      throw VideoBufferInvalid("a client may hold " +
                               std::to_string(VideoLeases::kPerSession));
    }
    if (layout.width() == 0 || layout.height() == 0 ||
        layout.width() > 16384 || layout.height() > 16384 ||
        layout.stride() < layout.width() * 4) {
      throw VideoBufferInvalid("layout does not describe a buffer");
    }
    const int fd = dmabuf.release();
    const uint32_t width = layout.width(), height = layout.height();
    const uint32_t fourcc = layout.fourcc(), offset = layout.planeOffset();
    const uint32_t stride = layout.stride();
    const uint64_t modifier = layout.modifier();
    const uint32_t handle = loop_.call([&] {
      const uint32_t made = compositor_.host().attachVideoBuffer(
          fd, width, height, fourcc, modifier, offset, stride);
      // Recorded on the loop, in the same visit: a session that ends between
      // the import and the record would otherwise leak the import.
      if (made != 0) compositor_.videoLeases().add(session, made);
      return made;
    });
    if (handle == 0) {
      throw VideoBufferInvalid("the renderer could not import it");
    }
    wlr_log(WLR_INFO, "video buffer %u: %ux%u fourcc %08x modifier 0x%016llx",
            handle, width, height, fourcc,
            static_cast<unsigned long long>(modifier));
    return handle;
  }

  ImageInfo ShowVideoBuffer(uint32_t handle) override {
    requireOwned(handle);
    return copyVideoBuffer(handle);
  }

  /// The wait is here, on the RPC pool thread serving the call, and never on
  /// the loop: a client's frame can take as long as its GPU likes, and the
  /// loop draws every window on the desktop. The copy itself is the same
  /// synchronous one `ShowVideoBuffer` makes, so nothing about when a window
  /// may sample the result changes.
  ImageInfo ShowFencedVideoBuffer(uint32_t handle,
                                  ::nprpc::UniqueFd ready) override {
    // Refused before waiting: a fence for somebody else's buffer is not
    // worth holding a thread for.
    requireOwned(handle);
    if (ready) {
      pollfd p{ready.get(), POLLIN, 0};
      int waited;
      do {
        waited = poll(&p, 1, kFenceWaitMs);
      } while (waited < 0 && errno == EINTR);
      if (waited == 0) {
        wlr_log(WLR_ERROR,
                "video buffer %u: its fence did not signal in %d ms; "
                "copying it anyway",
                handle, kFenceWaitMs);
      }
    }
    return copyVideoBuffer(handle);
  }

  void DetachVideoBuffer(uint32_t handle) override {
    const void *session = CompositorImpl::sessionOfCall();
    if (!compositor_.videoLeases().remove(session, handle)) return;
    loop_.call([&] { compositor_.host().detachVideoBuffer(handle); });
  }

 private:
  /// How long a fence may take before it is taken for a hung GPU.
  static constexpr int kFenceWaitMs = 2000;

  void requireOwned(uint32_t handle) const {
    const void *session = CompositorImpl::sessionOfCall();
    if (!compositor_.videoLeases().owns(session, handle)) {
      throw VideoBufferInvalid("video buffer " + std::to_string(handle) +
                               " is not this connection's");
    }
  }

  ImageInfo copyVideoBuffer(uint32_t handle) {
    ImageInfo info;
    const int id = loop_.call([&] {
      return compositor_.host().showVideoBuffer(handle, info.width,
                                                info.height);
    });
    if (id <= 0) throw VideoBufferInvalid("the renderer could not copy it");
    info.id = static_cast<uint32_t>(id);
    return info;
  }

  CompositorImpl &compositor_;
  LoopQueue &loop_;
};
class ControlPlaneImpl final : public ControlPlane {
 public:
  ~ControlPlaneImpl() override {
    if (rpc_) rpc_->destroy();
    // The path we published, not the one `referencePath()` would compute now:
    // a compositor must never unlink another session's reference, and the
    // only way to be sure is to remember what we wrote.
    if (!publishedPath_.empty()) std::remove(publishedPath_.c_str());
  }

  bool start(wl_event_loop *loop, CompositorHost &host) {
    if (!queue_.start(loop)) {
      wlr_log(WLR_ERROR, "control plane: could not add a loop source");
      return false;
    }

    // Two shared-memory rings per client, resident for as long as the window
    // is open, so this is what a window costs before it has drawn anything.
    // Almost everything here is tiny — input events, Present, heartbeats, a
    // window list — and would be happy with the 1 MiB default; `CaptureSurface`
    // is the exception, returning a whole window as a PNG in one reply, and a
    // ring that cannot carry one turns the agent's screenshot into a timeout.
    // So: sized for the one big message rather than for the traffic, and the
    // day captures travel in their own segment this can drop back.
    rpc_ = nprpc::RpcBuilder()
               .set_log_level(nprpc::LogLevel::warn)
               .shm_channel_sizes(4 * 1024 * 1024, 3 * 1024 * 1024)
               .build();
    if (rpc_ == nullptr) {
      wlr_log(WLR_ERROR, "control plane: could not build the RPC runtime");
      return false;
    }
    // One thread per concurrent client conversation, plus room for the input
    // streams, which live as long as their surfaces do — and since `Images`,
    // for decodes, which hold a thread for as long as one takes. Six leaves
    // the old four free while two pictures decode.
    rpc_->start_thread_pool(6);

    // Servants land on the compositor's loop, not on the shared-memory ring
    // thread. This is the rule "anything touching the scene runs on the loop"
    // expressed once, as a property of the POA, instead of as something every
    // servant method has to remember — and forgetting it would mean touching
    // wlroots from an RPC thread, which fails late and nowhere near the
    // mistake.
    //
    // It also frees the ring immediately: `CreateSurface` brings up a canvas
    // window and is not a microsecond-scale call like the rest of this
    // interface.
    nprpc::DispatchExecutor executor{};
    executor.ctx = &queue_;
    executor.post = [](void *ctx, nprpc::DispatchExecutor::WorkFn fn,
                       void *arg) {
      static_cast<LoopQueue *>(ctx)->post([fn, arg] { fn(arg); });
    };
    executor.is_running_on = [](void *ctx) {
      return static_cast<LoopQueue *>(ctx)->onLoopThread();
    };

    poa_ = rpc_->create_poa()
               .with_max_objects(8)
               .with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent)
               .with_object_id_policy(nprpc::PoaPolicy::ObjectIdPolicy::UserSupplied)
               .with_dispatch_executor(executor)
               .build();
    if (poa_ == nullptr) {
      wlr_log(WLR_ERROR, "control plane: could not create a POA");
      return false;
    }

    host_ = &host;
    servant_ = std::make_unique<CompositorImpl>(host, queue_, broker_, focus_,
                                                windows_, theme_, areas_,
                                                menu_, choices_, lock_);
    const nprpc::ObjectId oid = poa_->activate_object_with_id(
        0, servant_.get(), nprpc::ObjectActivationFlags::shm);

    // `Images` on a POA with no executor, so its calls stay on the RPC pool
    // and only visit the loop — see `ImagesImpl`. Off the transport thread
    // too: a decode blocks for as long as a decode takes, and the ring it
    // arrived on carries every other client's calls.
    imagesPoa_ = rpc_->create_poa()
                     .with_max_objects(1)
                     // Persistent, like the compositor's own: it lives as
                     // long as the process, not as long as one connection.
                     .with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent)
                     .with_object_id_policy(
                         nprpc::PoaPolicy::ObjectIdPolicy::UserSupplied)
                     .with_transport_affinity(
                         nprpc::PoaPolicy::TransportAffinity::NeverBlockTransport)
                     .build();
    if (imagesPoa_ == nullptr) {
      wlr_log(WLR_ERROR, "control plane: could not create the images POA");
      return false;
    }
    images_ = std::make_unique<ImagesImpl>(*servant_, queue_);
    servant_->setImagesReference(imagesPoa_->activate_object_with_id(
        0, images_.get(), nprpc::ObjectActivationFlags::shm));

    // The reference as a string: everything a client needs to reach this
    // object, shared-memory endpoint included, on one line of text. A file
    // rather than a nameserver because this is one machine and one desktop
    // session, and requiring a separate process to start first would be a
    // deployment step in exchange for nothing.
    const std::string path = ControlPlane::referencePath();
    std::ofstream file(path, std::ios::trunc);
    if (!file) {
      wlr_log(WLR_ERROR, "control plane: cannot write '%s'", path.c_str());
      return false;
    }
    file << oid.to_string();
    file.close();
    publishedPath_ = path;

    wlr_log(WLR_INFO, "control plane: listening, reference at %s", path.c_str());
    return true;
  }

  uint32_t postInput(uint32_t surfaceId, uint32_t kind, float x, float y,
                     int32_t button, int32_t mods) override {
    return broker_.broadcast(surfaceId, make_event(kind, x, y, button, mods));
  }

  void surfaceGone(uint32_t surfaceId) override {
    broker_.closeAll(surfaceId);
    // And its menu answers, for the same reason: the panel that asked for the
    // menu is the panel that has gone.
    choices_.closeAll(surfaceId);
    // A panel's area subscription dies with the panel, the same way its input
    // stream does — and it is the only thing that ends this stream from the
    // compositor's side, since nothing else is watching for the client.
    areas_.closeAll(surfaceId);
  }

  void postPanelAreas() override {
    // Nothing subscribed is the common case — no dock, or a dock that has not
    // asked — and it costs one empty vector.
    for (uint32_t id : areas_.panels()) {
      areas_.tell(id, host_->panelCovered(id));
    }
  }

  bool postMenu(
      uint32_t serial, int32_t x, int32_t y, uint32_t target,
      const std::string &title,
      const std::vector<CompositorHost::MenuEntry> &items,
      uint32_t maxHeight) override {
    MenuRequest request{};
    request.serial = serial;
    request.x = x;
    request.y = y;
    request.target = target;
    request.title = title;
    request.maxHeight = maxHeight;
    request.items.reserve(items.size());
    for (const auto &entry : items) {
      MenuItem item{};
      item.id = entry.id;
      item.title = entry.title;
      item.kind = static_cast<MenuItemKind>(entry.kind);
      item.checked = entry.checked;
      item.enabled = entry.enabled;
      item.shortcut = entry.shortcut;
      item.parent = entry.parent;
      item.icon = entry.icon;
      request.items.push_back(std::move(item));
    }
    return menu_.send(request);
  }

  bool postLockState(const LockInfo &info) override {
    LockState state{};
    state.status = static_cast<LockStatus>(info.status);
    state.failures = info.failures;
    state.user = info.user;
    state.message = info.message;
    state.capsLock = info.capsLock;
    state.numLock = info.numLock;
    state.layout = info.layout;
    state.screensOff = info.screensOff;
    return lock_.send(state);
  }

  bool postMenuChoice(uint32_t surfaceId, uint32_t serial,
                      uint32_t chosen) override {
    return choices_.send(surfaceId, serial, chosen);
  }

  bool menuChoiceSubscribed(uint32_t surfaceId) override {
    return choices_.subscribed(surfaceId);
  }

  void postWindowList() override {
    // Nothing to build when nobody is listening: a desktop with no dock and no
    // task list should not pay for a snapshot on every focus change.
    if (windows_.empty()) return;
    WindowList list = servant_->currentList();
    // Monotonic, so a shell's ack names the snapshot it drew — the same
    // contract `InputEvent.serial` has.
    list.serial = ++listSerial_;
    windows_.broadcast(list);
  }

  void postSystemTheme() override {
    if (theme_.empty()) return;
    SystemTheme theme = servant_->currentTheme();
    theme.serial = ++themeSerial_;
    theme_.broadcast(theme);
  }

  void postActiveWindow(uint32_t surfaceId, const std::string &title,
                        const std::string &menuService,
                        const std::string &menuObjectPath, uint32_t pid,
                        uint32_t registrarId, bool alwaysOnTop,
                        const std::string &appId) override {
    ActiveWindow window{};
    window.appId = appId;
    window.alwaysOnTop = alwaysOnTop;
    window.surfaceId = surfaceId;
    window.title = title;
    window.menuService = menuService;
    window.menuObjectPath = menuObjectPath;
    window.pid = pid;
    window.registrarId = registrarId;
    // Queued, never written from here. Two things go wrong when the loop
    // thread does the writing itself, and both were seen: focus changes
    // *inside* an RPC dispatch (`CreateSurface` focuses the window it just
    // opened) re-enter the RPC layer the loop is already running under, and a
    // subscriber that has stopped reading — the panel process dying is the
    // ordinary way — blocks the write on a full buffer. Either one stops the
    // compositor answering anybody. See `FocusBroker`.
    focus_.broadcast(window);
  }

 private:
  LoopQueue queue_;
  InputBroker broker_;
  FocusBroker focus_;
  ListBroker windows_;
  ThemeBroker theme_;
  AreaBroker areas_;
  MenuBroker menu_;
  ChoiceBroker choices_;
  LockBroker lock_;
  CompositorHost *host_ = nullptr;
  uint32_t listSerial_ = 0;
  uint32_t themeSerial_ = 0;
  nprpc::Rpc *rpc_ = nullptr;
  nprpc::Poa *poa_ = nullptr;
  std::unique_ptr<CompositorImpl> servant_;
  nprpc::Poa *imagesPoa_ = nullptr;
  /// After `servant_`, so it goes first: it holds a reference to it.
  std::unique_ptr<ImagesImpl> images_;
  std::string publishedPath_;
};

}  // namespace

std::string ControlPlane::sessionId() {
  // The Wayland socket names the session, so it names the control plane too.
  //
  // Nothing else has to be configured for that to work: `main` publishes
  // `WAYLAND_DISPLAY` before this runs, and every process started from inside
  // the session inherits it — which is exactly the set of processes that
  // should reach *this* compositor. A nested one, started from a terminal in
  // an existing session, gets its own socket from
  // `wl_display_add_socket_auto` and therefore its own name here, without
  // being told it is nested.
  const char *display = std::getenv("WAYLAND_DISPLAY");
  if (display == nullptr || *display == '\0') return "default";
  // The protocol allows an absolute path. The last component still names the
  // socket, and it is the only part that can go in a filename.
  std::string_view name{display};
  if (const auto slash = name.rfind('/'); slash != std::string_view::npos) {
    name.remove_prefix(slash + 1);
  }
  return std::string(name);
}

std::string ControlPlane::referencePath() {
  // One name per session, not per machine. Two compositors sharing
  // `XDG_RUNTIME_DIR` is the ordinary case while developing one — a nested
  // session inside the live one — and with a single well-known name the
  // second to start owns the file: every client launched afterwards connects
  // to it, including the clients of the session that was already running, and
  // the file is deleted out from under that session when the nested one ends.
  if (const char *forced = std::getenv("LAVA_COMPOSITOR_IOR")) {
    if (*forced != '\0') return forced;
  }
  const char *dir = std::getenv("XDG_RUNTIME_DIR");
  return std::string(dir ? dir : "/tmp") + "/lava-compositor-" + sessionId() +
         ".ior";
}

std::unique_ptr<ControlPlane> ControlPlane::start(wl_event_loop *loop,
                                                  CompositorHost &host) {
  auto self = std::make_unique<ControlPlaneImpl>();
  if (!self->start(loop, host)) return nullptr;
  return self;
}

}  // namespace lava
