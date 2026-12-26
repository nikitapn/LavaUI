#include "forge/net/host.hpp"

#include "forge/ship.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <xxhash.h>

#include <algorithm>
#include <fstream>
#include <functional>

namespace forge::net {

namespace {
/// So much may be on its way the sure way, unread.
constexpr uint64_t kUnread = 96 << 10;
/// Inputs that wait beyond this are too many: it lags behind itself.
constexpr size_t kMostWaiting = 10;
/// So long without input, ticks, and they let go of everything.
constexpr int kStarved = 15;
/// And so long without a word, and they are gone.
constexpr Tick kSilence = 10 * kTickRate;
/// How often they hear of a river that changes, ticks.
constexpr Tick kRivers = 30;
/// A key is random and this long at least, and nobody is kept for a longer one.
constexpr size_t kKeyLeast = 16, kKeyMost = 64;
/// So many are remembered: anybody with the invitation can make up more.
constexpr size_t kMostPeople = 10000;
/// How tall somebody is, m.
constexpr double kTall = 1.7;

uint64_t nameOf(EntityId id) { return uint64_t(id.index) << 32 | id.generation; }
EntityId idOf(uint64_t name) { return {uint32_t(name >> 32), uint32_t(name)}; }
}  // namespace

std::optional<Content> contentOf(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return std::nullopt;
  XXH3_state_t* state = XXH3_createState();
  XXH3_64bits_reset(state);
  Content c{file.filename().string(), 0, 0};
  std::vector<char> block(1 << 20);
  while (in.read(block.data(), std::streamsize(block.size())), in.gcount() > 0) {
    XXH3_64bits_update(state, block.data(), size_t(in.gcount()));
    c.bytes += uint64_t(in.gcount());
  }
  c.hash = XXH3_64bits_digest(state);
  XXH3_freeState(state);
  return c;
}

Host::Host(Simulation& world, Options options, std::vector<Person> known) : world_(world), options_(options) {
  for (Person& p : known) people_[p.key] = std::move(p);
  files_.resize(world.worlds()), waterAt_.resize(world.worlds()), riversAt_.resize(world.worlds());
  for (size_t i = 0; i < files_.size(); ++i)
    if (const auto ground = world.groundSpec(WorldId(i))) {
      if (!ground->recipe.empty()) files_[i].recipe = contentOf(ground->recipe);
      if (!ground->planet.empty()) files_[i].planet = contentOf(ground->planet);
    }
  if (world.parts()) parts_ = contentOf(world.parts()->file);
  for (const EntityId id : world.everything()) put(id);
}

Host::~Host() {
  for (const auto& o : observers_) leave(*o);
  world_.shareWater({}, 0);
}

void Host::welcome(std::unique_ptr<Link> link) {
  auto& o = *observers_.emplace_back(std::make_unique<Observer>());
  o.link = std::move(link), o.heardAt = world_.tick();
}

void Host::say(Observer& o, const Bytes& message) {
  o.queue.push_back(message);
  o.queued += message.size();
}

std::optional<Host::Person> Host::person(const Observer& o) const {
  const auto now = o.player && !o.key.empty() ? world_.player(o.player) : std::nullopt;
  if (!now) return std::nullopt;
  const Vec3 seat = world_.gait(o.player)->seat;
  return Person{o.key, o.name, now->at, now->heading, now->pitch, now->on, now->aboard, seat};
}

std::vector<Host::Person> Host::people() const {
  auto all = people_;
  for (const auto& o : observers_)
    if (auto p = person(*o)) all[o->key] = std::move(*p);
  std::vector<Person> out;
  for (auto& [key, p] : all) out.push_back(std::move(p));
  return out;
}

void Host::put(EntityId id) {
  const auto thing = world_.thing(id);
  if (!thing) return;
  std::optional<DVec3> at;
  if (const auto loose = world_.loose(id)) at = loose->pose.at;
  if (const auto player = world_.player(id)) at = player->at;
  const Reach reach = reachOf(*thing, at);
  nearby_.put(id, {reach.middle, world_.on(id)}, reach.metres);
}

Spot Host::placeOf(const Observer& o) const {
  const auto me = o.player ? world_.player(o.player) : std::nullopt;
  return me ? Spot{me->at, me->on} : o.expected;
}

void Host::meet(Observer& o) {
  if (o.touched.empty()) return;
  std::ranges::sort(o.touched);
  o.touched.erase(std::ranges::unique(o.touched).begin(), o.touched.end());
  const Spot here = placeOf(o);
  std::vector<std::pair<double, EntityId>> came;
  Removed gone{world_.tick(), {}};
  for (const EntityId id : std::exchange(o.touched, {})) {
    const bool near = nearby_.watches(o, id);
    if (near == o.since.contains(id)) continue;
    if (near) {
      // A ship is there before what is in it.
      came.push_back({world_.ship(id) ? -1 : length(nearby_.at(id)->at - here.at), id});
      continue;
    }
    gone.ids.push_back(id);
    o.since.erase(id);
    for (const Kind kind : {Kind::Loose, Kind::Player, Kind::Machine, Kind::Ship, Kind::Screen}) o.owed.erase({kind, id});
  }
  if (!gone.ids.empty()) say(o, written(ToClient(std::move(gone))));
  std::ranges::sort(came);
  Added some{world_.tick(), {}};
  size_t bytes = 0;
  const auto flush = [&] {
    if (some.things.empty()) return;
    say(o, written(ToClient(some)));
    for (const auto& one : some.things) o.since[one.id] = o.queued;
    some.things.clear(), bytes = 0;
  };
  for (const auto& [far, id] : came) {
    if (!world_.thing(id)) continue;  // since the last tick; it is said after the next
    auto one = described(id);
    bytes += written(one).size();
    some.things.push_back(std::move(one));
    if (bytes > kPartBytes) flush();
  }
  flush();
}

/// What they carry stays where they go from.
void Host::leave(Observer& o) {
  if (!o.player) return;
  if (auto p = person(o); p && (people_.size() < kMostPeople || people_.contains(o.key))) people_[o.key] = std::move(*p);
  world_.remove(std::exchange(o.player, {}));
}

bool Host::room(DVec3 at, WorldId on) const {
  const DVec3 up = world_.settings(on).planetRadius > 0 ? normalized(at) : DVec3{0, 1, 0};
  const DVec3 head = at + up * kTall;
  // A crate can be pushed aside.
  const auto free = [&](DVec3 from, DVec3 to) {
    const auto hit = world_.cast(from, Vec3(to - from), on);
    return hit.far >= 1 || hit.loose ? 1.0 : double(hit.far);
  };
  const auto ground = [&](DVec3 from, DVec3 to) {
    const double far = length(to - from);
    const auto hit = world_.groundAlong(from, Vec3((to - from) * (1 / far)), on);
    return hit ? std::min(length(*hit - from) / far, 1.0) : 1.0;
  };
  // Surfaces are only met from outside. So what is met on the way back from
  // where one can see to is something that one is in.
  constexpr double kFar = 200;
  const DVec3 low = at + up * 0.3;
  for (const auto& way : {std::function<double(DVec3, DVec3)>(free), std::function<double(DVec3, DVec3)>(ground)}) {
    if (way(head, low) < 1) return false;
    const DVec3 end = head + up * (kFar * way(head, head + up * kFar) - 0.05);
    if (dot(end - head, up) > 0 && way(end, head) < 1) return false;
  }
  return true;
}

std::optional<LooseState> Host::looseOf(EntityId id) const {
  const auto is = world_.loose(id), ship = is && is->aboard ? world_.loose(is->aboard) : std::nullopt;
  return ship ? std::optional(ship::aboard(*is, *ship)) : is;
}
std::optional<PlayerState> Host::playerOf(EntityId id) const {
  const auto is = world_.player(id);
  const auto ship = is && is->aboard ? world_.loose(is->aboard) : std::nullopt;
  return ship ? std::optional(ship::aboard(*is, *ship)) : is;
}

std::optional<Spot> Host::placeOf(const Person& p) const {
  if (p.on >= world_.worlds()) return std::nullopt;
  if (!p.aboard) return Spot{p.at, p.on};
  // It went on without them, and may be anywhere by now.
  const auto ship = world_.ship(p.aboard) ? world_.loose(p.aboard) : std::nullopt;
  if (!ship) return std::nullopt;
  return Spot{ship::outside(ship->pose, {DVec3(p.seat), {}}).at, ship->on};
}

/// Where they were, or as somebody new.
void Host::enter(Observer& o) {
  // Their last connection may not have noticed yet that it is one: they are
  // still there, with what they hold.
  for (const auto& other : observers_)
    if (other.get() != &o && other->player && !o.key.empty() && other->key == o.key) {
      o.player = std::exchange(other->player, {});
      o.askedBefore = o.asked = other->asked;
      other->gone = true;
      if (const auto now = world_.player(o.player)) world_.input(o.player, {++inputs_, 0, now->heading, now->pitch});
      return;
    }
  if (const auto it = people_.find(o.key); !o.key.empty() && it != people_.end()) {
    const Person& p = it->second;
    // Something may be there by now, or it was filled in.
    if (const auto at = placeOf(p); at && (p.aboard || room(at->at, at->on))) {
      o.player = world_.join(at->at, p.heading, at->on);
      world_.input(o.player, {++inputs_, 0, p.heading, p.pitch});
      return;
    }
  }
  o.player = world_.join(options_.spawn, options_.heading, options_.on);
}

Added::One Host::described(EntityId id) const {
  Added::One one{id, world_.on(id), world_.thing(id).value_or(PersonSpec{}), looseOf(id), playerOf(id), world_.machine(id), world_.ship(id), world_.partOf(id), world_.screen(id), world_.guise(id)};
  if (one.guise && one.guise->form == Guise::Form::Model) {
    const auto [it, fresh] = models_.try_emplace(one.guise->model);
    if (fresh) it->second = contentOf(it->first);
    one.model = it->second, one.mesh = one.guise->mesh;
  }
  return one;
}

void Host::greet(Observer& o, const Hello& hello) {
  const auto refuse = [&](std::string why) {
    o.link->sure(written(ToClient(Refused{std::move(why)})));
    o.gone = true;
  };
  if (hello.version != kVersion)
    return refuse("The server speaks version " + std::to_string(kVersion) + " and you speak " + std::to_string(hello.version) + ".");
  if (!hello.key.empty() && (hello.key.size() < kKeyLeast || hello.key.size() > kKeyMost)) return refuse("The key is none.");
  o.key = hello.key;
  // Somebody who comes again has their place already; not one who is loading.
  for (const auto& other : observers_)
    if (other.get() != &o && !other->player && !o.key.empty() && other->key == o.key) other->gone = true;
  // Reserve a place through loading. Other pending hellos still have to ask.
  const auto admitted = std::ranges::count_if(observers_, [&o](const auto& guest) { return guest->greeted && !guest->gone && (o.key.empty() || guest->key != o.key); });
  if (size_t(admitted) >= options_.most) return refuse("The server is full.");
  o.name = hello.name.substr(0, 64);
  o.greeted = true;

  Welcome w{.tick = world_.tick(), .sky = world_.sky(), .worlds = {}, .parts = parts_};
  Bytes parts;
  for (size_t i = 0; i < files_.size(); ++i) {
    const WorldId on = WorldId(i);
    Place& p = w.worlds.emplace_back(Place{world_.settings(on), false, files_[i].recipe, files_[i].planet, 0, 0, {}, world_.sea(on), {}});
    if (const auto water = world_.waterSettings(on)) p.spacing = water->spacing;
    if (const auto ground = world_.groundSpec(on)) {
      p.ground = true, p.extent = ground->extent, p.depth = ground->depth, p.seed = ground->seed;
      const auto file = std::filesystem::temp_directory_path() / ("forge-cuts-" + std::to_string(getpid()) + ".cms");
      std::string error;
      if (world_.writeCuts(file, error, on)) {
        std::ifstream in(file, std::ios::binary);
        const size_t before = parts.size();
        parts.insert(parts.end(), std::istreambuf_iterator<char>(in), {});
        p.cuts = parts.size() - before;
      }
      std::error_code ignored;
      std::filesystem::remove(file, ignored);
      if (!error.empty()) return refuse("What was dug could not be read: " + error);
    }
    const Bytes levels = world_.sharedLevels(on);
    p.levels = levels.size();
    parts.insert(parts.end(), levels.begin(), levels.end());
  }
  say(o, written(ToClient(w)));
  for (size_t at = 0; at < parts.size(); at += kPartBytes)
    say(o, written(ToClient(Part{{parts.begin() + ptrdiff_t(at), parts.begin() + ptrdiff_t(std::min(parts.size(), at + kPartBytes))}})));

  for (size_t i = 0; i < files_.size(); ++i) {
    uint64_t any = 0;
    if (auto rivers = world_.sharedRivers(any, WorldId(i)); rivers && !rivers->empty())
      say(o, written(ToClient(Rivers{WorldId(i), std::move(*rivers)})));
  }

  for (size_t i = 0; i < files_.size(); ++i)
    if (auto veins = world_.veins(WorldId(i)); !veins.empty()) say(o, written(ToClient(Veins{WorldId(i), std::move(veins)})));

  for (size_t i = 0; i < files_.size(); ++i)
    if (auto fires = world_.fires(WorldId(i)); !fires.empty()) say(o, written(ToClient(Fires{WorldId(i), std::move(fires)})));

  for (size_t i = 0; i < files_.size(); ++i)
    for (MapSheet& sheet : world_.sheets(WorldId(i))) say(o, written(ToClient(Sheets{WorldId(i), {std::move(sheet)}})));

  // Where they were, or will come in.
  o.expected = {options_.spawn, options_.on};
  if (const auto it = people_.find(o.key); !o.key.empty() && it != people_.end()) o.expected = placeOf(it->second).value_or(o.expected);
  for (const auto& other : observers_)
    if (other.get() != &o && other->player && !o.key.empty() && other->key == o.key) o.expected = placeOf(*other);
  nearby_.look(o, o.expected);
  meet(o);
  say(o, written(ToClient(Whole{})));
}

void Host::heed(Observer& o, const Steps& steps) {
  if (!o.heard.take(steps.sequence)) return;
  // Never more than was sent: it is only their word.
  o.got = std::max(o.got, std::min(steps.got, o.handed));
  for (auto packet = o.packets.begin(); packet != o.packets.end();) {
    if (steps.seen.has(packet->sequence)) {
      o.roundTrip += 0.1f * (float(world_.tick() - packet->at) - o.roundTrip);
      for (const auto& [key, changed] : packet->holds)
        if (const auto it = o.owed.find(key); it != o.owed.end() && it->second.changed <= changed) {
          o.owed.erase(it);
          // They forgot it, and so do we.
          if (key.kind == Kind::Water)
            if (const auto tile = o.water.find({key.on, nameOf(key.id)}); tile != o.water.end() && !tile->second) o.water.erase(tile);
        }
      packet = o.packets.erase(packet);
    } else if (int32_t(steps.seen.last - packet->sequence) > 32) {
      packet = o.packets.erase(packet);  // what it held is owed still
    } else {
      ++packet;
    }
  }
  if (!o.player || steps.inputs.size() > kStepsAgain) return;
  for (size_t i = 0; i < steps.inputs.size(); ++i) {
    const uint32_t n = steps.newest - uint32_t(steps.inputs.size() - 1 - i);
    // Not one from far ahead either: they come one a tick.
    if (int32_t(n - o.input) > 0 && int32_t(n - o.input) < 600) o.inputs.try_emplace(n, steps.inputs[i]);
  }
}

void Host::listen(Observer& o, std::vector<Request>& requests) {
  // No more at once than anybody means to say.
  for (int i = 0; i < 64; ++i) {
    const auto message = o.link->nextSure();
    if (!message) break;
    o.heardAt = world_.tick();
    const auto said = net::read<ToServer>(*message);
    if (!said) {
      o.gone = true;
      return;
    }
    if (const auto* hello = std::get_if<Hello>(&*said); hello && !o.greeted) greet(o, *hello);
    if (std::get_if<Ready>(&*said) && o.greeted && !o.player) {
      enter(o);
      // What is round them is there before they are.
      nearby_.look(o, placeOf(o));
      meet(o);
      say(o, written(ToClient(You{o.player})));
    }
    if (const auto* look = std::get_if<Look>(&*said); look && o.since.contains(look->machine))
      if (auto program = world_.program(look->machine)) say(o, written(ToClient(Shows{look->machine, std::move(*program)})));
    // Who it is from is not theirs to say.
    if (const auto* ask = std::get_if<Ask>(&*said); ask && o.player) {
      const uint32_t id = o.askedBefore + ask->id;
      o.asked = std::max(o.asked, id);
      requests.push_back({o.player, id, ask->action});
    }
  }
  while (const auto packet = o.link->nextFresh())
    if (const auto steps = net::read<Steps>(*packet)) heed(o, *steps), o.heardAt = world_.tick();
}

/// One input a tick, in the order they were made in.
void Host::feed(Observer& o) {
  if (!o.player) return;
  if (o.inputs.size() > kMostWaiting)
    while (o.inputs.size() > kMostWaiting / 2) o.input = o.inputs.begin()->first, o.inputs.erase(o.inputs.begin());
  if (o.inputs.empty()) {
    if (++o.starved != kStarved) return;
    const auto now = world_.player(o.player);
    if (now) world_.input(o.player, {++inputs_, 0, now->heading, now->pitch});
    return;
  }
  o.starved = 0;
  const auto [n, input] = *o.inputs.begin();
  o.inputs.erase(o.inputs.begin());
  o.input = n;
  Input in = input;
  in.sequence = ++inputs_;
  world_.input(o.player, in);
}

void Host::before(std::vector<Request>& requests) {
  for (auto& o : observers_) {
    if (o->link->closed() || world_.tick() - o->heardAt > kSilence) o->gone = true;
    if (!o->gone) listen(*o, requests);
    if (!o->gone) feed(*o);
    if (o->gone && o->player) {
      std::erase_if(requests, [&](const Request& r) { return r.player == o->player; });
      leave(*o);
    }
  }
  for (const auto& o : observers_)
    if (o->gone) nearby_.leave(*o);
  std::erase_if(observers_, [](const auto& o) { return o->gone; });

  std::vector<Spot> round;
  for (const auto& o : observers_)
    if (const auto me = o->player ? world_.player(o->player) : std::nullopt) round.push_back({me->at, me->on});
  // Water at rest is only looked at again once somebody went a tenth of that:
  // what comes near meanwhile has to be in it already.
  world_.shareWater(round, 1.2f * options_.waterReach);
}

void Host::owe(Observer& o, Key key, Tick changed) {
  if (o.since.contains(key.id)) o.owed[key].changed = changed;
}

bool Host::takeWater() {
  bool any = false;
  for (size_t i = 0; i < waterAt_.size(); ++i) {
    const WorldId on = WorldId(i);
    const uint64_t before = waterAt_[i];
    const auto tiles = world_.sharedWater(waterAt_[i], on);
    if (waterAt_[i] == before) continue;
    any = true;
    std::map<TileName, Tile> next;
    for (const WaterTile& t : tiles) {
      Tile& tile = next[{on, t.name}];
      if (auto it = water_.find({on, t.name}); it != water_.end()) tile = std::move(it->second);
      if (tile.version == t.version) continue;
      tile = {t.middle, t.version, t.wet, {t.bytes.begin(), t.bytes.end()}};
    }
    std::erase_if(water_, [on](const auto& tile) { return tile.first.first == on; });
    water_.merge(next);
  }
  return any;
}

/// Owes them the tiles that changed or came near, and that others are gone.
void Host::tellWater(Observer& o) {
  const auto me = o.player ? world_.player(o.player) : std::nullopt;
  if (!me) return;
  const Tick now = world_.tick();
  const auto owe = [&](const TileName& name) { o.owed[{Kind::Water, idOf(name.second), name.first}].changed = now; };
  for (auto it = water_.lower_bound({me->on, 0}); it != water_.end() && it->first.first == me->on; ++it) {
    const auto& [name, tile] = *it;
    if (length(tile.middle - me->at) > options_.waterReach) continue;
    const auto known = o.water.find(name);
    // New to them, or not to be forgotten after all, or not as it was.
    if (known == o.water.end() ? !tile.wet : known->second == tile.version) continue;
    o.water[name] = tile.version;
    owe(name);
  }
  for (auto& [name, version] : o.water) {
    if (!version) continue;
    // A little farther than they are told of it first, or it would come and
    // go with every step.
    const auto it = water_.find(name);
    if (it != water_.end() && name.first == me->on && length(it->second.middle - me->at) < 1.2 * options_.waterReach) continue;
    version.reset();
    owe(name);
  }
}

double Host::farOff(const Observer& o, const Key& key) const {
  const auto me = o.player ? world_.player(o.player) : std::nullopt;
  if (!me) return 0;
  if (key.id == me->holding || key.id == me->standing || key.id == me->aboard) return -1;
  constexpr double kElsewhere = 10000;
  const auto far = [&](DVec3 at, WorldId on) { return on == me->on ? length(at - me->at) : kElsewhere; };
  if (key.kind == Kind::Loose) return far(world_.loose(key.id)->pose.at, world_.on(key.id));
  if (key.kind == Kind::Player) return far(world_.player(key.id)->at, world_.on(key.id));
  if (key.kind != Kind::Water) return 0;
  // There is much of it, and nobody stumbles over it: things go first.
  const auto it = water_.find({key.on, nameOf(key.id)});
  return 20 + (it == water_.end() ? 0 : 2 * far(it->second.middle, key.on));
}

void Host::after(const Changes& changes) {
  const bool water = takeWater();
  std::vector<Bytes> all;
  // Stamps and what is taken back are for who has a world of their own: a
  // server is not sculpted.
  std::vector<Cut> cuts;
  std::ranges::copy_if(changes.cuts, std::back_inserter(cuts), [](const Cut& c) { return !c.undo && !c.stamp; });
  if (!cuts.empty()) all.push_back(written(ToClient(Cuts{std::move(cuts)})));
  for (const auto& found : changes.veins) all.push_back(written(ToClient(Veins{found.on, {found.vein}})));
  for (const WorldId on : changes.fires) all.push_back(written(ToClient(Fires{on, world_.fires(on)})));
  for (const auto& d : changes.sheets) {
    const MapSheet* sheet = d.edit ? nullptr : world_.sheet(d.on, d.sheet);
    if (d.edit) all.push_back(written(ToClient(Marked{d.on, d.sheet, *d.edit})));
    else if (sheet) all.push_back(written(ToClient(Sheets{d.on, {*sheet}})));
  }
  if (changes.sky) all.push_back(written(ToClient(Heavens{world_.sky()})));
  for (const auto& l : changes.levels) all.push_back(written(ToClient(Levels{l.on, l.change})));
  if (changes.tick % kRivers == 0)
    for (size_t i = 0; i < riversAt_.size(); ++i)
      if (auto rivers = world_.sharedRivers(riversAt_[i], WorldId(i))) all.push_back(written(ToClient(Rivers{WorldId(i), std::move(*rivers)})));
  for (const EntityId id : changes.removed) nearby_.take(id), seen_.erase(id), stowed_.erase(id);
  for (const EntityId id : changes.added) put(id);
  const auto changed = [&](Kind kind, EntityId id) {
    for (Nearby::Watcher* w : nearby_.watching(id)) owe(static_cast<Observer&>(*w), {kind, id}, changes.tick);
  };
  for (const auto& [id, state] : changes.loose) {
    nearby_.put(id, {state.pose.at, state.on}, 0);
    if (!state.aboard) stowed_.erase(id);
    else if (std::exchange(stowed_[id], state.aboard) == state.aboard) continue;
    changed(Kind::Loose, id);
  }
  for (const auto& of : changes.ships) changed(Kind::Ship, of.id);
  for (auto [id, state] : changes.players) {
    nearby_.put(id, {state.at, state.on}, 0);
    if (state.aboard) state = playerOf(id).value_or(state);
    state.input = 0;
    if (const auto [it, fresh] = seen_.try_emplace(id, state); fresh || it->second != state) it->second = state, changed(Kind::Player, id);
  }
  for (const auto& of : changes.machines) changed(Kind::Machine, of.id);
  for (const EntityId id : changes.readings) {
    const auto screen = world_.screen(id);
    if (!screen || written(screen->readings).size() <= kLongReadings) {
      changed(Kind::Screen, id);
      continue;
    }
    const Bytes message = written(ToClient(LongReadings{id, world_.tick(), screen->readings}));
    for (Nearby::Watcher* w : nearby_.watching(id))
      if (static_cast<Observer*>(w)->since.contains(id)) say(static_cast<Observer&>(*w), message);
  }
  for (const EntityId id : changes.screens)
    for (Nearby::Watcher* w : nearby_.watching(id))
      if (const auto screen = world_.screen(id); screen && static_cast<Observer*>(w)->since.contains(id)) say(static_cast<Observer&>(*w), written(ToClient(Screens{id, screen->layout})));
  for (auto& each : observers_) {
    Observer& o = *each;
    if (!o.greeted) continue;
    for (const Bytes& message : all) say(o, message);
    if (o.player && std::ranges::find(changes.heard, o.player) != changes.heard.end()) say(o, written(ToClient(Tuned{world_.stations(o.player)})));
    nearby_.look(o, placeOf(o));
    meet(o);
    for (const Result& r : changes.results)
      if (r.player == o.player && r.request > o.askedBefore) say(o, written(ToClient(Answer{r.request - o.askedBefore, r.outcome, r.tick, r.part})));
    if (water || changes.tick % 15 == 0) tellWater(o);
    tell(o);
  }
}

bool Host::write(Writer& w, const Observer& o, const Key& key) const {
  Kind kind = key.kind;
  EntityId id = key.id;
  if (kind == Kind::Water) {
    const TileName name{key.on, nameOf(id)};
    WorldId on = key.on;
    const auto tile = water_.find(name);
    const auto known = o.water.find(name);
    const bool there = tile != water_.end() && tile->second.wet && known != o.water.end() && known->second;
    Bytes bytes = there ? tile->second.bytes : Bytes{};
    io(w, kind), io(w, id), io(w, on), io(w, bytes);
    return true;
  }
  const auto put = [&](auto state) {
    if (!state) return false;
    io(w, kind), io(w, id), io(w, *state);
    return true;
  };
  switch (kind) {
    case Kind::Loose: return put(looseOf(id));
    case Kind::Player: return put(playerOf(id));
    case Kind::Ship: return put(world_.ship(id));
    case Kind::Machine: return put(world_.machine(id));
    case Kind::Screen: {
      const auto screen = world_.screen(id);
      // One that never fits would hold up all others.
      return put(screen && written(screen->readings).size() <= kLongReadings ? std::optional(screen->readings) : std::nullopt);
    }
    case Kind::Water: break;
  }
  return false;
}

void Host::tell(Observer& o) {
  const Tick now = world_.tick();
  // A second's worth at most is saved up.
  o.budget = std::min(o.budget + options_.bytesPerSecond / kTickRate, options_.bytesPerSecond / 4);

  if (now % options_.every == 0) {
    const Tick again = Tick(o.roundTrip * 1.5f) + options_.every;
    std::vector<std::pair<double, Key>> due;
    for (const auto& [key, owed] : o.owed) {
      if (key.kind != Kind::Water && o.got < o.since.at(key.id)) continue;  // it does not know of it yet
      if (owed.changed <= owed.sent && now < owed.at + again) continue;
      const double far = farOff(o, key);
      // The longer it was not told of, the sooner; nearer things first.
      due.push_back({double(now - owed.at) / (1 + std::max(far, 0.0) / 20) + (far < 0 ? 1e9 : 0), key});
    }
    std::ranges::sort(due, std::greater{}, &std::pair<double, Key>::first);

    size_t next = 0;
    do {
      Fresh head{++o.sequence, now, o.input, uint8_t(std::min<size_t>(o.inputs.size(), 255)), {}, {}};
      if (next == 0 && o.player) head.gait = world_.gait(o.player);
      if (head.gait && head.gait->helm) head.flight = world_.flight(head.gait->aboard);
      Writer w;
      io(w, head);
      Packet packet{o.sequence, now, {}};
      for (; next < due.size(); ++next) {
        const size_t before = w.bytes.size();
        if (!write(w, o, due[next].second)) continue;
        if (w.bytes.size() > kFreshBytes) {
          w.bytes.resize(before);
          break;
        }
        Owed& owed = o.owed[due[next].second];
        owed.sent = owed.changed, owed.at = now;
        packet.holds.push_back({due[next].second, owed.changed});
      }
      o.budget -= double(w.bytes.size()), o.sent += w.bytes.size();
      o.link->fresh(std::move(w.bytes));
      o.packets.push_back(std::move(packet));
    } while (next < due.size() && o.budget > 0);
  }

  // What is left goes to what can wait, and only so much at once: a long
  // queue in the network would hold up everything else.
  while (!o.queue.empty() && o.budget > 0 && (o.handed - o.got < kUnread)) {
    Bytes message = std::move(o.queue.front());
    o.queue.pop_front();
    o.budget -= double(message.size()), o.handed += message.size(), o.sent += message.size();
    if (!o.link->sure(std::move(message))) o.gone = true;
  }
}

std::vector<Host::Guest> Host::guests() const {
  std::vector<Guest> out;
  for (const auto& o : observers_)
    out.push_back({o->name, o->player, o->queued - o->got, o->owed.size(), o->since.size(), o->roundTrip, uint32_t(o->inputs.size()), o->sent});
  return out;
}

// MARK: Kept

template <class A>
void io(A& a, Host::Person& p) { io(a, p.key), io(a, p.name), io(a, p.at), io(a, p.heading), io(a, p.pitch), io(a, p.on), io(a, p.aboard), io(a, p.seat); }

namespace {
struct Kept {
  uint32_t version = 1;
  std::vector<Host::Person> people;
};
template <class A>
void io(A& a, Kept& k) { io(a, k.version), io(a, k.people); }
}  // namespace

bool writePeople(const std::filesystem::path& file, std::vector<Host::Person> people) {
  const auto fresh = file.string() + ".new";
  const Bytes bytes = written(Kept{.people = std::move(people)});
  const int out = open(fresh.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (out < 0) return false;
  size_t done = 0;
  while (done < bytes.size()) {
    const ssize_t n = ::write(out, bytes.data() + done, bytes.size() - done);
    if (n <= 0) break;
    done += size_t(n);
  }
  const bool good = close(out) == 0 && done == bytes.size();
  std::error_code wrong;
  if (good) std::filesystem::rename(fresh, file, wrong);
  return good && !wrong;
}

std::vector<Host::Person> readPeople(const std::filesystem::path& file, std::string& error) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return {};  // nobody was ever here
  const Bytes bytes(std::istreambuf_iterator<char>(in), {});
  auto kept = net::read<Kept>(bytes);
  if (!kept || kept->version != 1) {
    error = file.string() + " makes no sense";
    return {};
  }
  return std::move(kept->people);
}

}  // namespace forge::net
