#pragma once
// What a client and a server say to each other. "Sure" messages all arrive, in
// order. "Fresh" packets may be lost, late or in another order, and fit one
// datagram: whatever is in them is sent again until somebody has seen it, or
// something newer.
#include "forge/net/wire.hpp"

namespace forge::net {

/// Another one is another protocol: nobody plays together across it.
constexpr uint32_t kVersion = 25;
/// The most a fresh packet holds. NPRPC sends up to 1286 bytes in a datagram
/// with what it adds itself.
constexpr size_t kFreshBytes = 1100;
/// Parts of something larger, on the sure way.
constexpr size_t kPartBytes = 16 << 10;

// MARK: Client, sure

struct Hello {
  uint32_t version = kVersion;
  std::string name;
  /// To come back as who one was (key.hpp). Without one, one is new.
  Bytes key;
};
/// It has the world, and wants to be in it.
struct Ready {};
struct Ask {
  uint32_t id = 0;
  Action action;
};

/// How a controller's program is, answered once.
struct Look {
  EntityId machine;
};

// MARK: Server, sure

struct Refused {
  std::string why;
};
/// A file of the world both have to have.
struct Content {
  std::string name;
  uint64_t bytes = 0, hash = 0;
};
struct Place {
  WorldSettings settings;
  bool ground = false;
  std::optional<Content> recipe, planet;
  float extent = 0;
  int depth = 0;
  std::optional<uint32_t> seed;
  std::optional<double> sea;
  /// The columns of the flood, m, when there is one.
  std::optional<double> spacing;
  /// How many bytes come next, in Parts: of what was dug, and then of how high
  /// the lakes stand.
  uint64_t cuts = 0, levels = 0;
};
struct Welcome {
  Tick tick = 0;
  std::optional<Sky> sky;
  /// Their Parts come one world after the other.
  std::vector<Place> worlds;
  /// What can be built there.
  std::optional<Content> parts{};
};
struct Part {
  Bytes bytes;
};
struct Added {
  Tick tick = 0;
  struct One {
    EntityId id;
    WorldId on = 0;
    Thing thing;
    std::optional<LooseState> loose;
    std::optional<PlayerState> player;
    std::optional<MachineState> machine;
    std::optional<ShipState> ship{};
    /// Which part a machine is.
    PartRef part{};
    std::optional<ScreenState> screen{};
    std::optional<Guise> guise{};
    /// The file that its shape is out of, for the pictures on it, and which of
    /// its meshes: who has the same one draws that.
    std::optional<Content> model{};
    uint32_t mesh = 0;
  };
  std::vector<One> things;
};
/// All that was there when they came has been said.
struct Whole {};
struct Removed {
  Tick tick = 0;
  std::vector<EntityId> ids;
};
struct Cuts {
  std::vector<Cut> cuts;
};
/// How the lakes stand now, by how they stood before.
struct Levels {
  WorldId on = 0;
  Bytes change;
};
/// Ore that was laid bare.
struct Veins {
  WorldId on = 0;
  std::vector<Vein> veins;
};
/// What burns there, all of it.
struct Fires {
  WorldId on = 0;
  std::vector<Fire> fires;
};
/// Whole maps, and what is done to one after that.
struct Sheets {
  WorldId on = 0;
  std::vector<MapSheet> sheets;
};
struct Marked {
  WorldId on = 0;
  uint32_t sheet = 0;
  MapEdit edit;
};
/// What the receiver of who gets this has.
struct Tuned {
  std::vector<Station> stations;
};
/// How the rivers differ from when they rest, all of it.
struct Rivers {
  WorldId on = 0;
  Bytes changes;
};
/// Another one from now on, or none. While it goes on nothing is said of it.
struct Heavens {
  std::optional<Sky> sky;
};
/// Who they are.
struct You {
  EntityId player;
};
struct Answer {
  uint32_t id = 0;
  Outcome outcome = Outcome::Done;
  Tick tick = 0;
  PartRef part{};
};

struct Shows {
  EntityId machine;
  ProgramState program;
};

/// What a touchscreen shows, and its readings apart from it: these change
/// ten times a second.
struct Screens {
  EntityId machine;
  ScreenLayout layout;
};
/// What one shows, when that is too much for a fresh packet: the cores of
/// deep drills.
struct LongReadings {
  EntityId machine;
  Tick tick = 0;
  std::vector<Reading> readings;
};
constexpr size_t kLongReadings = 500;

using ToServer = std::variant<Hello, Ready, Ask, Look>;
using ToClient = std::variant<Refused, Welcome, Part, Added, Whole, Removed, Cuts, You, Answer, Levels, Rivers, Heavens, Shows, Screens, LongReadings, Veins, Fires, Sheets, Marked, Tuned>;

template <class A>
void io(A& a, Orbit& o) {
  io(a, o.semiMajor), io(a, o.eccentricity), io(a, o.inclination), io(a, o.ascendingNode), io(a, o.periapsis), io(a, o.phase);
}
template <class A>
void io(A& a, CelestialBody& b) {
  io(a, b.name), io(a, b.parent), io(a, b.orbit), io(a, b.radius), io(a, b.mu), io(a, b.color[0]), io(a, b.color[1]), io(a, b.color[2]), io(a, b.node);
}
template <class A>
void io(A& a, Sky& s) { io(a, s.bodies), io(a, s.home), io(a, s.dayLength), io(a, s.tilt), io(a, s.speed), io(a, s.time), io(a, s.since); }
template <class A>
void io(A& a, Hello& m) { io(a, m.version), io(a, m.name), io(a, m.key); }
template <class A>
void io(A&, Ready&) {}
template <class A>
void io(A& a, Ask& m) { io(a, m.id), io(a, m.action); }
template <class A>
void io(A& a, Look& m) { io(a, m.machine); }
template <class A>
void io(A& a, Shows& m) { io(a, m.machine), io(a, m.program); }
template <class A>
void io(A& a, Screens& m) { io(a, m.machine), io(a, m.layout); }
template <class A>
void io(A& a, LongReadings& m) { io(a, m.machine), io(a, m.tick), io(a, m.readings), needs(a, m.readings.size() <= ScreenLayout::kMost); }
template <class A>
void io(A& a, Refused& m) { io(a, m.why); }
template <class A>
void io(A& a, Content& m) { io(a, m.name), io(a, m.bytes), io(a, m.hash); }
template <class A>
void io(A& a, WorldSettings& w) {
  io(a, w.gravity), io(a, w.planetRadius), io(a, w.name), io(a, w.node), io(a, w.airless);  // its body follows from the sky
}
template <class A>
void io(A& a, Place& m) {
  io(a, m.settings), io(a, m.ground), io(a, m.recipe), io(a, m.planet), io(a, m.extent), io(a, m.depth), io(a, m.seed);
  io(a, m.sea), io(a, m.spacing), io(a, m.cuts), io(a, m.levels);
}
template <class A>
void io(A& a, Welcome& m) { io(a, m.tick), io(a, m.sky), io(a, m.worlds), io(a, m.parts); }
template <class A>
void io(A& a, Part& m) { io(a, m.bytes); }
template <class A>
void io(A& a, Added::One& m) { io(a, m.id), io(a, m.on), io(a, m.thing), io(a, m.loose), io(a, m.player), io(a, m.machine), io(a, m.ship), io(a, m.part), io(a, m.screen), io(a, m.guise), io(a, m.model), io(a, m.mesh); }
template <class A>
void io(A& a, Added& m) { io(a, m.tick), io(a, m.things); }
template <class A>
void io(A&, Whole&) {}
template <class A>
void io(A& a, Removed& m) { io(a, m.tick), io(a, m.ids); }
template <class A>
void io(A& a, Cuts& m) { io(a, m.cuts); }
template <class A>
void io(A& a, Levels& m) { io(a, m.on), io(a, m.change); }
template <class A>
void io(A& a, Rivers& m) { io(a, m.on), io(a, m.changes); }
template <class A>
void io(A& a, Veins& m) { io(a, m.on), io(a, m.veins); }
template <class A>
void io(A& a, Fire& f) { io(a, f.at), io(a, f.size), needs(a, f.size > 0 && f.size <= 100); }
template <class A>
void io(A& a, Fires& m) { io(a, m.on), io(a, m.fires); }
template <class A>
void io(A& a, Sheets& m) { io(a, m.on), io(a, m.sheets); }
template <class A>
void io(A& a, Tuned& m) { io(a, m.stations); }
template <class A>
void io(A& a, Marked& m) { io(a, m.on), io(a, m.sheet), io(a, m.edit); }
template <class A>
void io(A& a, Heavens& m) { io(a, m.sky); }
template <class A>
void io(A& a, You& m) { io(a, m.player); }
template <class A>
void io(A& a, Answer& m) { io(a, m.id), io(a, m.outcome), io(a, m.tick), io(a, m.part); }

template <class M>
Bytes written(M message) {
  Writer w;
  io(w, message);
  return std::move(w.bytes);
}
template <class M>
std::optional<M> read(std::span<const uint8_t> bytes) {
  Reader r(bytes);
  M message;
  io(r, message);
  return r.done() ? std::optional(std::move(message)) : std::nullopt;
}

// MARK: Fresh

/// Which of the other side's packets came: the last, and the 32 before it.
struct Seen {
  uint32_t last = 0, before = 0;

