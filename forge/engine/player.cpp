#include "player.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <glaze/glaze.hpp>
#include <iterator>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <vector>

#include "arranger.hpp"
#include "forge/client/view.hpp"
#include "gen/forge.hpp"
#include "line.hpp"

namespace forge {

namespace idl = lava::forge;

/// What a scene lets others set: a short
/// name for "fluid.heaterPower" or "Wax.color", and how far it goes.
struct SceneParameter {
  std::string name, target;
  std::optional<float> min, max;
};
struct SceneParameters {
  std::optional<std::vector<SceneParameter>> parameters;
};

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kBuffers = 3;
/// How long the lamp flares up, seconds.
constexpr float kFlare = 1.6f;

std::string str(nprpc::flat::Span<char> s) { return {s.begin(), s.end()}; }

std::optional<float Wax::Drive::*> driveOf(const std::string& name) {
  using D = Wax::Drive;
  static const std::map<std::string, float D::*> all{
      {"heaterPower", &D::heater}, {"glassCooling", &D::cooling},   {"roomTemp", &D::room},       {"buoyancy", &D::buoyancy},           {"crossoverTemp", &D::crossover},   {"surfaceTension", &D::tension},
      {"hotWaxDrag", &D::hotDrag}, {"viscositySensitivity", &D::viscosity}, {"liquidDrag", &D::liquidDrag}, {"waxHeatDiffusion", &D::diffusion}, {"cohesion", &D::cohesion}};
  const auto it = all.find(name);
  return it == all.end() ? std::nullopt : std::optional(it->second);
}

}  // namespace

struct ScenePlayer::Line final : idl::IScenePlayer_Servant {
  Loop& loop;
  std::string parts;
  nprpc::Rpc* rpc = nullptr;
  std::unique_ptr<Outbox<idl::ScenePlayerViewport>> outbox;

  std::unique_ptr<View> view;
  std::unique_ptr<Simulation> world;
  std::map<std::string, SceneParameter> named;
  /// What can be set, as the scene and the program want it, in the scene's
  /// order. A lamp that flares is drawn as another one meanwhile, so what is
  /// in the world can differ.
  struct Thing {
    EntityId id;
    Item is;
  };
  std::vector<Thing> things;
  size_t camera = SIZE_MAX;

  uint32_t width = 0, height = 0, generation = 0, last = kBuffers - 1;
  std::set<uint32_t> free;
  bool paused = false, dirty = false;
  uint32_t fps = 60;
  float flare = 0;
  double owed = 0;

  Line(Loop& loop, std::string parts) : loop(loop), parts(std::move(parts)) {}
  ~Line() override {
    // No more is asked or answered, then the world before what draws it.
    outbox.reset();
    leave();
  }
  void leave() {
    std::string ignored;
    if (view) view->show(nullptr, {}, ignored);
    world.reset(), things.clear(), named.clear(), camera = SIZE_MAX;
  }

  template <class F>
  static void tried(F&& f) {
    try {
      f();
    } catch (const nprpc::Exception&) {
      throw;
    } catch (const std::exception& wrong) {
      throw idl::EngineFailure(wrong.what());
    }
  }

  // MARK: What the program asks

