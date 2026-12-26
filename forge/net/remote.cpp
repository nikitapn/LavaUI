#include "forge/net/remote.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <fstream>

#include "forge/net/host.hpp"
#include "forge/ship.hpp"
#include "forge/simulation/flying.hpp"
#include "forge/simulation/ground.hpp"
#include "forge/simulation/walking.hpp"
#include "forge/simulation/water.hpp"
#include "forge/water_look.hpp"

namespace forge::net {

namespace {
/// How long ago others are shown, ticks: two rounds of packets and some, so
/// that one that is lost is not seen.
constexpr double kBehind = 8;
/// Something that lay still goes on from there no longer ago than this.
constexpr double kRound = 6;
/// How many of one's inputs are to wait over there.
constexpr double kInTime = 2.5;
constexpr size_t kMostGuessed = 240;
/// So long without a word, ticks, and there is no server any more.
constexpr uint32_t kSilence = 10 * uint32_t(kTickRate);
constexpr const char* kNowhere = "The server speaks of a world that is not there.";

void put(float (&to)[3], Vec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
void put(double (&to)[3], DVec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
void put(float (&to)[4], Quat q) { to[0] = q.x, to[1] = q.y, to[2] = q.z, to[3] = q.w; }

DVec3 mix(DVec3 a, DVec3 b, float t) { return a + (b - a) * double(t); }
Vec3 mix(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }
Quat mix(Quat a, Quat b, float t) {
  const float near = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -t : t, far = 1 - t;
  return normalized(Quat{a.x * far + b.x * near, a.y * far + b.y * near, a.z * far + b.z * near, a.w * far + b.w * near});
}
LooseState mix(const LooseState& a, const LooseState& b, float t) {
  if (t >= 1) return b;
  if (a.on != b.on || a.aboard != b.aboard) return a;  // there is nothing between two worlds
  return {{mix(a.pose.at, b.pose.at, t), mix(a.pose.turn, b.pose.turn, t)}, mix(a.velocity, b.velocity, t), mix(a.spin, b.spin, t), a.asleep, a.on, a.aboard};
}
PlayerState mix(const PlayerState& a, const PlayerState& b, float t) {
  if (t >= 1) return b;
  if (a.on != b.on || a.aboard != b.aboard) return a;
  PlayerState s = a;
  s.at = mix(a.at, b.at, t), s.velocity = mix(a.velocity, b.velocity, t), s.pitch = a.pitch + (b.pitch - a.pitch) * t;
  s.up = b.up, s.heading = across(mix(a.heading, b.heading, t), b.up);
  return s;
}
}  // namespace

struct Remote::Copy {
  WorldId id = 0;
  WorldSettings* settings = nullptr;
  Vec3 up(DVec3 at) const { return settings->planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }

  LFPhysics* physics = lf_physics_create();
  std::unique_ptr<Ground> ground;
  std::unique_ptr<Water> water;
  bool wallsChanged = true;
  struct Solid {
    LFPhysicsMesh* mesh;
    uint64_t body;
  };
  std::map<EntityId, Solid> solids;
  struct Loose {
    uint64_t body = 0;
    float reach = 0;
    DVec3 at;
  };
  std::map<EntityId, Loose> loose;

  /// Dug, and to be done as soon as nothing reads the ground.
  std::vector<Cut> digs;
  /// The lakes do not know yet of what was dug.
  bool unfollowed = false;
  /// The water is to be looked at again on the new ground.
  bool look = false;
  /// Of the rivers, not shown yet.
  std::optional<Bytes> rivers;
  std::vector<Bytes> levels;
  /// Of when each tile of the water is that was heard of.
  std::map<uint64_t, Tick> tiles;

  Copy() = default;
  Copy(const Copy&) = delete;
  ~Copy() {
    water.reset();
    ground.reset();
    lf_physics_destroy(physics);
    for (const auto& [id, s] : solids) lf_physics_mesh_destroy(s.mesh);
  }
};

struct Remote::Me {
  Walking walk;
  WorldId on = 0;
  struct Step {
    uint32_t number;
    Input input;
    bool jump;
  };
  /// Not confirmed yet.
  std::deque<Step> steps;
  uint32_t number = 0;
  uint16_t keys = 0;
  std::optional<Wet> wet;
  /// What it was off by, m, which goes away by and by in what is seen.
  Vec3 offset{};
  EntityId holding;
  Quat turn;
  /// Held in a ship, and what one makes of its flight when one has the helm.
  EntityId aboard{};
  bool helm = false;
  Vec3 seat{};
  std::optional<Flight> flight{};
  DVec3 shipOffset{};
};

// MARK: What moves

template <class S>
void Remote::Track<S>::hear(Tick tick, const S& state, bool latestOnly) {
  if (!heard.empty()) {
    if (double(tick) <= heard.back().tick) return;  // older than what is known
    // Local prediction replays inputs and never interpolates old snapshots.
    if (latestOnly) {
      heard.back() = {double(tick), state};
      return;
    }
    // It was still until about now.
    if (double(tick) - heard.back().tick > kRound) heard.push_back({double(tick) - kRound, S(heard.back().state)});
  }
  heard.push_back({double(tick), state});
}

/// Between the two states round a moment. True when it is not as it was.
template <class S>
bool Remote::Track<S>::show(double tick, S& out) {
  if (heard.empty()) return false;
  while (heard.size() > 1 && heard[1].tick <= tick) heard.pop_front();
  S now = heard.front().state;
  if (heard.size() > 1 && tick > heard[0].tick)
    now = mix(heard[0].state, heard[1].state, float((tick - heard[0].tick) / (heard[1].tick - heard[0].tick)));
  if (told && now == shown) return false;
  out = shown = now, told = true;
  return true;
}

// MARK: Coming in

Remote::Remote(std::unique_ptr<Link> link, std::string name, std::vector<std::filesystem::path> content, std::shared_ptr<Compute> compute,
               Bytes key)
    : link_(std::move(link)), content_(std::move(content)), compute_(std::move(compute)) {
  static std::atomic<int> count = 0;
  scratch_ = std::filesystem::temp_directory_path() / ("forge-joined-" + std::to_string(getpid()) + "-" + std::to_string(++count) + ".cms");
  link_->sure(written(ToServer(Hello{kVersion, std::move(name), std::move(key)})));
}

Remote::~Remote() {
  if (loading_.valid()) loading_.wait();
  copies_.clear();
  std::error_code ignored;
  std::filesystem::remove(scratch_, ignored);
}

void Remote::fail(std::string why) {
  if (stage_ == Stage::Over) return;
  stage_ = Stage::Over;
  failure_ = std::move(why);
}

void Remote::begin(const Welcome& w) {
  if (stage_ != Stage::Greeting) return fail("The server said hello twice.");
  if (w.worlds.empty() || w.worlds.size() > kMostWorlds) return fail("The server has no world, or too many.");
  if (w.sky && !w.sky->problem().empty()) return fail("The sky there makes no sense.");
  // What it counts in must not come to less than any of it.
  constexpr uint64_t kMost = uint64_t(1) << 40;
  for (const Place& p : w.worlds) {
    if (p.cuts > kMost || p.levels > kMost) return fail("The server's world is too large.");
    said_ += p.cuts + p.levels;
  }
  places_ = w.worlds;
  for (Place& p : places_) {
    Copy& copy = *copies_.emplace_back(std::make_unique<Copy>());
    copy.id = WorldId(copies_.size() - 1), copy.settings = &p.settings;
  }
  sky_ = w.sky, list_ = w.parts;
  seat();
  now_ = double(w.tick);
  stage_ = Stage::Loading;
  if (!said_) load();
}

void Remote::seat() {
  std::vector<WorldSettings*> all;
  for (Place& p : places_) all.push_back(&p.settings);
  forge::seat(sky_, all);
}

Remote::Copy* Remote::there(WorldId on) const { return stage_ == Stage::Playing && on < copies_.size() ? copies_[on].get() : nullptr; }

/// The same file in one of the folders, or in the `Assets` of one.
std::filesystem::path Remote::here(const Content& c) const {
  const auto name = std::filesystem::path(c.name).filename();
  if (name.empty() || name == "." || name == "..") return {};
  for (const auto& folder : content_)
    for (const auto& file : {folder / name, folder / "Assets" / name}) {
      std::error_code none;
      if (std::filesystem::file_size(file, none) != c.bytes || none) continue;
      if (const auto known = contentOf(file); known && known->hash == c.hash) return file;
    }
  return {};
}

void Remote::load() {
  const bool any = std::ranges::any_of(places_, &Place::ground);
  loading_ = std::async(any || list_ ? std::launch::async : std::launch::deferred, [this, places = places_, parts = std::move(parts_)]() -> std::string {
    // Whatever path it is called by over there, only its name counts here.
    const auto find = [&](const Content& c) { return here(c); };
    if (list_) {
      const auto file = find(*list_);
      if (file.empty()) return "What can be built there is in another " + list_->name + " than the one here.";
      std::string error;
      if (!(known_ = readParts(file, error))) return error;
    }
    std::span<const uint8_t> left = parts;
    const auto cut = [&left](uint64_t n) {
      const auto first = left.first(size_t(n));
      left = left.subspan(size_t(n));
      return first;
    };
    for (size_t i = 0; i < places.size(); ++i) {
      const Place& w = places[i];
      const auto cuts = cut(w.cuts), levels = cut(w.levels);
      if (!w.ground) continue;
      GroundSpec spec{.recipe = {}, .planet = {}, .extent = w.extent, .depth = w.depth, .seed = w.seed};
      if (w.recipe && (spec.recipe = find(*w.recipe)).empty()) return "The world is made of " + w.recipe->name + ", which is not here.";
      if (w.planet && (spec.planet = find(*w.planet)).empty()) return "The world is made of " + w.planet->name + ", which is not here.";
      if (!cuts.empty()) {
        std::ofstream out(scratch_, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(cuts.data()), std::streamsize(cuts.size()));
        if (!out.flush()) return "What was dug there could not be written to " + scratch_.string();
      }
      std::string error;
      Copy& copy = *copies_[i];
      copy.ground = Ground::make(spec, cuts.empty() ? std::string() : scratch_.string(), copy.physics, error);
      WaterSettings water;
      water.spacing = w.spacing.value_or(1), water.sea = w.sea, water.late = lateWater, water.giveUpSeconds = 30;
      if (copy.ground && w.spacing) copy.water = Water::copy(*copy.ground, compute_, water, levels, error);
      if (!error.empty()) return error;
    }
    return {};
  });
}

/// It is there, and so is all that was said of the world.
void Remote::loaded() {
  if (std::string error = loading_.get(); !error.empty()) return fail(std::move(error));
  stage_ = Stage::Playing;
  for (const auto& [id, thing] : things_) embody(id);
  link_->sure(written(ToServer(Ready{})));
}

// MARK: What is there

/// Makes solid what one can walk into.
void Remote::embody(EntityId id) {
  if (stage_ != Stage::Playing) return;
  const auto found = things_.find(id);
  if (found == things_.end()) return;
  Copy& copy = in(found->second.on);
  const Thing& thing = found->second.thing;
  const auto fix = [&](LFPhysicsMesh* mesh, const Pose& pose) {
    if (!mesh) return;
    double at[3];
    float turn[4];
    put(at, pose.at), put(turn, pose.turn);
    copy.solids[id] = {mesh, lf_physics_add(copy.physics, mesh, at, turn)};
  };
  if (const auto* mesh = std::get_if<MeshSpec>(&thing)) {
    const bool good = !mesh->vertices.empty() && std::ranges::all_of(mesh->indices, [&](uint32_t i) { return i < mesh->vertices.size(); });
    if (good) fix(lf_physics_mesh_create(&mesh->vertices[0].x, sizeof(PackedVec3), uint32_t(mesh->vertices.size()), mesh->indices.data(),
                                         uint32_t(mesh->indices.size())), mesh->pose);
  } else if (const auto* built = std::get_if<BlocksSpec>(&thing)) {
    copy.wallsChanged = true;
    fix(meshOf(built->blocks), built->pose);
  } else if (const auto* t = std::get_if<TurbineSpec>(&thing)) {
    copy.wallsChanged = true;
    const BlocksSpec::Block wall{{0, t->size.y / 2 - 1, 0}, t->size * 0.5f, true};
    fix(meshOf({&wall, 1}), t->pose);
  } else if (const auto* pieces = std::get_if<PiecesSpec>(&thing)) {
    if (known_) copy.wallsChanged = true, fix(meshOf(blocksOf(*pieces, *known_)), pieces->grid.pose);
  } else if (const auto* gate = std::get_if<GateSpec>(&thing)) {
    copy.wallsChanged = true;
    const BlocksSpec::Block panel{{}, gate->half, true};
    fix(meshOf({&panel, 1}), panelAt(*gate, machine(id).value_or(MachineState{}).open));
  } else if (std::holds_alternative<LooseSpec>(thing) || std::holds_alternative<ShipSpec>(thing)) {
    if (const auto now = heard(id)) place(id, *now);
  }
}

void Remote::moveGate(EntityId id) {
  const auto found = things_.find(id);
  const auto* gate = stage_ == Stage::Playing && found != things_.end() ? std::get_if<GateSpec>(&found->second.thing) : nullptr;
  if (!gate) return;
  Copy& copy = in(found->second.on);
  const auto solid = copy.solids.find(id);
  if (solid == copy.solids.end()) return;
  const Pose now = panelAt(*gate, machines_.at(id).second.open);
  double at[3];
  float turn[4];
  put(at, now.at), put(turn, now.turn);
  lf_physics_move(copy.physics, solid->second.body, at, turn);
  copy.wallsChanged = true;
}

/// A loose thing stands where it was last heard of, for one to walk into.
void Remote::place(EntityId id, const LooseState& state) {
  const auto found = things_.find(id);
  if (stage_ != Stage::Playing || found == things_.end()) return;
  const auto* spec = std::get_if<LooseSpec>(&found->second.thing);
  const auto* ship = std::get_if<ShipSpec>(&found->second.thing);
  if (!ship && (!spec || spec->hull.empty())) return;
  Copy& copy = in(state.on);
  for (auto& other : copies_)
    if (const auto it = other->loose.find(id); other.get() != &copy && it != other->loose.end()) {
      if (it->second.body) lf_physics_remove(other->physics, it->second.body);
      other->loose.erase(it);
    }
  auto& l = copy.loose[id];
  l.at = state.pose.at;
  // What is carried or aboard is in nobody's way, nor is the ship one flies in
  // its own.
  const bool held = state.aboard || (me_ && me_->flight && me_->aboard == id) || std::ranges::any_of(players_, [&](const auto& p) { return !p.second.heard.empty() && p.second.heard.back().state.holding == id; });
  double at[3];
  float turn[4], v[3];
  put(at, state.pose.at), put(turn, state.pose.turn);
  if (held) {
    if (l.body) lf_physics_remove(copy.physics, std::exchange(l.body, 0));
    return;
  }
  if (!l.body) {
    const uint32_t count = ship ? 0 : uint32_t(spec->hull.size());
    l.body = ship ? addShip(copy.physics, state, ship->density, true)
                  : lf_loose_add(copy.physics, &spec->hull[0].x, &count, 1, spec->density, spec->friction, at, turn, 1);
    LFLoose made;
    if (l.body && lf_loose_get(copy.physics, l.body, &made)) l.reach = made.reach;
    if (l.body) lf_loose_set_tag(copy.physics, l.body, uint64_t(id.index) << 32 | id.generation);
  } else {
    lf_loose_place(copy.physics, l.body, at, turn);
  }
  if (!l.body) return;
  put(v, state.velocity), lf_loose_set_velocity(copy.physics, l.body, v);
  put(v, state.spin), lf_loose_set_spin(copy.physics, l.body, v);
}

void Remote::add(const Added& added) {
  for (const auto& one : added.things) {
    if (one.on >= copies_.size() || (one.loose && one.loose->on >= copies_.size()) || (one.player && one.player->on >= copies_.size()))
      return fail(kNowhere);
    auto guise = one.guise;
    if (guise && one.model) {
      // Looked for once, whether it is here or not.
      const auto [it, fresh] = models_.try_emplace(one.model->hash);
      if (fresh) it->second = here(*one.model).string();
      guise->model = it->second, guise->mesh = one.mesh;
    }
    if (!things_.emplace(one.id, Known{one.thing, one.on, one.part, std::move(guise)}).second) continue;
    next_.added.push_back(one.id);
    if (one.part.construct) named_[one.part] = one.id;
    if (one.loose) {
      loose_[one.id].hear(added.tick, *one.loose);
      moving_.insert(one.id);
    }
    if (one.player) players_[one.id].hear(added.tick, *one.player);
    if (one.machine) machines_[one.id] = {added.tick, *one.machine};
    if (one.screen) screens_[one.id] = {added.tick, *one.screen};
    if (one.ship) ships_[one.id] = {added.tick, *one.ship};
    embody(one.id);
  }
}

void Remote::take(EntityId id) {
  const auto known = things_.find(id);
  if (known == things_.end()) return;
  if (const auto it = named_.find(known->second.part); it != named_.end() && it->second == id) named_.erase(it);
  things_.erase(known);
  moving_.erase(id), loose_.erase(id), players_.erase(id), machines_.erase(id), ships_.erase(id), programs_.erase(id), screens_.erase(id);
  for (auto& copy : copies_) {
    if (const auto it = copy->solids.find(id); it != copy->solids.end()) {
      lf_physics_remove(copy->physics, it->second.body);
      lf_physics_mesh_destroy(it->second.mesh);
      copy->solids.erase(it);
      copy->wallsChanged = true;
    }
    if (const auto it = copy->loose.find(id); it != copy->loose.end()) {
      if (it->second.body) lf_physics_remove(copy->physics, it->second.body);
      copy->loose.erase(it);
    }
  }
  if (id == you_) return fail("You were taken out of the world.");
  std::erase(next_.added, id);
  next_.removed.push_back(id);
}

// MARK: What is said

void Remote::sure(const Bytes& bytes) {
  got_ += bytes.size(), report_.received += bytes.size(), quiet_ = 0;
  auto message = net::read<ToClient>(bytes);
  if (!message) return fail("The server said something that makes no sense.");
  if (const auto* m = std::get_if<Refused>(&*message)) return fail(m->why);
  if (const auto* m = std::get_if<Welcome>(&*message)) return begin(*m);
  if (stage_ == Stage::Greeting) return fail("The server did not say what world it is.");
  if (const auto* m = std::get_if<Part>(&*message)) {
    if (loading_.valid() || stage_ != Stage::Loading) return fail("The server sent more than it said.");
    parts_.insert(parts_.end(), m->bytes.begin(), m->bytes.end());
    if (parts_.size() > said_) return fail("The server sent more than it said.");
    if (parts_.size() == said_) load();
  } else if (const auto* m = std::get_if<Added>(&*message)) {
    add(*m);
  } else if (std::get_if<Whole>(&*message)) {
    whole_ = true;
  } else if (const auto* m = std::get_if<Removed>(&*message)) {
    for (const EntityId id : m->ids) take(id);
  } else if (const auto* m = std::get_if<Cuts>(&*message)) {
    for (const Cut& c : m->cuts) {
      if (c.on >= copies_.size()) return fail(kNowhere);
      in(c.on).digs.push_back(c);
    }
  } else if (auto* found = std::get_if<Veins>(&*message)) {
    if (found->on >= copies_.size()) return fail(kNowhere);
    veins_.resize(copies_.size());
    for (const Vein& v : found->veins) {
      // Never so many that drawing them would take for ever.
      if (veins_[found->on].size() >= 4096) break;
      veins_[found->on].push_back(v), next_.veins.push_back({found->on, v});
    }
  } else if (auto* maps = std::get_if<Sheets>(&*message)) {
    if (maps->on >= copies_.size()) return fail(kNowhere);
    sheets_.resize(copies_.size());
    for (MapSheet& s : maps->sheets) {
      std::erase_if(sheets_[maps->on], [&](const MapSheet& was) { return was.id == s.id; });
      next_.sheets.push_back({maps->on, s.id, std::nullopt});
      sheets_[maps->on].push_back(std::move(s));
    }
  } else if (auto* mark = std::get_if<Marked>(&*message)) {
    if (mark->on >= copies_.size()) return fail(kNowhere);
    sheets_.resize(copies_.size());
    for (MapSheet& s : sheets_[mark->on]) {
      // A sheet that came whole may have had it already.
      const bool had = s.id == mark->sheet && std::visit([&](const auto& e) { return !std::is_same_v<std::decay_t<decltype(e)>, MapErase> && e.id < s.next; }, mark->edit);
      if (s.id == mark->sheet && !had && s.apply(mark->edit)) next_.sheets.push_back({mark->on, s.id, std::move(mark->edit)});
    }
  } else if (auto* tuned = std::get_if<Tuned>(&*message)) {
    stations_ = std::move(tuned->stations);
  } else if (auto* now = std::get_if<Fires>(&*message)) {
    if (now->on >= copies_.size()) return fail(kNowhere);
    fires_.resize(copies_.size());
    fires_[now->on] = std::move(now->fires), next_.fires.push_back(now->on);
  } else if (auto* change = std::get_if<Levels>(&*message)) {
    if (change->on >= copies_.size()) return fail(kNowhere);
    in(change->on).levels.push_back(std::move(change->change));
  } else if (auto* heavens = std::get_if<Heavens>(&*message)) {
    if (heavens->sky && !heavens->sky->problem().empty()) return fail("The sky there makes no sense.");
    sky_ = std::move(heavens->sky), next_.sky = true;
    seat();
  } else if (auto* rivers = std::get_if<Rivers>(&*message)) {
    if (rivers->on >= copies_.size()) return fail(kNowhere);
    in(rivers->on).rivers = std::move(rivers->changes);
  } else if (auto* shows = std::get_if<Shows>(&*message)) {
    if (things_.contains(shows->machine)) programs_[shows->machine] = std::move(shows->program);
  } else if (auto* screen = std::get_if<Screens>(&*message)) {
    if (things_.contains(screen->machine)) screens_[screen->machine].is.layout = std::move(screen->layout), next_.screens.push_back(screen->machine);
  } else if (auto* m = std::get_if<LongReadings>(&*message)) {
    if (!things_.contains(m->machine)) return;
    Screen& screen = screens_[m->machine];
    if (screen.at >= m->tick) return;
    screen.at = m->tick, screen.is.readings = std::move(m->readings);
    next_.readings.push_back(m->machine);
  } else if (const auto* m = std::get_if<You>(&*message)) {
    you_ = m->player;
    me_ = std::make_unique<Me>();
  } else if (const auto* m = std::get_if<Answer>(&*message)) {
    next_.results.push_back({you_, m->id, m->outcome, m->tick, m->part});
  }
}

void Remote::fresh(const Bytes& bytes) {
  report_.received += bytes.size();
  Reader r(bytes);
  Fresh head;
  io(r, head);
  if (!r.good || !seen_.take(head.sequence)) return;
  ++report_.packets, quiet_ = 0;
  newest_ = std::max(newest_, head.tick);
  // Late ones do not turn it back, and it does not jump for one that is early.
  const double off = double(head.tick) - now_;
  if (std::abs(off) > 60) now_ = double(head.tick);
  else now_ += off * (off > 0 ? 0.2 : 0.02);

  while (r.good && r.left()) {
    Kind kind{};
    EntityId id;
    io(r, kind), io(r, id);
    if (kind == Kind::Loose) {
      LooseState s;
      io(r, s);
      const auto it = loose_.find(id);
      if (!r.good || s.on >= copies_.size() || it == loose_.end()) continue;
      const double before = it->second.heard.empty() ? 0 : it->second.heard.back().tick;
      it->second.hear(head.tick, s);
      if (double(head.tick) > before) {
        moving_.insert(id);
        place(id, s);
      }
    } else if (kind == Kind::Player) {
      PlayerState s;
      io(r, s);
      const auto it = players_.find(id);
      if (!r.good || s.on >= copies_.size() || it == players_.end()) continue;
      const EntityId held = it->second.heard.empty() ? EntityId{} : it->second.heard.back().state.holding;
      it->second.hear(head.tick, s, id == you_);
      // Taken up it is no longer in the way, and put down it is again.
      if (held != it->second.heard.back().state.holding)
        for (const EntityId thing : {held, it->second.heard.back().state.holding})
          if (const auto now = heard(thing)) place(thing, *now);
    } else if (kind == Kind::Machine) {
      MachineState s;
      io(r, s);
      const auto it = machines_.find(id);
      if (!r.good || it == machines_.end() || it->second.first >= head.tick) continue;
      it->second = {head.tick, s};
      next_.machines.push_back({id, s});
      moveGate(id);
    } else if (kind == Kind::Screen) {
      std::vector<Reading> readings;
      io(r, readings);
      // They may be here before what they are the readings of.
      if (!r.good || !machines_.contains(id)) continue;
      Screen& screen = screens_[id];
      if (screen.at >= head.tick) continue;
      screen.at = head.tick, screen.is.readings = std::move(readings);
      next_.readings.push_back(id);
    } else if (kind == Kind::Ship) {
      ShipState s;
      io(r, s);
      const auto it = ships_.find(id);
      if (!r.good || it == ships_.end() || it->second.first >= head.tick) continue;
      it->second = {head.tick, s};
      next_.ships.push_back({id, s});
    } else if (kind == Kind::Water) {
      WorldId on = 0;
      Bytes water;
      io(r, on), io(r, water);
      Copy* copy = there(on);
      if (!r.good || !copy || !copy->water) continue;
      const uint64_t name = uint64_t(id.index) << 32 | id.generation;
      Tick& of = copy->tiles[name];
      if (of < head.tick && copy->water->put(name, water)) of = head.tick;
    } else {
      return;
    }
  }
  if (head.gait && head.gait->on < copies_.size() && (!head.flight || head.flight->body.on == head.gait->on) && head.tick > corrected_ && me_) correct(head);
}

// MARK: Oneself

void Remote::walk(const Input& input) {
  Me& me = *me_;
  const bool jump = (input.keys & kUp) && !(me.keys & kUp);
  me.keys = input.keys;
  me.steps.push_back({++me.number, input, jump});
  if (me.steps.size() > kMostGuessed) me.steps.pop_front();
  if (!corrected_) return;
  if (me.flight) steer(input);
  if (me.aboard) return;
  const Copy& copy = in(me.on);
  stepWalker(copy.physics, me.walk, copy.up(me.walk.at()), input, jump, copy.settings->gravity, me.wet, true);
}

void Remote::steer(const Input& input) {
  Flight& f = *me_->flight;
  const Copy& copy = in(f.body.on);
  const Skies skies{copy.physics, 0, copy.ground.get(), copy.settings->planetRadius, places_[f.body.on].sea};
  fly(f, Helming{input.keys, input.yaw, input.nod}, skies, false);
  if (!f.engines) return;
  glide(f);
  // It stands on something, which the solver would find.
  const Vec3 up = skies.up(f.body.pose.at);
  if (const float climb = dot(f.body.velocity, up); f.height < 0.03 && climb < 0) {
    f.body.pose.at = f.body.pose.at - DVec3(up * (climb * kTickSeconds));
    f.body.velocity = f.body.velocity - up * climb;
  }
}

/// Goes back to where the world has one, and from there through everything it
/// has not seen yet.
void Remote::correct(const Fresh& head) {
  Me& me = *me_;
  const Gait& g = *head.gait;
  const EntityId was = me.aboard, flew = me.flight ? was : EntityId{};
  const auto guess = me.flight;
  me.aboard = g.aboard, me.helm = g.helm, me.seat = g.seat;
  me.flight = head.flight && head.flight->engines && g.helm ? head.flight : std::nullopt;
  const DVec3 guessed = me.walk.at();
  // What was guessed in another world was guessed of something else.
  const bool first = corrected_ == 0 || me.on != g.on || was != me.aboard;
  me.on = g.on;
  Copy& copy = in(g.on);
  corrected_ = head.tick;
  LFWalker& b = me.walk.body;
  put(b.position, g.at), put(b.velocity, g.velocity), put(b.carried, g.carried);
  b.spring = g.spring, b.climb = g.climb, b.on_ground = g.onGround, b.swimming = g.swimming;
  b.standing = 0;
  if (const auto it = copy.loose.find(g.standing); g.standing && it != copy.loose.end()) b.standing = it->second.body;
  me.wet = g.wet ? std::optional(Wet{g.over, g.flow}) : std::nullopt;
  std::erase_if(me.steps, [&](const Me::Step& s) { return int32_t(s.number - head.input) <= 0; });
  const EntityId flies = me.flight ? me.aboard : EntityId{};
  if (flies != flew)
    for (const EntityId ship : {flew, flies})
      if (const auto now = heard(ship)) place(ship, *now);
  if (me.aboard) {
    if (me.flight) {
      const LooseState seen = loose(me.aboard).value_or(me.flight->body);
      if (copy.ground && needsGround(*me.flight)) {
        const Ground::Anchor here{me.flight->body.pose.at, double(shipBody().reach) + 2, 8};
        copy.ground->surround({&here, 1}, ticks_);
      }
      for (const Me::Step& s : me.steps) steer(s.input);
      // From what one saw of it, when one did not guess before.
      const bool known = guess && !first;
      const DVec3 from = known ? guess->body.pose.at : seen.pose.at - me.shipOffset;
      const DVec3 off = seen.on == me.flight->body.on ? from - me.flight->body.pose.at : DVec3{};
      me.shipOffset += off;
      if (length(me.shipOffset) > 3) me.shipOffset = {};
      if (known) {
        report_.off = length(off), report_.worst = std::max(report_.worst, length(off));
        report_.corrections += length(off) > 0.01;
      }
    }
    waiting_ += 0.1 * (double(head.waiting) - waiting_);
    report_.waiting = head.waiting, me.offset = {};
    return;
  }
  if (copy.ground) {
    const Ground::Anchor here{g.at + DVec3(copy.up(g.at) * 0.9f), 3, 8};
    copy.ground->surround({&here, 1}, ticks_);
  }
  for (const Me::Step& s : me.steps) stepWalker(copy.physics, me.walk, copy.up(me.walk.at()), s.input, s.jump, copy.settings->gravity, me.wet, true);

  waiting_ += 0.1 * (double(head.waiting) - waiting_);
  report_.waiting = head.waiting;
  if (first) {
    me.offset = {};
    return;
  }
  const Vec3 off(guessed - me.walk.at());
  report_.off = length(off), report_.worst = std::max(report_.worst, double(length(off)));
  report_.corrections += length(off) > 0.01f;
  me.offset = me.offset + off;
  if (length(me.offset) > 3) me.offset = {};  // too far to pretend
}

uint32_t Remote::ask(const Action& action) {
  link_->sure(written(ToServer(Ask{++asked_, action})));
  return asked_;
}

// MARK: A step

const Changes& Remote::step(const Input& input) {
  ++ticks_;
  while (stage_ != Stage::Over) {
    const auto message = link_->nextSure();
    if (!message) break;
    sure(*message);
  }
  if (stage_ == Stage::Loading && whole_ && loading_.valid() && loading_.wait_for(std::chrono::seconds(0)) != std::future_status::timeout) loaded();
  while (stage_ != Stage::Over) {
    const auto packet = link_->nextFresh();
    if (!packet) break;
    fresh(*packet);
  }
  for (size_t i = 0; i < copies_.size() && stage_ == Stage::Playing; ++i) flow(*copies_[i]);
  if (stage_ != Stage::Over && (link_->closed() || ++quiet_ > kSilence)) fail("The server is gone.");
  if (stage_ == Stage::Over) {
    changes_.clear();
    changes_.tick = ticks_;
    return changes_;
  }

  now_ += 1;
  if (me_) {
    if (Copy& copy = in(me_->on); copy.ground) {
      const Ground::Anchor here{me_->walk.at() + DVec3(copy.up(me_->walk.at()) * 0.9f), 2 + length(me_->walk.velocity()) * 0.05, 8};
      const auto ship = me_->flight && needsGround(*me_->flight) ? me_->flight : std::nullopt;
      const Ground::Anchor under{ship ? ship->body.pose.at : here.at, double(shipBody().reach) + 2, 8};
      if (corrected_ && (!me_->aboard || ship)) copy.ground->surround({ship ? &under : &here, 1}, ticks_);
    }
    // As the other side gets it, or the guess would be of something else.
    Writer w;
    Input rounded = input;
    io(w, rounded);
    walk(rounded);
    // They wait too long, or do not come in time.
    pace_ = corrected_ ? 1 + std::clamp((kInTime - waiting_) * 0.02, -0.05, 0.05) : 1;
  }

  Steps steps{.sequence = ++sequence_, .seen = seen_, .got = got_, .newest = me_ ? me_->number : 0, .inputs = {}};
  if (me_)
    for (size_t i = me_->steps.size() - std::min(me_->steps.size(), kStepsAgain); i < me_->steps.size(); ++i) steps.inputs.push_back(me_->steps[i].input);
  link_->fresh(written(steps));

  show();
  next_.tick = ticks_;
  std::swap(changes_, next_);
  next_.clear();
  return changes_;
}

/// Digs while nothing reads the ground, and then has the water drawn again.
void Remote::flow(Copy& in) {
  if (!in.ground) return;
  if (in.water && in.rivers) {
    if (!in.water->showRivers(*std::exchange(in.rivers, {}))) return fail("What the server said of the rivers makes no sense.");
  }
  if (in.water) {
    std::string failure;
    const Water::Turn turn = in.water->collect(failure);
    if (turn == Water::Turn::Late) return;
    if (turn == Water::Turn::Failed) in.water.reset();  // the rest goes on
  }
  // As in the world itself: not dug again before the lakes know of the last.
  if (in.water && in.unfollowed) {
    if (!in.water->follow()) return;
    in.unfollowed = false;
  }
  for (const Cut& c : in.digs) {
    in.ground->cut(c);
    next_.cuts.push_back(c);
  }
  const bool dug = !std::exchange(in.digs, {}).empty();
  if (!in.water) return;
  const bool walls = std::exchange(in.wallsChanged, false);
  in.unfollowed |= dug || walls, in.look |= dug || walls;
  if (walls) {
    std::vector<LFCmsSolid> solids;
    const auto add = [&](const Pose& pose, const BlocksSpec::Block& b) {
      LFCmsSolid& s = solids.emplace_back();
      const DVec3 at = pose.at + DVec3(pose.turn.turn(b.middle));
      const Vec3 axes[3] = {pose.turn.turn({1, 0, 0}), pose.turn.turn({0, 1, 0}), pose.turn.turn({0, 0, 1})};
      put(s.centre, at), put(s.half, b.half);
      for (int i = 0; i < 3; ++i) put(s.axes[i], axes[i]);
    };
    for (const auto& [id, known] : things_) {
      if (known.on != in.id) continue;
      const Thing& thing = known.thing;
      if (const auto* built = std::get_if<BlocksSpec>(&thing)) {
        for (const auto& b : built->blocks)
          if (b.stopsWater) add(built->pose, b);
      } else if (const auto* pieces = std::get_if<PiecesSpec>(&thing); pieces && known_) {
        for (const auto& b : blocksOf(*pieces, *known_))
          if (b.stopsWater) add(pieces->grid.pose, b);
      } else if (const auto* gate = std::get_if<GateSpec>(&thing)) {
        add(panelAt(*gate, machine(id).value_or(MachineState{}).open), {{}, gate->half, true});
      } else if (const auto* t = std::get_if<TurbineSpec>(&thing)) {
        add(t->pose, {{0, t->size.y / 2 - 1, 0}, t->size * 0.5f, true});
      }
    }
    in.water->setSolids(solids);
  }
  if (in.unfollowed) {
    if (!in.water->follow()) return;
    in.unfollowed = false;
  }
  for (Bytes& change : std::exchange(in.levels, {})) in.water->tellLevels(std::move(change));
  if (std::string failure; !in.water->refresh(failure)) return fail(failure);
  if ((ticks_ % kWaterEvery == 0 && in.water->stale()) || std::exchange(in.look, false)) in.water->launch(true);
}

LooseState Remote::ashore(const LooseState& is) const {
  const auto ship = is.aboard && ships_.contains(is.aboard) ? loose(is.aboard) : std::nullopt;
  return ship ? ship::ashore(is, *ship) : is;
}
PlayerState Remote::ashore(const PlayerState& is) const {
  const auto ship = is.aboard ? loose(is.aboard) : std::nullopt;
  return ship ? ship::ashore(is, *ship) : is;
}

void Remote::showPlayer(EntityId id, double then) {
  auto& track = players_.at(id);
  PlayerState s;
  if (id != you_) {
    track.show(then, s);
    s = ashore(track.shown);
  } else {
    if (!me_ || !corrected_) return;
    const Walking& w = me_->walk;
    me_->offset = me_->offset * std::exp(-10 * kTickSeconds);
    if (!track.heard.empty()) s = track.heard.back().state;  // what they hold is not guessed
    const auto ship = me_->aboard ? loose(me_->aboard) : std::nullopt;
    s.aboard = me_->aboard, s.helm = me_->helm;
    if (ship) {
      // Only where they look is their own.
      s.at = DVec3(me_->seat);
      s = ship::ashore(s, *ship);
      const Input look = me_->steps.empty() ? Input{} : me_->steps.back().input;
      s.heading = me_->helm ? ship->pose.turn.turn({0, 0, -1}) : across(look.heading, s.up);
      s.pitch = me_->helm ? 0 : look.pitch;
      s.onGround = true, s.swimming = false;
      put(me_->walk.body.position, s.at);
    } else {
      s.on = me_->on, s.at = w.at() + DVec3(me_->offset), s.velocity = w.velocity(), s.up = w.up, s.heading = w.heading, s.pitch = w.pitch;
      s.onGround = w.body.on_ground != 0, s.swimming = w.body.swimming != 0;
    }
  }
  if (!track.seen || s != track.out) next_.players.push_back({id, track.out = s}), track.seen = true;
  if (id == you_ && s.holding != me_->holding) {
    me_->holding = s.holding;
    if (const auto it = loose_.find(s.holding); it != loose_.end()) {
      moving_.insert(s.holding);
      me_->turn = normalized(me_->walk.bearing().inverse() * it->second.out.pose.turn);
    }
  }
}

void Remote::showLoose(EntityId id, double then) {
  auto& track = loose_.at(id);
  LooseState s;
  track.show(then, s);
  s = ashore(track.shown);
  if (me_ && me_->holding == id && in(me_->on).loose.contains(id)) {
    // In one's own hands it goes where they go, now.
    Walking seen = me_->walk;
    put(seen.body.position, seen.at() + DVec3(me_->offset));
    s.pose = {hands(seen, in(me_->on).loose.at(id).reach), normalized(seen.bearing() * me_->turn)};
    s.velocity = seen.velocity(), s.asleep = false, s.on = me_->on;
  } else if (me_ && me_->flight && me_->aboard == id) {
    me_->shipOffset = me_->shipOffset * double(std::exp(-10 * kTickSeconds));
    s = me_->flight->body, s.pose.at += me_->shipOffset, s.asleep = false;
  }
  if (!track.seen || s != track.out) next_.loose.push_back({id, track.out = s}), track.seen = true;
}

void Remote::show() {
  const double then = now_ - kBehind;
  if (me_ && me_->flight) moving_.insert(me_->aboard);
  report_.looseVisited = moving_.size();
  // Ships first, for all that is in them to go along.
  std::vector<EntityId> ships, others;
  for (const EntityId id : moving_)
    if (loose_.contains(id)) (ships_.contains(id) ? ships : others).push_back(id);
  for (const EntityId id : ships) showLoose(id, then);
  for (const auto& [id, track] : players_) showPlayer(id, then);
  for (const EntityId id : others) showLoose(id, then);
  std::erase_if(moving_, [&](EntityId id) {
    const auto it = loose_.find(id);
    if (it == loose_.end()) return true;
    return it->second.heard.size() == 1 && !it->second.shown.aboard && !(me_ && me_->holding == id) && !(me_ && me_->flight && me_->aboard == id);
  });
}

// MARK: To be asked

Remote::Report Remote::report() const {
  Report r = report_;
  r.heard = newest_, r.shown = now_ - kBehind, r.ahead = me_ ? uint32_t(me_->steps.size()) : 0;
  if (const auto it = players_.find(you_); it != players_.end()) r.ownSnapshots = it->second.heard.size();
  return r;
}
std::optional<LooseState> Remote::heard(EntityId id) const {
  const auto it = loose_.find(id);
  if (it == loose_.end() || it->second.heard.empty()) return std::nullopt;
  const LooseState& is = it->second.heard.back().state;
  const auto ship = is.aboard && !ships_.contains(id) && ships_.contains(is.aboard) ? heard(is.aboard) : std::nullopt;
  return ship ? ship::ashore(is, *ship) : is;
}
std::vector<EntityId> Remote::everything() const {
  std::vector<EntityId> out;
  for (const auto& [id, thing] : things_) out.push_back(id);
  return out;
}
std::vector<EntityId> Remote::machines() const {
  std::vector<EntityId> out;
  for (const auto& [id, state] : machines_) out.push_back(id);
  return out;
}
std::vector<EntityId> Remote::ships() const {
  std::vector<EntityId> out;
  for (const auto& [id, state] : ships_) out.push_back(id);
  return out;
}
std::optional<Thing> Remote::thing(EntityId id) const {
  const auto it = things_.find(id);
  return it == things_.end() ? std::nullopt : std::optional(it->second.thing);
}
std::optional<Guise> Remote::guise(EntityId id) const {
  const auto it = things_.find(id);
  return it == things_.end() ? std::nullopt : it->second.guise;
}
void Remote::look(EntityId controller) { link_->sure(written(ToServer(Look{controller}))); }
std::optional<ProgramState> Remote::program(EntityId id) const {
  const auto it = programs_.find(id);
  return it == programs_.end() ? std::nullopt : std::optional(it->second);
}

std::vector<PiecesSpec> Remote::built(DVec3 a, DVec3 b, double within, WorldId on) const {
  std::vector<PiecesSpec> out;
  for (const auto& [id, known] : things_) {
    const auto* p = std::get_if<PiecesSpec>(&known.thing);
    if (!p || known.on != on || !known_ || p->pieces.empty()) continue;
    const PartDef* first = known_->find(p->pieces[0].kind);
    if (first && near(p->grid, chunkOf(p->pieces[0].on(first->bounds).lo), a, b, within)) out.push_back(*p);
  }
  return out;
}

PartRef Remote::partOf(EntityId id) const {
  const auto it = things_.find(id);
  return it == things_.end() ? PartRef{} : it->second.part;
}
EntityId Remote::part(PartRef part) const {
  const auto it = named_.find(part);
  return it == named_.end() ? EntityId{} : it->second;
}
WorldId Remote::on(EntityId id) const {
  if (const auto it = loose_.find(id); it != loose_.end()) return loose(id).value_or(LooseState{}).on;
  if (const auto it = players_.find(id); it != players_.end()) return player(id).value_or(PlayerState{}).on;
  const auto it = things_.find(id);
  return it == things_.end() ? WorldId(0) : it->second.on;
}
std::optional<LooseState> Remote::loose(EntityId id) const {
  const auto it = loose_.find(id);
  return it == loose_.end() ? std::nullopt : it->second.seen ? std::optional(it->second.out) : heard(id);
}
std::optional<PlayerState> Remote::player(EntityId id) const {
  const auto it = players_.find(id);
  if (it == players_.end() || it->second.heard.empty()) return std::nullopt;
  return it->second.seen ? it->second.out : ashore(it->second.heard.back().state);
}
std::optional<ScreenState> Remote::screen(EntityId id) const {
  const auto it = screens_.find(id);
  return it == screens_.end() ? std::nullopt : std::optional(it->second.is);
}
std::optional<MachineState> Remote::machine(EntityId id) const {
  const auto it = machines_.find(id);
  return it == machines_.end() ? std::nullopt : std::optional(it->second.second);
}
std::optional<ShipState> Remote::ship(EntityId id) const {
  const auto it = ships_.find(id);
  return it == ships_.end() ? std::nullopt : std::optional(it->second.second);
}
std::optional<GroundSpec> Remote::groundSpec(WorldId on) const {
  const Copy* copy = there(on);
  return copy && copy->ground ? std::optional(copy->ground->spec()) : std::nullopt;
}
std::shared_ptr<const LFCmsPlanet> Remote::planet(WorldId on) const {
  const Copy* copy = there(on);
  return copy && copy->ground ? copy->ground->sharedPlanet() : nullptr;
}
bool Remote::writeCuts(const std::filesystem::path& file, std::string& error, WorldId on) const {
  error.clear();
  const Copy* copy = there(on);
  if (!copy || !copy->ground || !lf_cms_has_edits(copy->ground->volume())) return false;
  char why[256]{};
  if (lf_cms_save(copy->ground->volume(), file.c_str(), why, sizeof why) == 0) return true;
  error = why;
  return false;
}
WaterLook Remote::waterLook(WorldId on) {
  Copy* copy = there(on);
  return copy && copy->water ? copy->water->look() : WaterLook{};
}
void Remote::lookFrom(DVec3 eye, WorldId on) {
  if (Copy* copy = there(on); copy && copy->water) copy->water->lookFrom(eye);
}
/// As late as everything else that is seen.
double Remote::skyTime(double between) const { return sky_ ? sky_->at(now_ - kBehind - 1 + between) : 0; }

WaterReport Remote::water(WorldId on) const {
  const Copy* copy = there(on);
  return copy && copy->water ? copy->water->report() : WaterReport{};
}

Shown::Hit Remote::cast(DVec3 origin, Vec3 ray, WorldId on) const {
  const Copy* copy = there(on);
  if (!copy) return {1, {}};
  double from[3];
  float along[3];
  put(from, origin), put(along, ray);
  uint64_t body = 0;
  const float far = lf_physics_ray_loose(copy->physics, from, along, &body);
  const uint64_t tag = body ? lf_loose_tag(copy->physics, body) : 0;
  return {far, tag ? EntityId{uint32_t(tag >> 32), uint32_t(tag)} : EntityId{}};
}

std::optional<DVec3> Remote::groundAlong(DVec3 origin, Vec3 direction, WorldId on) const {
  const Copy* copy = there(on);
  return copy && copy->ground ? copy->ground->along(origin, direction) : std::nullopt;
}
bool Remote::inGround(DVec3 at, WorldId on) const {
  const Copy* copy = there(on);
  return copy && copy->ground && copy->ground->solid(at);
}

}  // namespace forge::net
