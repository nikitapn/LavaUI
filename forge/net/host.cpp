#include "forge/net/host.hpp"

#include <unistd.h>
#include <xxhash.h>

#include <algorithm>
#include <fstream>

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

Host::Host(Simulation& world, Options options) : world_(world), options_(options) {
  if (const auto ground = world.groundSpec()) {
    if (!ground->recipe.empty()) recipe_ = contentOf(ground->recipe);
    if (!ground->planet.empty()) planet_ = contentOf(ground->planet);
  }
}

Host::~Host() {
  for (const auto& o : observers_)
    if (o->player) world_.remove(o->player);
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

Added::One Host::described(EntityId id) const {
  Added::One one{id, world_.thing(id).value_or(PersonSpec{}), world_.loose(id), world_.player(id), world_.machine(id)};
  return one;
}

void Host::greet(Observer& o, const Hello& hello) {
  const auto refuse = [&](std::string why) {
    o.link->sure(written(ToClient(Refused{std::move(why)})));
    o.gone = true;
  };
  if (hello.version != kVersion)
    return refuse("The server speaks version " + std::to_string(kVersion) + " and you speak " + std::to_string(hello.version) + ".");
  // Reserve a place through loading. Other pending hellos still have to ask.
  const auto admitted = std::ranges::count_if(observers_, [](const auto& guest) { return guest->greeted && !guest->gone; });
  if (size_t(admitted) >= options_.most) return refuse("The server is full.");
  o.name = hello.name.substr(0, 64);
  o.greeted = true;

  Welcome w{.tick = world_.tick(), .gravity = world_.settings().gravity, .planetRadius = world_.settings().planetRadius, .ground = false,
            .recipe = recipe_, .planet = planet_, .extent = 0, .depth = 0, .seed = {}, .sea = world_.sea(), .spacing = {}, .cuts = 0};
  if (const auto water = world_.waterSettings()) w.spacing = water->spacing;
  Bytes cuts;
  if (const auto ground = world_.groundSpec()) {
    w.ground = true, w.extent = ground->extent, w.depth = ground->depth, w.seed = ground->seed;
    const auto file = std::filesystem::temp_directory_path() / ("forge-cuts-" + std::to_string(getpid()) + ".cms");
    std::string error;
    if (world_.writeCuts(file, error)) {
      std::ifstream in(file, std::ios::binary);
      cuts.assign(std::istreambuf_iterator<char>(in), {});
    }
    std::error_code ignored;
    std::filesystem::remove(file, ignored);
    if (!error.empty()) return refuse("What was dug could not be read: " + error);
  }
  w.cuts = cuts.size();
  say(o, written(ToClient(w)));
  for (size_t at = 0; at < cuts.size(); at += kPartBytes)
    say(o, written(ToClient(Part{{cuts.begin() + ptrdiff_t(at), cuts.begin() + ptrdiff_t(std::min(cuts.size(), at + kPartBytes))}})));

  // Some at a time: the ones that things are tied to come before the ties.
  auto all = world_.everything();
  std::ranges::stable_partition(all, [&](EntityId id) { return !std::holds_alternative<CableSpec>(world_.thing(id).value_or(PersonSpec{})); });
  Added some{world_.tick(), {}};
  size_t bytes = 0;
  const auto flush = [&] {
    if (some.things.empty()) return;
    say(o, written(ToClient(some)));
    for (const auto& one : some.things) o.since[one.id] = o.queued;
    some.things.clear(), bytes = 0;
  };
  for (const EntityId id : all) {
    auto one = described(id);
    bytes += written(one).size();
    some.things.push_back(std::move(one));
    if (bytes > kPartBytes) flush();
  }
  flush();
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
          if (key.first == Kind::Water)
            if (const auto tile = o.water.find(nameOf(key.second)); tile != o.water.end() && !tile->second) o.water.erase(tile);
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
      o.player = world_.join(options_.spawn, options_.heading);
      say(o, written(ToClient(You{o.player})));
    }
    // Who it is from is not theirs to say.
    if (const auto* ask = std::get_if<Ask>(&*said); ask && o.player) requests.push_back({o.player, ask->id, ask->action});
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
      world_.remove(std::exchange(o->player, {}));
    }
  }
  std::erase_if(observers_, [](const auto& o) { return o->gone; });

  std::vector<DVec3> round;
  for (const auto& o : observers_)
    if (const auto me = o->player ? world_.player(o->player) : std::nullopt) round.push_back(me->at);
  // Water at rest is only looked at again once somebody went a tenth of that:
  // what comes near meanwhile has to be in it already.
  world_.shareWater(std::move(round), 1.2f * options_.waterReach);
}

void Host::owe(Observer& o, Key key, Tick changed) {
  if (o.since.contains(key.second)) o.owed[key].changed = changed;
}

/// What is new of the water.
void Host::takeWater() {
  const uint64_t before = waterAt_;
  const auto tiles = world_.sharedWater(waterAt_);
  if (waterAt_ == before) return;
  std::map<uint64_t, Tile> next;
  for (const WaterTile& t : tiles) {
    Tile& tile = next[t.name];
    if (auto it = water_.find(t.name); it != water_.end()) tile = std::move(it->second);
    if (tile.version == t.version) continue;
    tile = {t.middle, t.version, t.wet, {t.bytes.begin(), t.bytes.end()}};
  }
  water_ = std::move(next);
}