  void Start(nprpc::flat::Span<char> node, nprpc::flat::Span<uint64_t> modifiers, nprpc::flat::Span<char> path, nprpc::flat::Span<char> by, uint32_t w, uint32_t h) override {
    tried([&] { start(str(node), {modifiers.begin(), modifiers.end()}, str(path), str(by), w, h); });
  }
  void Resize(uint32_t w, uint32_t h) override {
    tried([&] { resize(w, h); });
  }
  void SetFloat(nprpc::flat::Span<char> name, float value) override { set(str(name), value); }
  void SetVec4(nprpc::flat::Span<char> name, float x, float y, float z, float w) override {
    const auto [thing, what] = target(str(name));
    if (!thing) return;
    Item to = thing->is;
    if (what == "color") to.surface.color = {x, y, z}, to.surface.opacity = w;
    else if (what == "position") to.pose.at = placed(to, {x, y, z});
    change(*thing, to);
  }
  void SetBool(nprpc::flat::Span<char> name, nprpc::flat::Boolean value) override {
    const auto [thing, what] = target(str(name));
    if (!thing || what != "transparent") return;
    Item to = thing->is;
    to.lens.clear = value.get();
    change(*thing, to);
  }
  void Trigger(nprpc::flat::Span<char> name) override {
    std::string what = str(name);
    std::ranges::transform(what, what.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (what == "flare" || what == "pulse" || what == "shake") flare = kFlare;
    // Shown anew it begins anew.
    std::string ignored;
    if (what == "reset" && view && world) view->show(nullptr, {}, ignored), view->show(world.get(), eye(), ignored);
    dirty = true;
  }
  void SetPaused(nprpc::flat::Boolean on) override { paused = on.get(), dirty = true; }
  void SetMaxFps(uint32_t most) override { fps = most ? std::min(most, 120u) : 60; }
  /// Somebody touches it.
  void Pointer(float, float, uint8_t kind) override {
    if (kind == 1) flare = std::max(flare, 0.9f);
  }

  // MARK: The scene

  void start(const std::string& node, const std::vector<uint64_t>& modifiers, const std::filesystem::path& path, const std::string& by, uint32_t w, uint32_t h) {
    std::string error;
    if (!view && !(view = View::open(node, modifiers, std::getenv("LAVA_FORGE_NO_RT") == nullptr, error))) throw std::runtime_error("Could not start the renderer: " + error);
    leave();
    std::vector<std::string> skipped;
    world = Simulation::open({.scene = path, .parts = parts}, view->compute(), skipped, error);
    if (!world) throw std::runtime_error("Could not load " + path.filename().string() + ": " + error);
    for (const std::string& what : skipped) std::fprintf(stderr, "LavaForgeEngine: %s: left out: %s\n", path.filename().c_str(), what.c_str());
    {
      std::ifstream in(path, std::ios::binary);
      const std::string text{std::istreambuf_iterator<char>(in), {}};
      SceneParameters is;
      constexpr glz::opts kLoose{.error_on_unknown_keys = false};
      if (!glz::read<kLoose>(is, text) && is.parameters)
        for (const SceneParameter& p : *is.parameters) named[p.name] = p;
    }
    for (const EntityId id : world->everything())
      if (const auto is = world->item(id)) things.push_back({id, *is});
    for (size_t i = 0; i < things.size(); ++i) {
      if (things[i].is.is != Item::Is::Camera) continue;
      if (camera == SIZE_MAX) camera = i;
      if (!by.empty() && things[i].is.name == by) {
        camera = i;
        break;
      }
    }
    if (!view->surround(world->surrounding(), error)) std::fprintf(stderr, "LavaForgeEngine: %s\n", error.c_str());
    if (!view->show(world.get(), eye(), error)) std::fprintf(stderr, "LavaForgeEngine: the ground cannot be drawn: %s\n", error.c_str());
    const Lens lens = camera < things.size() ? things[camera].is.lens : Lens{};
    resize(w ? w : lens.width, h ? h : lens.height);
    owed = kTickSeconds, dirty = true;
  }

  void resize(uint32_t w, uint32_t h) {
    if (!view) throw std::runtime_error("Resize before Start");
    w = std::clamp(w, 32u, 3840u), h = std::clamp(h, 32u, 2160u);
    if (w == width && h == height && generation) return;
    char why[512]{};
    std::vector<LFBufferInfo> buffers(kBuffers);
    if (lf_renderer_allocate_target(view->renderer(), 0, w, h, kBuffers, buffers.data(), why, sizeof why) != 0)
      throw std::runtime_error("Could not make frames of " + std::to_string(w) + " by " + std::to_string(h) + ": " + why);
    ++generation, width = w, height = h;
    free = {0, 1, 2}, last = kBuffers - 1, dirty = true;
    std::exception_ptr wrong;
    for (uint32_t slot = 0; slot < kBuffers; ++slot) {
      const LFBufferInfo& b = buffers[slot];
      const idl::ForgeBufferLayout layout{b.width, b.height, b.fourcc, b.modifier, b.offset, b.stride};
      try {
        if (!wrong) outbox->ask([&](idl::ScenePlayerViewport& to) { to.AttachBuffer(generation, slot, kBuffers, b.fd, layout); });
      } catch (...) {
        wrong = std::current_exception();
      }
      ::close(b.fd);
    }
    if (wrong) std::rethrow_exception(wrong);
  }

  // MARK: What can be set

  /// "Name.what", or for "fluid.what" the first lamp there is.
  std::pair<Thing*, std::string> target(const std::string& name) {
    const auto known = named.find(name);
    const std::string all = known == named.end() ? name : known->second.target;
    const size_t dot = all.find('.');
    if (dot == std::string::npos) return {};
    const std::string who = all.substr(0, dot);
    const auto it = std::ranges::find_if(things, [&](const Thing& t) { return who == "fluid" ? t.is.is == Item::Is::Wax : t.is.name == who; });
    if (it == things.end()) return {};
    return {&*it, who == "fluid" ? all : all.substr(dot + 1)};
  }

  /// From the space of what it hangs on, which is what a scene speaks of.
  const Item* over(const Item& is) const {
    const auto it = std::ranges::find(things, is.under, &Thing::id);
    return it == things.end() || !is.under ? nullptr : &it->is;
  }
  DVec3 placed(const Item& is, Vec3 local) const {
    const Item* on = over(is);
    return on ? on->pose.at + DVec3(on->pose.turn.turn({local.x * on->sides.x, local.y * on->sides.y, local.z * on->sides.z})) : DVec3(local);
  }

  void set(const std::string& name, float value) {
    const auto [thing, what] = target(name);
    if (!thing || !std::isfinite(value)) return;
    if (const auto known = named.find(name); known != named.end()) value = std::min(std::max(value, known->second.min.value_or(value)), known->second.max.value_or(value));
    Item to = thing->is;
    const Item* on = over(to);
    if (what.starts_with("fluid.")) {
      const std::string which = what.substr(6);
      if (to.is != Item::Is::Wax) return;
      if (which == "steps") to.wax.drive.steps = uint32_t(std::clamp(std::lround(value), 0l, 16l));
      else if (const auto field = driveOf(which)) to.wax.drive.**field = value;
    } else if (what == "emissive") {
      to.surface.emissive = std::max(value, 0.0f);
    } else if (what == "alpha") {
      to.surface.opacity = std::clamp(value, 0.0f, 1.0f);
    } else if (what == "fov" || what == "fovDegrees") {
      to.lens.fov = std::clamp(value, 10.0f, 120.0f);
    } else if (what == "scale") {
      to.sides = (on ? on->sides : Vec3{1, 1, 1}) * std::max(value, 0.001f);
    } else if (what == "rotY") {
      to.pose.turn = normalized((on ? on->pose.turn : Quat{}) * Camera::about({0, 1, 0}, value * std::numbers::pi_v<float> / 180));
    }
    change(*thing, to);
  }

  /// With all that hangs on it.
  void change(Thing& thing, const Item& to) {
    const Item was = thing.is;
    if (was == to) return;
    // Who it hangs on may have another id by the time it is its turn.
    std::vector<std::pair<Thing*, Item>> all{{&thing, to}};
    const bool moves = was.pose != to.pose || was.sides != to.sides;
    for (size_t i = 0; i < all.size(); ++i)
      for (Thing& t : things)
        if (t.is.under && t.is.under == all[i].first->id) all.push_back({&t, moves ? hung(t.is, was, to) : t.is});
    for (auto& [t, is] : all) {
      const EntityId old = t->id;
      const EntityId now = world->arrange(is, old);
      // There can be no such thing.
      if (!now) return;
      t->id = now, t->is = is;
      if (now == old) continue;
      for (Thing& other : things)
        if (other.is.under == old) other.is.under = now;
      for (auto& [other, wanted] : all)
        if (wanted.under == old) wanted.under = now;
    }
    dirty = true;
  }

  /// Brighter, redder and hotter for a moment.
  void flaring(float seconds) {
    if (flare <= 0) return;
    flare = std::max(flare - seconds, 0.0f);
    const float much = std::min(flare / kFlare, 1.0f);
    for (Thing& t : things) {
      if (t.is.is != Item::Is::Wax) continue;
      Item hot = t.is;
      Surface& s = hot.surface;
      s.color = {std::min(s.color.x + much * 0.25f, 1.0f), std::max(s.color.y - much * 0.18f, 0.0f), std::max(s.color.z - much * 0.1f, 0.0f)};
      s.emissive += much * 0.45f;
      hot.wax.drive.heater += much * (hot.wax.lamp ? 0.6f : 0.22f);
      if (!hot.wax.lamp) hot.wax.drive.buoyancy += much * 0.25f;
      if (const EntityId now = world->arrange(hot, t.id)) t.id = now;
    }
    dirty = true;
  }

  // MARK: Frames

  Camera eye() const {
    if (camera >= things.size()) return {};
    const Item& is = things[camera].is;
    return {.target = is.pose.at, .on = is.on, .turn = is.pose.turn, .distance = 0, .fovY = is.lens.fov * std::numbers::pi_v<float> / 180};
  }

  void frame(double seconds) {
    if (paused || !view || !world || !width) return;
    if (lf_renderer_poll_shaders(view->renderer()) > 0) dirty = true;
    flaring(float(seconds));
    owed = std::min(owed + seconds, 0.1);
    while (owed >= kTickSeconds) owed -= kTickSeconds, view->apply(world->step());
    // Nothing else moves by itself in here.
    if (!dirty && std::ranges::none_of(things, [](const Thing& t) { return t.is.is == Item::Is::Wax || t.is.density > 0; })) return;
    std::optional<uint32_t> slot;
    for (uint32_t i = 1; i <= kBuffers && !slot; ++i)
      if (free.contains((last + i) % kBuffers)) slot = (last + i) % kBuffers;
    if (!slot) return;
    View::Shot shot{.camera = eye(), .between = float(owed / kTickSeconds), .self = {}, .width = width, .height = height, .studio = false};
    // Without a camera there is nothing behind it either.
    shot.lens = camera < things.size() ? things[camera].is.lens : Lens{.fov = shot.camera.fovY * 180 / std::numbers::pi_v<float>, .far = 5000, .clear = true};
    const int fence = view->draw(0, *slot, shot);
    if (fence == -2) return;
    dirty = false, last = *slot, free.erase(*slot);
    outbox->send("Present", [generation = generation, slot = *slot, fence](idl::ScenePlayerViewport& to) {
      if (fence >= 0) to.Present(generation, slot, fence);
      else to.PresentFinished(generation, slot);
    }, [this, of = generation, slot = *slot, fence] {
      if (fence >= 0) ::close(fence);
      loop.post([this, of, slot] {
        if (of == generation) free.insert(slot);
      });
    });
  }
};

ScenePlayer::ScenePlayer(std::unique_ptr<Line> line) : line_(std::move(line)) {}
ScenePlayer::~ScenePlayer() = default;

std::unique_ptr<ScenePlayer> ScenePlayer::connect(Loop& loop, const std::string& parts, const std::string& viewport, std::string& error) {
  try {
    auto line = std::make_unique<Line>(loop, parts);
    const std::string self = connectTo<idl::ScenePlayerViewport>(loop, *line, viewport, line->rpc, line->outbox);
    line->outbox->send("Hello", [self](idl::ScenePlayerViewport& v) { v.Hello(self); });
    return std::unique_ptr<ScenePlayer>(new ScenePlayer(std::move(line)));
  } catch (const std::exception& wrong) {
    error = wrong.what();
    return nullptr;
  }
}

void ScenePlayer::run(const std::function<bool()>& going) {
  auto last = Clock::now(), next = last;
  std::vector<pollfd> others;
  while (going()) {
    // Paused it only waits to be asked, and looks whether all is over.
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now()).count();
    line_->loop.wait(others, line_->paused ? 1000 : int(std::max<long>(left, 0)));
    const auto now = Clock::now();
    if (now < next) continue;
    line_->frame(std::min(std::chrono::duration<double>(now - last).count(), 0.1));
    last = now;
    next = std::max(next + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / line_->fps)), now);
  }
}

}  // namespace forge
