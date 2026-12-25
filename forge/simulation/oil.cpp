#include "oil.hpp"

#include <algorithm>

namespace forge {

void OilField::take(double amount) {
  /// How springy rock and oil are, 1/Pa.
  constexpr double kSpring = 2.1e-7;
  amount = std::min(amount, oil);
  oil -= amount, pressure -= amount / (kSpring * pores);
}

Bore::Out Bore::run(OilField* field, const Top& top, double seconds) {
  /// The pumps change the mud this fast, kg/m3 each second, bring what oil is
  /// in it up in so many seconds, and a finished well is clear in so many.
  constexpr double kMixes = 40, kRound = 20, kClears = 15;
  if (top.pumps) mud += std::clamp(std::clamp(top.mud, kLight, kHeavy) - mud, -kMixes * seconds, kMixes * seconds);
  if (!field || !field->any() || !open()) return oil = 0, Out{};
  Out out;
  if (top.lets && top.open > 0 && top.most > 0 && oil < 1) {
    const double goes = std::min(1 - oil, seconds / kClears);
    oil += goes, out.flow += goes * kHolds / seconds;
  }
  const double over = field->pressure - weight();
  if (over <= 0) {
    if (top.pumps) oil = std::max(oil - seconds / kRound, 0.0);
    // Too heavy: it goes into the cracks, and stays there.
    if (weight() > field->bears()) harm = std::max(harm - 0.02 * seconds, 0.2);
    return out;
  }
  out.pressure = over * (1 - top.open);
  if (top.open <= 0 || top.most <= 0) {
    out.pressure = over;
    if (top.pumps) oil = std::max(oil - seconds / kRound, 0.0);
    return out;
  }
  const double freely = kEase * harm * over * top.open * seconds, amount = std::min({freely, field->oil, top.most});
  if (freely > 0) out.pressure = over * (1 - top.open * amount / freely);
  field->take(amount);
  out.flow += amount / seconds;
  // Oil is lighter than the mud it pushes out, so the more there is the
  // faster more comes.
  if (oil < 1) oil = std::min(oil + amount / kHolds, 1.0);
  else out.oil = amount / seconds;
  return out;
}

}  // namespace forge