/// Owes them the tiles that changed or came near, and that others are gone.
void Host::tellWater(Observer& o) {
  const auto me = o.player ? world_.player(o.player) : std::nullopt;
  if (!me) return;
  const Tick now = world_.tick();
  for (const auto& [name, tile] : water_) {
    if (length(tile.middle - me->at) > options_.waterReach) continue;
    const auto known = o.water.find(name);
    // New to them, or not to be forgotten after all, or not as it was.
    if (known == o.water.end() ? !tile.wet : known->second == tile.version) continue;
    o.water[name] = tile.version;
    o.owed[{Kind::Water, idOf(name)}].changed = now;
  }
  for (auto& [name, version] : o.water) {
    if (!version) continue;
    // A little farther than they are told of it first, or it would come and
    // go with every step.
    const auto it = water_.find(name);
    if (it != water_.end() && length(it->second.middle - me->at) < 1.2 * options_.waterReach) continue;
    version.reset();
    o.owed[{Kind::Water, idOf(name)}].changed = now;
  }
}

double Host::farOff(const Observer& o, const Key& key) const {
  const auto me = o.player ? world_.player(o.player) : std::nullopt;
  if (!me) return 0;
  if (key.second == me->holding || key.second == me->standing) return -1;
  if (key.first == Kind::Loose) return length(world_.loose(key.second)->pose.at - me->at);
  if (key.first == Kind::Player) return length(world_.player(key.second)->at - me->at);
  if (key.first != Kind::Water) return 0;
  // There is much of it, and nobody stumbles over it: things go first.
  const auto it = water_.find(nameOf(key.second));
  return 20 + (it == water_.end() ? 0 : 2 * length(it->second.middle - me->at));
}

void Host::after(const Changes& changes) {
  const uint64_t water = waterAt_;
  takeWater();
  std::vector<Bytes> all;
  if (!changes.removed.empty()) all.push_back(written(ToClient(Removed{changes.tick, changes.removed})));
  if (!changes.cuts.empty()) all.push_back(written(ToClient(Cuts{changes.cuts})));
  std::vector<std::pair<EntityId, Bytes>> added;
  for (const EntityId id : changes.added) {
    Added one{changes.tick, {}};
    one.things.push_back(described(id));
    added.emplace_back(id, written(ToClient(one)));
  }
  for (const EntityId id : changes.removed) seen_.erase(id);
  std::vector<EntityId> moved;
  for (auto [id, state] : changes.players) {
    state.input = 0;
    if (const auto [it, fresh] = seen_.try_emplace(id, state); fresh || it->second != state) it->second = state, moved.push_back(id);
  }
  for (auto& each : observers_) {
    Observer& o = *each;
    if (!o.greeted) continue;
    for (const Bytes& message : all) say(o, message);
    for (const EntityId id : changes.removed) {
      o.since.erase(id);
      for (const Kind kind : {Kind::Loose, Kind::Player, Kind::Machine}) o.owed.erase({kind, id});
    }
    for (const auto& [id, message] : added)
      if (!o.since.contains(id)) say(o, message), o.since[id] = o.queued;
    for (const auto& of : changes.loose) owe(o, {Kind::Loose, of.id}, changes.tick);
    for (const EntityId id : moved) owe(o, {Kind::Player, id}, changes.tick);
    for (const auto& of : changes.machines) owe(o, {Kind::Machine, of.id}, changes.tick);
    for (const Result& r : changes.results)
      if (r.player == o.player) say(o, written(ToClient(Answer{r.request, r.outcome, r.tick})));
    if (waterAt_ != water || changes.tick % 15 == 0) tellWater(o);
    tell(o);
  }
}

bool Host::write(Writer& w, const Observer& o, const Key& key) const {
  if (key.first == Kind::Water) {
    Kind kind = key.first;
    EntityId id = key.second;
    const auto tile = water_.find(nameOf(id));
    const auto known = o.water.find(nameOf(id));
    const bool there = tile != water_.end() && tile->second.wet && known != o.water.end() && known->second;
    Bytes bytes = there ? tile->second.bytes : Bytes{};
    io(w, kind), io(w, id), io(w, bytes);
    return true;
  }
  const auto put = [&](auto state) {
    if (!state) return false;
    Kind kind = key.first;
    EntityId id = key.second;
    io(w, kind), io(w, id), io(w, *state);
    return true;
  };
  switch (key.first) {
    case Kind::Loose: return put(world_.loose(key.second));
    case Kind::Player: return put(world_.player(key.second));
    case Kind::Machine: return put(world_.machine(key.second));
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
      if (key.first != Kind::Water && o.got < o.since.at(key.second)) continue;  // it does not know of it yet
      if (owed.changed <= owed.sent && now < owed.at + again) continue;
      const double far = farOff(o, key);
      // The longer it was not told of, the sooner; nearer things first.
      due.push_back({double(now - owed.at) / (1 + std::max(far, 0.0) / 20) + (far < 0 ? 1e9 : 0), key});
    }
    std::ranges::sort(due, std::greater{}, &std::pair<double, Key>::first);

    size_t next = 0;
    do {
      Fresh head{++o.sequence, now, o.input, uint8_t(std::min<size_t>(o.inputs.size(), 255)), {}};
      if (next == 0 && o.player) head.gait = world_.gait(o.player);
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
    out.push_back({o->name, o->player, o->queued - o->got, o->owed.size(), o->roundTrip, uint32_t(o->inputs.size()), o->sent});
  return out;
}

}  // namespace forge::net
