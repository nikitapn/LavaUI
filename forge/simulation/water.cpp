#include "water.hpp"

#include <algorithm>

namespace forge {

std::shared_ptr<Compute> Compute::open(const std::string& name, std::string& error) {
  char why[256]{};
  LFCmsDevice* device = lf_cms_device_create(name.empty() ? nullptr : name.c_str(), why, sizeof why);
  if (!device) error = why;
  return device ? std::shared_ptr<Compute>(new Compute(device)) : nullptr;
}
Compute::~Compute() { lf_cms_device_destroy(device_); }
std::string Compute::name() const { return lf_cms_device_name(device_); }

std::unique_ptr<Water> Water::make(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings,
                                   float gravity, std::string& error) {
  std::unique_ptr<Water> water(new Water(ground, std::move(compute), settings));
  const bool gpu = water->compute_ != nullptr;
  if (gpu) lf_cms_use_device(ground.volume(), water->compute_->handle());
  char why[256]{};
  water->flood_ = lf_cms_flood_create_hybrid(ground.volume(), settings.spacing, gpu, why, sizeof why);
  if (!water->flood_) {
    error = why;
    return nullptr;
  }
  lf_cms_flood_set_drawn(water->flood_, 0);
  lf_cms_flood_set_gravity(water->flood_, gravity);
  lf_cms_flood_set_lifetime(water->flood_, settings.filmSeconds);
  lf_cms_flood_set_aging(water->flood_, settings.filmSeconds > 0);
  water->report_.onGpu = gpu;
  return water;
}

Water::~Water() { lf_cms_flood_destroy(flood_); }

Water::Turn Water::collect(std::string& failure) {
  if (!out_) return Turn::Nothing;
  const double spent = std::chrono::duration<double>(std::chrono::steady_clock::now() - since_).count();
  const double left = std::max(0.0, settings_.giveUpSeconds - spent);
  if (!lf_cms_flood_wait(flood_, settings_.late == LateWater::Wait ? left : 0)) {
    ++report_.late;
    if (settings_.late == LateWater::Lag && left > 0) return Turn::Late;
    failure = "a step of the water was not done in time";
    failed_ = true;
    out_ = false;
    return Turn::Failed;
  }
  out_ = false;
  char why[256]{};
  if (lf_cms_flood_poll(flood_, why, sizeof why) < 0) {
    failure = why;
    failed_ = true;
    return Turn::Failed;
  }
  if (!still_) ++report_.steps;
  read();
  return Turn::Taken;
}

void Water::read() {
  const LFCmsFloodStats st = lf_cms_flood_stats(flood_);
  report_.added = st.added;
  report_.stored = st.stored;
  report_.error = st.error;
  report_.drawings = lf_cms_flood_drawings(flood_);

  turbines_.clear();
  std::vector<LFCmsTurbine> found(lf_cms_flood_turbines(flood_, nullptr, 0));
  found.resize(std::min<size_t>(found.size(), lf_cms_flood_turbines(flood_, found.data(), uint32_t(found.size()))));
  bool turning = false;
  for (const LFCmsTurbine& t : found) turbines_[t.edge] = {t.flow, t.head}, turning |= t.flow > 0;

  const float* boxes = nullptr;
  const uint32_t n = lf_cms_flood_awake_boxes(flood_, &boxes);
  awake_.clear();
  for (uint32_t i = 0; i < n; ++i, boxes += 6)
    awake_.push_back({{boxes[0], boxes[1], boxes[2]}, {boxes[3], boxes[4], boxes[5]}});
  // Splashes in the air are bricks that do not sleep.
  resting_ = n == 0 && st.bricks == st.sleeping_bricks && !turning && !fed_;
}

void Water::setSprings(std::span<const LFCmsSpring> springs) {
  lf_cms_flood_set_springs(flood_, springs.data(), uint32_t(springs.size()));
  fed_ = !springs.empty();
  resting_ = false;
}

void Water::setPipes(const Pipes& pipes) {
  lf_cms_flood_set_pipes(flood_, pipes.nodes.data(), uint32_t(pipes.nodes.size()), pipes.edges.data(), uint32_t(pipes.edges.size()));
  resting_ = false;
}

void Water::setSolids(std::span<const LFCmsSolid> solids) {
  if (lf_cms_set_solids(ground_.volume(), solids.data(), uint32_t(solids.size()))) resting_ = false;
}

void Water::pour(DVec3 at, float radius) {
  lf_cms_flood_pour(flood_, float(at.x), float(at.y), float(at.z), radius);
  resting_ = false;
}

void Water::watch(std::span<const DVec3> points) {
  std::vector<float> xyz;
  xyz.reserve(points.size() * 3);
  for (const DVec3& p : points) xyz.insert(xyz.end(), {float(p.x), float(p.y), float(p.z)});
  unseen_ = lf_cms_flood_watch(flood_, xyz.data(), uint32_t(points.size())) != 0;
}

void Water::launch(bool still) {
  if (failed_ || out_) return;
  still_ = still || resting_;
  if (still_ && !still && !unseen_) {
    ++report_.steps;  // its time goes on
    return;
  }
  out_ = lf_cms_flood_step(flood_, still_ ? 0 : 1, 0, 0, 0) == 1;
  if (still_ && !still) ++report_.steps;
  since_ = std::chrono::steady_clock::now();
}

std::optional<Water::At> Water::at(DVec3 p) const {
  const float at[3] = {float(p.x), float(p.y), float(p.z)};
  LFCmsWaterAt found{};
  if (lf_cms_flood_water_at(flood_, at, &found) != 1) return std::nullopt;
  const double radius = ground_.radius();
  const double height = radius > 0 ? length(p) - radius : p.y;
  return At{found.surface - height, {found.velocity[0], found.velocity[1], found.velocity[2]}};
}

bool Water::knows(DVec3 p) const {
  const float at[3] = {float(p.x), float(p.y), float(p.z)};
  return lf_cms_flood_water_at(flood_, at, nullptr) >= 0;
}

bool Water::out() const { return out_ || !lf_cms_flood_wait(flood_, 0); }

Water::Through Water::turbine(uint32_t edge) const {
  const auto it = turbines_.find(edge);
  return it == turbines_.end() ? Through{} : it->second;
}

uint64_t Water::save(const std::string& file, const std::string& edits, std::string& error) const {
  char why[256]{};
  const uint64_t end = lf_cms_checkpoint_save(file.c_str(), 0, edits.c_str(), nullptr, flood_, nullptr, nullptr, 0, why, sizeof why);
  if (!end) error = why;
  return end;
}

bool Water::restore(const std::string& file, uint64_t end, const std::string& edits, uint64_t steps, std::string& error) {
  char why[256]{};
  LFCmsCheckpoint* save = lf_cms_checkpoint_open(file.c_str(), end, edits.c_str(), nullptr, 0, 0, settings_.spacing,
                                                 settings_.filmSeconds, compute_ != nullptr, why, sizeof why);
  if (!save) {
    error = why;
    return false;
  }
  lf_cms_checkpoint_attach(save, flood_);
  lf_cms_checkpoint_destroy(save);
  // What it looks like has to be there before anybody moves in it.
  launch(true);
  if (!out_) return true;  // never wet
  lf_cms_flood_wait(flood_, settings_.giveUpSeconds);
  if (collect(error) != Turn::Taken) return false;
  report_.steps = steps;
  resting_ = false;
  return true;
}

}  // namespace forge
