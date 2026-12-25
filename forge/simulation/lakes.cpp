#include "lakes.hpp"

#include "levels.hpp"

#include <algorithm>
#include <limits>
#include <thread>

namespace forge {

namespace {
/// 64 << 4 cells to a face's edge: some 15 m on a planet of 10 km. Saves are
/// made for it.
constexpr uint32_t kMapLevel = 4;
/// New levels count this many steps of the water after they were asked for:
/// two seconds.
constexpr uint64_t kSolveSteps = 40;
/// How far, m, trades must move a lake before that is worth it.
constexpr float kDrift = 0.02f;
/// How far, m, a level has to move before those who sleep there hear of it.
constexpr float kTell = 0.04f;
}  // namespace

/// The ground water stands on, and the rivers: each reads all of the planet.
bool Lakes::survey(Ground& ground, std::string& error) {
  char why[256]{}, whyNot[256]{};
  auto rivers = std::async(std::launch::async, [&] { return lf_cms_planet_rivers(ground.planet(), sea_, whyNot, sizeof whyNot); });
  ground_ = lf_cms_planet_ground(ground.planet(), kMapLevel, why, sizeof why);
  rivers_ = rivers.get();
  if (!ground_ || !rivers_) error = ground_ ? whyNot : why;
  return ground_ && rivers_;
}

std::unique_ptr<Lakes> Lakes::make(Ground& ground, double sea, bool drawn, bool resumes, std::string& error) {
  std::unique_ptr<Lakes> lakes(new Lakes(ground, sea, drawn));
  if (!lakes->survey(ground, error)) return nullptr;
  lakes->follow(true);  // what is dug and built already
  if (resumes) {
    lakes->wanted_ = lakes->newGround_ = false;
    return lakes;
  }
  Solved first = lakes->solve(nullptr).get();
  lakes->water_ = first.water;
  lakes->wanted_ = lakes->newGround_ = false;
  error = first.error;
  return lakes->water_ ? std::move(lakes) : nullptr;
}

std::unique_ptr<Lakes> Lakes::copy(Ground& ground, double sea, std::span<const uint8_t> levels, std::string& error) {
  std::unique_ptr<Lakes> lakes(new Lakes(ground, sea, true));
  lakes->copy_ = true;
  char why[256]{};
  if (!lakes->survey(ground, error)) return nullptr;
  const size_t n = lf_cms_ground_cells(lakes->ground_);
  lakes->levels_.resize(6 * n * n);
  if (!unpackLevels(levels, lakes->levels_, true)) {
    error = "what was said of the lakes makes no sense";
    return nullptr;
  }
  lakes->follow(true);
  lakes->water_ = lf_cms_ground_water_at(lakes->ground_, sea, nullptr, lakes->levels_.data(), uint32_t(lakes->levels_.size()), why, sizeof why);
  lakes->wanted_ = false;
  if (!lakes->water_) error = why;
  return lakes->water_ ? std::move(lakes) : nullptr;
}

std::vector<uint8_t> Lakes::packed() const {
  uint32_t count = 0;
  const float* levels = lf_cms_water_levels(water_, &count);
  return packLevels({levels, count}, {});
}

Lakes::Turn Lakes::refresh(bool wait, std::string& failure) {
  if (job_.valid()) {
    if (!wait && job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return Turn::Late;
    Solved done = job_.get();
    if (!done.water) {
      failure = done.error;
      return Turn::Failed;
    }
    lf_cms_water_destroy(std::exchange(water_, done.water));
    return Turn::New;
  }
  // Dug, their beds are others too: something is said after that as well.
  if (news_.empty()) return Turn::Nothing;
  job_ = std::async(std::launch::async, [this, ground = lf_cms_ground_copy(ground_), previous = water_, news = std::exchange(news_, {})] {
    Solved out{};
    char why[256]{};
    for (const auto& change : news)
      if (!unpackLevels(change, levels_, false)) out.error = "what was said of the lakes makes no sense";
    if (out.error.empty()) {
      out.water = lf_cms_ground_water_at(ground, sea_, previous, levels_.data(), uint32_t(levels_.size()), why, sizeof why);
      out.error = why;
    }
    lf_cms_ground_destroy(ground);
    return out;
  });
  return wait ? refresh(true, failure) : Turn::Late;
}

Lakes::~Lakes() {
  if (job_.valid()) lf_cms_water_destroy(job_.get().water);
  lf_cms_rivers_destroy(rivers_);
  lf_cms_water_destroy(water_);
  lf_cms_ground_destroy(ground_);
}

namespace {
void append(std::vector<Ground::Box>& to, const float* boxes, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i, boxes += 6)
    to.push_back({{boxes[0], boxes[1], boxes[2]}, {boxes[3], boxes[4], boxes[5]}});
}
}  // namespace

std::future<Lakes::Solved> Lakes::solve(const LFCmsWater* previous) {
  // A copy, as the ground may be dug meanwhile.
  LFCmsGround* ground = lf_cms_ground_copy(ground_);
  return std::async(std::launch::async, [this, ground, previous, sea = sea_, cells = heldCells_, volumes = heldVolumes_] {
    char why[256]{};
    LFCmsWater* water = lf_cms_ground_water(ground, sea, previous, 1, LF_CMS_WATER_WET_AT_ONCE, cells.data(), volumes.data(),
                                            uint32_t(cells.size()), why, sizeof why);
    lf_cms_ground_destroy(ground);
    if (!drawn_) lf_cms_water_trim(water);
    Solved out{water, why, {}, {}};
    if (!water) return out;
    if (previous) {
      // Nobody changes the levels of what was there: only its volumes.
      uint32_t count = 0, before = 0;
      const float *now = lf_cms_water_levels(water, &count), *then = lf_cms_water_levels(previous, &before);
      if (count == before) out.change = packLevels({now, count}, {then, before});
    }
    told_.resize(lf_cms_water_moved(water, 0, nullptr, 0, nullptr), std::numeric_limits<float>::quiet_NaN());
    const float* boxes = nullptr;
    const uint32_t count = lf_cms_water_moved(water, kTell, told_.data(), uint32_t(told_.size()), &boxes);
    append(out.moved, boxes, count);
    return out;
  });
}

std::vector<Ground::Box> Lakes::moved() {
  const float* boxes = nullptr;
  const uint32_t count = lf_cms_rivers_moved(rivers_, kTell, &boxes);
  append(moved_, boxes, count);
  return std::exchange(moved_, {});
}

std::optional<Lakes::At> Lakes::at(DVec3 p, bool flooded) const {
  const float at[3] = {float(p.x), float(p.y), float(p.z)};
  const double height = length(p) - planet_.radius();
  std::optional<At> best;
  const auto take = [&](const LFCmsWaterAt& w) {
    const double over = w.surface - height;
    if (over > 0 && (!best || over > best->over)) best = At{over, {w.velocity[0], w.velocity[1], w.velocity[2]}};
  };
  LFCmsWaterAt found{};
  if (!flooded && lf_cms_water_at(water_, at, &found)) take(found);
  if (lf_cms_rivers_water_at(rivers_, at, &found)) take(found);
  return best;
}

bool Lakes::follow(bool wait) {
  int32_t changed;
  while ((changed = lf_cms_ground_follow(ground_, planet_.volume())) < 0) {
    if (!wait) return false;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  if (changed) wanted_ = newGround_ = true;
  if (copy_) return true;  // whoever runs the rivers says how they are
  while ((changed = lf_cms_rivers_follow(rivers_, planet_.volume())) < 0) {
    if (!wait) return false;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  touched_ |= changed == 1;
  return true;
}

void Lakes::apply(uint32_t cell, double volume) {
  if (!lf_cms_water_exchange(water_, ground_, cell, volume)) lost_ += volume;
}

void Lakes::trade(std::span<const uint32_t> cells, std::span<const double> volumes) {
  for (size_t i = 0; i < cells.size(); ++i) {
    if (job_.valid()) queued_[cells[i]] += volumes[i];
    else apply(cells[i], volumes[i]);
  }
}

void Lakes::hold(std::span<const uint32_t> cells, std::span<const double> volumes) {
  heldCells_.assign(cells.begin(), cells.end());
  heldVolumes_.assign(volumes.begin(), volumes.end());
}

Lakes::Turn Lakes::turn(uint64_t step, bool wait, double giveUp, std::string& failure) {
  if (job_.valid()) {
    if (step < started_ + kSolveSteps) return Turn::Nothing;
    const double spent = std::chrono::duration<double>(std::chrono::steady_clock::now() - since_).count();
    const double left = std::max(0.0, giveUp - spent);
    if (job_.wait_for(std::chrono::duration<double>(wait ? left : 0)) != std::future_status::ready) {
      if (!wait && left > 0) return Turn::Late;
      failure = "the levels of the lakes were not done in time";
      return Turn::Failed;
    }
    Solved done = job_.get();
    if (!done.water) {
      failure = done.error;
      return Turn::Failed;
    }
    lf_cms_water_destroy(std::exchange(water_, done.water));
    packedChange_ = std::move(done.change);
    moved_.insert(moved_.end(), done.moved.begin(), done.moved.end());
    for (const auto& [cell, volume] : queued_) apply(cell, volume);
    queued_.clear();
    return Turn::New;
  }
  // A scan of the pools that traded: not worth it at every step.
  if (!wanted_ && step >= started_ + kSolveSteps && step % 10 == 0)
    wanted_ = lf_cms_water_drift(water_, heldCells_.data(), heldVolumes_.data(), uint32_t(heldCells_.size())) >= kDrift;
  if (std::exchange(wanted_, false)) {
    job_ = solve(water_);
    solvedGround_ = std::exchange(newGround_, false);
    started_ = step;
    since_ = std::chrono::steady_clock::now();
  }
  return Turn::Nothing;
}

double Lakes::waiting() const {
  double sum = 0;
  for (const auto& [cell, volume] : queued_) sum += volume;
  return sum;
}
double Lakes::stored() const { return lf_cms_water_stats(water_).stored - waiting(); }
double Lakes::given() const { return lf_cms_water_stats(water_).volumetric + waiting() + lost_; }
double Lakes::error() const { return lf_cms_water_stats(water_).error; }

std::pair<std::vector<uint32_t>, std::vector<double>> Lakes::owed() const {
  std::pair<std::vector<uint32_t>, std::vector<double>> out;
  for (const auto& [cell, volume] : queued_) out.first.push_back(cell), out.second.push_back(volume);
  return out;
}

std::vector<uint32_t> Lakes::liveRivers() const {
  std::vector<uint32_t> out(lf_cms_rivers_save(rivers_, nullptr, 0));
  lf_cms_rivers_save(rivers_, out.data(), uint32_t(out.size()));
  return out;
}

bool Lakes::resume(LFCmsWater* water, std::string& error) {
  told_.clear();  // of the lakes as they once were
  const Solved now = solve(water).get();
  lf_cms_water_destroy(water);
  if (!now.water) {
    error = now.error;
    return false;
  }
  lf_cms_water_destroy(std::exchange(water_, now.water));
  return true;
}

}  // namespace forge
