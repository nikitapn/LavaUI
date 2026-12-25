#include "editor.hpp"

#include "desk.hpp"

#include <sys/resource.h>
#include <unistd.h>

#include <condition_variable>
#include <cstdio>
#include <deque>
#include <nprpc/nprpc.hpp>
#include <set>
#include <string_view>

#include "gen/forge.hpp"

namespace forge {

namespace idl = lava::forge;

namespace {

/// The calls to the app, in order, on a thread of their own: a frame is only
/// answered once the compositor has it, and the next one is drawn meanwhile.
class Outbox {
 public:
  using Call = std::function<void(idl::ForgeViewport&)>;
  explicit Outbox(nprpc::ObjectPtr<idl::ForgeViewport> to) : to_(std::move(to)), thread_([this] { run(); }) {}
  ~Outbox() {
    {
      std::lock_guard lock(mutex_);
      over_ = true;
    }
    came_.notify_one();
    thread_.join();
  }

  /// `then`, however it went.
  void send(const char* what, Call call, std::function<void()> then = {}) {
    {
      std::lock_guard lock(mutex_);
      calls_.push_back([this, what, call = std::move(call), then = std::move(then)] {
        try {
          call(*to_.get());
        } catch (const std::exception& wrong) {
          std::fprintf(stderr, "LavaForgeEngine: %s: %s\n", what, wrong.what());
        }
        if (then) then();
      });
    }
    came_.notify_one();
  }
  /// After all before it, and only then goes on. What it throws comes out.
  void ask(Call call) {
    std::promise<void> done;
    {
      std::lock_guard lock(mutex_);
      calls_.push_back([this, &call, &done] {
        try {
          call(*to_.get());
          done.set_value();
        } catch (...) {
          done.set_exception(std::current_exception());
        }
      });
    }
    came_.notify_one();
    done.get_future().get();
  }

 private:
  void run() {
    for (;;) {
      std::function<void()> next;
      {
        std::unique_lock lock(mutex_);
        came_.wait(lock, [this] { return over_ || !calls_.empty(); });
        if (over_) return;
        next = std::move(calls_.front());
        calls_.pop_front();
      }
      next();
    }
  }
  nprpc::ObjectPtr<idl::ForgeViewport> to_;
  std::mutex mutex_;
  std::condition_variable came_;
  std::deque<std::function<void()>> calls_;
  bool over_ = false;
  std::thread thread_;
};

std::string str(nprpc::flat::Span<char> s) { return {s.begin(), s.end()}; }
bool yes(nprpc::flat::Boolean b) { return b.get(); }

}  // namespace

// MARK: What the app asks

struct Editor::Line final : Display, idl::IForgeEngine_Servant {
  Loop& loop;
  Engine& engine;
  nprpc::Rpc* rpc = nullptr;
  std::unique_ptr<Outbox> outbox;
  bool rayTracing = std::getenv("LAVA_FORGE_NO_RT") == nullptr;
  double slowest = 0, passed = 0, cpuBefore = 0;
  bool told = false;
  /// By world: the app was told of water in it.
  std::vector<char> pools;
  int frames = 0;
  /// Said once each.
  std::set<std::string> missing;

  Line(Loop& loop, Engine& engine) : loop(loop), engine(engine) {}

  /// Runs what may fail, and hands the reason to the app.
  template <class F>
  static auto tried(F&& f) {
    try {
      return f();
    } catch (const nprpc::Exception&) {
      throw;
    } catch (const std::exception& wrong) {
      throw idl::EngineFailure(wrong.what());
    }
  }
  [[noreturn]] static void later(const char* what) { throw idl::EngineFailure(std::string(what) + " cannot be done in the C++ engine yet."); }
  void unable(const char* what) {
    if (missing.insert(what).second) notice(std::string(what) + " cannot be done in the C++ engine yet.");
  }

  void never(const char* why) {
    if (missing.insert(why).second) notice(why);
    sceneChanged();  // it shows what it asked for
  }

  // MARK: To the app

