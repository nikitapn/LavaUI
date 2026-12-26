#include "engine.hpp"

#include "forge/trace.hpp"
#include "forge/ship.hpp"
#include "forge/snap.hpp"

#include <malloc.h>
#include <stdlib.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <limits>
#include <glaze/glaze.hpp>
#include <iterator>
#include <numbers>
#include <stdexcept>

namespace forge {

/// Where a scene is looked at from.
struct SceneCamera {
  std::vector<double> target;
  float yaw = 0.6f, pitch = 0.45f, distance = 9;
  std::vector<float> rotation;
  /// The node of the world it was at.
  std::optional<int32_t> world;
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

std::optional<Camera> cameraOf(const std::filesystem::path& scene, std::optional<int32_t>& node) {
  std::ifstream in(scene, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(in), {}};
  SceneHead head;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (glz::read<kLoose>(head, text) || !head.camera || head.camera->target.size() != 3) return std::nullopt;
  const SceneCamera& c = *head.camera;
  node = c.world;
  Camera camera;
  camera.setAngles(c.yaw, c.pitch);
  if (const auto& q = c.rotation; q.size() == 4) camera.turn = normalized(Quat{q[0], q[1], q[2], q[3]});
  camera.target = {c.target[0], c.target[1], c.target[2]};
  camera.distance = std::max(c.distance, 0.2f);
  return camera;
}

/// From where the scene has it into the space of the world it looks at.
void settle(Camera& camera, const Simulation& world, const std::vector<Pose>& placed, std::optional<int32_t> node) {
  double least = std::numeric_limits<double>::max();
  const DVec3 target = camera.target;
  const Quat turn = camera.turn;
  for (size_t i = 0; i < placed.size(); ++i) {
    const DVec3 p = target - placed[i].at;
    const WorldSettings& is = world.settings(WorldId(i));
    const double far = node && is.node == node ? -1 : length(p) / std::max(is.planetRadius, 1.0);
    if (far >= least) continue;
    least = far;
    const auto along = [&](Vec3 axis) { return dot(DVec3(placed[i].turn.turn(axis)), p); };
    camera.on = WorldId(i), camera.target = {along({1, 0, 0}), along({0, 1, 0}), along({0, 0, 1})};
    camera.turn = normalized(placed[i].turn.inverse() * turn);
  }
}

}  // namespace

Engine::~Engine() {
  if (opening_.valid()) opening_.wait();
  if (coming_.valid()) coming_.wait();
  scripts_.reset();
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
  renderNode_ = node, modifiers_ = modifiers, rayTracing_ = rayTracing;
  // The app's setting, as it starts the engine with it.
  if (const char* asked = std::getenv("LAVA_FORGE_MSAA")) samples_ = std::max(1u, uint32_t(std::strtoul(asked, nullptr, 10)));
  sample(*view_, samples_);
  return view_->device();
}

/// As many as there may be; what cannot be had is said, and it goes on without.
void Engine::sample(View& view, uint32_t count) {
  char why[256]{};
  const uint32_t got = lf_renderer_set_samples(view.renderer(), count, why, sizeof why);
  if (!got) throw std::runtime_error(std::string("Anti-aliasing could not be changed: ") + why);
  samples_ = got;
}

void Engine::setSamples(uint32_t count) {
  if (count != 1 && count != 2 && count != 4 && count != 8) throw std::runtime_error("There are 1, 2, 4 or 8 samples for a pixel.");
  if (view_) sample(*view_, count);
  else samples_ = count;
  changed();
}

void Engine::setRayTracing(bool on) {
  if (!view_) throw std::runtime_error("Ray tracing can be changed once the renderer has started.");
  if (on == rayTracing_) return;
  // The water of a guest comes from the server, over a while.
  if (remote_ || joining_ || coming_.valid()) throw std::runtime_error("Ray tracing cannot be changed on a server of somebody else.");
  if (opening() || toCome_) throw std::runtime_error("Another world is being opened.");
  std::string error;
  std::unique_ptr<View> view = View::open(renderNode_, modifiers_, on, error);
  if (!view) throw std::runtime_error("The engine could not start its renderer: " + error);
  sample(*view, samples_);
  // The water is on the GPU by way of the renderer, so the world has to move.
  std::unique_ptr<Simulation> world;
  if (world_) {
    std::string at = (std::filesystem::temp_directory_path() / "forge-world-XXXXXX").string();
    if (!mkdtemp(at.data())) throw std::runtime_error("There is no room for a copy of the world.");
    const Shelf shelf(at);
    finish(shelf.folder / "world", "The world could not be put away: ");
    if (!(world = Simulation::load(shelf.folder / "world", view->compute(), error))) throw std::runtime_error("The world could not be taken over: " + error);
  }
  // All of it is there, and by the ids it had: nobody has to begin again.
  if (world) world->cameFrom(*world_);
  scripts_.reset(), clipOf_ = -1;
  view_->show(nullptr, camera_, error);
  world_ = std::move(world);
  std::swap(view_, view);
  rayTracing_ = on;
  if (world_) {
    if (!view_->surround(world_->surrounding(), error)) say("What is round the scene cannot be shown: " + error);
    if (!view_->show(world_.get(), camera_, error)) say("The ground cannot be drawn: " + error);
  }
  for (const uint32_t which : {0u, 1u})
    if (const Target& to = targets_[which]; to.width) allocate(which, to.width, to.height);
  view.reset();
  // Gigabytes of a planet that is gone, which it would keep.
  malloc_trim(0);
  changed();
}

void Engine::resize(uint32_t width, uint32_t height) { allocate(0, width, height); }

void Engine::allocate(uint32_t which, uint32_t width, uint32_t height) {
  if (!view_) throw std::runtime_error("The renderer has not started.");
  Target& to = targets_[which];
  char why[512]{};
  std::vector<LFBufferInfo> buffers(kBuffers);
  if (lf_renderer_allocate_target(view_->renderer(), which, width, height, kBuffers, buffers.data(), why, sizeof why) != 0)
    throw std::runtime_error("Could not make frames of " + std::to_string(width) + " by " + std::to_string(height) + ": " + why);
  const auto closeAll = [&] {
    for (const LFBufferInfo& b : buffers) ::close(b.fd);
  };
  try {
    if (display_) display_->attach(which, to.generation + 1, buffers);
  } catch (...) {
    closeAll();
    throw;
  }
  closeAll();
  ++to.generation;
  to.width = width, to.height = height;
  to.free.clear();
  for (uint32_t i = 0; i < kBuffers; ++i) to.free.insert(i);
  to.last = kBuffers - 1;
}

void Engine::released(uint32_t target, uint32_t generation, uint32_t slot) {
  if (target < 2 && generation == targets_[target].generation) targets_[target].free.insert(slot);
}

void Engine::preview(int node) {
  if (node >= 0) {
    const auto is = arranger_.item(node);
    if (!is || is->is != Item::Is::Camera) throw std::runtime_error("That is not a camera.");
    if (Target& to = targets_[1]; to.width != is->lens.width || to.height != is->lens.height) allocate(1, is->lens.width, is->lens.height);
  } else if (targets_[1].width) {
    if (view_) lf_renderer_release_target(view_->renderer(), 1);
    // Those still on their way back are of the ones before.
    targets_[1] = {.generation = targets_[1].generation + 1};
  }
  if (std::exchange(previewed_, node) != node) changed();
}

/// In turn, so that each has time to go quiet.
std::optional<uint32_t> Engine::Target::next() const {
  for (uint32_t i = 1; i <= kBuffers; ++i)
    if (const uint32_t slot = (last + i) % kBuffers; free.contains(slot)) return slot;
  return std::nullopt;
}

// MARK: Worlds

void Engine::begin(std::function<Opened()> open, Done done) {
  if (!view_) throw std::runtime_error("The renderer has not started.");
  if (opening()) throw std::runtime_error("Another world is being opened.");
  opening_ = std::async(std::launch::async, std::move(open));
  opened_ = std::move(done);
}

void Engine::openScene(const std::filesystem::path& scene, Done done) {
  if (!std::filesystem::is_regular_file(scene)) throw std::runtime_error("There is no scene " + scene.string());
  begin([scene, parts = parts_, compute = view_ ? view_->compute() : nullptr] {
    Opened out;
    out.path = scene, out.name = scene.parent_path().filename().string();
    std::optional<int32_t> node;
    out.camera = cameraOf(scene, node);
    SceneSpec spec{.scene = scene, .parts = parts};
    spec.water.late = LateWater::Lag, spec.water.giveUpSeconds = 10;
    std::vector<Pose> placed;
    out.world = Simulation::open(spec, compute, out.skipped, out.error, &placed);
    if (out.world && out.camera) settle(*out.camera, *out.world, placed, node);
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
  // Whoever was on the way elsewhere stays here.
  if (coming_.valid()) coming_.wait(), coming_ = {};
  joining_.reset();
  if (opened_ && !opening_.valid()) std::exchange(opened_, {})("the world was closed");
  setAiming(false);
  me_ = followed_ = aimedThing_ = {}, touch_ = {}, held_ = {}, heldBy_ = {}, mapUp_ = false;
  steered_.clear(), requests_.clear(), waiting_.clear();
  for (const Done& done : std::exchange(saved_, {})) done("the world was closed");
  std::string ignored;
  camera_.on = 0;
  if (view_) view_->show(nullptr, camera_, ignored);
  world_.reset(), remote_.reset();
  builder_.reset(), brush_.reset(), arranger_.reset(), toldOf_.reset(), scripts_.reset();
  if (previewed_ >= 0) preview(-1);
  clipOf_ = -1;
  name_.clear(), path_.clear(), skipped_.clear();
  toCome_.reset(), shelf_.reset();
  owed_ = 0;
}

void Engine::adopt(Opened opened) {
  const Done done = std::exchange(opened_, {});
  if (!opened.world) return done(opened.error.empty() ? "it could not be opened" : opened.error);
  close();
  world_ = std::move(opened.world);
  if (!ages_) world_->ageWater(false);
  name_ = opened.name, path_ = opened.path, skipped_ = opened.skipped;
  camera_.on = 0;
  if (opened.camera) camera_ = *opened.camera;
  // From a save there are players: the first one's place is as good as any.
  for (const EntityId id : world_->everything())
    if (const auto player = world_->player(id)) {
      steered_[id].input = {.sequence = player->input, .heading = player->heading, .pitch = player->pitch}, steered_[id].requests = 1u << 20;
      if (!opened.camera) camera_.follow(player->at + DVec3(player->up * kHead), player->heading, player->up, 6), camera_.on = player->on, opened.camera = camera_;
    }
  std::string error;
  if (std::string wrong; !view_->surround(world_->surrounding(), wrong)) say("What is round the scene cannot be shown: " + wrong);
  if (!view_->show(world_.get(), camera_, error) && display_) display_->notice("The ground cannot be drawn: " + error);
  malloc_trim(0);
  if (display_) display_->sceneChanged();
  done("");
}

void Engine::save(const std::filesystem::path& folder, Done done) {
  own().save(folder);
  saved_.push_back(std::move(done));
}

template <class To>
void Engine::finish(const To& to, const std::string& otherwise) {
  // Another may be on its way: they are answered in turn.
  std::optional<std::string> answer;
  own().save(to);
  saved_.push_back([&answer](const std::string& error) { answer = error; });
  for (int i = 0; i < 120 && !answer; ++i) step(), world_->awaitWater();
  if (!answer) saved_.back() = [](const std::string&) {};
  if (!answer || !answer->empty()) throw std::runtime_error(otherwise + answer.value_or("the water takes too long"));
}

void Engine::saveScene(const std::filesystem::path& scene) {
  finish(SceneFile{scene, SceneFile::Look{camera_.on, camera_.target, camera_.turn, camera_.distance}}, "The scene could not be saved: ");
  path_ = scene, name_ = scene.parent_path().filename().string();
  if (display_) display_->sceneChanged();
}

// MARK: Other worlds in the scene

Shelf::~Shelf() {
  std::error_code failed;
  std::filesystem::remove_all(folder, failed);
}

std::shared_ptr<Shelf> Engine::putAway() {
  std::string at = (std::filesystem::temp_directory_path() / "forge-scene-XXXXXX").string();
  if (!mkdtemp(at.data())) throw std::runtime_error("There is no room for a copy of the scene.");
  auto shelf = std::make_shared<Shelf>(at);
  const std::filesystem::path path = path_;
  const std::string name = name_;
  saveScene(shelf->folder / "scene.json");
  path_ = path, name_ = name;
  return shelf;
}

void Engine::takeOut(std::shared_ptr<Shelf> shelf, std::function<void()> then, Done done) {
  const std::filesystem::path path = path_;
  const std::string name = name_;
  openScene(shelf->folder / "scene.json", [this, shelf, path, name, kept = arranger_.kept(), then = std::move(then), done = std::move(done)](const std::string& error) {
    if (!error.empty()) {
      say("It is as it was: " + error);
      if (done) done(error);
      return;
    }
    path_ = path, name_ = name, shelf_ = shelf;
    arranger_.restore(*kept);
    then();
    changed();
    if (done) done({});
  });
}

void Engine::reworld(const Reworld& how, const std::string& what) {
  own();
  if (walking()) throw std::runtime_error("Nobody may walk there while a world changes.");
  if (path_.empty() || !std::filesystem::is_regular_file(path_)) {
    if (!shelf_) throw std::runtime_error("Only the worlds of a scene can be changed.");
  }
  // What came before to another is done first.
  if (toCome_ && (toCome_->node != how.node || how.gone || toCome_->gone || how.another || toCome_->another || !how.node)) throw std::runtime_error("Another world is being changed.");
  if (opening() && (!how.node || how.another)) throw std::runtime_error("Another world is being opened.");
  if (!toCome_) toCome_ = Reworld{.node = how.node, .gone = how.gone, .another = how.another};
  const auto over = [](auto& to, const auto& from) {
    if (from) to = from;
  };
  Reworld& to = *toCome_;
  over(to.name, how.name), over(to.seed, how.seed), over(to.extent, how.extent), over(to.depth, how.depth), over(to.gravity, how.gravity), over(to.sea, how.sea);
  toComeIs_ = what;
  toComeIn_ = how.node && !how.gone && !how.another ? 0.35 : 0;
}

/// What was asked for, once no more of it comes.
void Engine::change() {
  const Reworld how = *std::exchange(toCome_, std::nullopt);
  const std::string what = toComeIs_;
  std::shared_ptr<Shelf> before;
  bool harmed = false;
  try {
    before = putAway();
    // Another one is no use without a way there.
    if ((!how.node || how.another) && !own().sky() && own().settings().planetRadius > 0) harmed = true, setSky(true, {});
    // Things of no parent are on a world by where they are.
    if (how.gone)
      for (const EntityId id : world_->everything())
        if (const auto is = world_->item(id); is && world_->settings(is->on).node == how.node) harmed = true, world_->remove(id);
    remake(before, putAway(), how, what);
  } catch (const std::exception& e) {
    say(e.what());
    if (harmed && !opening()) takeOut(before, [] {});
    changed();
  }
}

void Engine::remake(std::shared_ptr<Shelf> before, std::shared_ptr<Shelf> after, const Reworld& how, const std::string& what) {
  int32_t node = -1;
  if (const std::string wrong = forge::reworld(after->folder / "scene.json", how, node); !wrong.empty()) throw std::runtime_error("It is as it was: " + wrong);
  // A moon that is added is chosen, and one stays where one is.
  const bool look = how.another || (!how.gone && (how.seed || how.extent) && (how.node || !world_->groundSpec()));
  takeOut(after, [this, before, node, what, look] {
    arranger_.remade(before, what);
    for (size_t i = 0; i < world_->worlds(); ++i)
      if (world_->settings(WorldId(i)).node == node) {
        arranger_.choose(int(i));
        // From where all of it is seen, if it is another.
        if (const double radius = world_->settings(WorldId(i)).planetRadius; look && radius > 0)
          camera_.on = WorldId(i), camera_.target = {}, camera_.distance = float(radius * 3.4);
      }
  });
}

void Engine::surround(const std::string& file) {
  Simulation& world = own();
  // As a scene has it, or from here.
  std::filesystem::path path = file;
  if (!file.empty() && path.is_relative() && std::filesystem::exists(path_.parent_path() / path)) path = path_.parent_path() / path;
  if (!file.empty()) path = std::filesystem::absolute(path).lexically_normal();
  std::string error;
  if (view_ && !view_->surround(path.string(), error)) throw std::runtime_error(error);
  world.surround(path.string());
  changed();
}

void Engine::newScene(Done done) {
  if (opening()) throw std::runtime_error("Another world is being opened.");
  std::string at = (std::filesystem::temp_directory_path() / "forge-scene-XXXXXX").string();
  if (!mkdtemp(at.data())) throw std::runtime_error("There is no room for a scene.");
  const auto shelf = std::make_shared<Shelf>(at);
  std::ofstream(shelf->folder / "scene.json") << R"({"version": 1, "camera": {"target": [0, 0.5, 0], "yaw": 0.6, "pitch": 0.35, "distance": 9}, "nodes": [
    {"id": 1, "parent": -1, "name": "Ground", "position": [0, -0.1, 0], "rotation": [0, 0, 0, 1], "scale": [12, 0.2, 12],
     "color": [0.32, 0.34, 0.38, 1], "checker": 12, "mesh": {"primitive": {"_0": "cube"}}}]})";
  takeOut(shelf, [this] { path_.clear(), name_ = "New scene", arranger_.forget(); }, std::move(done));
}

