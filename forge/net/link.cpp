#include "forge/net/link.hpp"

#include <algorithm>

namespace forge::net {

void Wire::advance(double seconds) { state_->now += seconds; }

bool Wire::End::sure(Bytes message) {
  State& s = *state_;
  if (s.closed) return false;
  s.sent[side_] += message.size();
  double& free = s.sureFree[side_];
  free = std::max(free, s.now);
  if (s.weather.sureRate > 0) free += double(message.size()) / s.weather.sureRate;
  auto& queue = s.sure[1 - side_];
  // Lost and sent again it is later, and so is all behind it.
  double due = free + s.weather.delay;
  if (std::uniform_real_distribution<double>()(s.dice) < s.weather.lost) due += 2 * s.weather.delay;
  if (!queue.empty()) due = std::max(due, queue.back().due);
  queue.push_back({due, std::move(message)});
  return true;
}

void Wire::End::fresh(Bytes packet) {
  State& s = *state_;
  s.sent[side_] += packet.size();
  std::uniform_real_distribution<double> chance;
  const double luck = chance(s.dice), late = chance(s.dice);
  if (s.closed || packet.size() > 1286 || luck < s.weather.lost || (s.loses && s.loses(side_, packet))) return;
  s.fresh[1 - side_].push_back({s.now + s.weather.delay + late * s.weather.jitter, std::move(packet)});
}

std::optional<Bytes> Wire::End::nextSure() {
  auto& queue = state_->sure[side_];
  if (queue.empty() || queue.front().due > state_->now + 1e-9) return std::nullopt;
  Bytes out = std::move(queue.front().bytes);
  queue.pop_front();
  return out;
}

std::optional<Bytes> Wire::End::nextFresh() {
  auto& under = state_->fresh[side_];
  const auto next = std::ranges::min_element(under, {}, &State::Under::due);
  if (next == under.end() || next->due > state_->now + 1e-9) return std::nullopt;
  Bytes out = std::move(next->bytes);
  under.erase(next);
  return out;
}

}  // namespace forge::net