  void attach(uint32_t target, uint32_t generation, const std::vector<LFBufferInfo>& buffers) override {
    for (uint32_t slot = 0; slot < buffers.size(); ++slot) {
      const LFBufferInfo& b = buffers[slot];
      const idl::ForgeBufferLayout layout{b.width, b.height, b.fourcc, b.modifier, b.offset, b.stride};
      outbox->ask([&](idl::ForgeViewport& to) { to.AttachBuffer(target, generation, slot, uint32_t(buffers.size()), b.fd, layout, false); });
    }
  }
  void present(uint32_t target, uint32_t generation, uint32_t slot, int fence) override {
    outbox->send("Present", [=](idl::ForgeViewport& to) {
      if (fence >= 0) to.Present(target, generation, slot, fence);
      else to.PresentFinished(target, generation, slot);
    }, [this, target, generation, slot, fence] {
      if (fence >= 0) ::close(fence);
      loop.post([this, target, generation, slot] { engine.released(target, generation, slot); });
    });
  }
  void aimed(uint8_t at) override {
    outbox->send("WalkAim", [at](idl::ForgeViewport& to) { to.WalkAim(at); });
  }
  void designing(PartRef screen) override {
    outbox->send("OpenHmi", [id = std::to_string(screen.construct) + ":" + std::to_string(screen.part)](idl::ForgeViewport& to) { to.OpenHmi(id); });
  }
  void programming(PartRef controller) override {
    outbox->send("OpenPlc", [id = std::to_string(controller.construct) + ":" + std::to_string(controller.part)](idl::ForgeViewport& to) { to.OpenPlc(id); });
  }
  void flew(float speed, float height, const std::string& world) override {
    outbox->send("ShipStatus", [=](idl::ForgeViewport& to) { to.ShipStatus(speed, height, world); });
  }
  /// The numbers over the picture, some four times a second.
  void drew(double frame, double draw) override {
    slowest = std::max(slowest, frame), passed += frame, ++frames;
    if (passed < 250) return;
    idl::ForgePerfStats s{};
    s.frameMs = float(slowest), s.drawCpuMs = float(draw), s.fps = float(1000 * frames / passed), s.skyHour = float(engine.hour().value_or(-1));
    rusage used{};
    ::getrusage(RUSAGE_SELF, &used);
    const auto ms = [](const timeval& t) { return double(t.tv_sec) * 1e3 + double(t.tv_usec) / 1e3; };
    const double cpu = ms(used.ru_utime) + ms(used.ru_stime);
    s.cpuPercent = float(100 * (cpu - std::exchange(cpuBefore, cpu)) / passed);
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
      long all = 0, here = 0;
      if (std::fscanf(f, "%ld %ld", &all, &here) == 2) s.ramMb = float(double(here) * double(::sysconf(_SC_PAGESIZE)) / (1 << 20));
      std::fclose(f);
    }
    LFRendererStats r{};
    lf_renderer_stats(engine.view()->renderer(), &r);
    s.vramUsedMb = r.vram_used_mb, s.vramBudgetMb = r.vram_budget_mb, s.triangles = r.triangles, s.drawCalls = r.draw_calls;
    s.viewportW = r.width, s.viewportH = r.height, s.rayTracing = r.ray_tracing;
    if (Shown* w = engine.shown()) {
      // Of the world that is looked at: each has a flood of its own.
      const WaterReport water = w->water(engine.camera().on);
      s.waterActive = water.bricks > 0, s.waterSleeping = water.resting, s.waterTickMs = water.took * 1000, s.waterBudgetMs = 50;
      s.waterBricks = water.bricks, s.waterWetCells = water.wetCells, s.waterStoredM3 = float(water.stored), s.waterMaxSpeed = water.fastest;
      for (const EntityId id : w->machines()) {
        const auto thing = w->thing(id);
        const auto state = w->machine(id);
        if (std::get_if<TurbineSpec>(&*thing)) s.powerActive = true, s.powerMadeKw += state->watts / 1000, s.turbineFlow += state->flow;
        else if (std::get_if<LampSpec>(&*thing)) s.powerUsedKw += state->watts / 1000;
      }
      if (const Simulation* here = engine.world()) s.looseCount = here->work().loose, s.looseAwake = here->work().awake;
    }
    outbox->send("PerfStats", [s](idl::ForgeViewport& to) { to.PerfStats(s); });
    slowest = passed = 0, frames = 0;
    if (std::exchange(told, !told)) inspect();
  }
  /// Twice a second: what the worlds' panels show of water and ground.
  void inspect() {
    const size_t worlds = engine.shown() ? engine.shown()->worlds() : 0;
    pools.resize(std::max(pools.size(), worlds));
    for (size_t i = 0; i < pools.size(); ++i) {
      std::vector<idl::ForgeWaterIsland> all;
      if (i < worlds)
        for (const WaterBody& b : engine.shown()->waterBodies(WorldId(i)))
          all.push_back({float(b.at.x), float(b.at.y), float(b.at.z), b.radius, float(b.volume), b.tiles, b.awake, b.costly});
      // Once more when the last has gone.
      if (std::exchange(pools[i], char(!all.empty())) || !all.empty())
        outbox->send("WaterIslands", [node = int32_t(i), all = std::move(all)](idl::ForgeViewport& to) { to.WaterIslands(node, nprpc::flat::make_read_only_span(all)); });
      const LFCmsStats* s = i < worlds && engine.view() ? engine.view()->groundStats(WorldId(i)) : nullptr;
      if (!s) continue;
      idl::ForgeVoxelStats is{s->cells_per_side, s->cell_size, s->live_bricks, s->cached_bricks, s->remeshed_bricks, s->triangles, s->open_loops, s->edit_count,
                              s->last_remesh_ms, s->last_assemble_ms, s->last_gpu_ms, s->using_gpu != 0, {std::begin(s->reason_counts), std::end(s->reason_counts)}};
      outbox->send("VoxelStats", [node = int32_t(i), is = std::move(is)](idl::ForgeViewport& to) { to.VoxelStats(node, is); });
    }
  }
  void notice(const std::string& text) override {
    std::fprintf(stderr, "LavaForgeEngine: %s\n", text.c_str());
    outbox->send("Failed", [text](idl::ForgeViewport& to) { to.Failed(text); });
  }
  static idl::ForgeTransform transform(const Item& is) {
    const Vec3 s = is.is == Item::Is::Ship || is.is == Item::Is::Light || is.is == Item::Is::Camera ? Vec3{1, 1, 1} : is.sides;
    const Quat q = is.pose.turn;
    return {float(is.pose.at.x), float(is.pose.at.y), float(is.pose.at.z), q.x, q.y, q.z, q.w, s.x, s.y, s.z};
  }
  void moved(int node, const Item& to) override {
    outbox->send("TransformChanged", [node, t = transform(to)](idl::ForgeViewport& app) { app.TransformChanged(node, t); });
  }
  void playing(int node, const std::optional<LavaLamp::At>& at) override {
    outbox->send("ClipPlayback", [node, at](idl::ForgeViewport& app) { app.ClipPlayback(node, at ? at->clip : "", at ? at->time : -1); });
  }
  void sceneChanged() override {
    idl::ForgeScene s{};
    s.selected = s.selectedSpring = -1, s.previewCamera = engine.previewed();
    s.selectedTransform.rw = s.selectedTransform.sx = s.selectedTransform.sy = s.selectedTransform.sz = 1;
    s.selectedCamera = {50, 0.1f, 1000, 1280, 720, false};
    s.studioLight = engine.studio(), s.rayTracing = engine.view() ? engine.rayTracing() : rayTracing, s.waterAging = engine.ages(), s.gizmoMode = uint8_t(engine.arranger().handles());
    s.paused = engine.paused(), s.walking = engine.walking();
    if (engine.shown()) {
      for (const Arranger::Node& n : engine.arranger().nodes()) {
        idl::ForgeNode node;
        node.id = n.id, node.parent = n.parent, node.name = n.name, node.shape = !n.item ? 5 : n.item->is == Item::Is::Light ? 4 : n.item->is == Item::Is::Camera ? 3 : n.item->is == Item::Is::Wax ? 2 : n.item->is == Item::Is::Group ? 0 : 1;
        if (n.item) node.script = n.item->script.name;
        s.nodes.push_back(node);
      }
      Arranger& things = engine.arranger();
      s.selected = things.chosen();
      s.undoLabel = engine.builder().tool().active ? (engine.builder().undoes() ? "Building" : "") : things.undone();
      s.redoLabel = engine.builder().tool().active ? (engine.builder().redoes() ? "Building" : "") : things.redone();
      if (const auto is = things.item(s.selected)) {
        s.selectedTransform = transform(*is);
        const Surface& f = is->surface;
        const Light& l = is->light;
        s.selectedDensity = is->density, s.selectedScriptParameters = is->script.parameters;
        if (is->is == Item::Is::Wax) {
          const Wax::Drive& d = is->wax.drive;
          s.selectedModel = is->wax.lamp ? 2 : 1, s.selectedClips = is->wax.clips, s.selectedBulbIntensity = is->wax.bulb;
          s.selectedFluid = {d.steps, d.heater, d.cooling, d.room, d.buoyancy, d.crossover, d.tension, d.hotDrag, d.viscosity, d.liquidDrag, d.diffusion, d.cohesion};
        }
        s.selectedCamera = {is->lens.fov, is->lens.near, is->lens.far, is->lens.width, is->lens.height, is->lens.clear};
        s.selectedMaterial = {f.color.x, f.color.y, f.color.z, f.opacity, f.emissive, f.metallic, f.roughness};
        s.selectedLight = {uint32_t(l.kind), l.color.x, l.color.y, l.color.z, l.intensity, l.range, l.radius, l.inner, l.outer};
      }
      for (const auto& [node, why] : engine.scripts().problems()) {
        s.scriptProblems.push_back(why);
        if (node == s.selected) s.selectedScriptProblem = why;
      }
      const WorldId on = things.world();
      s.voxelGravity = engine.shown()->settings(on).gravity;
      if (const auto spec = engine.shown()->groundSpec(on)) {
        s.voxelSeed = spec->seed.value_or(engine.shown()->settings(on).airless ? 10 : 9), s.voxelExtent = spec->extent, s.voxelDepth = spec->depth;
        const auto sea = engine.shown()->sea(on);
        s.voxelHasSea = sea.has_value(), s.voxelSeaLevel = float(sea.value_or(0));
      }
      // As the sliders have it, while it is on its way.
      if (const auto& how = engine.toCome(); how && how->node && how->node == engine.shown()->settings(on).node) {
        s.voxelSeed = how->seed.value_or(s.voxelSeed), s.voxelExtent = how->extent.value_or(s.voxelExtent), s.voxelDepth = how->depth.value_or(s.voxelDepth);
        if (how->sea) s.voxelHasSea = how->sea->has_value(), s.voxelSeaLevel = float(how->sea->value_or(0));
      }
      // Of the one the camera is in: the brush is there.
      if (on == engine.camera().on) {
        for (const auto& spring : engine.brush().springs()) s.voxelSprings.push_back({float(spring.is.at.x), float(spring.is.at.y), float(spring.is.at.z), spring.is.flow});
        s.selectedSpring = engine.brush().chosen();
      }
    }
    if (engine.shown()) {
      if (const auto& sky = engine.shown()->sky()) {
        s.sky = {true, float(sky->dayLength / 60), float(sky->tilt * 180 / std::numbers::pi), float(sky->speed)};
        s.studioLight = false;
      }
    }
    outbox->send("SceneChanged", [s = std::move(s)](idl::ForgeViewport& to) { to.SceneChanged(s); });
  }

