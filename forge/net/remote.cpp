#include "forge/net/remote.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <fstream>

#include "forge/net/host.hpp"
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
  return {{mix(a.pose.at, b.pose.at, t), mix(a.pose.turn, b.pose.turn, t)}, mix(a.velocity, b.velocity, t), mix(a.spin, b.spin, t), a.asleep};
}
PlayerState mix(const PlayerState& a, const PlayerState& b, float t) {
  if (t >= 1) return b;
  PlayerState s = a;
  s.at = mix(a.at, b.at, t), s.velocity = mix(a.velocity, b.velocity, t), s.pitch = a.pitch + (b.pitch - a.pitch) * t;
  s.up = b.up, s.heading = across(mix(a.heading, b.heading, t), b.up);
  return s;
}
}  // namespace

struct Remote::Copy {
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

  ~Copy() {
    water.reset();
    ground.reset();
    lf_physics_destroy(physics);
    for (const auto& [id, s] : solids) lf_physics_mesh_destroy(s.mesh);
  }
};

struct Remote::Me {
  Walking walk;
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
    : link_(std::move(link)), content_(std::move(content)), compute_(std::move(compute)), copy_(std::make_unique<Copy>()) {
  static std::atomic<int> count = 0;
  scratch_ = std::filesystem::temp_directory_path() / ("forge-joined-" + std::to_string(getpid()) + "-" + std::to_string(++count) + ".cms");
  link_->sure(written(ToServer(Hello{kVersion, std::move(name), std::move(key)})));
}

Remote::~Remote() {
  if (loading_.valid()) loading_.wait();
  copy_.reset();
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
  welcome_ = w;
  settings_ = {w.gravity, w.planetRadius};
  sea_ = w.sea;
  if (w.sky && !w.sky->problem().empty()) return fail("The sky there makes no sense.");
  sky_ = w.sky;
  now_ = double(w.tick);
  stage_ = Stage::Loading;
  if (!w.cuts && !w.levels) load();
}

void Remote::load() {
  if (!welcome_.ground) {
    loading_ = std::async(std::launch::deferred, [] { return std::string(); });
    return;
  }
  loading_ = std::async(std::launch::async, [this, w = welcome_, cuts = std::move(parts_)]() mutable -> std::string {
    const Bytes levels(cuts.begin() + ptrdiff_t(w.cuts), cuts.end());
    cuts.resize(w.cuts);
    // Whatever path it is called by over there, only its name counts here.
    const auto find = [&](const Content& c) -> std::filesystem::path {
      const auto name = std::filesystem::path(c.name).filename();
      for (const auto& folder : content_) {
        std::error_code none;
        const auto file = folder / name;
        if (std::filesystem::file_size(file, none) != c.bytes || none) continue;
        if (const auto known = contentOf(file); known && known->hash == c.hash) return file;
      }
      return {};
    };
    GroundSpec spec{.recipe = {}, .planet = {}, .extent = w.extent, .depth = w.depth, .seed = w.seed};
    if (w.recipe && (spec.recipe = find(*w.recipe)).empty()) return "The world is made of " + w.recipe->name + ", which is not here.";
    if (w.planet && (spec.planet = find(*w.planet)).empty()) return "The world is made of " + w.planet->name + ", which is not here.";
    if (!cuts.empty()) {
      std::ofstream out(scratch_, std::ios::binary);
      out.write(reinterpret_cast<const char*>(cuts.data()), std::streamsize(cuts.size()));
      if (!out.flush()) return "What was dug there could not be written to " + scratch_.string();
    }
    std::string error;
    copy_->ground = Ground::make(spec, cuts.empty() ? std::string() : scratch_.string(), copy_->physics, error);
    WaterSettings water;
    water.spacing = w.spacing.value_or(1), water.sea = w.sea, water.late = lateWater, water.giveUpSeconds = 30;
    if (copy_->ground && w.spacing) copy_->water = Water::copy(*copy_->ground, compute_, water, levels, error);
    return error;
  });
}

/// It is there, and so is all that was said of the world.
void Remote::loaded() {
  if (std::string error = loading_.get(); !error.empty()) return fail(std::move(error));
  stage_ = Stage::Playing;
  for (const auto& [id, thing] : things_) embody(id);
  link_->sure(written(ToServer(Ready{})));
}

Vec3 Remote::up(DVec3 at) const { return settings_.planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }

// MARK: What is there

/// Makes solid what one can walk into.
void Remote::embody(EntityId id) {
  if (stage_ != Stage::Playing) return;
  const auto found = things_.find(id);
  if (found == things_.end()) return;
  const auto fix = [&](LFPhysicsMesh* mesh, const Pose& pose) {
    if (!mesh) return;
    double at[3];
    float turn[4];
    put(at, pose.at), put(turn, pose.turn);
    copy_->solids[id] = {mesh, lf_physics_add(copy_->physics, mesh, at, turn)};
  };
  if (const auto* mesh = std::get_if<MeshSpec>(&found->second)) {
    const bool good = !mesh->vertices.empty() && std::ranges::all_of(mesh->indices, [&](uint32_t i) { return i < mesh->vertices.size(); });
    if (good) fix(lf_physics_mesh_create(&mesh->vertices[0].x, sizeof(Vec3), uint32_t(mesh->vertices.size()), mesh->indices.data(),
                                         uint32_t(mesh->indices.size())), mesh->pose);
  } else if (const auto* built = std::get_if<BlocksSpec>(&found->second)) {
    copy_->wallsChanged = true;
    fix(meshOf(built->blocks), built->pose);
  } else if (const auto* t = std::get_if<TurbineSpec>(&found->second)) {
    copy_->wallsChanged = true;
    const BlocksSpec::Block wall{{0, t->size.y / 2 - 1, 0}, t->size * 0.5f, true};
    fix(meshOf({&wall, 1}), t->pose);
  } else if (std::holds_alternative<LooseSpec>(found->second)) {
    if (const auto now = heard(id)) place(id, *now);
  }
}

/// A loose thing stands where it was last heard of, for one to walk into.
void Remote::place(EntityId id, const LooseState& state) {
  const auto found = things_.find(id);
  if (stage_ != Stage::Playing || found == things_.end()) return;
  const auto* spec = std::get_if<LooseSpec>(&found->second);
  if (!spec || spec->hull.empty()) return;
  auto& l = copy_->loose[id];
  l.at = state.pose.at;
  // What is carried is in nobody's way.
  const bool held = std::ranges::any_of(players_, [&](const auto& p) { return !p.second.heard.empty() && p.second.heard.back().state.holding == id; });
  double at[3];
  float turn[4], v[3];
  put(at, state.pose.at), put(turn, state.pose.turn);
  if (held) {
    if (l.body) lf_physics_remove(copy_->physics, std::exchange(l.body, 0));
    return;
  }
  if (!l.body) {
    const uint32_t count = uint32_t(spec->hull.size());
    l.body = lf_loose_add(copy_->physics, &spec->hull[0].x, &count, 1, spec->density, spec->friction, at, turn, 1);
    LFLoose made;
    if (l.body && lf_loose_get(copy_->physics, l.body, &made)) l.reach = made.reach;
    if (l.body) lf_loose_set_tag(copy_->physics, l.body, uint64_t(id.index) << 32 | id.generation);
  } else {
    lf_loose_place(copy_->physics, l.body, at, turn);
  }
  if (!l.body) return;
  put(v, state.velocity), lf_loose_set_velocity(copy_->physics, l.body, v);
  put(v, state.spin), lf_loose_set_spin(copy_->physics, l.body, v);
}

void Remote::add(const Added& added) {
  for (const auto& one : added.things) {
    if (!things_.emplace(one.id, one.thing).second) continue;
    next_.added.push_back(one.id);
    if (one.loose) {
      loose_[one.id].hear(added.tick, *one.loose);
      moving_.insert(one.id);
    }
    if (one.player) players_[one.id].hear(added.tick, *one.player);
    if (one.machine) machines_[one.id] = {added.tick, *one.machine};
    embody(one.id);
  }
}

void Remote::take(EntityId id) {
  if (!things_.erase(id)) return;
  moving_.erase(id), loose_.erase(id), players_.erase(id), machines_.erase(id);
  if (const auto it = copy_->solids.find(id); it != copy_->solids.end()) {
    lf_physics_remove(copy_->physics, it->second.body);
    lf_physics_mesh_destroy(it->second.mesh);
    copy_->solids.erase(it);
    copy_->wallsChanged = true;
  }
  if (const auto it = copy_->loose.find(id); it != copy_->loose.end()) {
    if (it->second.body) lf_physics_remove(copy_->physics, it->second.body);
    copy_->loose.erase(it);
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
    const uint64_t said = welcome_.cuts + welcome_.levels;
    if (said < welcome_.cuts || parts_.size() > said) return fail("The server sent more than it said.");
    if (parts_.size() == said) load();
  } else if (const auto* m = std::get_if<Added>(&*message)) {
    add(*m);
  } else if (std::get_if<Whole>(&*message)) {
    whole_ = true;
  } else if (const auto* m = std::get_if<Removed>(&*message)) {
    for (const EntityId id : m->ids) take(id);
  } else if (const auto* m = std::get_if<Cuts>(&*message)) {
    digs_.insert(digs_.end(), m->cuts.begin(), m->cuts.end());
  } else if (auto* change = std::get_if<Levels>(&*message)) {
    levels_.push_back(std::move(change->change));
  } else if (auto* heavens = std::get_if<Heavens>(&*message)) {
    if (heavens->sky && !heavens->sky->problem().empty()) return fail("The sky there makes no sense.");
    sky_ = std::move(heavens->sky), next_.sky = true;
  } else if (auto* rivers = std::get_if<Rivers>(&*message)) {
    rivers_ = std::move(rivers->changes);
  } else if (const auto* m = std::get_if<You>(&*message)) {
    you_ = m->player;
    me_ = std::make_unique<Me>();
  } else if (const auto* m = std::get_if<Answer>(&*message)) {
    next_.results.push_back({you_, m->id, m->outcome, m->tick});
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
      if (!r.good || it == loose_.end()) continue;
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
      if (!r.good || it == players_.end()) continue;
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
    } else if (kind == Kind::Water) {
      Bytes water;
      io(r, water);
      if (!r.good || !copy_->water) continue;
      const uint64_t name = uint64_t(id.index) << 32 | id.generation;
      Tick& of = tiles_[name];
      if (of < head.tick && copy_->water->put(name, water)) of = head.tick;
    } else {
      return;
    }
  }
  if (head.gait && head.tick > corrected_ && me_) correct(head);
}