  /// False when it came before, or is too old to say.
  bool take(uint32_t sequence) {
    const int32_t ahead = int32_t(sequence - last);
    if (ahead > 0) {
      before = ahead < 32 ? before << ahead : 0;
      if (last && ahead <= 32) before |= 1u << (ahead - 1);
      last = sequence;
      return true;
    }
    if (ahead == 0 || ahead < -32) return false;
    const uint32_t bit = 1u << (-ahead - 1), had = before;
    before |= bit;
    return !(had & bit);
  }
  bool has(uint32_t sequence) const {
    const int32_t behind = int32_t(last - sequence);
    return last && (behind == 0 || (behind > 0 && behind <= 32 && (before >> (behind - 1) & 1)));
  }
};
template <class A>
void io(A& a, Seen& s) { io(a, s.last), a.raw(&s.before, 4); }

/// What somebody held down, one a tick, the last of them again and again so
/// that a lost packet loses none.
struct Steps {
  uint32_t sequence = 0;
  Seen seen;
  /// How much of the sure way was read, bytes in all.
  uint64_t got = 0;
  /// The last of them has the number `newest`.
  uint32_t newest = 0;
  std::vector<Input> inputs;
};
constexpr size_t kStepsAgain = 12;
template <class A>
void io(A& a, Steps& m) { io(a, m.sequence), io(a, m.seen), io(a, m.got), io(a, m.newest), io(a, m.inputs); }

/// What begins each fresh packet of a server. Records follow until it ends:
/// a kind, an id, and how that is at this tick.
struct Fresh {
  uint32_t sequence = 0;
  Tick tick = 0;
  /// Their own: up to which input that is, how many more wait, and where it
  /// got them.
  uint32_t input = 0;
  uint8_t waiting = 0;
  std::optional<Gait> gait;
  /// Of the ship whose helm they have.
  std::optional<Flight> flight{};
};
template <class A>
void io(A& a, Fresh& m) { io(a, m.sequence), io(a, m.tick), io(a, m.input), io(a, m.waiting), io(a, m.gait), io(a, m.flight); }

/// Whoever and whatever is aboard a ship is told of by the place in its space.
/// Water: a tile's name for an id, which world it is in, and its bytes. None: it is dry, or too far
/// off to be told of any more, and not to be shown.
enum class Kind : uint8_t { Loose, Player, Machine, Water, Ship, Screen };

}  // namespace forge::net