  // MARK: From the app, on the engine's thread

  std::string Start(nprpc::flat::Span<char> renderNode, nprpc::flat::Span<uint64_t> modifiers) override {
    return tried([&] {
      const std::string device = engine.start(str(renderNode), {modifiers.begin(), modifiers.end()}, rayTracing);
      sceneChanged();
      return device;
    });
  }
  void Resize(uint32_t width, uint32_t height) override {
    tried([&] { engine.resize(width, height); });
  }
  void LoadScene(nprpc::flat::Span<char> path) override {
    tried([&] {
      engine.openScene(str(path), [this](const std::string& error) {
        if (!error.empty()) return notice("The scene could not be opened: " + error);
        std::string left;
        for (const std::string& what : engine.skipped()) left += (left.empty() ? "" : ", ") + what;
        if (!left.empty()) notice("Not in the C++ engine yet: " + left);
      });
    });
  }
  void NewScene() override {
    tried([&] { engine.newScene(); });
  }
  /// The world as the scene has it.
  void ResetScene() override {
    const auto path = engine.path();
    if (path.empty() || !std::filesystem::is_regular_file(path)) return;
    try {
      engine.openScene(path, [this](const std::string& error) {
        if (!error.empty()) notice("The scene could not be opened: " + error);
      });
    } catch (const std::exception& wrong) {
      notice(wrong.what());
    }
  }
  void SetPaused(nprpc::flat::Boolean paused) override {
    tried([&] { engine.setPaused(yes(paused)); });
  }

