#include "engine.hpp"

#include <unistd.h>

#include <chrono>
#include <fstream>
#include <glaze/glaze.hpp>
#include <iterator>
#include <stdexcept>

namespace forge {

/// Where a scene is looked at from (CameraRecord in SceneFile.swift).
struct SceneCamera {
  std::vector<double> target;
  float yaw = 0.6f, pitch = 0.45f, distance = 9;
  std::vector<float> rotation;
};
struct SceneHead {
  std::optional<SceneCamera> camera;
};

namespace {

/// Never waited for by the app: one it draws into, one that is shown, and one
/// that is on its way.
constexpr uint32_t kBuffers = 3;
/// The most a frame makes up for, ticks.
constexpr int kMostTicks = 6;
constexpr double kTick = 1.0 / kTickRate;
constexpr float kHead = 1.62f, kArms = 2.8f;

double since(std::chrono::steady_clock::time_point then) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - then).count();
}

Vec3 along(Vec3 v, Vec3 up) {
  const Vec3 flat = v - up * dot(v, up);
  if (length(flat) > 1e-3f) return normalized(flat);
  return normalized(cross(up, std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}));
}

std::optional<Camera> cameraOf(const std::filesystem::path& scene) {
  std::ifstream in(scene, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(in), {}};
  SceneHead head;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (glz::read<kLoose>(head, text) || !head.camera || head.camera->target.size() != 3) return std::nullopt;
  const SceneCamera& c = *head.camera;
  Camera camera;
  camera.setAngles(c.yaw, c.pitch);
  if (const auto& q = c.rotation; q.size() == 4) camera.turn = normalized(Quat{q[0], q[1], q[2], q[3]});
  camera.target = {c.target[0], c.target[1], c.target[2]};
  camera.distance = std::max(c.distance, 0.2f);
  return camera;
}

}  // namespace

Engine::~Engine() {
  if (opening_.valid()) opening_.wait();
  if (view_) {
    std::string ignored;
    view_->show(nullptr, {}, ignored);
  }
}

// MARK: The renderer

std::string Engine::start(const std::string& node, const std::vector<uint64_t>& modifiers, bool rayTracing) {
  if (view_) return view_->device();
  std::string error;
  view_ = View::open(node, modifiers, rayTracing, error);
  if (!view_) throw std::runtime_error("The engine could not start its renderer: " + error);
  return view_->device();
}

void Engine::resize(uint32_t width, uint32_t height) {
  if (!view_) throw std::runtime_error("The renderer has not started.");
  char why[512]{};
  std::vector<LFBufferInfo> buffers(kBuffers);
  if (lf_renderer_allocate_target(view_->renderer(), 0, width, height, kBuffers, buffers.data(), why, sizeof why) != 0)
    throw std::runtime_error("Could not make frames of " + std::to_string(width) + " by " + std::to_string(height) + ": " + why);
  const auto closeAll = [&] {
    for (const LFBufferInfo& b : buffers) ::close(b.fd);
  };
  try {
    if (display_) display_->attach(generation_ + 1, buffers);
  } catch (...) {
    closeAll();
    throw;
  }
  closeAll();
  ++generation_;
  width_ = width, height_ = height;
  free_.clear();
  for (uint32_t i = 0; i < kBuffers; ++i) free_.insert(i);
  lastSlot_ = kBuffers - 1;
}

void Engine::released(uint32_t generation, uint32_t slot) {
  if (generation == generation_) free_.insert(slot);
}

/// In turn, so that each has time to go quiet.
std::optional<uint32_t> Engine::freeSlot() const {
  for (uint32_t i = 1; i <= kBuffers; ++i)
    if (const uint32_t slot = (lastSlot_ + i) % kBuffers; free_.contains(slot)) return slot;
  return std::nullopt;
}

// MARK: Worlds

void Engine::begin(std::function<Opened()> open, Done done) {
  if (!view_) throw std::runtime_error("The renderer has not started.");
  if (opening_.valid()) throw std::runtime_error("Another world is being opened.");
  opening_ = std::async(std::launch::async, std::move(open));
  opened_ = std::move(done);
}

