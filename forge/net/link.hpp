#pragma once
// A way to one other program, and one in this one that is as bad as asked for.
#include <deque>
#include <functional>
#include <memory>
#include <random>
#include <utility>

#include "forge/net/wire.hpp"

namespace forge::net {

/// Used from one thread, which asks it for what came.
class Link {
 public:
  virtual ~Link() = default;
  /// Arrives, after all that was sent this way before. False when the way is
  /// closed.
  virtual bool sure(Bytes message) = 0;
  /// May not arrive. No more than kFreshBytes.
  virtual void fresh(Bytes packet) = 0;
  /// The next that came, sure ones or fresh ones.
  virtual std::optional<Bytes> nextSure() = 0;
  virtual std::optional<Bytes> nextFresh() = 0;
  /// Nobody is there any more. What came before that can still be read.
  virtual bool closed() const = 0;
};

/// Two ends in memory. Time goes by when it is told to, so that a run is the
/// same every time.
class Wire {
 public:
  struct Weather {
    /// One way, seconds, and up to so much more, which also mixes up the order.
    double delay = 0, jitter = 0;
    /// Of the fresh packets.
    double lost = 0;
    /// Bytes a second each way that the sure way gets through; 0: all.
    double sureRate = 0;
  };
  Wire() : Wire(Weather(), 1) {}
  explicit Wire(Weather weather, uint32_t seed = 1) : state_(std::make_shared<State>(weather, seed)) {}
  std::unique_ptr<Link> end(int side) { return std::make_unique<End>(state_, side); }
  void advance(double seconds);
  Weather& weather() { return state_->weather; }
  /// Looks at a fresh packet that is about to be sent, and may lose it.
  std::function<bool(int from, const Bytes&)>& loses() { return state_->loses; }
  uint64_t sent(int side) const { return state_->sent[side]; }

 private:
  struct State {
    State(Weather weather, uint32_t seed) : weather(weather), dice(seed) {}
    Weather weather;
    std::mt19937 dice;
    std::function<bool(int, const Bytes&)> loses;
    double now = 0;
    bool closed = false;
    struct Under {
      double due;
      Bytes bytes;
    };
    std::deque<Under> sure[2];
    double sureFree[2] = {};
    std::vector<Under> fresh[2];
    uint64_t sent[2] = {};
  };
  class End : public Link {
   public:
    End(std::shared_ptr<State> state, int side) : state_(std::move(state)), side_(side) {}
    ~End() override { state_->closed = true; }
    bool sure(Bytes message) override;
    void fresh(Bytes packet) override;
    std::optional<Bytes> nextSure() override;
    std::optional<Bytes> nextFresh() override;
    bool closed() const override { return state_->closed; }

   private:
    std::shared_ptr<State> state_;
    int side_;
  };
  std::shared_ptr<State> state_;
};

}  // namespace forge::net