  void Orbit(float dx, float dy) override { engine.orbit(dx, dy); }
  void Pan(float dx, float dy) override { engine.pan(dx, dy); }
  void Look(float dx, float dy) override { engine.look(dx, dy); }
  void Zoom(float notches) override { engine.zoom(notches); }
  void SetFlyKeys(uint16_t mask) override { engine.setKeys(mask); }
  void SetFlySpeed(float speed) override { engine.setFlySpeed(speed); }
  void SetWalking(nprpc::flat::Boolean active) override {
    tried([&] { engine.setWalking(yes(active)); });
  }
  void SetWalkPointer(nprpc::flat::Boolean held) override { engine.setAiming(yes(held)); }
  void WalkButton(uint8_t button, nprpc::flat::Boolean pressed) override { engine.button(button, yes(pressed)); }
  void FrameSelected() override {
    const double radius = engine.shown() ? engine.shown()->settings().planetRadius : 0;
    engine.lookAt({}, radius > 0 ? float(3.4 * radius) : 12);
  }
  void FocusPoint(float x, float y, float z, float radius) override { engine.lookAt({x, y, z}, std::max(4.0f, 2.5f * radius)); }
  void SetDebugView(uint8_t flags) override {
    if (engine.view()) lf_renderer_set_debug_view(engine.view()->renderer(), flags);
  }
  void Crash() override { std::abort(); }