void Engine::openScene(const std::filesystem::path& scene, Done done) {
  if (!std::filesystem::is_regular_file(scene)) throw std::runtime_error("There is no scene " + scene.string());
  begin([scene, parts = parts_, compute = view_ ? view_->compute() : nullptr] {
    Opened out;
    out.path = scene, out.name = scene.parent_path().filename().string();
    out.camera = cameraOf(scene);
    SceneSpec spec{.scene = scene, .parts = parts};
    spec.water.late = LateWater::Lag, spec.water.giveUpSeconds = 10;
    out.world = Simulation::open(spec, compute, out.skipped, out.error);
    return out;
  }, std::move(done));
}

void Engine::openSave(const std::filesystem::path& folder, Done done) {
  begin([folder, compute = view_ ? view_->compute() : nullptr] {
    Opened out;
    out.path = folder, out.name = folder.filename().string();
    out.world = Simulation::load(folder, compute, out.error);
    return out;
  }, std::move(done));
}

void Engine::close() {
  setAiming(false);
  me_ = followed_ = aimedThing_ = {};
  steered_.clear(), requests_.clear(), waiting_.clear();
  for (const Done& done : std::exchange(saved_, {})) done("the world was closed");
  std::string ignored;
  if (view_) view_->show(nullptr, {}, ignored);
  world_.reset();
  name_.clear(), path_.clear(), skipped_.clear();
  owed_ = 0;
}

void Engine::adopt(Opened opened) {
  const Done done = std::exchange(opened_, {});
  if (!opened.world) return done(opened.error.empty() ? "it could not be opened" : opened.error);
  close();
  world_ = std::move(opened.world);
  name_ = opened.name, path_ = opened.path, skipped_ = opened.skipped;
  if (opened.camera) camera_ = *opened.camera;
  // From a save there are players: the first one's place is as good as any.
  for (const EntityId id : world_->everything())
    if (const auto player = world_->player(id)) {
      steered_[id] = {.input = {.sequence = player->input, .heading = player->heading, .pitch = player->pitch}, .requests = 1u << 20};
      if (!opened.camera) camera_.follow(player->at + DVec3(player->up * kHead), player->heading, player->up, 6), opened.camera = camera_;
    }
  std::string error;
  if (!view_->show(world_.get(), camera_.eye(), error) && display_) display_->notice("The ground cannot be drawn: " + error);
  if (display_) display_->sceneChanged();
  done("");
}

void Engine::save(const std::filesystem::path& folder, Done done) {
  if (!world_) throw std::runtime_error("There is no world to save.");
  world_->save(folder);
  saved_.push_back(std::move(done));
}

// MARK: Players

EntityId Engine::join(DVec3 at, Vec3 heading) {
  if (!world_) throw std::runtime_error("There is no world to be in.");
  const EntityId id = world_->join(at, heading);
  steered_[id].input.heading = along(heading, upAt(at));
  return id;
}

EntityId Engine::crate(DVec3 at, float size, float density) {
  if (!world_) throw std::runtime_error("There is no world to put it in.");
  if (!(size > 0.05f && size <= 10 && density > 0 && density < 20000)) throw std::runtime_error("There is no such crate.");
  LooseSpec spec = LooseSpec::box({size, size, size}, density, at);
  const Vec3 up = upAt(at), side = along({1, 0, 0}, up);
  spec.pose.turn = fromAxes(side, up, cross(side, up));
  return world_->addLoose(spec);
}

void Engine::leave(EntityId player) {
  if (!world_ || !world_->player(player)) throw std::runtime_error("There is no such player.");
  world_->remove(player);
  steered_.erase(player);
  if (followed_ == player) followed_ = {};
  if (me_ == player) {
    setAiming(false);
    me_ = {};
    if (display_) display_->sceneChanged();
  }
}

