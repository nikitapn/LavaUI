#include "water.hpp"

#include <algorithm>
#include <utility>

namespace forge {

namespace {
/// How far, m, the eye goes before water at rest is made to look at again.
constexpr double kSeenFrom = 40;
}  // namespace

std::shared_ptr<Compute> Compute::open(const std::string& name, std::string& error) {
  char why[256]{};
  LFCmsDevice* device = lf_cms_device_create(name.empty() ? nullptr : name.c_str(), why, sizeof why);
  if (!device) error = why;
  return device ? std::shared_ptr<Compute>(new Compute(device)) : nullptr;
}
std::shared_ptr<Compute> Compute::borrow(const Borrowed& from) {
  std::shared_ptr<Compute> shared(new Compute(lf_cms_device_borrow(from.physicalDevice, from.device, from.queue, from.queueFamily,
                                                                   from.queueMutex, from.allocator, from.name.c_str())));
  shared->drawn_ = true;
  shared->graphics_ = from.graphicsFamily;
  return shared;
}
Compute::~Compute() { lf_cms_device_destroy(device_); }
std::string Compute::name() const { return lf_cms_device_name(device_); }

std::unique_ptr<Water> Water::make(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings,
                                   float gravity, bool restores, std::string& error) {
  std::unique_ptr<Water> water(new Water(ground, std::move(compute), settings));
  const bool gpu = water->compute_ != nullptr;
  if (gpu) lf_cms_use_device(ground.volume(), water->compute_->handle());
  char why[256]{};
  water->flood_ = lf_cms_flood_create_hybrid(ground.volume(), settings.spacing, gpu, why, sizeof why);
  if (!water->flood_) {
    error = why;
    return nullptr;
  }
  lf_cms_flood_set_drawn(water->flood_, water->drawn());
  if (water->drawn()) lf_cms_flood_bind_graphics(water->flood_, water->compute_->graphicsFamily());
  lf_cms_flood_set_gravity(water->flood_, gravity);
  lf_cms_flood_set_lifetime(water->flood_, settings.filmSeconds);
  lf_cms_flood_set_aging(water->flood_, settings.filmSeconds > 0);
  water->report_.onGpu = gpu;
  if (settings.sea && ground.planet()) {
    water->lakes_ = Lakes::make(ground, *settings.sea, water->drawn(), restores, error);
    if (!water->lakes_) return nullptr;
    if (!restores) lf_cms_flood_set_water(water->flood_, water->lakes_->levels());
  }
  return water;
}

std::unique_ptr<Water> Water::copy(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings,
                                   std::span<const uint8_t> levels, std::string& error) {
  // Without somebody to draw on it a GPU has nothing to do here.
  if (compute && !compute->drawn()) compute.reset();
  std::unique_ptr<Water> water(new Water(ground, std::move(compute), settings));
  water->copy_ = true;
  char why[256]{};
  const bool gpu = water->compute_ != nullptr;
  if (gpu) lf_cms_use_device(ground.volume(), water->compute_->handle());
  water->report_.onGpu = gpu;
  water->flood_ = lf_cms_flood_create_hybrid(ground.volume(), settings.spacing, gpu, why, sizeof why);
  if (!water->flood_) {
    error = why;
    return nullptr;
  }
  lf_cms_flood_set_drawn(water->flood_, 1);
  if (gpu) lf_cms_flood_bind_graphics(water->flood_, water->compute_->graphicsFamily());
  if (settings.sea && ground.planet()) {
    water->lakes_ = Lakes::copy(ground, *settings.sea, levels, error);
    if (!water->lakes_) return nullptr;
    lf_cms_flood_set_water(water->flood_, water->lakes_->levels());
  }
  return water;
}

void Water::share(std::span<const DVec3> points, float reach) {
  std::vector<float> xyz;
  for (const DVec3& p : points) xyz.insert(xyz.end(), {float(p.x), float(p.y), float(p.z)});
  unseen_ |= lf_cms_flood_share(flood_, xyz.data(), uint32_t(points.size()), reach) != 0;
}

bool Water::put(uint64_t name, std::span<const uint8_t> bytes) {
  return lf_cms_flood_put(flood_, name, bytes.data(), uint32_t(bytes.size())) != 0;
}

std::vector<uint8_t> Water::packedRivers() const {
  std::vector<uint8_t> out(lakes_ ? lf_cms_rivers_changes(lakes_->rivers(), nullptr, 0) : 0);
  if (!out.empty()) lf_cms_rivers_changes(lakes_->rivers(), out.data(), uint32_t(out.size()));
  return out;
}

bool Water::showRivers(std::span<const uint8_t> bytes) {
  if (!lakes_) return bytes.empty();
  const int32_t now = lf_cms_rivers_show(lakes_->rivers(), bytes.data(), uint32_t(bytes.size()));
  if (now < 0) return false;
  riversAt_ += (now & LF_CMS_RIVERS_REDRAW) != 0;
  wavesAt_ += (now & LF_CMS_RIVERS_WAVES) != 0;
  return true;
}

bool Water::refresh(std::string& failure) {
  if (!lakes_) return true;
  switch (lakes_->refresh(settings_.late == LateWater::Wait, failure)) {
    case Lakes::Turn::New:
      lf_cms_flood_set_water(flood_, lakes_->levels());
      ++lakesAt_, newLakes_ = true;
      return true;
    case Lakes::Turn::Failed: return false;
    case Lakes::Turn::Nothing:
    case Lakes::Turn::Late: return true;
  }
  return true;
}

bool Water::stale() const { return newLakes_ || lf_cms_flood_changing(flood_) || length(eye_ - seenFrom_) > kSeenFrom; }

void Water::show() {
  if (!lf_cms_flood_republished(flood_)) return;
  auto look = std::make_unique<FloodLook>();
  look->indirect = lf_cms_flood_take_draw(flood_, &look->draw) != 0;
  if (look->indirect) {
    look->grid = look->draw.grid;
  } else {
    const LFCmsVertex* vertices = nullptr;
    const uint32_t* indices = nullptr;
    uint32_t count = 0, corners = 0;
    lf_cms_flood_mesh(flood_, &vertices, &count, &indices, &corners);
    if (corners) look->vertices.assign(vertices, vertices + count), look->indices.assign(indices, indices + corners);
    if (const uint8_t* texels = lf_cms_flood_grid(flood_, &look->grid))
      look->texels.assign(texels, texels + size_t(look->grid.width) * look->grid.height * 4);
  }
  look_ = std::move(look);
}

Water::~Water() {
  look_.reset();
  lf_cms_flood_destroy(flood_);
  lakes_.reset();
}

void Water::disturbed() {
  resting_ = steady_ = false;
  if (lakes_) lf_cms_rivers_wake(lakes_->rivers());
}

bool Water::follow(bool wait) {
  if (!lakes_) return true;
  if (!lakes_->follow(wait || settings_.late == LateWater::Wait)) return false;
  if (lakes_->riverTouched()) disturbed();
  return true;
}

void Water::opened(const Ground::Box& box) {
  const float lo[3] = {float(box.lo.x), float(box.lo.y), float(box.lo.z)}, hi[3] = {float(box.hi.x), float(box.hi.y), float(box.hi.z)};
  if (lakes_) lf_cms_flood_activate(flood_, lo, hi);
}

Water::Turn Water::collect(std::string& failure) {
  if (!lakesFailure_.empty()) {
    failure = std::exchange(lakesFailure_, {});
    failed_ = true;
    return Turn::Failed;
  }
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
  const LFCmsWaterTile* tiles = nullptr;
  const uint32_t count = lf_cms_flood_shared(flood_, &tiles);
  shared_ = {tiles, count}, ++sharedAt_;
  read();
  pourOut();
  if (drawn()) show(), inspect();
  return Turn::Taken;
}

/// What falls out of open pipes.
void Water::pourOut() {
  constexpr uint32_t kMost = 80;
  std::array<float, 3 * kMost> xyz;
  std::array<float, kMost> radii;
  jets_.clear();
  for (uint32_t i = 0, n = lf_cms_flood_pipe_stream_count(flood_); i < n; ++i) {
    const uint32_t points = lf_cms_flood_pipe_stream_points(flood_, i, xyz.data(), radii.data(), kMost);
    if (points < 2) continue;
    Jet& jet = jets_.emplace_back();
    for (uint32_t k = 0; k < points; ++k) jet.points.push_back({xyz[3 * k], xyz[3 * k + 1], xyz[3 * k + 2]}), jet.radii.push_back(radii[k]);
  }
}

/// Borrowed from the flood, which has another step out most of the time.
void Water::inspect() {
  const LFCmsWaterIsland* islands = nullptr;
  const uint32_t count = lf_cms_flood_islands(flood_, &islands);
  bodies_.clear();
  for (const LFCmsWaterIsland& w : std::span(islands, count)) {
    const Vec3 lo{w.lo[0], w.lo[1], w.lo[2]}, hi{w.hi[0], w.hi[1], w.hi[2]};
    bodies_.push_back({{w.centre[0], w.centre[1], w.centre[2]}, length(hi - lo) / 2, w.volume, w.tiles, w.awake, w.costly});
  }
  const LFCmsDebugLine* lines = nullptr;
  const uint32_t drawn = lf_cms_flood_debug_lines(flood_, &lines);
  marks_.clear();
  for (const LFCmsDebugLine& l : std::span(lines, drawn))
    marks_.push_back({{l.a[0], l.a[1], l.a[2]}, {l.b[0], l.b[1], l.b[2]}, {l.color[0], l.color[1], l.color[2], l.color[3]}});
}

void Water::age(bool ages) {
  if (settings_.filmSeconds > 0) lf_cms_flood_set_aging(flood_, ages), disturbed();
}

void Water::markTiles(bool shown) {
  if (std::exchange(marked_, shown) == shown) return;
  lf_cms_flood_set_debug_tiles(flood_, shown);
  if (shown) unseen_ = true;
  else marks_.clear();
}

void Water::read() {
  const LFCmsFloodStats st = lf_cms_flood_stats(flood_);
  report_.added = st.added;
  report_.stored = st.stored;
  report_.error = st.error;
  report_.exchanged = st.exchanged;
  report_.drawings = lf_cms_flood_drawings(flood_);
  report_.bricks = st.bricks, report_.wetCells = st.liquid;
  report_.fastest = float(st.max_speed), report_.took = st.seconds;

  turbines_.clear();
  std::vector<LFCmsTurbine> found(lf_cms_flood_pipe_flows(flood_, nullptr, 0));
  found.resize(std::min<size_t>(found.size(), lf_cms_flood_pipe_flows(flood_, found.data(), uint32_t(found.size()))));
  bool turning = false;
  for (const LFCmsTurbine& t : found) turbines_[t.edge] = {t.flow, t.head}, turning |= std::abs(t.flow) > 1e-5f;
  std::vector<LFCmsTank> tanks(lf_cms_flood_tanks(flood_, nullptr, 0));
  tanks.resize(std::min<size_t>(tanks.size(), lf_cms_flood_tanks(flood_, tanks.data(), uint32_t(tanks.size()))));
  tanks_.clear();
  for (const LFCmsTank& t : tanks) tanks_[t.node] = t.capacity > 0 ? float(t.stored / t.capacity) : 0;

  const float* boxes = nullptr;
  const uint32_t n = lf_cms_flood_awake_boxes(flood_, &boxes);
  awake_.clear();
  for (uint32_t i = 0; i < n; ++i, boxes += 6)
    awake_.push_back({{boxes[0], boxes[1], boxes[2]}, {boxes[3], boxes[4], boxes[5]}});
  // Splashes in the air are bricks that do not sleep.
  resting_ = live_ ? steady_ && !fed_ : n == 0 && st.bricks == st.sleeping_bricks && !turning && !fed_;

  if (!lakes_) return;
  const uint32_t* cells = nullptr;
  const double* volumes = nullptr;
  const uint32_t traded = lf_cms_flood_exchange(flood_, &cells, &volumes);
  lakes_->trade({cells, traded}, {volumes, traded});
  if (const int32_t held = lf_cms_flood_held(flood_, &cells, &volumes); held >= 0)
    lakes_->hold({cells, size_t(held)}, {volumes, size_t(held)});
}

WaterReport Water::report() const {
  WaterReport r = report_;
  r.resting = resting_;
  if (lakes_) {
    r.fromLakes = lakes_->given();
    r.inLakes = lakes_->stored();
    r.lakesError = lakes_->error();
  }
  return r;
}

void Water::setSprings(std::span<const LFCmsSpring> springs) {
  lf_cms_flood_set_springs(flood_, springs.data(), uint32_t(springs.size()));
  fed_ = !springs.empty();
  disturbed();
}

void Water::setPipes(const Pipes& pipes) {
  lf_cms_flood_set_pipes(flood_, pipes.nodes.data(), uint32_t(pipes.nodes.size()), pipes.edges.data(), uint32_t(pipes.edges.size()));
  disturbed();
}

void Water::setSolids(std::span<const LFCmsSolid> solids) {
  if (lf_cms_set_solids(ground_.volume(), solids.data(), uint32_t(solids.size()))) disturbed();
}

void Water::pour(DVec3 at, float radius) {
  lf_cms_flood_pour(flood_, float(at.x), float(at.y), float(at.z), radius);
  disturbed();
}

void Water::watch(std::span<const DVec3> points) {
  std::vector<float> xyz;
  xyz.reserve(points.size() * 3);
  for (const DVec3& p : points) xyz.insert(xyz.end(), {float(p.x), float(p.y), float(p.z)});
  unseen_ = lf_cms_flood_watch(flood_, xyz.data(), uint32_t(points.size())) != 0;
}

void Water::launch(bool still) {
  if (failed_ || out_) return;
  if (lakes_ && !still) {
    std::string failure;
    switch (lakes_->turn(report_.steps, settings_.late == LateWater::Wait, settings_.giveUpSeconds, failure)) {
      case Lakes::Turn::New:
        lf_cms_flood_set_water(flood_, lakes_->levels());
        ++lakesAt_;
        if (!lakes_->packedChange().empty() || lakes_->groundChanged()) levelsChanged_ = lakes_->packedChange();
        // From its own trades alone, a flood at rest has nothing to do.
        if (lakes_->groundChanged()) disturbed();
        break;
      case Lakes::Turn::Failed: lakesFailure_ = failure; break;
      case Lakes::Turn::Nothing:
      case Lakes::Turn::Late: break;
    }
    // The rivers below a dam run dry, or full again, in their own time.
    const uint32_t waves = lf_cms_rivers_advance(lakes_->rivers(), 0.05);
    const uint32_t now = lf_cms_rivers_run(lakes_->rivers(), flood_);
    live_ = now & LF_CMS_RIVERS_LIVE;
    steady_ = now & LF_CMS_RIVERS_STEADY;
    riversAt_ += ((waves | now) & LF_CMS_RIVERS_REDRAW) != 0;
    wavesAt_ += (waves & LF_CMS_RIVERS_WAVES) != 0;
    if (waves & LF_CMS_RIVERS_WAKE) steady_ = false;
    if (now & LF_CMS_RIVERS_REDRAW) resting_ = false;
    else if (live_) resting_ = steady_ && !fed_;
  }
  // At rest it is still drawn finer near the eye.
  if (drawn() && length(eye_ - seenFrom_) > kSeenFrom) unseen_ = true;
  still_ = still || resting_;
  if (still_ && !still && !unseen_) {
    ++report_.steps;  // its time goes on
    return;
  }
  if (gravity_) lf_cms_flood_set_gravity(flood_, *std::exchange(gravity_, std::nullopt));
  const int32_t sent = lf_cms_flood_step(flood_, still_ ? 0 : 1, float(eye_.x), float(eye_.y), float(eye_.z));
  if (sent >= 0) seenFrom_ = eye_, newLakes_ = false;
  out_ = sent == 1;
  if (sent == 0) resting_ = true;  // it was never wet
  if (!still && (still_ || sent == 0)) ++report_.steps;
  since_ = std::chrono::steady_clock::now();
}

WaterLook Water::look() {
  if (!drawn()) return {};
  WaterLook look{.flood = &look_};
  if (lakes_) {
    look.lakes = lakes_->levels(), look.lakesAt = lakesAt_;
    look.rivers = lakes_->rivers(), look.riversAt = riversAt_, look.wavesAt = wavesAt_;
  }
  return look;
}

std::optional<Water::At> Water::at(DVec3 p) const {
  const float at[3] = {float(p.x), float(p.y), float(p.z)};
  LFCmsWaterAt found{};
  const int32_t known = lf_cms_flood_water_at(flood_, at, &found);
  std::optional<At> best;
  if (lakes_)
    if (const auto resting = lakes_->at(p, known >= 0)) best = At{resting->over, resting->flow};
  if (known != 1) return best;
  const double radius = ground_.radius();
  const double over = found.surface - (radius > 0 ? length(p) - radius : p.y);
  if (!best || over > best->over) best = At{over, {found.velocity[0], found.velocity[1], found.velocity[2]}};
  return best;
}

bool Water::knows(DVec3 p) const {
  const float at[3] = {float(p.x), float(p.y), float(p.z)};
  return lf_cms_flood_water_at(flood_, at, nullptr) >= 0;
}

void Water::await() const {
  if (out_) lf_cms_flood_wait(flood_, settings_.giveUpSeconds);
}

bool Water::out() const { return out_ || !lf_cms_flood_wait(flood_, 0); }

Water::Through Water::turbine(uint32_t edge) const {
  const auto it = turbines_.find(edge);
  return it == turbines_.end() ? Through{} : it->second;
}

float Water::tank(uint32_t node) const {
  const auto it = tanks_.find(node);
  return it == tanks_.end() ? 0 : it->second;
}

uint64_t Water::save(const std::string& file, const std::string& edits, std::string& error) const {
  char why[256]{};
  const auto owed = lakes_ ? lakes_->owed() : std::pair<std::vector<uint32_t>, std::vector<double>>{};
  const uint64_t end = lf_cms_checkpoint_save(file.c_str(), 0, edits.c_str(), lakes_ ? lakes_->levels() : nullptr, flood_,
                                              owed.first.data(), owed.second.data(), uint32_t(owed.first.size()), why, sizeof why);
  if (!end) error = why;
  return end;
}

bool Water::restore(const std::string& file, const Restored& from, const std::string& edits, std::string& error) {
  char why[256]{};
  LFCmsCheckpoint* save = lf_cms_checkpoint_open(file.c_str(), from.end, edits.c_str(), lakes_ ? ground_.planet() : nullptr,
                                                 settings_.sea.value_or(0), 0, settings_.spacing,
                                                 settings_.filmSeconds, compute_ != nullptr, why, sizeof why);
  if (!save) {
    error = why;
    return false;
  }
  if (lakes_) {
    lakes_->hold(from.heldCells, from.heldVolumes);
    LFCmsWater* levels = lf_cms_checkpoint_take_water(save);
    if (!levels || !lakes_->resume(levels, error)) {
      if (!levels) error = "the save has no lakes";
      lf_cms_checkpoint_destroy(save);
      return false;
    }
    lf_cms_flood_set_water(flood_, lakes_->levels());
  }
  lf_cms_checkpoint_attach(save, flood_);
  if (lakes_ && !lf_cms_rivers_load(lakes_->rivers(), flood_, from.rivers.data(), uint32_t(from.rivers.size()))) {
    error = "the save is of other rivers";
    lf_cms_checkpoint_destroy(save);
    return false;
  }
  lf_cms_checkpoint_destroy(save);
  // What it looks like has to be there before anybody moves in it.
  launch(true);
  if (!out_) return true;  // never wet
  lf_cms_flood_wait(flood_, settings_.giveUpSeconds);
  if (collect(error) != Turn::Taken) return false;
  report_.steps = from.steps;
  resting_ = false;
  return true;
}

}  // namespace forge