// MARK: Oneself

void Remote::walk(const Input& input) {
  Me& me = *me_;
  const bool jump = (input.keys & kUp) && !(me.keys & kUp);
  me.keys = input.keys;
  me.steps.push_back({++me.number, input, jump});
  if (me.steps.size() > kMostGuessed) me.steps.pop_front();
  if (corrected_) stepWalker(copy_->physics, me.walk, up(me.walk.at()), input, jump, settings_.gravity, me.wet, true);
}

/// Goes back to where the world has one, and from there through everything it
/// has not seen yet.
void Remote::correct(const Fresh& head) {
  Me& me = *me_;
  const Gait& g = *head.gait;
  const DVec3 guessed = me.walk.at();
  const bool first = corrected_ == 0;
  corrected_ = head.tick;
  LFWalker& b = me.walk.body;
  put(b.position, g.at), put(b.velocity, g.velocity), put(b.carried, g.carried);
  b.spring = g.spring, b.climb = g.climb, b.on_ground = g.onGround, b.swimming = g.swimming;
  b.standing = 0;
  if (const auto it = copy_->loose.find(g.standing); g.standing && it != copy_->loose.end()) b.standing = it->second.body;
  me.wet = g.wet ? std::optional(Wet{g.over, g.flow}) : std::nullopt;
  std::erase_if(me.steps, [&](const Me::Step& s) { return int32_t(s.number - head.input) <= 0; });
  if (copy_->ground) {
    const Ground::Anchor here{g.at + DVec3(up(g.at) * 0.9f), 3, 8};
    copy_->ground->surround({&here, 1}, ticks_);
  }
  for (const Me::Step& s : me.steps) stepWalker(copy_->physics, me.walk, up(me.walk.at()), s.input, s.jump, settings_.gravity, me.wet, true);

  waiting_ += 0.1 * (double(head.waiting) - waiting_);
  report_.waiting = head.waiting;
  if (first) return;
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
  flow();
  if (stage_ != Stage::Over && (link_->closed() || ++quiet_ > kSilence)) fail("The server is gone.");
  if (stage_ == Stage::Over) {
    changes_.clear();
    changes_.tick = ticks_;
    return changes_;
  }

  now_ += 1;
  if (me_) {
    if (copy_->ground) {
      const Ground::Anchor here{me_->walk.at() + DVec3(up(me_->walk.at()) * 0.9f), 2 + length(me_->walk.velocity()) * 0.05, 8};
      if (corrected_) copy_->ground->surround({&here, 1}, ticks_);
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
void Remote::flow() {
  if (stage_ != Stage::Playing || !copy_->ground) return;
  if (copy_->water && rivers_) {
    if (!copy_->water->showRivers(*std::exchange(rivers_, {}))) return fail("What the server said of the rivers makes no sense.");
  }
  if (copy_->water) {
    std::string failure;
    const Water::Turn turn = copy_->water->collect(failure);
    if (turn == Water::Turn::Late) return;
    if (turn == Water::Turn::Failed) copy_->water.reset();  // the rest goes on
  }
  // As in the world itself: not dug again before the lakes know of the last.
  if (copy_->water && unfollowed_) {
    if (!copy_->water->follow()) return;
    unfollowed_ = false;
  }
  for (const Cut& c : digs_) {
    copy_->ground->cut(c.at, c.radius, c.add);
    next_.cuts.push_back(c);
  }
  const bool dug = !std::exchange(digs_, {}).empty();
  if (!copy_->water) return;
  const bool walls = std::exchange(copy_->wallsChanged, false);
  unfollowed_ |= dug || walls, look_ |= dug || walls;
  if (walls) {
    std::vector<LFCmsSolid> solids;
    const auto add = [&](const Pose& pose, const BlocksSpec::Block& b) {
      LFCmsSolid& s = solids.emplace_back();
      const DVec3 at = pose.at + DVec3(pose.turn.turn(b.middle));
      const Vec3 axes[3] = {pose.turn.turn({1, 0, 0}), pose.turn.turn({0, 1, 0}), pose.turn.turn({0, 0, 1})};
      put(s.centre, at), put(s.half, b.half);
      for (int i = 0; i < 3; ++i) put(s.axes[i], axes[i]);
    };
    for (const auto& [id, thing] : things_) {
      if (const auto* built = std::get_if<BlocksSpec>(&thing)) {
        for (const auto& b : built->blocks)
          if (b.stopsWater) add(built->pose, b);
      } else if (const auto* t = std::get_if<TurbineSpec>(&thing)) {
        add(t->pose, {{0, t->size.y / 2 - 1, 0}, t->size * 0.5f, true});
      }
    }
    copy_->water->setSolids(solids);
  }
  if (unfollowed_) {
    if (!copy_->water->follow()) return;
    unfollowed_ = false;
  }
  for (Bytes& change : std::exchange(levels_, {})) copy_->water->tellLevels(std::move(change));
  if (std::string failure; !copy_->water->refresh(failure)) return fail(failure);
  if ((ticks_ % kWaterEvery == 0 && copy_->water->stale()) || std::exchange(look_, false)) copy_->water->launch(true);
}

void Remote::show() {
  const double then = now_ - kBehind;
  for (auto& [id, track] : players_) {
    PlayerState s;
    if (id != you_) {
      if (track.show(then, s)) next_.players.push_back({id, s});
      continue;
    }
    if (!me_ || !corrected_) continue;
    const Walking& w = me_->walk;
    me_->offset = me_->offset * std::exp(-10 * kTickSeconds);
    if (!track.heard.empty()) s = track.heard.back().state;  // what they hold is not guessed
    s.at = w.at() + DVec3(me_->offset), s.velocity = w.velocity(), s.up = w.up, s.heading = w.heading, s.pitch = w.pitch;
    s.onGround = w.body.on_ground != 0, s.swimming = w.body.swimming != 0;
    if (s != track.shown) next_.players.push_back({id, track.shown = s});
    if (s.holding != me_->holding) {
      me_->holding = s.holding;
      if (const auto it = loose_.find(s.holding); it != loose_.end()) {
        moving_.insert(s.holding);
        me_->turn = normalized(w.bearing().inverse() * it->second.shown.pose.turn);
      }
    }
  }
  report_.looseVisited = moving_.size();
  std::erase_if(moving_, [&](EntityId id) {
    auto& track = loose_.at(id);
    LooseState s;
    const bool changed = track.show(then, s);
    if (me_ && me_->holding == id && copy_->loose.contains(id)) {
      // In one's own hands it goes where they go, now.
      s = track.shown;
      Walking seen = me_->walk;
      put(seen.body.position, seen.at() + DVec3(me_->offset));
      s.pose = {hands(seen, copy_->loose.at(id).reach), normalized(seen.bearing() * me_->turn)};
      s.velocity = seen.velocity(), s.asleep = false;
      if (s != track.shown) next_.loose.push_back({id, track.shown = s});
      return false;
    }
    if (changed) next_.loose.push_back({id, s});
    return track.heard.size() == 1;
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
  return it == loose_.end() || it->second.heard.empty() ? std::nullopt : std::optional(it->second.heard.back().state);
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
std::optional<Thing> Remote::thing(EntityId id) const {
  const auto it = things_.find(id);
  return it == things_.end() ? std::nullopt : std::optional(it->second);
}
std::optional<LooseState> Remote::loose(EntityId id) const {
  const auto it = loose_.find(id);
  return it == loose_.end() ? std::nullopt : it->second.told ? std::optional(it->second.shown) : heard(id);
}
std::optional<PlayerState> Remote::player(EntityId id) const {
  const auto it = players_.find(id);
  if (it == players_.end() || it->second.heard.empty()) return std::nullopt;
  return it->second.told || (id == you_ && corrected_) ? it->second.shown : it->second.heard.back().state;
}
std::optional<MachineState> Remote::machine(EntityId id) const {
  const auto it = machines_.find(id);
  return it == machines_.end() ? std::nullopt : std::optional(it->second.second);
}
std::optional<GroundSpec> Remote::groundSpec() const {
  return stage_ == Stage::Playing && copy_->ground ? std::optional(copy_->ground->spec()) : std::nullopt;
}
std::shared_ptr<const LFCmsPlanet> Remote::planet() const {
  return stage_ == Stage::Playing && copy_->ground ? copy_->ground->sharedPlanet() : nullptr;
}
bool Remote::writeCuts(const std::filesystem::path& file, std::string& error) const {
  error.clear();
  if (stage_ != Stage::Playing || !copy_->ground || !lf_cms_has_edits(copy_->ground->volume())) return false;
  char why[256]{};
  if (lf_cms_save(copy_->ground->volume(), file.c_str(), why, sizeof why) == 0) return true;
  error = why;
  return false;
}
WaterLook Remote::waterLook() { return stage_ == Stage::Playing && copy_->water ? copy_->water->look() : WaterLook{}; }
void Remote::lookFrom(DVec3 eye) {
  if (stage_ == Stage::Playing && copy_->water) copy_->water->lookFrom(eye);
}
/// As late as everything else that is seen.
double Remote::skyTime(double between) const { return sky_ ? sky_->at(now_ - kBehind - 1 + between) : 0; }

WaterReport Remote::water() const { return stage_ == Stage::Playing && copy_->water ? copy_->water->report() : WaterReport{}; }

Shown::Hit Remote::cast(DVec3 origin, Vec3 ray) const {
  double from[3];
  float along[3];
  put(from, origin), put(along, ray);
  if (stage_ != Stage::Playing) return {1, {}};
  uint64_t body = 0;
  const float far = lf_physics_ray_loose(copy_->physics, from, along, &body);
  const uint64_t tag = body ? lf_loose_tag(copy_->physics, body) : 0;
  return {far, tag ? EntityId{uint32_t(tag >> 32), uint32_t(tag)} : EntityId{}};
}

std::optional<DVec3> Remote::groundAlong(DVec3 origin, Vec3 direction) const {
  return stage_ == Stage::Playing && copy_->ground ? copy_->ground->along(origin, direction) : std::nullopt;
}

}  // namespace forge::net
