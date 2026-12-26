#pragma once
// What everybody who knows of a Forge world agrees on: who and what is in it,
// what can be asked of it, and what it answers. Plain values: they are kept,
// compared and, later, sent. No handle of a registry, a solver or a GPU.
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "forge/geology.hpp"
#include "forge/map.hpp"
#include "forge/math.hpp"
#include "forge/parts.hpp"
#include "forge/screen.hpp"

namespace forge {

/// Whole ticks of 1/60 s. Nothing in a world goes by any other time.
using Tick = uint64_t;
constexpr int kTickRate = 60;
constexpr float kTickSeconds = 1.0f / kTickRate;

/// One of the worlds there are, counted from 0. Every place is in the space of
/// one of them, which turns and flies with it: what lies there does not move
/// when its world does.
using WorldId = uint8_t;
constexpr size_t kMostWorlds = 16;

/// Something in the world, given out by whoever has the say over it. A slot is
/// used again under another generation, so an id is never taken for what came
/// after. Generation 0 is nothing at all.
struct EntityId {
  uint32_t index = 0;
  uint32_t generation = 0;
  explicit constexpr operator bool() const { return generation != 0; }
  friend constexpr auto operator<=>(EntityId, EntityId) = default;
};


/// What a player holds down.
enum Keys : uint16_t {
  kForward = 1 << 0,
  kBackward = 1 << 1,
  kLeft = 1 << 2,
  kRight = 1 << 3,
  kUp = 1 << 4,
  kDown = 1 << 5,
  kBoost = 1 << 6,
  /// Of a ship.
  kRollLeft = 1 << 7,
  kRollRight = 1 << 8,
};

/// Replaceable: only the newest counts, until the next one comes.
struct Input {
  uint32_t sequence = 0;
  uint16_t keys = 0;
  /// Where they look: along the ground, and up from it in radians.
  Vec3 heading{0, 0, 1};
  float pitch = 0;
  /// At a ship's helm: how far it is to turn this tick, to the left and up,
  /// radians.
  float yaw = 0, nod = 0;
};

/// Takes something loose into the hands.
struct Lift {
  EntityId thing;
};
/// Puts what is carried down, or throws it where they look.
struct LetGo {
  bool throwing = false;
};
/// Turns a machine on or off, by hand.
struct Switch {
  EntityId machine;
  bool on = true;
};
/// Takes the helm of a ship one stands in, looking at it.
struct Helm {
  EntityId ship;
};
/// Steps back from it, once the ship stands.
struct LeaveHelm {};
/// Has the ship one flies put itself down, or not any more.
struct SetDown {
  bool on = true;
};
/// How far a gate or a valve is to be open, 0 to 1.
struct Set {
  EntityId machine;
  float open = 0;
};
/// Puts a part on the grid of a construct, or begins one at `pose`.
struct Build {
  uint32_t construct = 0;
  Pose pose{};
  std::string kind{};
  Cell cell{};
  uint8_t rot = 0;
  uint8_t material = 0;
};
/// Several at once, all of them or none: a row of walls, or a pipe, which may
/// take the place of what was there.
struct Assemble {
  uint32_t construct = 0;
  Pose pose{};
  std::vector<uint32_t> away{};
  /// Their numbers are for the world to give, and 0 here. One that was taken
  /// away comes back under its own: a machine as it was set, with its program,
  /// its screen and its cables.
  std::vector<Piece> put{};
};
constexpr size_t kMostAtOnce = 256;
/// Takes it away again, with the cables on it.
struct Unbuild {
  PartRef part;
};
/// Ties a cable between two machines, or takes it away.
struct Tie {
  EntityId a, b;
  int aSide = 0, bSide = 0;
  bool on = true;
};
/// Has a controller run a program, or stop. Without a source it is the one it
/// has. Whether that can be compiled is seen later, in how it is.
struct Program {
  EntityId machine;
  bool run = true;
  std::string source{};
  /// What other programs know it by, if that is to change.
  std::optional<std::string> name{};
  /// Only forgets what it has printed; all else here is of no account then.
  bool wipe = false;
};
constexpr size_t kLongestProgram = 64 << 10;
/// Touches a screen, at a point of it.
struct Press {
  EntityId machine;
  float x = 0, y = 0;
};
/// What a screen shows from now on, or without it what one shows by itself.
struct Design {
  EntityId machine;
  std::optional<ScreenLayout> layout{};
};
/// Does something to the map on a survey board, or without one to the sheet
/// that somebody has in their hands.
struct Draw {
  EntityId board;
  MapEdit edit;
  uint32_t sheet = 0;
};
/// What somebody has out of their pocket, for all to see.
enum class InHand : uint8_t { None, Receiver, Map };

/// Takes something out of the pocket, or puts it away. The receiver listens
/// while it is out. The map is that of where one stands, and a blank one if
/// nobody made any there yet.
struct TakeOut {
  InHand what = InHand::None;
};
using Action = std::variant<Lift, LetGo, Switch, Helm, LeaveHelm, SetDown, Set, Build, Assemble, Unbuild, Tie, Program, Press, Design, Draw, TakeOut>;

struct Request {
  EntityId player;
  /// Counts up from 1 for each player. Sent again, it is answered again and
  /// not done again.
  uint32_t id = 0;
  Action action;
};

enum class Outcome : uint8_t {
  Done,
  /// Too old to say any more whether it was done.
  Forgotten,
  NoSuchPlayer,
  NoSuchThing,
  /// Somebody else has it.
  Taken,
  TooFar,
  TooHeavy,
  HandsFull,
  HandsEmpty,
  /// Not in a ship that flies.
  Aloft,
  NotAtHelm,
  /// Something is built there.
  NoRoom,
  /// Somebody stands there.
  InTheWay,
  /// Only a transformer goes between two voltages.
  WrongVolts,
  CableTooLong,
  /// It has too little of it to work.
  NoPower,
  /// One line of pipes is for one of water, oil and what comes from a well.
  WrongPipe,
  /// A wellhead only fits on the casing that an oil rig leaves.
  NoWell,
};
constexpr Outcome kLastOutcome = Outcome::NoWell;

struct Result {
  EntityId player;
  uint32_t request = 0;
  Outcome outcome = Outcome::Done;
  /// When it was looked into, for one sent again the first time.
  Tick tick = 0;
  /// What was built.
  PartRef part{};
  friend constexpr bool operator==(const Result&, const Result&) = default;
};

struct LooseState {
  Pose pose;
  Vec3 velocity;
  Vec3 spin;
  bool asleep = false;
  WorldId on = 0;
  /// The ship it flies along in.
  EntityId aboard{};
  friend constexpr bool operator==(const LooseState&, const LooseState&) = default;
};

/// A beacon, as a receiver has it.
struct Station {
  PartRef part{};
  std::string call{};
  float bearing = 0;  ///< from it to who listens, 0 to 360
  float signal = 0;   ///< 0 to 1
  friend bool operator==(const Station&, const Station&) = default;
};

struct PlayerState {
  /// Between the feet.
  DVec3 at;
  Vec3 velocity;
  Vec3 up{0, 1, 0};
  Vec3 heading{0, 0, 1};
  float pitch = 0;
  bool onGround = false;
  bool swimming = false;
  /// The loose thing underfoot, and the one in the hands.
  EntityId standing;
  EntityId holding;
  InHand carries = InHand::None;
  uint32_t input = 0;
  WorldId on = 0;
  /// The ship they are held in, while it flies or they are at its helm.
  EntityId aboard{};
  bool helm = false;
  friend constexpr bool operator==(const PlayerState&, const PlayerState&) = default;
};

struct ShipState {
  EntityId pilot;
  bool engines = false;
  /// It puts itself down.
  bool landing = false;
  /// How hard its engines and lifters blow, 0 to 1.
  float push = 0, lift = 0;
  /// Air under it, or water, m.
  float height = 0;
  friend constexpr bool operator==(const ShipState&, const ShipState&) = default;
};

struct MachineState {
  bool on = true;
  /// How far a gate or a valve is open, and is to be: 0 to 1. Gates take their
  /// time.
  float open = 0, set = 0;
  /// A turbine's water: m3/s through it, and how far it falls, m. A pump and
  /// a valve have it as well. How far down a drill is, m, is its head.
  float flow = 0;
  float head = 0;
  /// Its volts over what it is made for, a pylon's as they are, and what it
  /// makes or draws, W. A transformer's are those of its low side. How full a
  /// tank is, 0 to 1, and how deep the water at a float, m.
  float level = 0;
  float watts = 0;
  /// Of the grid a turbine or a touchscreen is on: 50 when all is well, and 0
  /// without power.
  float hertz = 0;
  /// At the top of a well, bar. What comes up there is the flow of its rig and
  /// its wellhead. How far those are open is how heavy the mud is, from 1 to 2
  /// kg/l, and the choke. What a wellhead has given so far, m3, is its head,
  /// and a well pours out oil when it is on. A preventer is shut when it is off.
  /// A separator says by its level how full of water it is, burns gas while it is on, and what a generator has left, l, is
  /// its head.
  /// A battery says how full it is by its level and, in kWh, its head. It gives
  /// its watts and takes its flow, kW, and lasts so many minutes, its pressure.
  /// The level of a solar panel is how much of the sun it has.
  float pressure = 0;
  friend constexpr bool operator==(const MachineState&, const MachineState&) = default;
};

/// The program of a controller.
struct ProgramState {
  enum class Is : uint8_t { Empty, Stopped, Compiling, Running, Broken };
  Is is = Is::Empty;
  std::string source{};
  /// What is wrong with it.
  std::string why{};
  /// What it printed last.
  std::vector<std::string> console{};
  uint64_t scans = 0;
  std::string name{};
  friend bool operator==(const ProgramState&, const ProgramState&) = default;
};

class Stamp;
/// A ball dug out of the ground, or filled in, or another shape.
struct Cut {
  enum class Shape : uint8_t { Ball, Box, Stamp };
  DVec3 at;
  /// Half of a box's side, and of the longest of a stamp.
  float radius = 0;
  bool add = false;
  WorldId on = 0;
  Shape shape = Shape::Ball;
  /// What it is made of from then on: by slope and height, rock, dirt, snow
  /// or ice, and oil in the ground.
  uint8_t material = 1;
  /// Only that, and nothing dug.
  bool paint = false;
  /// Takes back the last one instead that is not to be kept.
  bool undo = false;
  /// A machine did it, and not a hand: no undo takes it back.
  bool keep = false;
  Quat turn{};
  /// Not sent to others.
  std::shared_ptr<const Stamp> stamp{};
  friend constexpr bool operator==(const Cut&, const Cut&) = default;
};

/// What one tick changed. A thing that lies still is not in it.
/// Oil that burns there: a place of it, or with a size over 1 a gusher, whose
/// flame is so high, m.
struct Fire {
  DVec3 at;
  float size = 1;
  friend bool operator==(const Fire&, const Fire&) = default;
};

struct Changes {
  template <class T>
  struct Of {
    EntityId id;
    T state;
    friend constexpr bool operator==(const Of&, const Of&) = default;
  };
  struct Hold {
    EntityId thing;
    /// Nothing when it was let go of.
    EntityId holder;
    friend constexpr bool operator==(const Hold&, const Hold&) = default;
  };