void Engine::steer(EntityId player, Input input) {
  const auto it = steered_.find(player);
  if (it == steered_.end()) throw std::runtime_error("There is no such player.");
  input.sequence = it->second.input.sequence;
  it->second.input = input;
}

void Engine::ask(EntityId player, const Action& action, std::function<void(const Result&)> then) {
  const auto it = steered_.find(player);
  if (it == steered_.end()) throw std::runtime_error("There is no such player.");
  const uint32_t id = ++it->second.requests;
  requests_.push_back({player, id, action});
  if (then) waiting_[{player, id}] = std::move(then);
}

// MARK: Time

void Engine::step() {
  const auto began = std::chrono::steady_clock::now();
  for (auto& [player, steered] : steered_) {
    const auto state = world_->player(player);
    if (!state) continue;
    // The ground curves away under them.
    steered.input.heading = along(steered.input.heading, state->up);
    ++steered.input.sequence;
    world_->input(player, steered.input);
  }
  const std::vector<Request> requests = std::exchange(requests_, {});
  const Changes& changes = world_->step(requests);
  view_->apply(changes);
  for (const Result& r : changes.results)
    if (const auto it = waiting_.find({r.player, r.request}); it != waiting_.end()) {
      const auto then = std::move(it->second);
      waiting_.erase(it);
      then(r);
    }
  for (const std::string& error : changes.saves)
    if (!saved_.empty()) {
      const Done done = std::move(saved_.front());
      saved_.pop_front();
      done(error);
    }
  if (!changes.waterFailure.empty() && display_) display_->notice("The water stopped: " + changes.waterFailure);
  slowTick_ = std::max(slowTick_, since(began));
}

void Engine::tick(uint32_t count) {
  if (!world_) throw std::runtime_error("There is no world.");
  if (!paused_) throw std::runtime_error("The world has to be paused to go on by single ticks.");
  for (uint32_t i = 0; i < count; ++i) {
    step();
    world_->awaitWater();
  }
}

void Engine::setPaused(bool paused) {
  paused_ = paused, owed_ = 0;
  if (display_) display_->sceneChanged();
}

void Engine::frame(double delta) {
  const auto began = std::chrono::steady_clock::now();
  if (opening_.valid() && opening_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) adopt(opening_.get());
  if (world_ && !paused_) {
    // On a display of about that rate every frame has one tick, not now and
    // then none or two.
    owed_ += std::abs(delta - kTick) < 0.15 * kTick ? kTick : std::min(delta, kMostTicks * kTick);
    for (int i = 0; i < kMostTicks && owed_ > kTick - 1e-9; ++i) {
      step();
      owed_ = std::max(0.0, owed_ - kTick);
    }
  }
  sinceLast_ += delta;
  moveCamera(float(delta));
  for (Wanted& w : pictures_) w.patience -= delta;
  if (view_ && width_ && (display_ || !pictures_.empty())) draw();
  slowFrame_ = std::max(slowFrame_, since(began));
}

// MARK: The camera

Vec3 Engine::upAt(DVec3 at) const {
  return world_ && world_->settings().planetRadius > 0 && length(at) > 1 ? Vec3(normalized(at)) : Vec3{0, 1, 0};
}

void Engine::setWalking(bool active) {
  if (active == walking()) return;
  if (!active) return leave(me_);
  if (!world_) throw std::runtime_error("There is no world to walk in.");
  // On what the camera looks at: the ground, or what is built before it.
  const DVec3 eye = camera_.eye();
  const Vec3 way = camera_.forward();
  const auto hit = world_->groundAlong(eye, way);
  if (!hit) throw std::runtime_error("There is no ground to stand on where the camera looks");
  const Vec3 up = upAt(*hit);
  me_ = join(*hit + DVec3(up * 0.3f), way);
  followed_ = me_, distance_ = room_ = 4;
  steered_[me_].input.pitch = -0.2f, steered_[me_].input.keys = keys_;
  if (display_) display_->sceneChanged();
}