  void Hover(float x, float y) override { engine.hover(x, y); }
  void PointerDown(float x, float y) override { engine.pointerDown(x, y); }
  void PointerMove(float x, float y, float, float) override { engine.pointerMove(x, y); }
  void PointerUp(float x, float y, float moved) override { engine.pointerUp(x, y, moved); }
  /// The step is in the low half of `snap`, and what walls are made of in the
  /// high one.
  void SetBuildTool(nprpc::flat::Boolean active, uint8_t mode, nprpc::flat::Span<char> part, uint8_t snap, uint8_t rot, uint8_t port) override {
    engine.builder().set({yes(active), Builder::Tool::Mode(std::min<uint8_t>(mode, 4)), str(part), snap & 15, uint8_t(snap >> 4), rot, port});
  }
  void Undo() override { engine.undo(); }
  void Redo() override { engine.redo(); }

  // Sent all the time, and nothing to say about.
  void Pick(float, float) override {}
  void SetStudioLight(nprpc::flat::Boolean on) override { engine.setStudio(yes(on)); }
  void SetWaterAging(nprpc::flat::Boolean on) override { engine.ageWater(yes(on)), sceneChanged(); }
  void AuditionClip(int32_t node, nprpc::flat::Span<char> clip, float time, uint8_t mode) override {
    engine.show(node, LavaLamp::Show(mode > 3 ? 0 : mode), str(clip), time);
  }

