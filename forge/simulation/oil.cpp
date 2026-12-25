#include "oil.hpp"

#include <algorithm>

namespace forge {

namespace {
/// How springy rock and oil are, 1/Pa.
constexpr double kSpring = 2.1e-7;
}  // namespace

double OilField::wet() const {
  // Water gets at a little more than half of what there was, and where it was
  // pressed in beside the well it finds a short way.
  const double x = std::clamp(flood / std::max(0.55 * 0.7 * pores * swept, 1e-9), 0.0, 1.0), a = x * x * x, b = (1 - x) * (1 - x) * (1 - x);
  return a / (a + b);
}

double OilField::take(double amount) {
  const double water = std::min(amount * wet(), flood), out = std::min(amount - water, oil);
  oil -= out, flood -= water, pressure -= (out + water) / (kSpring * pores);
  return water;
}

void OilField::put(double amount, double sweeps) {
  if (amount <= 0) return;
  swept = (swept * pushed + sweeps * amount) / (pushed + amount);
  pushed += amount, flood += amount, pressure += amount / (kSpring * pores);
}

double Bore::inject(OilField& field, double over, double open, double sweeps, double most, double seconds) {
  mud = kLight, oil = 0;
  if (!this->open()) return 0;
  // Not so hard that the rock cracks.
  const double push = std::min(kLight * 9.81 * reach + over, field.bears()) - field.pressure;
  if (push <= 0 || open <= 0) return 0;
  const double goes = std::min({kEase * harm * push * open * seconds, push * kSpring * field.pores, most});
  field.put(goes, sweeps);
  return goes;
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
  const double wet = field->wet(), over = field->pressure - weight(wet);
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
  const double freely = kEase * harm * over * top.open * seconds, amount = std::min({freely, field->oil + field->flood, top.most});
  if (freely > 0) out.pressure = over * (1 - top.open * amount / freely);
  const double water = field->take(amount);
  out.flow += amount / seconds;
  // Oil is lighter than the mud it pushes out, so the more there is the
  // faster more comes.
  if (oil < 1) oil = std::min(oil + amount / kHolds, 1.0);
  else out.oil = (amount - water) / seconds, out.water = water / seconds;
  return out;
}

}  // namespace forge
