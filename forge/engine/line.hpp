#pragma once
// What both have who show the engine's frames, the editor and whatever has a
// scene in it: how they are reached, and how they are told.
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <nprpc/nprpc.hpp>
#include <stdexcept>
#include <string>
#include <thread>

#include "loop.hpp"

namespace forge {

/// The calls to the app, in order, on a thread of their own: a frame is only
/// answered once the compositor has it, and the next one is drawn meanwhile.
template <class App>
class Outbox {
 public:
  using Call = std::function<void(App&)>;
  explicit Outbox(nprpc::ObjectPtr<App> to) : to_(std::move(to)), thread_([this] { run(); }) {}
  ~Outbox() {
    {
      std::lock_guard lock(mutex_);
      over_ = true;
    }
    came_.notify_one();
    thread_.join();
  }

  /// `then`, however it went.
  void send(const char* what, Call call, std::function<void()> then = {}) {
    {
      std::lock_guard lock(mutex_);
      calls_.push_back([this, what, call = std::move(call), then = std::move(then)] {
        try {
          call(*to_.get());
        } catch (const std::exception& wrong) {
          std::fprintf(stderr, "LavaForgeEngine: %s: %s\n", what, wrong.what());
        }
        if (then) then();
      });
    }
    came_.notify_one();
  }
  /// After all before it, and only then goes on. What it throws comes out.
  void ask(Call call) {
    std::promise<void> done;
    {
      std::lock_guard lock(mutex_);
      calls_.push_back([this, &call, &done] {
        try {
          call(*to_.get());
          done.set_value();
        } catch (...) {
          done.set_exception(std::current_exception());
        }
      });
    }
    came_.notify_one();
    done.get_future().get();
  }

 private:
  void run() {
    for (;;) {
      std::function<void()> next;
      {
        std::unique_lock lock(mutex_);
        came_.wait(lock, [this] { return over_ || !calls_.empty(); });
        if (over_) return;
        next = std::move(calls_.front());
        calls_.pop_front();
      }
      next();
    }
  }
  nprpc::ObjectPtr<App> to_;
  std::mutex mutex_;
  std::condition_variable came_;
  std::deque<std::function<void()>> calls_;
  bool over_ = false;
  std::thread thread_;
};

/// Of a program that was started with the reference of `App`: `servant` is
/// asked on the loop's thread, by the reference that is returned. Throws.
template <class App, class Servant>
std::string connectTo(Loop& loop, Servant& servant, const std::string& app, nprpc::Rpc*& rpc, std::unique_ptr<Outbox<App>>& outbox) {
  rpc = nprpc::RpcBuilder().set_log_level(nprpc::LogLevel::warn).build();
  rpc->start_thread_pool(2);
  nprpc::DispatchExecutor executor{};
  executor.ctx = &loop;
  executor.post = [](void* to, nprpc::DispatchExecutor::WorkFn work, void* arg) { static_cast<Loop*>(to)->post([work, arg] { work(arg); }); };
  executor.is_running_on = [](void* on) { return static_cast<Loop*>(on)->here(); };
  nprpc::Poa* poa = rpc->create_poa()
                        .with_max_objects(1)
                        .with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent)
                        .with_dispatch_executor(executor)
                        .build();
  const nprpc::ObjectId self = poa->activate_object(&servant, nprpc::ObjectActivationFlags::shm);

  nprpc::Object* there = nprpc::Object::from_string(app);
  if (!there || !there->select_endpoint()) throw std::runtime_error("the app's viewport cannot be reached");
  // Longer than a call takes: the first frame waits for the compositor.
  there->set_timeout(5000);
  nprpc::ObjectPtr<App> to(nprpc::narrow<App>(there));
  if (!to) throw std::runtime_error("that is no viewport of this version");
  outbox = std::make_unique<Outbox<App>>(std::move(to));
  return self.to_string();
}

}  // namespace forge