  void Select(int32_t node) override { engine.arranger().choose(node); }
  void SetGizmoMode(uint8_t mode) override { engine.arranger().set(Arranger::Handles(std::min<uint8_t>(mode, 2))), sceneChanged(); }
  /// By place, turn and sides; a ship keeps its size.
  void SetTransform(int32_t node, idl::flat::ForgeTransform_Direct t) override {
    auto is = engine.arranger().item(node);
    if (!is) return never("A world stays where it is: the sky moves it, and all else is in its place.");
    is->pose = {{t.px(), t.py(), t.pz()}, normalized(Quat{t.rx(), t.ry(), t.rz(), t.rw()})};
    if (is->is != Item::Is::Ship && is->is != Item::Is::Light && is->is != Item::Is::Camera) is->sides = {std::abs(t.sx()), std::abs(t.sy()), std::abs(t.sz())};
    engine.arranger().change(node, *is, "Change");
  }
  void SetLoose(int32_t node, float density) override {
    auto is = engine.arranger().item(node);
    if (!is) return;
    is->density = std::clamp(density, 0.0f, 30000.0f);
    if (!engine.arranger().change(node, *is, "Density of")) notice("That cannot be fixed where it is.");
  }
  int32_t AddNode(uint8_t kind, int32_t on) override {
    switch (kind) {
      case 0: return engine.arranger().add(Item::Is::Group, on);
      case 1: return engine.arranger().add(Item::Is::Box, on);
      case 2: return engine.arranger().add(Item::Is::Ball, on);
      case 3: return engine.arranger().add(Item::Is::Sheet, on);
      case 4: return engine.arranger().add(Item::Is::Wax, on);
      case 5: return engine.arranger().add(Item::Is::Camera, on);
      case 6: return engine.arranger().add(Item::Is::Light, on);
      case 8: return engine.arranger().add(Item::Is::Crate, on);
      case 10: return engine.arranger().add(Item::Is::Ship, on);
      // They come when the scene is open again, and are chosen then.
      case 7:
        if (engine.shown() && engine.shown()->groundSpec()) return notice("There is ground already. Each world of a scene has one."), -1;
        return tried([&] { engine.reworld({.name = "Voxel", .seed = 7, .extent = 32, .depth = 3}, "Add Voxel"); }), -1;
      case 9: return tried([&] { engine.reworld({.name = "Moon", .seed = 10, .extent = 2560, .depth = 10, .gravity = 1.62f}, "Add Moon"); }), -1;
      default: return unable("Adding one of these"), -1;
    }
  }
  void DeleteNode(int32_t node) override { engine.arranger().item(node) ? engine.arranger().remove(node) : change(node, {.gone = true}, "Delete"); }
  int32_t DuplicateNode(int32_t node) override {
    if (engine.arranger().item(node)) return engine.arranger().duplicate(node);
    const Shown* shown = engine.shown();
    if (!shown || node < 0 || size_t(node) >= shown->worlds()) return -1;
    if (!(shown->settings(WorldId(node)).planetRadius > 0)) return never("Only planets and moons can be there twice."), -1;
    // It comes when the scene is open again, and is chosen then.
    change(node, {.another = true}, "Duplicate");
    return -1;
  }
  void RenameNode(int32_t node, nprpc::flat::Span<char> name) override {
    if (auto is = engine.arranger().item(node)) is->name = str(name), engine.arranger().change(node, *is, "Rename");
    else change(node, {.name = str(name)}, "Rename");
  }
  void SetSculptBrush(nprpc::flat::Boolean active, uint8_t op, uint8_t shape, float radius, uint8_t material, float yaw, float pitch, float roll, uint8_t placement,
                      float distance, float offset) override {
    engine.brush().set({yes(active), Brush::Tool::Op(std::min<uint8_t>(op, 4)), Cut::Shape(std::min<uint8_t>(shape, 2)), radius, material, yaw, pitch, roll, placement == 1, distance, offset});
  }
  void LoadSculptStamp(nprpc::flat::Span<char> path, int32_t resolution) override {
    engine.brush().load(str(path), resolution, [this, path = str(path)](const std::string& error, float half) {
      outbox->send("SculptStampLoaded", [=](idl::ForgeViewport& to) { to.SculptStampLoaded(path, error, half); });
    });
  }
  void SculptUndo(int32_t) override { engine.brush().undo(); }
  void SetSpringFlow(float flow) override { engine.brush().setFlow(flow); }
  void SelectSpring(int32_t index) override { engine.brush().choose(index); }
  void FocusSpring(int32_t index) override { engine.brush().focus(index); }
  void RemoveSpring(int32_t index) override { engine.brush().remove(index); }