// MARK: Others' worlds

/// Of a world that runs elsewhere this decides nothing.
Simulation& Engine::own() {
  if (remote_) throw std::runtime_error("This world runs on a server, which decides about that.");
  if (!world_) throw std::runtime_error("There is no world open.");
  return *world_;
}

void Engine::connect(const std::filesystem::path& invitation, const std::string& name, std::vector<std::filesystem::path> content, Done done) {
  if (!view_) throw std::runtime_error("The renderer has not started.");
  if (!road_) throw std::runtime_error("This engine cannot go anywhere.");
  if (opening()) throw std::runtime_error("Another world is being opened.");
  there_ = invitation.stem().string(), as_ = name, content_ = std::move(content);
  content_.push_back(parts_.parent_path());
  opened_ = std::move(done);
  coming_ = std::async(std::launch::async, road_, invitation);
}

/// A step on the way into it.
void Engine::goThere() {
  // The reason can belong to the Remote we are about to destroy.
  const auto fail = [this](std::string why) {
    joining_.reset();
    std::exchange(opened_, {})(why);
  };
  if (coming_.valid()) {
    if (coming_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    try {
      Way way = coming_.get();
      joining_ = std::make_unique<net::Remote>(std::move(way.link), as_, std::move(content_), view_->compute(), std::move(way.key));
    } catch (const std::exception& wrong) {
      return fail(wrong.what());
    }
  }
  if (!joining_) return;
  joining_->step({});
  if (joining_->stage() == net::Remote::Stage::Over) return fail(joining_->failure());
  const auto here = joining_->you() ? joining_->player(joining_->you()) : std::nullopt;
  if (!here) return;
  const Done done = std::exchange(opened_, {});
  auto there = std::move(joining_);
  close();
  remote_ = std::move(there);
  paused_ = false, name_ = there_;
  me_ = followed_ = remote_->you(), distance_ = room_ = 4;
  steered_[me_].input = {.keys = keys_, .heading = here->heading, .pitch = -0.2f};
  camera_.follow(here->at + DVec3(here->up * kHead), here->heading, here->up, 4), camera_.on = here->on;
  std::string error;
  if (!view_->show(remote_.get(), camera_, error) && display_) display_->notice("The ground cannot be drawn: " + error);
  if (display_) display_->sceneChanged();
  done("");
}

// MARK: Players

EntityId Engine::join(DVec3 at, Vec3 heading, WorldId on) {
  const EntityId id = own().join(at, heading, on);
  if (!id) throw std::runtime_error("There is no such world.");
  steered_[id].input.heading = along(heading, upAt(at, on));
  return id;
}

EntityId Engine::crate(DVec3 at, float size, float density, WorldId on) {
  Simulation& world = own();
  if (!(size > 0.05f && size <= 10 && density > 0 && density < 20000)) throw std::runtime_error("There is no such crate.");
  LooseSpec spec = LooseSpec::box({size, size, size}, density, at);
  const Vec3 up = upAt(at, on), side = along({1, 0, 0}, up);
  spec.pose.turn = fromAxes(side, up, cross(side, up));
  return world.addLoose(spec, on);
}

EntityId Engine::ship(DVec3 at, Vec3 heading, WorldId on) {
  Simulation& world = own();
  const Vec3 up = upAt(at, on), back = along(heading, up) * -1.0f;
  return world.addShip({.pose = {at + DVec3(up * (0.05f - ship::kFeet)), fromAxes(cross(up, back), up, back)}, .density = 250, .awake = true}, on);
}

void Engine::leave(EntityId player) {
  if (!own().player(player)) throw std::runtime_error("There is no such player.");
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
  uint32_t id;
  if (remote_) id = remote_->ask(action);
  else id = ++it->second.requests, requests_.push_back({player, id, action});
  if (then) waiting_[{player, id}] = std::move(then);
}

void Engine::act(const Action& action, Heard then, WorldId on) {
  if (!then) then = [this](Outcome o, PartRef) {
    if (o == Outcome::TooFar) say("That is too far off.");
    else if (o == Outcome::NoPower) say("It has no power.");
  };
  if (remote_) return ask(remote_->you(), action, [then = std::move(then)](const Result& r) { then(r.outcome, r.part); });
  Simulation& world = own();
  std::visit([&](const auto& how) {
    using A = std::decay_t<decltype(how)>;
    if constexpr (std::is_same_v<A, Build> || std::is_same_v<A, Assemble>) {
      const Simulation::Made made = world.build(how, on);
      then(made.outcome, made.part);
    } else if constexpr (std::is_same_v<A, Unbuild>) {
      then(world.unbuild(how.part), {});
    } else if constexpr (std::is_same_v<A, Tie>) {
      then(world.tie(how), {});
    } else if constexpr (std::is_same_v<A, Set>) {
      then(world.set(how), {});
    } else if constexpr (std::is_same_v<A, Switch>) {
      then(world.flip(how), {});
    } else if constexpr (std::is_same_v<A, Press>) {
      then(world.press(how), {});
    } else if constexpr (std::is_same_v<A, Program>) {
      then(world.program(how), {});
    } else if constexpr (std::is_same_v<A, Design>) {
      then(world.design(how), {});
    } else if constexpr (std::is_same_v<A, Draw>) {
      then(world.draw(how), {});
    } else {
      then(Outcome::NoSuchPlayer, {});  // only who is there can do that
    }
  }, action);
  // One that stands still shows it at once.
  if (paused_ && world_ && view_) view_->apply(world_->catchUp()), builder_.changed();
}

void Engine::changed(bool tell) {
  if (paused_ && world_ && view_) view_->apply(world_->catchUp()), builder_.changed();
  if (display_ && tell) display_->sceneChanged();
}

void Engine::undo() { builder_.tool().active ? builder_.undo() : arranger_.undo(); }
void Engine::redo() { builder_.tool().active ? builder_.redo() : arranger_.redo(); }

void Engine::hover(float x, float y) {
  if (builder_.tool().active) builder_.hover(x, y);
  else if (brush_.tool().active) brush_.hover(x, y);
  else arranger_.hover(x, y);
}
void Engine::pointerDown(float x, float y) {
  if (builder_.tool().active) builder_.down(x, y);
  else if (brush_.tool().active) brush_.down(x, y);
  else arranger_.down(x, y);
}
void Engine::pointerMove(float x, float y) {
  if (builder_.tool().active) builder_.move(x, y);
  else if (brush_.tool().active) brush_.move(x, y);
  else arranger_.move(x, y);
}
void Engine::pointerUp(float x, float y, float moved) {
  if (builder_.tool().active) builder_.up(x, y, moved);
  else if (brush_.tool().active) brush_.up();
  else arranger_.up(x, y, moved);
}

// MARK: Time

Input Engine::inputOf(EntityId player) {
  Steered& s = steered_[player];
  const auto state = shown()->player(player);
  if (!state) return s.input;
  // Also over to another world, where the same way has another name.
  const auto ship = state->aboard ? shown()->loose(state->aboard) : std::nullopt;
  if (ship && s.turned) s.input.heading = (ship->pose.turn * s.turned->inverse()).turn(s.input.heading);
  s.turned = ship ? std::optional(ship->pose.turn) : std::nullopt;
  // The ground curves away under them.
  s.input.heading = along(s.input.heading, state->up);
  Input now = s.input;
  now.yaw += std::exchange(s.yaw, 0), now.nod += std::exchange(s.nod, 0);
  return now;
}

void Engine::step() {
  FORGE_ZONE("Tick");
  const auto began = std::chrono::steady_clock::now();
  if (remote_) {
    const Changes& changes = remote_->step(inputOf(remote_->you()));
    if (remote_->stage() == net::Remote::Stage::Over) {
      const std::string why = remote_->failure();
      close();
      if (display_) display_->notice("You are no longer in that world. " + why), display_->sceneChanged();
      return;
    }
    view_->apply(changes);
    if (!changes.added.empty() || !changes.removed.empty()) builder_.changed();
    answer(changes);
    slowTick_ = std::max(slowTick_, since(began));
    return;
  }
  for (auto& [player, steered] : steered_) {
    if (!world_->player(player)) continue;
    ++steered.input.sequence;
    world_->input(player, inputOf(player));
  }
  const std::vector<Request> requests = std::exchange(requests_, {});
  const Changes& changes = world_->step(requests);
  view_->apply(changes);
  if (!changes.added.empty() || !changes.removed.empty()) builder_.changed(), listStale_ = true;
  answer(changes);
  for (const std::string& error : changes.saves)
    if (!saved_.empty()) {
      const Done done = std::move(saved_.front());
      saved_.pop_front();
      done(error);
    }
  if (!changes.waterFailure.empty() && display_) display_->notice("The water stopped: " + changes.waterFailure);
  slowTick_ = std::max(slowTick_, since(began));
}

void Engine::answer(const Changes& changes) {
  for (const Result& r : changes.results)
    if (const auto it = waiting_.find({r.player, r.request}); it != waiting_.end()) {
      const auto then = std::move(it->second);
      waiting_.erase(it);
      then(r);
    }
}

void Engine::tick(uint32_t count) {
  own();
  if (!paused_) throw std::runtime_error("The world has to be paused to go on by single ticks.");
  for (uint32_t i = 0; i < count; ++i) {
    step();
    world_->awaitWater();
  }
}

void Engine::setPaused(bool paused) {
  if (paused && remote_) throw std::runtime_error("Others are in this world: it does not stop.");
  paused_ = paused, owed_ = 0;
  if (display_) display_->sceneChanged();
}

void Engine::frame(double delta) {
  FORGE_ZONE("Frame");
  const auto began = std::chrono::steady_clock::now();
  if (opening_.valid() && opening_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) adopt(opening_.get());
  if (coming_.valid() || joining_) goThere();
  if (toCome_ && !opening() && (toComeIn_ -= delta) <= 0) change();
  if (shown() && !paused_) {
    // On a display of about that rate every frame has one tick, not now and
    // then none or two.
    const double passed = std::abs(delta - kTick) < 0.15 * kTick ? kTick : std::min(delta, kMostTicks * kTick);
    // In step with a server: a little faster or slower than time goes here.
    owed_ += passed * (remote_ ? remote_->pace() : 1);
    for (int i = 0; i < kMostTicks && owed_ > kTick - 1e-9 && shown(); ++i) {
      step();
      owed_ = std::max(0.0, owed_ - kTick);
    }
  }
  sinceLast_ += delta;
  if (touch_.down && (pressed_ -= delta) <= 0) touch_.down = false;
  moveCamera(float(delta));
  builder_.frame(), brush_.frame(), arranger_.frame();
  if (world_ && scripts_.frame(arranger_, view_.get(), double(world_->tick()) * kTick + (paused_ ? 0 : owed_))) changed();
  sinceList_ += delta;
  if (display_ && listStale_ && sinceList_ >= 0.25) listStale_ = false, sinceList_ = 0, display_->sceneChanged();
  if (const auto is = display_ ? arranger_.item(arranger_.chosen()) : std::nullopt; is != toldOf_) {
    if (is && toldOf_) display_->moved(arranger_.chosen(), *is);
    toldOf_ = is;
  }
  for (Wanted& w : pictures_) w.patience -= delta;
  // The source was edited.
  if (view_ && lf_renderer_poll_shaders(view_->renderer()) > 0) changed(false);
  if (view_ && width_ && (display_ || !pictures_.empty())) draw();
  slowFrame_ = std::max(slowFrame_, since(began));
}

// MARK: The sky

void Engine::setSky(bool enabled, const SkySettings& how) {
  Simulation& world = own();
  std::string error;
  std::optional<Sky> sky = world.sky();
  if (!enabled) {
    if (sky && !world.setSky(std::nullopt, error)) throw std::runtime_error(error);
    if (display_) display_->sceneChanged();
    return;
  }
  const WorldSettings& settings = world.settings();
  if (!(settings.planetRadius > 0)) throw std::runtime_error("Only a planet has a sky.");
  const auto known = hour();
  const int body = world.settings(camera_.on).body.value_or(1);
  if (sky) sky->time = world.skyTime();
  else sky = Sky::round(settings.planetRadius, settings.gravity);
  const auto within = [](std::optional<double> v, double now, double lo, double hi) {
    if (v && !std::isfinite(*v)) throw std::runtime_error("That is not a number.");
    return std::clamp(v.value_or(now), lo, hi);
  };
  constexpr double kDegree = std::numbers::pi / 180;
  const double day = within(how.dayMinutes, sky->dayLength / 60, Sky::kShortestDay / 60, Sky::kLongestDay / 60) * 60;
  sky->tilt = within(how.tiltDegrees, sky->tilt / kDegree, 0, 90) * kDegree;
  sky->speed = within(how.speed, sky->speed, 0, Sky::kFastest);
  // A new one begins in the morning.
  if (!known || std::abs(day - sky->dayLength) > 0.5) {
    sky->dayLength = day;
    if (!known) sky->time = sky->timeOfHour(9, settings.node == world.settings(camera_.on).node ? camera_.eye() : DVec3{1, 0, 0}, sky->time, sky->home);
    else sky->time = sky->timeOfHour(*known, camera_.eye(), sky->time, body);
  }
  if (!world.setSky(std::move(sky), error)) throw std::runtime_error(error);
  if (display_) display_->sceneChanged();
}

void Engine::setHour(double hour) {
  Simulation& world = own();
  std::optional<Sky> sky = world.sky();
  if (!sky) throw std::runtime_error("There is no sky.");
  const int body = world.settings(camera_.on).body.value_or(sky->home);
  if (!std::isfinite(hour)) throw std::runtime_error("That is no hour.");
  sky->time = sky->timeOfHour(std::clamp(hour, 0.0, 24.0), camera_.eye(), world.skyTime() - 0.5 * sky->dayOn(body), body);
  std::string error;
  if (!world.setSky(std::move(sky), error)) throw std::runtime_error(error);
}

std::optional<double> Engine::hour() {
  Shown* world = shown();
  if (!world || !world->sky()) return std::nullopt;
  return world->sky()->hour(world->skyTime(), camera_.eye(), world->settings(camera_.on).body.value_or(world->sky()->home));
}

// MARK: The camera

Vec3 Engine::upAt(DVec3 at, WorldId on) const {
  const Shown* world = remote_ ? static_cast<const Shown*>(remote_.get()) : world_.get();
  return world && world->settings(on).planetRadius > 0 && length(at) > 1 ? Vec3(normalized(at)) : Vec3{0, 1, 0};
}

void Engine::setWalking(bool active) {
  if (active == walking()) return;
  if (remote_) {
    // One stays in it, and only looks round.
    steered_[remote_->you()].input.keys = active ? keys_ : uint16_t(0);
    me_ = followed_ = active ? remote_->you() : EntityId{};
    if (!active) setAiming(false);
    if (display_) display_->sceneChanged();
    return;
  }
  if (!active) return leave(me_);
  if (!world_) throw std::runtime_error("There is no world to walk in.");
  // On what the camera looks at: the ground, or what is built before it.
  const DVec3 eye = camera_.eye();
  const Vec3 way = camera_.forward();
  const auto hit = world_->groundAlong(eye, way, camera_.on);
  if (!hit) throw std::runtime_error("There is no ground to stand on where the camera looks");
  const Vec3 up = upAt(*hit, camera_.on);
  me_ = join(*hit + DVec3(up * 0.3f), way, camera_.on);
  followed_ = me_, distance_ = room_ = 4;
  steered_[me_].input.pitch = -0.2f, steered_[me_].input.keys = keys_;
  if (display_) display_->sceneChanged();
}

void Engine::follow(EntityId player, float distance) {
  if (player && (!shown() || !shown()->player(player))) throw std::runtime_error("There is no such player.");
  followed_ = player, distance_ = room_ = std::max(distance, 0.0f);
}

void Engine::turn(float dx, float dy) {
  Input& input = steered_[me_].input;
  const auto state = shown()->player(me_);
  if (!state) return;
  if (touch_.cursor || mapUp_) return moveCursor(dx, dy);
  if (state->helm) {
    const auto ship = shown()->ship(state->aboard);
    constexpr float kTurn = 0.0022f;
    if (ship && ship->engines && !ship->landing) {
      steered_[me_].yaw -= dx * kTurn, steered_[me_].nod -= dy * kTurn;
    } else {
      helmYaw_ -= dx * kTurn, helmPitch_ = std::clamp(helmPitch_ - dy * kTurn, -1.2f, 1.0f);
    }
    return;
  }
  // Slower than a drag, which has only the width of the picture.
  const float by = aiming_ ? 0.003f : 0.0055f;
  input.heading = along(Camera::about(state->up, -dx * by).turn(input.heading), state->up);
  input.pitch = std::clamp(input.pitch - dy * by, -1.4f, 1.3f);
}

/// Once, when they change: between that, an agent may steer whom the app walks.
void Engine::setKeys(uint16_t keys) {
  keys_ = keys;
  if (me_ && !touch_.cursor && !mapUp_) steered_[me_].input.keys = keys;
}

void Engine::orbit(float dx, float dy) {
  if (me_) return turn(dx, dy);
  camera_.orbit(dx, dy, upAt(camera_.target, camera_.on));
}
void Engine::look(float dx, float dy) {
  if (me_) return turn(dx, dy);
  camera_.look(dx, dy);
}
void Engine::pan(float dx, float dy) {
  if (!me_) camera_.pan(dx, dy);
}
void Engine::zoom(float notches) {
  if (me_ && atHelm_) {
    const float next = helmFar_ * std::pow(0.88f, notches);
    helmFar_ = helmFar_ < 4 ? (notches < 0 ? 9.0f : 1.0f) : next < 8.5f ? 1.0f : std::min(next, 60.0f);
    return;
  }
  if (me_ && handy() && held_.what == Held::What::Receiver) {
    // Whole notches: a touchpad sends many small parts of one.
    wheel_ += notches;
    const int whole = int(wheel_);
    wheel_ -= float(whole);
    return whole ? nextStation(-whole) : void();
  }
  if (me_ && mapUp_) {
    // About where the cursor is.
    const MapSheet* sheet = shown()->sheet(held_.on, held_.sheet);
    if (sheet) mapHand_.closer(*sheet, std::pow(1.25f, std::clamp(notches, -8.0f, 8.0f)), mapX_, mapY_);
    return;
  }
  if (me_) {
    // Nearer than a metre there is no room behind the head: from the eyes.
    const float next = distance_ * std::pow(0.88f, notches);
    distance_ = std::min(notches > 0 && next < 1 ? 0.05f : std::max(next, notches < 0 ? 1.0f : 0.05f), 20.0f);
    return;
  }
  camera_.zoom(notches, shown() && shown()->settings(camera_.on).planetRadius > 0 ? 131072.0f : 2500.0f);
}
void Engine::lookAt(DVec3 target, float distance) {
  if (me_) setWalking(false);
  followed_ = {};
  camera_.target = target, camera_.distance = std::max(distance, 0.2f);
  const double radius = shown() ? shown()->settings(camera_.on).planetRadius : 0;
  if (!(radius > 0) || length(target) < radius / 2) return;
  // Up is another way there than where it looked before: from above, or it
  // would be in the ground.
  const Vec3 up(normalized(target)), way = camera_.forward();
  if (dot(way, up) < -0.3f) return;
  Vec3 along = way - up * dot(way, up);
  if (length(along) < 1e-3f) along = camera_.up() - up * dot(camera_.up(), up);
  camera_.follow(target, normalized(normalized(along) - up * 0.7f), up, camera_.distance);
}

void Engine::lookAtChosen() {
  Shown* const world = shown();
  if (!world) return;
  const int node = arranger_.chosen();
  if (const auto is = arranger_.item(node)) {
    camera_.on = is->on;
    // No nearer than it is large, and not from another planet.
    const float large = std::max({is->sides.x, is->sides.y, is->sides.z, 0.5f});
    return lookAt(is->pose.at, std::clamp(camera_.distance, 1.5f * large, 40 * large));
  }
  if (node >= 0 && size_t(node) < world->worlds()) camera_.on = WorldId(node);
  const double radius = world->settings(camera_.on).planetRadius;
  lookAt({}, radius > 0 ? float(3.4 * radius) : 12);
}

/// Keeps the camera with the world whose surface is nearest, where they are in
/// the sky. Nothing jumps in view: both skies are the same one.
void Engine::carryCamera() {
  Shown* const world = shown();
  if (!world || !world->sky() || world->worlds() < 2) return;
  const Sky& sky = *world->sky();
  const double time = world->skyTime(paused_ ? 1 : owed_ / kTick);
  std::vector<const WorldSettings*> all;
  for (size_t i = 0; i < world->worlds(); ++i) all.push_back(&world->settings(WorldId(i)));
  const auto next = nearer(sky, time, all, {camera_.eye(), camera_.on});
  if (!next) return;
  const auto turned = [&](Vec3 v) { return sky.turned(DVec3(v), next->from, next->to, time); };
  const Vec3 right(turned(camera_.right())), up(turned(camera_.up()));
  camera_.turn = normalized(fromAxes(right, up, cross(right, up)));
  camera_.on = next->on;
  // It goes on looking as far ahead.
  camera_.target = next->at + DVec3(camera_.forward()) * double(camera_.distance);
}

void Engine::moveCamera(float seconds) {
  Shown* const world = shown();
  const auto state = world && followed_ ? world->player(followed_) : std::nullopt;
  if (!state) {
    followed_ = {};
    carryCamera();
    if (!keys_ || me_) return;
    const auto axis = [this](uint16_t a, uint16_t b) { return float((keys_ & a) != 0) - float((keys_ & b) != 0); };
    if (const float bank = axis(1 << 7, 1 << 8)) camera_.roll(bank * seconds * 1.5708f);
    const Vec3 way = camera_.forward() * axis(kForward, kBackward) + camera_.right() * axis(kRight, kLeft) + camera_.up() * axis(kUp, kDown);
    if (length(way) > 0) camera_.target += DVec3(normalized(way) * (flySpeed_ * (keys_ & kBoost ? 2.8f : 1.0f) * seconds));
    return;
  }
  if (state->helm != atHelm_) {
    // From the helm they look out of their own eyes at first.
    if (!state->helm) room_ = 0.05f;
    atHelm_ = state->helm, helmYaw_ = helmPitch_ = 0;
  }
  if (state->helm) {
    sinceFlew_ += double(seconds);
    const auto ship = world->ship(state->aboard);
    if (ship && ship->engines && !ship->landing) {
      const float fades = std::exp(-6.3f * seconds);
      helmYaw_ *= fades, helmPitch_ *= fades;
    }
    followHelm(*state, paused_ ? 1 : float(owed_ / kTick));
    if (followed_ == me_) aim();
    if (display_ && ship && followed_ == me_ && sinceFlew_ > 0.12) {
      sinceFlew_ = 0;
      display_->flew(length(world->loose(state->aboard)->velocity), ship->height, world->settings(state->on).name);
    }
    return;
  }
  // Where they look is not a tick behind the mouse.
  const auto steered = steered_.find(followed_);
  const bool ours = steered != steered_.end();
  const Vec3 up = state->up, heading = along(ours ? steered->second.input.heading : state->heading, up);
  const float pitch = ours ? steered->second.input.pitch : state->pitch;
  const Vec3 way = normalized(heading * std::cos(pitch) + up * std::sin(pitch));
  const DVec3 head = view_->feetOf(followed_, paused_ ? 1 : float(owed_ / kTick)) + DVec3(up * kHead);
  constexpr float kGap = 0.25f;
  const Vec3 right = normalized(cross(way, up));
  const float aside = 0.5f * std::min(room_ / 1.5f, 1.0f);
  const auto reach = [&](DVec3 from, Vec3 direction, float far) {
    return std::max(0.0f, world->cast(from, direction * (far + kGap), state->on).far * (far + kGap) - kGap);
  };
  const DVec3 past = aside > 0 ? head + DVec3(right * reach(head, right, aside)) : head;
  // What is in the hands is looked at with one's own eyes.
  const float free = std::max(0.05f, reach(past, way * -1.0f, held_.what != Held::What::None && handy() ? 0.05f : distance_));
  // At once when something is in the way, and slowly back.
  room_ = free < room_ ? free : room_ + (free - room_) * (1 - std::exp(-6 * seconds));
  camera_.follow(past, way, up, room_), camera_.on = state->on;
  if (followed_ == me_) aim(), lean(up, seconds), carry(heading, up, seconds);
}

/// Whoever works at a survey board stands right before it.
void Engine::lean(Vec3 up, float seconds) {
  const auto paper = touch_.cursor ? paperOf(*shown(), touch_.screen) : std::nullopt;
  leaning_ = paper ? leaning_ + (1 - leaning_) * (1 - std::exp(-12 * seconds)) : 0;
  if (!paper) return;
  const auto& [middle, out] = *paper;
  // As far off as shows all of it, whichever way the picture is the narrower.
  constexpr float kHigh = (kBoardGlass.high - kBoardGlass.low) * Grid{}.cell * 1.08f, kWide = (kBoardGlass.right - kBoardGlass.left) * Grid{}.cell * 1.08f;
  const float far = std::max(kHigh, kWide / aspect()) / 2 / std::tan(camera_.fovY / 2);
  const DVec3 from = camera_.eye(), eye = from + (middle + DVec3(out * far) - from) * double(leaning_);
  const Vec3 way = normalized(camera_.forward() * (1 - leaning_) - out * leaning_);
  camera_.follow(eye, way, up, 0.05f), touchFar_ = far;
}

/// The view from behind the ship, or from its helm.
void Engine::followHelm(const PlayerState& state, float between) {
  const Pose ship = view_->poseOf(state.aboard, between);
  const bool inside = helmFar_ < 4;
  const Quat turn = normalized(ship.turn * Camera::about({0, 1, 0}, helmYaw_) * Camera::about({1, 0, 0}, helmPitch_ - (inside ? 0.04f : 0.13f)));
  const Vec3 way = turn.turn({0, 0, -1});
  const DVec3 target = ship::outside(ship, {inside ? DVec3{0, 0.62, -1.95} : DVec3{0, 1.6, 0}, {}}).at;
  room_ = inside ? 0.05f : helmFar_;
  if (!inside)
    if (const auto hit = shown()->groundAlong(target, -way, state.on)) room_ = std::clamp(float(length(*hit - target)) - 0.5f, 1.0f, helmFar_);
  camera_.follow(target, way, turn.turn({0, 1, 0}), room_), camera_.on = state.on;
}

/// The ship somebody stands in and faces the helm of.
EntityId Engine::helmAhead(const PlayerState& state) {
  if (state.holding || state.aboard) return {};
  Shown* const world = shown();
  const Input& input = steered_[me_].input;
  const Vec3 way = normalized(along(input.heading, state.up) * std::cos(input.pitch) + state.up * std::sin(input.pitch));
  for (const EntityId id : world->ships()) {
    const auto is = world->loose(id);
    if (!is || is->on != state.on || world->ship(id)->pilot) continue;
    const Vec3 head(ship::within(is->pose, {state.at + DVec3(state.up * kHead), {}}).at);
    if (ship::inHold(head) && head.z < 1.5f && dot(way, is->pose.turn.turn({0, 0, -1})) > 0.4f) return id;
  }
  return {};
}

// MARK: What they aim at

void Engine::setAiming(bool aiming) {
  aiming_ = aiming;
  if (!aiming) leaveScreen(), lowerMap(), touch_ = {};
  if (!aiming && std::exchange(aimedAt_, 0) && display_) display_->aimed(0);
}

void Engine::aim() {
  if (!aiming_) return;
  Shown* const world = shown();
  const auto state = world->player(me_);
  uint8_t at = 0;
  aimedThing_ = {}, aimedProgram_ = false;
  // They go on with it from where they stand, as long as it is there.
  if (touch_.cursor && (state->helm || state->holding || !(world->screen(touch_.screen) || sheetOf(*world, touch_.screen)))) leaveScreen();
  if (!touch_.cursor) touch_ = {};
  const bool building = builder_.tool().active && builder_.tool().mode != Builder::Tool::Mode::Operate && !state->helm && !state->holding;
  if (mapUp_ && !handy()) lowerMap();
  if ((touch_.cursor || mapUp_) && !building) {
    at = 2;
  } else if (state->helm) {
    const auto ship = world->ship(state->aboard);
    at = !ship || !ship->engines ? 6 : ship->landing ? 8 : 7;
  } else if (building) {
    touch_ = {}, builder_.hover(0.5f, 0.5f);
  } else if (state->holding) {
    at = 3;
  } else {
    const DVec3 eye = camera_.eye(), head = state->at + DVec3(state->up * kHead);
    const Vec3 ray = camera_.forward() * (room_ + kArms);
    const auto hit = world->cast(eye, ray, state->on);
    const DVec3 point = eye + DVec3(ray * hit.far);
    const auto spot = screenAt(*world, eye, ray, state->on);
    // The glass is a little inside of what is solid.
    if (spot && spot->far < hit.far * length(ray) + 0.15f && length(eye + DVec3(normalized(ray) * spot->far) - head) < kArms) {
      at = 1, touch_ = {.screen = spot->machine, .x = spot->x, .y = spot->y}, touchFar_ = spot->far;
    } else if (hit.loose && !world->ship(hit.loose) && length(point - head) < kArms) {
      at = 4, aimedThing_ = hit.loose;
    } else {
      // What is built says which part it is. Another machine goes by where it
      // stands: what of it is solid does not say whose.
      if (const auto part = partAt(*world, eye, ray, state->on); part && part->far < hit.far * length(ray) + 0.3f && length(eye + DVec3(normalized(ray) * part->far) - head) < kArms && usable(*part)) {
        const PartDef& def = *world->parts()->find(part->kind);
        // On the rim of a touchscreen there is nothing to press.
        if (!def.screen && !def.board) aimedThing_ = world->part(part->part), aimedProgram_ = def.controller;
      }
      at = aimedThing_ ? 1 : 0;
      double best = 3;
      for (const EntityId id : world->machines()) {
        const auto thing = world->thing(id);
        if (at || hit.far >= 1 || !thing || world->on(id) != state->on || world->partOf(id).construct) continue;
        const auto* turbine = std::get_if<TurbineSpec>(&*thing);
        const auto* lamp = std::get_if<LampSpec>(&*thing);
        if (!turbine && !lamp) continue;
        const double far = length((turbine ? turbine->pose.at : lamp->at) + DVec3(state->up) - point);
        if (far < best) best = far, at = 1, aimedThing_ = id;
      }
    }
    if (const EntityId ship = at ? EntityId{} : helmAhead(*state)) at = 5, aimedThing_ = ship;
  }
  if (std::exchange(aimedAt_, at) != at && display_) display_->aimed(at);
}

bool Engine::usable(const PartSpot& part) const {
  const Shown* world = remote_ ? static_cast<const Shown*>(remote_.get()) : world_.get();
  const PartDef* def = world && world->parts() ? world->parts()->find(part.kind) : nullptr;
  const bool plumbing = def && (std::holds_alternative<PartDef::Pump>(def->plumbing) || std::holds_alternative<PartDef::Valve>(def->plumbing));
  return def && (def->controller || def->screen || def->board || def->turbine || def->load || def->panel || def->drill || (def->oil != PartDef::Oil::No && def->oil != PartDef::Oil::Separator && def->oil != PartDef::Oil::Mud) || plumbing) && world->part(part.part);
}

std::optional<Action> Engine::turned(EntityId id) {
  const auto machine = shown()->machine(id);
  const auto thing = shown()->thing(id);
  if (!machine || !thing) return std::nullopt;
  const auto* plumbing = std::get_if<PlumbingSpec>(&*thing);
  if (std::holds_alternative<GateSpec>(*thing) || (plumbing && (plumbing->is == PlumbingSpec::Is::Valve || plumbing->is == PlumbingSpec::Is::Wellhead || plumbing->is == PlumbingSpec::Is::Injector))) return Set{id, machine->set > 0 ? 0.0f : 1.0f};
  return Switch{id, !machine->on};
}

void Engine::work(const PartSpot& part, DVec3 from, Vec3 ray) {
  const PartDef* def = usable(part) ? shown()->parts()->find(part.kind) : nullptr;
  const EntityId id = def ? shown()->part(part.part) : EntityId{};
  if (!id) return;
  if (def->controller) return display_ ? display_->programming(part.part) : void();
  if (!def->screen && !def->board) {
    if (const auto action = turned(id)) act(*action, {});
    return;
  }
  const auto spot = screenAt(*shown(), from, normalized(ray) * (part.far + 1), camera_.on);
  if (def->board) return spot && spot->machine == id ? onBoard(id, spot->x, spot->y, true) : void();
  const auto screen = shown()->screen(id);
  if (!spot || spot->machine != id || !screen || shown()->machine(id)->level < 0.5f) return;
  const auto* button = screen->layout.button(spot->x, spot->y);
  if (button && button->does == ScreenLayout::Widget::Does::Edit) return display_ ? display_->designing(part.part) : void();
  if (button) act(Press{id, spot->x, spot->y}, {});
}

void Engine::button(uint8_t which, bool pressed) {
  if (!me_ || !aiming_) return;
  const auto state = shown()->player(me_);
  if (builder_.tool().active && builder_.tool().mode != Builder::Tool::Mode::Operate && state && !state->helm && !state->holding) {
    if (which == 0) pressed ? builder_.down(0.5f, 0.5f) : builder_.up(0.5f, 0.5f, 0);
    return;
  }
  if (!pressed) {
    if (which == 0) offBoard();
    if (const auto edit = which == 0 ? mapHand_.release() : std::nullopt) ask(me_, Draw{{}, *edit, held_.sheet});
    if (which == 0) mapDown_ = false;
    return;
  }
  if (mapUp_) return which == 1 ? lowerMap() : onPaper(true);
  if (aimedAt_ == 3) return ask(me_, LetGo{which == 1});
  if (which == 0 && aimedAt_ == 6) return ask(me_, LeaveHelm{});
  if (which == 0 && aimedAt_ > 6) return ask(me_, SetDown{aimedAt_ == 7});
  if (touch_.cursor && which == 1) return leaveScreen();
  if (touch_.cursor && which == 0) {
    pressed_ = 0.16, touch_.down = true;
    if (sheetOf(*shown(), touch_.screen)) return onBoard(touch_.screen, touch_.x, touch_.y, true);
    const auto screen = shown()->screen(touch_.screen);
    const auto* button = screen && shown()->machine(touch_.screen)->level >= 0.5f ? screen->layout.button(touch_.x, touch_.y) : nullptr;
    if (button && button->does == ScreenLayout::Widget::Does::Edit && display_) return display_->designing(shown()->partOf(touch_.screen));
    if (button) ask(me_, Press{touch_.screen, touch_.x, touch_.y});
    return;
  }
  if (which == 0 && touch_.screen) {
    touch_.cursor = true, steered_[me_].input.keys = 0;
    return;
  }
  // Whatever is before them goes first.
  if (which == 0 && !aimedThing_ && handy()) {
    if (held_.what == Held::What::Receiver) return nextStation(1);
    if (held_.what == Held::What::Map && held_.sheet) {
      mapUp_ = true, steered_[me_].input.keys = 0;
      return;
    }
  }
  if (which != 0 || !aimedThing_) return;
  if (aimedAt_ == 5) return ask(me_, Helm{aimedThing_});
  if (aimedAt_ == 4) return ask(me_, Lift{aimedThing_});
  if (aimedProgram_) return display_ ? display_->programming(shown()->partOf(aimedThing_)) : void();
  if (const auto action = turned(aimedThing_)) ask(me_, *action);
}

/// The mouse moves the cursor as fast across the view as a pointer would go.
void Engine::moveCursor(float dx, float dy) {
  if (mapUp_) {
    const float each = 2 * HeldView::reach(camera_.fovY, aspect()) * std::tan(camera_.fovY / 2) / float(std::max(height_, 1u)) * MapFace::kWidth / HeldView::kPaper;
    mapX_ = std::clamp(mapX_ + dx * each, 0.0f, MapFace::kWidth - 1), mapY_ = std::clamp(mapY_ + dy * each, 0.0f, MapFace::kHeight - 1);
    return onPaper(false);
  }
  const bool board = sheetOf(*shown(), touch_.screen);
  const ScreenGlass g = board ? kBoardGlass : ScreenGlass{};
  const float wide = board ? MapFace::kWidth : ScreenLayout::kWidth, high = board ? MapFace::kHeight : ScreenLayout::kHeight;
  const float metresPerPixel = 2 * touchFar_ * std::tan(camera_.fovY / 2) / float(std::max(height_, 1u));
  const float speed = std::clamp(metresPerPixel * wide / ((g.right - g.left) * Grid{}.cell), 0.4f, 3.0f);
  touch_.x = std::clamp(touch_.x + dx * speed, 0.0f, wide - 1), touch_.y = std::clamp(touch_.y + dy * speed, 0.0f, high - 1);
  if (board) onBoard(touch_.screen, touch_.x, touch_.y, false);
}

// MARK: What they carry

bool Engine::handy() const {
  const Shown* world = remote_ ? static_cast<const Shown*>(remote_.get()) : world_.get();
  const auto state = world && me_ ? world->player(me_) : std::nullopt;
  return state && me_ == heldBy_ && !state->helm && !state->holding && !touch_.cursor && !(builder_.tool().active && builder_.tool().mode != Builder::Tool::Mode::Operate);
}

void Engine::hold(Held::What what) {
  using What = Held::What;
  if (!me_ || !shown()) return;
  if (std::exchange(heldBy_, me_) != me_) held_ = {}, mapUp_ = false;
  const What was = held_.what, now = what == was ? What::None : what;
  if (now == was) return;
  lowerMap();
  // What is put away goes down first, while there is nothing else to show.
  held_.what = now;
  if (now != What::None) held_.out = 0;
  if (now != What::Map) return ask(me_, TakeOut{now});
  held_.sheet = 0;
  const EntityId who = me_;
  ask(me_, TakeOut{now}, [this, who](const Result& r) {
    const auto state = r.outcome == Outcome::Done && who == me_ ? shown()->player(me_) : std::nullopt;
    if (!state) return;
    const auto all = shown()->sheets(state->on);
    const MapSheet* sheet = sheetOver(all, state->at, shown()->settings(state->on).planetRadius);
    if (!sheet && !all.empty()) sheet = &all.back();
    if (sheet && (held_.sheet != sheet->id || held_.on != state->on)) mapHand_.from.reset(), mapHand_.a.reset(), mapHand_.b.reset(), mapHand_.middle = {}, mapHand_.zoom = 1;
    held_.on = state->on, held_.sheet = sheet ? sheet->id : 0;
  });
}

void Engine::nextStation(int by) {
  if (held_.what != Held::What::Receiver || !shown()) return;
  const auto all = shown()->stations(me_);
  if (all.empty()) return;
  const auto at = std::ranges::find(all, station_, &Station::part);
  const int n = int(all.size()), i = at == all.end() ? 0 : int(at - all.begin()) + by;
  station_ = all[size_t(((i % n) + n) % n)].part;
}

void Engine::lowerMap() {
  if (!std::exchange(mapUp_, false)) return;
  mapDown_ = false;
  if (const auto edit = mapHand_.release()) ask(me_, Draw{{}, *edit, held_.sheet});
  if (me_) steered_[me_].input.keys = keys_;
}

void Engine::type(std::string_view text) {
  const bool paper = mapUp_;
  if (!me_ || !shown() || (!paper && !touch_.cursor)) return;
  const MapSheet* sheet = paper ? shown()->sheet(held_.on, held_.sheet) : sheetOf(*shown(), touch_.screen);
  if (!sheet) return;
  if (!paper) hand(touch_.screen);
  for (const char c : text)
    if (const auto edit = (paper ? mapHand_ : hand_).type(*sheet, c)) ask(me_, paper ? Draw{{}, *edit, held_.sheet} : Draw{touch_.screen, *edit});
}

void Engine::onPaper(bool down) {
  const MapSheet* sheet = shown()->sheet(held_.on, held_.sheet);
  if (!sheet) return;
  if (!down) return mapHand_.drag(*sheet, mapX_, mapY_);
  mapDown_ = true;
  if (const auto edit = mapHand_.press(*sheet, shown()->settings(held_.on).planetRadius, mapX_, mapY_)) ask(me_, Draw{{}, *edit, held_.sheet});
}

/// Needles have weight: they run past where they point, and come back.
void Engine::carry(Vec3 heading, Vec3 up, float seconds) {
  using What = Held::What;
  const auto state = shown()->player(me_);
  if (!state || me_ != heldBy_ || held_.what == What::None) return;
  const float t = std::min(seconds, 0.05f);
  held_.out = std::clamp(held_.out + (handy() ? t : -t) * 3.2f, 0.0f, 1.0f);
  held_.up = std::clamp(held_.up + (mapUp_ ? t : -t) * 4.5f, 0.0f, 1.0f);
  // Behind the steps a little.
  const float speed = std::min(length(state->velocity), 6.0f), time = float(double(shown()->tick()) * kTick + (paused_ ? 0 : owed_));
  const Vec3 wants = state->onGround ? Vec3{0.0016f * std::sin(time * 6.5f), 0.0013f * std::sin(time * 13), 0} * speed : Vec3{};
  held_.sway = held_.sway + (wants - held_.sway) * (1 - std::exp(-10 * t));
  if (held_.what == What::Map) {
    held_.touch = {.screen = {}, .x = mapX_, .y = mapY_, .cursor = mapUp_, .down = mapDown_, .hand = mapHand_};
    return;
  }

  const double radius = shown()->settings(state->on).planetRadius;
  const Compass north = Compass::at(state->at, radius);
  const float looks = float(north.degrees(DVec3(along(heading, up))) * std::numbers::pi / 180);
  const auto swing = [&](float& at, float& spins, float to) {
    // In small steps, or it would fly off when a frame is late.
    for (int k = 0; k < 4; ++k) {
      spins += (38 * std::sin(to - at) - 5 * spins) * t / 4;
      at = std::remainder(at + spins * t / 4, 2 * std::numbers::pi_v<float>);
    }
  };
  swing(held_.card, cardSpins_, looks);
  const auto all = shown()->stations(me_);
  auto is = std::ranges::find(all, station_, &Station::part);
  // The one it was tuned to is kept while it is gone, but another is better than none.
  if (is == all.end() && !all.empty()) is = std::ranges::max_element(all, {}, &Station::signal);
  held_.station = is == all.end() ? std::nullopt : std::optional(*is);
  held_.of = all.size(), held_.which = size_t(is - all.begin());
  if (held_.station) swing(held_.radial, radialSpins_, held_.card - held_.station->bearing * std::numbers::pi_v<float> / 180);
}

const MapHand& Engine::hand(EntityId board) {
  if (std::exchange(handAt_, board) != board) hand_ = {};
  return hand_;
}

void Engine::onBoard(EntityId board, float x, float y, bool down) {
  const MapSheet* sheet = sheetOf(*shown(), board);
  if (!sheet) return;
  hand(board);
  if (!down) return hand_.drag(*sheet, x, y);
  if (const auto edit = hand_.press(*sheet, shown()->settings(shown()->on(board)).planetRadius, x, y)) me_ ? ask(me_, Draw{board, *edit}) : act(Draw{board, *edit}, {});
}

void Engine::offBoard() {
  if (const auto edit = hand_.release()) me_ ? ask(me_, Draw{handAt_, *edit}) : act(Draw{handAt_, *edit}, {});
}

void Engine::program(PartRef part, bool run, std::string source, bool wipe) {
  Program how{.machine = shown() ? shown()->part(part) : EntityId{}, .run = run, .source = std::move(source), .wipe = wipe};
  if (me_) return ask(me_, std::move(how));
  if (own().program(how) != Outcome::Done) throw std::runtime_error("There is no such controller, or no program in it.");
}

void Engine::laptop(Program how) { own().laptop(how); }

void Engine::ageWater(bool ages) {
  ages_ = ages;
  if (world_) world_->ageWater(ages);
}

void Engine::design(PartRef part, std::optional<ScreenLayout> layout) {
  Design how{shown() ? shown()->part(part) : EntityId{}, std::move(layout)};
  if (me_) return ask(me_, std::move(how));
  if (own().design(how) != Outcome::Done) throw std::runtime_error("There is no such touchscreen.");
}

void Engine::leaveScreen() {
  if (!touch_.cursor) return;
  offBoard();
  touch_ = {}, leaning_ = 0;
  if (me_) steered_[me_].input.keys = keys_;
}

// MARK: Pictures

void Engine::draw() {
  Target& to = targets_[0];
  const auto slot = to.next();
  if (!slot) return;
  View::Shot shot{.camera = camera_, .between = paused_ ? 1 : float(owed_ / kTick), .self = {}, .mine = me_ ? me_ : followed_, .width = width_, .height = height_, .touch = touch_.screen ? touch_ : builder_.touch(), .ghost = builder_.ghost() ? builder_.ghost() : brush_.ghost() ? brush_.ghost() : arranger_.ghost(), .studio = studio_};
  if (shot.touch.screen && sheetOf(*shown(), shot.touch.screen)) shot.touch.hand = hand(shot.touch.screen), shot.touch.cursor |= !touch_.screen;
  if (me_ && me_ == followed_ && me_ == heldBy_ && held_.what != Held::What::None) shot.held = &held_;
  if (followed_ && (room_ < 0.6f || leaning_ > 0.4f)) shot.self = followed_;
  const auto began = std::chrono::steady_clock::now();
  const int fence = view_->draw(0, *slot, shot);
  if (fence == -2) {
    static int rate = -1;
    if (display_ && (++rate % 120 == 0)) display_->notice("A frame could not be drawn.");
    for (const Wanted& w : std::exchange(pictures_, {})) w.then({}, "the frame could not be drawn");
    return;
  }
  ++drawn_;
  to.last = *slot;
  answerPictures(*slot);
  if (display_) {
    to.free.erase(*slot);
    display_->present(0, to.generation, *slot, fence);
  } else if (fence >= 0) {
    ::close(fence);
  }
  if (previewed_ >= 0) drawPreview();
  if (clipOf_ >= 0 && clipTold_++ % 4 == 0 && display_) {
    const auto at = view_->playing(arranger_.thing(clipOf_));
    display_->playing(clipOf_, at);
    if (!at) clipOf_ = -1;
  }
  if (display_) display_->drew(1000 * std::exchange(sinceLast_, 0), since(began));
}

void Engine::show(int node, LavaLamp::Show how, const std::string& clip, float time) {
  if (!view_) return;
  view_->show(arranger_.thing(node), how, clip, time);
  clipOf_ = node, clipTold_ = 0;
}

void Engine::drawPreview() {
  const auto is = arranger_.item(previewed_);
  if (!is || is->is != Item::Is::Camera) return preview(-1);
  Target& to = targets_[1];
  if (to.width != is->lens.width || to.height != is->lens.height) preview(previewed_);
  const auto slot = to.next();
  if (!slot) return;
  const auto by = view_->played().find(arranger_.thing(previewed_));
  const Pose pose = by == view_->played().end() ? is->pose : by->second.pose;
  View::Shot shot{.camera = {.target = pose.at, .on = is->on, .turn = pose.turn, .distance = 0, .fovY = is->lens.fov * std::numbers::pi_v<float> / 180},
                  .between = paused_ ? 1 : float(owed_ / kTick), .self = {}, .mine = me_ ? me_ : followed_, .width = to.width, .height = to.height, .studio = studio_, .aside = true, .lens = is->lens};
  const int fence = view_->draw(1, *slot, shot);
  if (fence == -2) return;
  to.last = *slot;
  if (display_) {
    to.free.erase(*slot);
    display_->present(1, to.generation, *slot, fence);
  } else if (fence >= 0) {
    ::close(fence);
  }
}

void Engine::takePicture(double patience, std::function<void(const Picture&, const std::string&)> then, bool preview) {
  if (!view_ || !width_) throw std::runtime_error("There is nothing to draw into yet.");
  if (preview) {
    if (previewed_ < 0) throw std::runtime_error("No camera is previewed.");
    drawPreview();
    if (previewed_ < 0) throw std::runtime_error("That camera is gone.");
    char why[256]{};
    size_t bytes = 0;
    Picture picture;
    uint8_t* png = lf_renderer_readback_png(view_->renderer(), 1, targets_[1].last, &bytes, &picture.width, &picture.height, why, sizeof why);
    if (png) picture.png.assign(png, png + bytes);
    lf_free(png);
    return then(picture, png ? "" : why);
  }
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