void Engine::follow(EntityId player, float distance) {
  if (player && (!world_ || !world_->player(player))) throw std::runtime_error("There is no such player.");
  followed_ = player, distance_ = room_ = std::max(distance, 0.0f);
}

void Engine::turn(float dx, float dy) {
  Input& input = steered_[me_].input;
  const auto state = world_->player(me_);
  if (!state) return;
  // Slower than a drag, which has only the width of the picture.
  const float by = aiming_ ? 0.003f : 0.0055f;
  input.heading = along(Camera::about(state->up, -dx * by).turn(input.heading), state->up);
  input.pitch = std::clamp(input.pitch - dy * by, -1.4f, 1.3f);
}

/// Once, when they change: between that, an agent may steer whom the app walks.
void Engine::setKeys(uint16_t keys) {
  keys_ = keys;
  if (me_) steered_[me_].input.keys = keys;
}

void Engine::orbit(float dx, float dy) {
  if (me_) return turn(dx, dy);
  camera_.orbit(dx, dy, upAt(camera_.target));
}
void Engine::look(float dx, float dy) {
  if (me_) return turn(dx, dy);
  camera_.look(dx, dy);
}
void Engine::pan(float dx, float dy) {
  if (!me_) camera_.pan(dx, dy);
}
void Engine::zoom(float notches) {
  if (me_) {
    // Nearer than a metre there is no room behind the head: from the eyes.
    const float next = distance_ * std::pow(0.88f, notches);
    distance_ = std::min(notches > 0 && next < 1 ? 0.05f : std::max(next, notches < 0 ? 1.0f : 0.05f), 20.0f);
    return;
  }
  camera_.zoom(notches, world_ && world_->settings().planetRadius > 0 ? 131072.0f : 2500.0f);
}
void Engine::lookAt(DVec3 target, float distance) {
  if (me_) setWalking(false);
  followed_ = {};
  camera_.target = target, camera_.distance = std::max(distance, 0.2f);
}

void Engine::moveCamera(float seconds) {
  const auto state = world_ && followed_ ? world_->player(followed_) : std::nullopt;
  if (!state) {
    followed_ = {};
    if (!keys_ || me_) return;
    const auto axis = [this](uint16_t a, uint16_t b) { return float((keys_ & a) != 0) - float((keys_ & b) != 0); };
    if (const float bank = axis(1 << 7, 1 << 8)) camera_.roll(bank * seconds * 1.5708f);
    const Vec3 way = camera_.forward() * axis(kForward, kBackward) + camera_.right() * axis(kRight, kLeft) + camera_.up() * axis(kUp, kDown);
    if (length(way) > 0) camera_.target += DVec3(normalized(way) * (flySpeed_ * (keys_ & kBoost ? 2.8f : 1.0f) * seconds));
    return;
  }
  // Where they look is not a tick behind the mouse.
  const Input& input = steered_[followed_].input;
  const Vec3 up = state->up, heading = along(input.heading, up);
  const Vec3 way = normalized(heading * std::cos(input.pitch) + up * std::sin(input.pitch));
  const DVec3 head = view_->feetOf(followed_, paused_ ? 1 : float(owed_ / kTick)) + DVec3(up * kHead);
  constexpr float kGap = 0.25f;
  const Vec3 right = normalized(cross(way, up));
  const float aside = 0.5f * std::min(room_ / 1.5f, 1.0f);
  const auto reach = [&](DVec3 from, Vec3 direction, float far) {
    return std::max(0.0f, world_->cast(from, direction * (far + kGap)).far * (far + kGap) - kGap);
  };
  const DVec3 past = aside > 0 ? head + DVec3(right * reach(head, right, aside)) : head;
  const float free = std::max(0.05f, reach(past, way * -1.0f, distance_));
  // At once when something is in the way, and slowly back.
  room_ = free < room_ ? free : room_ + (free - room_) * (1 - std::exp(-6 * seconds));
  camera_.follow(past, way, up, room_);
  if (followed_ == me_) aim();
}

// MARK: What they aim at