  // Of stages to come (docs/forge-cpp-rewrite.md).
  template <class F>
  void changeWax(int32_t node, const char* what, F&& f) {
    auto is = engine.arranger().item(node);
    if (!is || is->is != Item::Is::Wax) return;
    f(is->wax);
    engine.arranger().change(node, *is, what);
  }
  void SetFluidParams(int32_t node, idl::flat::ForgeFluidParams_Direct p) override {
    const auto one = [](float v) { return std::clamp(v, 0.0f, 1000.0f); };
    changeWax(node, "Heat of", [&](Wax& w) {
      w.drive = {one(p.heaterPower()), one(p.glassCooling()), one(p.roomTemp()), one(p.buoyancy()), one(p.crossoverTemp()), one(p.surfaceTension()), one(p.hotWaxDrag()),
                 one(p.viscositySensitivity()), one(p.liquidDrag()), one(p.waxHeatDiffusion()), one(p.cohesion()), std::clamp(p.steps(), 1u, 16u)};
    });
  }
  void SetBulbIntensity(int32_t node, float intensity) override {
    changeWax(node, "Bulb of", [&](Wax& w) { w.bulb = std::clamp(intensity, 0.0f, 1e4f); });
  }
  void SetVolumeModel(int32_t node, uint8_t model) override {
    changeWax(node, "Wax of", [&](Wax& w) { w.lamp = model == 2; });
  }
  void SetLampClips(int32_t node, nprpc::flat::Span<char> clips) override {
    std::string error;
    const std::string text = str(clips);
    if (!LampClip::read(text, error)) throw idl::EngineFailure(error);
    changeWax(node, "Clips of", [&](Wax& w) { w.clips = text == "[]" ? "" : text; });
  }
  void SetCameraConfig(int32_t node, idl::flat::ForgeCameraConfig_Direct c) override {
    auto is = engine.arranger().item(node);
    if (!is || is->is != Item::Is::Camera) return;
    const float near = std::max(c.near(), 0.01f);
    is->lens = {std::clamp(c.fovDegrees(), 10.0f, 140.0f), near, std::max(c.far(), near + 0.1f), std::clamp(c.width(), 64u, 3840u), std::clamp(c.height(), 64u, 2160u), yes(c.transparent())};
    engine.arranger().change(node, *is, "Camera Settings of");
  }
  void SetLightConfig(int32_t node, idl::flat::ForgeLightConfig_Direct l) override {
    auto is = engine.arranger().item(node);
    if (!is || is->is != Item::Is::Light) return;
    const float outer = std::clamp(l.outerAngleDegrees(), 1.0f, 89.0f);
    is->light = {Light::Kind(std::min<uint32_t>(l.kind(), 2)), {l.r(), l.g(), l.b()}, std::max(l.intensity(), 0.0f), std::max(l.range(), 0.0f),
                 std::max(l.radius(), 0.01f), std::clamp(l.innerAngleDegrees(), 1.0f, outer), outer};
    engine.arranger().change(node, *is, "Shine of");
  }
  void SetMaterial(int32_t node, idl::flat::ForgeMaterial_Direct m) override {
    auto is = engine.arranger().item(node);
    if (!is) return never("The ground has the colours of what it is made of.");
    Surface& s = is->surface;
    s.color = {m.r(), m.g(), m.b()}, s.opacity = std::clamp(m.a(), 0.0f, 1.0f), s.emissive = std::clamp(m.emissive(), 0.0f, 1.0f);
    s.metallic = std::clamp(m.metallic(), 0.0f, 1.0f), s.roughness = std::clamp(m.roughness(), 0.04f, 1.0f);
    engine.arranger().change(node, *is, "Material of");
  }
  void SaveScene(nprpc::flat::Span<char> path) override {
    tried([&] { engine.saveScene(str(path)); });
  }
  void SetPreviewCamera(int32_t node) override {
    tried([&] { engine.preview(node); });
  }
  idl::ForgeScripts LoadScripts(nprpc::flat::Span<char> path) override {
    return tried([&] {
      ScriptHost& scripts = engine.scripts();
      scripts.load(str(path));
      idl::ForgeScripts out;
      out.version = scripts.version(), out.names = scripts.names(), out.fields = scripts.fields();
      for (const auto& [node, why] : scripts.problems()) out.problems.push_back(why);
      return out;
    });
  }
  void SetScript(int32_t node, nprpc::flat::Span<char> name, nprpc::flat::Span<char> parameters) override {
    auto is = engine.arranger().item(node);
    if (!is) return never("Scripts move things, and not worlds.");
    is->script = {str(name), str(name).empty() ? "" : str(parameters)};
    engine.arranger().change(node, *is, "Script of");
  }
  idl::ForgeImport ImportModel(nprpc::flat::Span<char> path) override {
    return tried([&] {
      idl::ForgeImport out;
      out.root = engine.arranger().import(str(path), out.skipped);
      for (const Arranger::Node& n : engine.arranger().nodes()) out.meshes += n.id >= out.root && n.item && n.item->is == Item::Is::Model;
      return out;
    });
  }
  void SetEnvironment(nprpc::flat::Span<char> path) override {
    tried([&] { engine.surround(str(path)); });
  }
  void SetVoxelConfig(int32_t node, uint32_t seed, float extent, int32_t depth) override {
    const bool round = seed == 9 || seed == 10;
    if (!std::isfinite(extent)) return;
    change(node, {.seed = seed, .extent = std::clamp(extent, 2.0f, round ? 32768.0f : 1024.0f), .depth = std::clamp(depth, 1, round ? 14 : 6)}, "Shape of");
  }
  /// By what the eye sees, which is the only way there is here.
  void SetVoxelLod(int32_t node, int32_t level, nprpc::flat::Boolean, nprpc::flat::Boolean byEye, float pixels) override {
    if (level >= 0 || !yes(byEye)) return never("The ground is always as fine as the eye can see.");
    if (engine.view() && engine.shown() && node >= 0 && size_t(node) < engine.shown()->worlds() && std::isfinite(pixels)) engine.view()->coarse(WorldId(node), pixels);
  }
  /// Contours are what the CPU finds on its way, and here the GPU makes the
  /// ground.
  void SetVoxelDebug(int32_t node, nprpc::flat::Boolean bricks, nprpc::flat::Boolean octree, nprpc::flat::Boolean contours, nprpc::flat::Boolean water) override {
    if (yes(contours)) never("There are no contours to show: the GPU makes the ground.");
    if (engine.view() && node >= 0) engine.view()->mark(WorldId(node), {yes(bricks), yes(octree), yes(water)});
  }
  void SetVoxelMesher(int32_t, nprpc::flat::Boolean, nprpc::flat::Boolean) override { never("There is one mesher in this engine, on the GPU."); }
  void SetVoxelSeaLevel(int32_t node, nprpc::flat::Boolean enabled, float level) override {
    if (!std::isfinite(level)) return;
    change(node, {.sea = yes(enabled) ? std::optional(double(std::clamp(level, -32768.0f, 32768.0f))) : std::nullopt}, "Sea of");
  }
  void SetVoxelGravity(int32_t node, float gravity) override {
    if (std::isfinite(gravity)) engine.arranger().pull(node, std::clamp(gravity, 0.5f, 30.0f));
  }
  /// `node`: one of the worlds, as the app has them.
  void change(int32_t node, Reworld how, const std::string& what) {
    tried([&] {
      Shown* shown = engine.shown();
      if (!shown || node < 0 || size_t(node) >= shown->worlds()) return;
      how.node = shown->settings(WorldId(node)).node;
      if (!how.node) throw std::runtime_error("That is not a world of the scene.");
      engine.reworld(how, what + " " + shown->settings(WorldId(node)).name);
    });
    sceneChanged();
  }
  void SetSky(idl::flat::ForgeSky_Direct sky) override {
    tried([&] { engine.setSky(yes(sky.enabled()), {double(sky.dayMinutes()), double(sky.tiltDegrees()), double(sky.speed())}); });
  }
  void SetSkyHour(float hour) override {
    tried([&] { engine.setHour(double(hour)); });
  }
  void SetRayTracing(nprpc::flat::Boolean enabled) override {
    tried([&] { engine.setRayTracing(yes(enabled)); });
  }
  std::string PlcAction(nprpc::flat::Span<char> action, nprpc::flat::Span<char> controller, nprpc::flat::Span<char> source) override {
    return controllerDesk(engine, str(action), str(controller), str(source));
  }
  std::string HmiAction(nprpc::flat::Span<char> action, nprpc::flat::Span<char> panel, nprpc::flat::Span<char> layout) override {
    return screenDesk(engine, str(action), str(panel), str(layout));
  }
};