  Tick tick = 0;
  std::vector<EntityId> added;
  std::vector<EntityId> removed;
  std::vector<Result> results;
  std::vector<Hold> holds;
  std::vector<Of<LooseState>> loose;
  std::vector<Of<PlayerState>> players;
  std::vector<Of<MachineState>> machines;
  std::vector<Of<ShipState>> ships;
  /// Touchscreens that show something else now, and those of which only the
  /// readings are others.
  std::vector<EntityId> screens, readings;
  /// In the order they were made in: another one makes another ground.
  std::vector<Cut> cuts;
  /// How high the lakes stand now, packed for who was told before.
  struct Levels {
    WorldId on = 0;
    std::vector<uint8_t> change;
    friend bool operator==(const Levels&, const Levels&) = default;
  };
  std::vector<Levels> levels;
  /// Ore that was laid bare.
  struct Found {
    WorldId on = 0;
    Vein vein;
    friend bool operator==(const Found&, const Found&) = default;
  };
  std::vector<Found> veins;
  /// What was drawn on a sheet, or that there is another one.
  struct Drawn {
    WorldId on = 0;
    uint32_t sheet = 0;
    std::optional<MapEdit> edit;
    friend bool operator==(const Drawn&, const Drawn&) = default;
  };
  std::vector<Drawn> sheets;
  /// Whose receivers have something else now.
  std::vector<EntityId> heard;
  /// The worlds where something else burns now.
  std::vector<WorldId> fires;
  /// There is another sky, or none any more.
  bool sky = false;
  /// Saves that were asked for: empty when it went well, else the reason.
  std::vector<std::string> saves;
  /// Why the water stopped, on the tick it did.
  std::string waterFailure;

  void clear() {
    added.clear(), removed.clear(), screens.clear(), readings.clear(), results.clear(), holds.clear(), loose.clear(), players.clear();
    machines.clear(), ships.clear(), cuts.clear(), levels.clear(), veins.clear(), fires.clear(), sheets.clear(), heard.clear(), sky = false, saves.clear(), waterFailure.clear();
  }
  friend bool operator==(const Changes&, const Changes&) = default;
};

}  // namespace forge