void Engine::setAiming(bool aiming) {
  aiming_ = aiming;
  if (!aiming && std::exchange(aimedAt_, 0) && display_) display_->aimed(0);
}

void Engine::aim() {
  if (!aiming_) return;
  const auto state = world_->player(me_);
  uint8_t at = 0;
  aimedThing_ = {};
  if (state->holding) {
    at = 3;
  } else {
    const DVec3 eye = camera_.eye(), head = state->at + DVec3(state->up * kHead);
    const Vec3 ray = camera_.forward() * (room_ + kArms);
    const auto hit = world_->cast(eye, ray);
    const DVec3 point = eye + DVec3(ray * hit.far);
    if (hit.loose && length(point - head) < kArms) {
      at = 4, aimedThing_ = hit.loose;
    } else if (hit.far < 1) {
      // A machine by where it stands: what of it is solid does not say whose.
      double best = 3;
      for (const EntityId id : world_->machines()) {
        const auto thing = world_->thing(id);
        if (!thing) continue;
        const auto* turbine = std::get_if<TurbineSpec>(&*thing);
        const auto* lamp = std::get_if<LampSpec>(&*thing);
        if (!turbine && !lamp) continue;
        const double far = length((turbine ? turbine->pose.at : lamp->at) + DVec3(state->up) - point);
        if (far < best) best = far, at = 1, aimedThing_ = id;
      }
    }
  }
  if (std::exchange(aimedAt_, at) != at && display_) display_->aimed(at);
}

void Engine::button(uint8_t which, bool pressed) {
  if (!me_ || !aiming_ || !pressed) return;
  if (aimedAt_ == 3) return ask(me_, LetGo{which == 1});
  if (which != 0 || !aimedThing_) return;
  if (aimedAt_ == 4) return ask(me_, Lift{aimedThing_});
  if (const auto machine = world_->machine(aimedThing_)) ask(me_, Switch{aimedThing_, !machine->on});
}

// MARK: Pictures

void Engine::draw() {
  const auto slot = freeSlot();
  if (!slot) return;
  View::Shot shot{.camera = camera_, .between = paused_ ? 1 : float(owed_ / kTick), .self = {}, .width = width_, .height = height_};
  if (followed_ && room_ < 0.6f) shot.self = followed_;
  const auto began = std::chrono::steady_clock::now();
  const int fence = view_->draw(0, *slot, shot);
  if (fence == -2) {
    if (display_) display_->notice("A frame could not be drawn.");
    for (const Wanted& w : std::exchange(pictures_, {})) w.then({}, "the frame could not be drawn");
    return;
  }
  ++drawn_;
  lastSlot_ = *slot;
  answerPictures(*slot);
  if (display_) {
    free_.erase(*slot);
    display_->present(generation_, *slot, fence);
    display_->drew(1000 * std::exchange(sinceLast_, 0), since(began));
  } else if (fence >= 0) {
    ::close(fence);
  }
}

void Engine::takePicture(double patience, std::function<void(const Picture&, const std::string&)> then) {
  if (!view_ || !width_) throw std::runtime_error("There is nothing to draw into yet.");
  pictures_.push_back({patience, std::move(then)});
}

void Engine::answerPictures(uint32_t slot) {
  if (pictures_.empty()) return;
  const bool settled = view_->settled() && !opening();
  if (!settled && std::ranges::none_of(pictures_, [](const Wanted& w) { return w.patience <= 0; })) return;
  char why[256]{};
  size_t bytes = 0;
  Picture picture;
  uint8_t* png = lf_renderer_readback_png(view_->renderer(), 0, slot, &bytes, &picture.width, &picture.height, why, sizeof why);
  if (png) picture.png.assign(png, png + bytes);
  picture.settled = settled;
  lf_free(png);
  std::vector<Wanted> ready;
  std::erase_if(pictures_, [&](Wanted& w) {
    if (!settled && w.patience > 0) return false;
    ready.push_back(std::move(w));
    return true;
  });
  for (const Wanted& w : ready) w.then(picture, png ? "" : why);
}

}  // namespace forge