// MARK: Coming and going

Editor::Editor(std::unique_ptr<Line> line) : line_(std::move(line)) {}
nprpc::Rpc& Editor::rpc() { return *line_->rpc; }
Editor::~Editor() {
  line_->engine.setDisplay(nullptr);
  line_->outbox.reset();
}

std::unique_ptr<Editor> Editor::connect(Loop& loop, Engine& engine, const std::string& viewport, std::string& error) {
  try {
    auto line = std::make_unique<Line>(loop, engine);
    line->rpc = nprpc::RpcBuilder().set_log_level(nprpc::LogLevel::warn).build();
    line->rpc->start_thread_pool(2);
    nprpc::DispatchExecutor executor{};
    executor.ctx = &loop;
    executor.post = [](void* to, nprpc::DispatchExecutor::WorkFn work, void* arg) { static_cast<Loop*>(to)->post([work, arg] { work(arg); }); };
    executor.is_running_on = [](void* on) { return static_cast<Loop*>(on)->here(); };
    nprpc::Poa* poa = line->rpc->create_poa()
                          .with_max_objects(1)
                          .with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent)
                          .with_dispatch_executor(executor)
                          .build();
    const nprpc::ObjectId self = poa->activate_object(line.get(), nprpc::ObjectActivationFlags::shm);

    nprpc::Object* app = nprpc::Object::from_string(viewport);
    if (!app || !app->select_endpoint()) {
      error = "the app's viewport cannot be reached";
      return nullptr;
    }
    // Longer than a call takes: the first frame waits for the compositor.
    app->set_timeout(5000);
    nprpc::ObjectPtr<idl::ForgeViewport> to(nprpc::narrow<idl::ForgeViewport>(app));
    if (!to) {
      error = "that is no viewport of this version";
      return nullptr;
    }
    line->outbox = std::make_unique<Outbox>(std::move(to));
    engine.setDisplay(line.get());
    line->outbox->send("Hello", [reference = self.to_string()](idl::ForgeViewport& v) { v.Hello(reference); });
    return std::unique_ptr<Editor>(new Editor(std::move(line)));
  } catch (const std::exception& wrong) {
    error = wrong.what();
    return nullptr;
  }
}

}  // namespace forge
