#pragma once
// What a world is made of, and what it does in a tick. Private to the
// simulation: entities, bodies and floods never leave it.
#include <array>
#include <deque>
#include <entt/entity/registry.hpp>
#include <limits>
#include <random>
#include <set>

#include "controller.hpp"
#include "directory.hpp"
#include "forge/ship.hpp"
#include "forge/simulation.hpp"
#include "ground.hpp"
#include "oil.hpp"
#include "walking.hpp"
#include "water.hpp"

namespace forge {

struct Id {
  EntityId id;
};
/// Which world it is in. All its places are in that one's space.
struct On {
  WorldId on;
};

struct Solid {
  uint64_t body;
  LFPhysicsMesh* mesh;
};
using SolidMesh = MeshSpec;
/// It holds water.
struct SolidBox {
  DVec3 half;
  Pose pose;
};
/// What is built and stays put: boxes along the axes of one frame, and as many
/// as there are, one body.
using Structure = BlocksSpec;

struct Loose {
  LooseSpec spec;
  uint64_t body;
  float mass, reach;
  DVec3 middle;
  LooseState state;
  /// How far the water was over its middle when it was last pulled at, no
  /// less than -reach, and how it ran: what it fell asleep with.
  float sea = -std::numeric_limits<float>::max();
  Vec3 flow{};
  bool isShip = false;
};
/// It is loose as well.
struct Ship {
  Flight flight;
  ShipState told;
  entt::entity pilot = entt::null;
  /// Players, the pilot too, and loose things.
  std::vector<entt::entity> aboard;
};
/// Held in a ship: where, in its space. A loose thing has no body then.
struct Aboard {
  entt::entity ship;
  Pose seat;
  bool helm = false;
  /// Of a loose thing, from its origin.
  Vec3 middle{};
};
/// The solver moves it. Only these are gone through in a tick.
struct Awake {};
/// It sleeps on ground that has to stay.
struct Pinned {
  DVec3 at;
  double reach;
};
struct HeldBy {
  entt::entity player;
};
struct Hold {
  entt::entity thing;
  /// Turned so against the way they face.
  Quat turn;
  float strained = 0;
};
struct Player {
  Walking walk;
  Input input;
  bool jump = false;
  /// What they turned a helm by since it was last asked.
  float yaw = 0, nod = 0;
  /// What they stood in at the last step.
  std::optional<Wet> wet;
  PlayerState told;
  /// Their receiver: what they have out, of which only a receiver listens, which mast it tries next, and what it has.
  InHand carries = InHand::None;
  bool news = false;
  size_t tries = 0;
  std::map<PartRef, Station> hears{};
  /// The last answers, by request id.
  std::array<Result, 64> answers{};
};

using Spring = SpringSpec;
struct Machine {
  DVec3 at;
  MachineState state, told;
  PartRef part{};
  /// Where a cable ends, by side; none for where it stands. And how long one is
  /// at most, m.
  std::vector<DVec3> ends{};
  float reach = 40;
};
/// What of a construct is in one piece of its grid. What is solid of it, if
/// anything is, are its Structure and its Solid.
struct Pieces {
  uint32_t construct;
  Cell chunk;
};
/// Its SolidBox is where the water takes the panel to be: that follows in steps.
struct Gate {
  GateSpec spec;
};
struct Plumbing {
  PlumbingSpec spec;
};
struct Turbine {
  TurbineSpec spec;
  /// For how long it has had water, s: it is on the grid once it is up to speed.
  double ran = 0;
  /// How far its governor has opened, the grid's Hz, and for how long those
  /// have been too far off.
  double gate = 0, hertz = 0, fault = 0;
};
/// What a drill has found so far.
struct Drill {
  double depth = 0;  ///< m
  std::vector<Bed> beds;
  Quat turn{};
  double oil = 0;  ///< how far down that is, m; 0 for none
};
/// A hole a rig made.
struct Well {
  Bore bore;
  double given = 0, spilled = 0;  ///< of oil, m3
  Quat turn{};
  double put = 0;  ///< of water, m3
  /// What ground it soiled: steps to the side and to the front from the well.
  std::vector<std::array<int, 2>> soiled{};
  static constexpr size_t kMostSoiled = 3000;
  /// Of each of those: oil lies there, it burns, or there is none any more.
  enum class Fire : uint8_t { Oil, Burns, Gone };
  std::vector<Fire> fire{};
};
/// Where its oil may go next, by how high that is. Found again from the well.
struct Slick {
  std::map<std::array<int, 2>, double> edge;
  size_t known = 0;
};
/// Where the soiled places of a well are. Found again from those.
struct Blaze {
  std::vector<DVec3> places;
  std::vector<double> left;  ///< s that each has yet to burn
  std::map<std::array<int, 2>, size_t> numbers;
  double sparks = 0;  ///< s that a rig ran in what comes up
};
/// Tells everybody around which way it is to them.
struct Mast {
  DVec3 top;
  std::string call;  ///< three letters
  /// Of the other masts that it hears, and how: from which side of them, and
  /// how well.
  std::map<PartRef, std::pair<double, double>> hears{};
};
/// Hears the layers under a line of places along its X.
struct Thumper {
  static constexpr int kThumps = 16;
  int thumps = 0;
  Quat turn{};
  double waited = 0;  ///< s since the last
  /// How high the ground is at each ear, and the rock from there down.
  std::vector<float> tops{};
  std::vector<uint8_t> rocks{};
  Section is{};
};
/// Between the water in the pipes and a machine: a little that it has taken out
/// of them, or is to put in, m3.
struct Sump {
  double held = 0, holds = 0;
  bool gives = false;  ///< to the pipes
  float level = 0;     ///< of the tank the pipes know it by, 0 to 1
};
/// A hole for water. What it takes is felt round about.
struct WaterWell {
  double depth = 0;  ///< m
  Quat turn{};
  Seep round;
  double gives = 0;  ///< m3/s, as it is shown
};
/// And where it is, as it is written down.
struct Hole {
  DVec3 at;
  Well is;
};
/// A vein, by which of the areas it is in.
struct Lode {
  std::array<int64_t, 3> cell{};
  Vein is;
  bool open = false;   ///< to be seen without digging
  bool known = false;  ///< and guests are told of it
};
bool sound(const Lode& lode);
bool sound(const Seep& s);
/// The ground round a place, and how far off each point is.
struct Around {
  DVec3 at;
  std::vector<DVec3> asked;  ///< still to look at, from there
  std::vector<std::pair<DVec3, double>> tops;
};
/// What a tank or a generator has of oil, and can have, m3.
struct OilIn {
  double held = 0, holds = 0;
};
/// Burns oil. Its governor, and what its breaker remembers, are as a
/// turbine's.
struct Generator {
  static constexpr double kHolds = 0.02, kRunUp = 3;
  float volts = 0, maxWatts = 0;
  double ran = 0, gate = 0, hertz = 0, fault = 0;
};
/// What it gives follows the same rules as a generator, on its side 1.
struct Battery {
  PartDef::Battery spec;
  double held = 0;   ///< J
  double takes = 0;  ///< W, and it takes its time to want more
  /// Not until it could go on for a while: else it would flicker.
  bool empty = true;
  double gate = 0, hertz = 0, fault = 0;
};
/// Its inverter tries again by itself, `waits` seconds after it was thrown off.
struct Panel {
  PartDef::Solar spec;
  double sun = -1;  ///< 0 to 1, and less before anybody looked
  double waits = 0;
  double gate = 0, hertz = 0, fault = 0;
};
enum class Fluid : uint8_t { Any, Water, Raw, Oil, Mixed };
/// A part with pipes, as it stands or is to.
struct Laid {
  const PartDef* def;
  Piece piece;
  entt::entity machine = entt::null;
};
struct OilLines {
  /// From wells to separators, each with the line its oil goes to.
  struct Raw {
    std::vector<entt::entity> heads;
    std::vector<std::pair<entt::entity, size_t>> separators;
  };
  struct Oil {
    std::vector<entt::entity> tanks, generators;
  };
  std::vector<Raw> raw;
  std::vector<Oil> oil;
};
/// What turns a pump, or a drill.
struct Motor {
  PartDef::Motor spec;
  double speed = 0;  ///< 0 to 1
  /// It ran when the world was saved, and does again as soon as there is power.
  bool ready = false;
};
struct Lamp {
  LampSpec spec;
};
struct Pole {
  PoleSpec spec;
};
/// Under half its volts a controller is off, and so is a screen.
constexpr float kEnough = 0.5f;
struct Touchscreen {
  /// Somebody made it: otherwise it is for the first gate and turbine there.
  bool own = false;
  ScreenLayout layout;
  PartRef gate{}, turbine{};
  /// The drills it shows, when it is tied to one.
  std::vector<PartRef> cores;
  bool changed = false;
  std::vector<Reading> readings;
  /// What its buttons sent last, by channel, and when, counted in presses.
  std::map<int32_t, Signals::Value> sent;
  uint64_t pressed = 0;
};
struct Transformer {
  TransformerSpec spec;
};
struct Cable {
  entt::entity a, b;
  float metres;
  int aSide, bSide;
  DVec3 from, to;
  double heat = 0;  ///< 1 at what it may carry for good
};

/// One of the worlds: its ground, its water and the solver for what moves
/// there. Nothing in it says where among the stars it is.
struct Land {
  Land(WorldId id, WorldSettings settings) : id(id), settings(std::move(settings)) {}
  /// Its meshes are its entities', and go after it.
  ~Land() {
    water.reset();   // it reads the ground
    ground.reset();  // and that has bodies
    lf_physics_destroy(physics);
  }
  Land(const Land&) = delete;
  Land& operator=(const Land&) = delete;

  Vec3 up(DVec3 at) const { return settings.planetRadius > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0}; }

  WorldId id;
  WorldSettings settings;
  LFPhysics* physics = lf_physics_create();
  std::unique_ptr<Ground> ground;
  std::unique_ptr<Water> water;
  /// Made when somebody asks first.
  std::optional<Geology> geology;
  /// Of the traps somebody drilled near, those without oil as well.
  std::vector<OilField> fields;
  /// Of ore, those somebody came near to.
  std::vector<Lode> veins;
  /// Where groundwater comes in.
  std::vector<Seep> seeps;
  std::vector<MapSheet> sheets;
  /// What burns, as everybody was told.
  std::vector<Fire> fires;
  std::optional<Around> around;
  std::optional<DVec3> watched;  ///< from there, by who has no player
  /// Dug out and not lying about yet, m3: iron and copper.
  std::array<double, 2> crumbs{};
  bool waterStopped = false;
  std::vector<DVec3> sharedRound;
  std::vector<Cut> cuts;
  std::vector<std::pair<DVec3, float>> pours;
  /// What is made there and used, W.
  float made = 0, used = 0;
  /// Tanks that were taken away, as the water knows them.
  std::vector<uint32_t> emptied;
  /// Dug or built, and the lakes have not looked at it yet.
  bool unfollowed = false;
  bool springsChanged = false, pipesChanged = false, boxesChanged = false;
  /// Asleep where water moves.
  std::vector<entt::entity> lapped;

  // Of this tick.
  std::vector<LFPull> pulls;
  std::vector<Ground::Anchor> anchors;
  std::vector<DVec3> eyes;
};

/// How many cells a piece of a construct is wide.

struct Construct {
  uint32_t id = 0;
  std::string name;
  WorldId on = 0;
  Grid grid;
  uint32_t next = 1;
  struct Part {
    Piece piece;
    const PartDef* def;
    CellBox bounds;
    entt::entity machine = entt::null;
  };
  std::map<uint32_t, Part> parts;
  struct Chunk {
    /// Those that begin in it, and those that reach into it.
    std::set<uint32_t> own, near;
    entt::entity pieces = entt::null;
    bool stale = false;
  };
  std::map<Cell, Chunk> chunks;
  /// Goes up with every part and every valve, and the oil's lines are of one.
  uint64_t version = 1, linesOf = 0;
  std::optional<OilLines> lines;
};

/// The machine a part is has the id and the state it had in a save.
struct Was {
  EntityId id;
  bool on = true;
  std::optional<float> open{}, set{}, head{};
  std::optional<bool> oneWay{};
  /// How far down a drill was, m.
  double drilled = 0;
  /// In a tank or a generator, m3.
  std::optional<double> oil{};
  /// In a battery, J.
  std::optional<double> charge{};
  /// From a file, not built just now.
  bool saved = false;
  /// Of a radio mast.
  std::string call{};
};

/// How a machine was when it was taken away, for it to be put up again.
struct Attic {
  std::string kind;
  Was was;
  std::string name;
  std::optional<Controller::Kept> program;
  std::optional<ScreenLayout> screen;
  struct End {
    PartRef other;
    int side = 0, otherSide = 0;
  };
  std::vector<End> cables;
};

/// Whether numbers from a file can be gone on with.
bool sound(const OilField& field);
bool sound(const Well& well);

struct Simulation::World {
  /// One at least.
  std::vector<std::unique_ptr<Land>> lands;
  std::optional<Sky> sky;
  entt::registry registry;
  Directory directory;
  /// In the order they are stepped in, that of their ids.
  std::vector<entt::entity> players, machines, cables;
  std::shared_ptr<const Parts> parts;
  std::map<uint32_t, Construct> constructs;
  /// Of the last one there was: a new one gets the next, not that of one gone.
  uint32_t lastConstruct = 0;
  /// Not in a save. The oldest go first, and of constructs of which nothing is
  /// left there is what the next part's number would have been.
  std::map<PartRef, Attic> attic;
  std::deque<PartRef> putAway;
  std::map<uint32_t, uint32_t> emptied;
  /// Constructs with a piece to make again, and gates on their way.
  std::set<uint32_t> stale;
  std::vector<entt::entity> moving;
  Tick tick = 0;
  Work work;
  /// The last tick's, and what has gathered for the next.
  Changes changes, next;
  float sharedReach = 0;

  std::vector<std::variant<std::filesystem::path, SceneFile>> saves;
  /// The scene it was opened from, or was saved to since.
  struct Authored {
    std::string text;
    std::filesystem::path folder;
    /// Where the scene has each of the worlds.
    std::vector<Pose> placed;
    /// Its nodes that are items here.
    std::map<int32_t, EntityId> things;
    /// The last save, and what files came with it.
    std::filesystem::path saved;
    std::vector<std::filesystem::path> files;
  } authored;
  /// A controller that is nowhere, for whoever has the world to try things
  /// with. Not in a save.
  std::unique_ptr<Controller> laptop;
  /// Of the last save, which the next one's files are not called.
  uint64_t serial = 0;

  std::vector<LFMoved> moved;

  explicit World(const WorldSettings& first) { lands.push_back(std::make_unique<Land>(0, first)); }
  ~World();

  Land& on(entt::entity e) { return *lands[registry.get<On>(e).on]; }
  const Land& on(entt::entity e) const { return *lands[registry.get<On>(e).on]; }
  /// Null when there is none.
  Land* land(WorldId id) const { return id < lands.size() ? lands[id].get() : nullptr; }
  void seat();
  /// Gives those of the worlds that it does not know a moon of it each.
  void settle(Sky& sky) const;

  EntityId id(entt::entity e) const;
  EntityId enrol(entt::entity e, EntityId as = {});
  void line(std::vector<entt::entity>& in, entt::entity e);
  template <class T>
  T* find(EntityId id) {
    const entt::entity e = directory.find(id);
    return e == entt::null ? nullptr : registry.try_get<T>(e);
  }
  template <class T>
  const T* find(EntityId id) const {
    const entt::entity e = directory.find(id);
    return e == entt::null ? nullptr : registry.try_get<T>(e);
  }

  // Making things. `as`: the id one had in a save.
  entt::entity create(const Land& in);
  EntityId solid(Land& in, SolidMesh mesh, EntityId as = {});
  EntityId box(Land& in, const SolidBox& box, EntityId as = {});
  bool wall(entt::entity e, const SolidBox& box);
  template <class T>
  EntityId machine(Land& in, const T& of, DVec3 at, bool on, EntityId as) {
    const entt::entity e = create(in);
    registry.emplace<T>(e, of);
    registry.emplace<Machine>(e, at).state.on = on;
    const EntityId id = enrol(e, as);
    line(machines, e);
    return id;
  }
  EntityId loose(Land& in, const LooseSpec& spec, EntityId as = {}, const LooseState* state = nullptr, bool isShip = false);
  EntityId ship(Land& in, const ShipSpec& spec, EntityId as = {}, const LooseState* state = nullptr);
  EntityId player(Land& in, DVec3 at, Vec3 heading, EntityId as = {});
  EntityId spring(Land& in, const Spring& spring, EntityId as = {});
  EntityId turbine(Land& in, const TurbineSpec& spec, bool on, EntityId as = {});
  EntityId lamp(Land& in, const LampSpec& spec, bool on, EntityId as = {});
  EntityId pole(Land& in, const PoleSpec& spec, EntityId as = {});
  EntityId transformer(Land& in, const TransformerSpec& spec, EntityId as = {});
  EntityId structure(Land& in, Structure structure, EntityId as = {});
  EntityId light(Land& in, const LightSpec& spec, EntityId as = {});
  EntityId camera(Land& in, const CameraSpec& spec, EntityId as = {});
  EntityId lava(Land& in, const WaxSpec& spec, EntityId as = {});
  EntityId group(Land& in, const GroupSpec& spec, EntityId as = {});
  EntityId cable(EntityId a, EntityId b, float metres, int aSide = 0, int bSide = 0,
                 const std::pair<DVec3, DVec3>* ends = nullptr, EntityId as = {});
  bool remove(EntityId id);

  // building.cpp
  /// Null when there is one of that id.
  Construct* construct(uint32_t id, WorldId on, const Grid& grid, std::string name = {});
  bool room(const Construct& in, const PartDef& def, const Piece& piece, std::span<const uint32_t> gone = {}) const;
  void stand(Construct& in, Piece piece, const PartDef& def, const Was& was = {});
  Made build(const Build& how, WorldId on);
  Made build(const Assemble& how, WorldId on);
  Outcome unbuild(PartRef part);
  void putAside(PartRef ref, const Construct::Part& part);
  void bringBack(PartRef ref);
  void putUp(const std::map<std::pair<uint32_t, Cell>, EntityId>* ids = nullptr);
  PiecesSpec pieces(const Pieces& of) const;
  std::optional<float> lineVolts(entt::entity machine, int side) const;
  std::optional<float> volts(entt::entity machine, int side) const;
  Outcome tie(const Tie& how);
  Outcome set(EntityId machine, float open);
  void moveGates();
  // programs.cpp
  Outcome program(const Program& how);
  std::optional<ProgramState> program(EntityId id) const;
  void scan();
  /// Switches a machine, whoever wants it.
  Outcome flip(const Switch& how);
  const Changes& catchUp();
  // screens.cpp
  void hear(Signals& signals) const;
  void readScreens(const Signals& signals);
  std::optional<ScreenState> screen(EntityId id) const;
  Outcome design(const Design& how);
  Outcome draw(const Draw& how);
  Outcome draw(Land& in, uint32_t sheet, MapEdit edit);
  Outcome press(const Press& how);
  uint64_t presses = 0;
  /// What a program means by a number: construct times 100000 and the part, or
  /// a part alone, of its own construct before the others.
  enum class Device : uint8_t { Gate, Turbine, Pump, Tank, Float };
  entt::entity device(int32_t number, uint32_t own, Device is) const;
  const Construct::Part* find(PartRef part) const;

  // players.cpp
  void take(entt::entity player, entt::entity thing);
  void letGo(entt::entity player, bool throwing);
  Outcome act(entt::entity player, const Lift& lift);
  Outcome act(entt::entity player, const LetGo& how);
  Outcome act(entt::entity player, const Switch& how);
  Outcome act(entt::entity player, const Helm& helm);
  Outcome act(entt::entity player, const LeaveHelm&);
  Outcome act(entt::entity player, const SetDown& how);
  Outcome act(entt::entity player, const Set& how);
  Outcome act(entt::entity player, const Build& how, PartRef& made);
  Outcome act(entt::entity player, const Assemble& how, PartRef& made);
  Outcome act(entt::entity player, const Unbuild& how);
  Outcome act(entt::entity player, const Tie& how);
  Outcome act(entt::entity player, const Program& how);
  Outcome act(entt::entity player, const Press& how);
  Outcome act(entt::entity player, const Design& how);
  Outcome act(entt::entity player, const Draw& how);
  Outcome act(entt::entity player, const TakeOut& how);
  bool within(entt::entity player, DVec3 at, double far) const;
  double wide(const Machine& m) const;
  void answer(const Request& request);
  void walk(entt::entity player);
  void strain(entt::entity player);
  PlayerState playerState(entt::entity player) const;

  // loose.cpp
  void rouse(entt::entity thing);
  void rest(entt::entity thing);
  void rouseIn(const Land& in, const Ground::Box& box);
  std::vector<entt::entity> touching(const Land& in, const Ground::Box& box);
  void surround();
  void pull();
  void settle(Land& in);

  // ships.cpp
  bool embody(entt::entity thing, bool awake);
  void disembody(entt::entity thing);
  void seat(entt::entity ship, entt::entity e, const Pose& seat, bool helm);
  void alight(entt::entity e);
  void follow(entt::entity ship);
  void embark(entt::entity player, entt::entity ship);
  void takeOff(entt::entity ship);
  void putDown(entt::entity ship);
  void fly();
  void voyage();
  void carryOver(entt::entity ship, const Nearer& to, double time);
  ShipState shipState(entt::entity ship) const;

  // flow.cpp
  void takeWater(Land& in);
  void receive(Land& in);
  void giveWater(Land& in);
  void dig(Land& in);
  Pipes pipes(const Land& in) const;
  void plumb(const Construct& in, const Land& land, Pipes& out) const;
  std::vector<LFCmsSolid> solids(const Land& in) const;
  void electrify(double seconds);
  void lookAtSun();
  double sunlight(const Land& in, DVec3 at) const;
  void drill(double seconds);
  void bite(Land& in, DVec3 top, const Quat& turn, double from, double to);
  void logCore(Land& in, DVec3 at, Drill& drill);
  OilField* fieldAt(Land& in, DVec3 place);
  double oilUnder(Land& in, DVec3 place);
  entt::entity wellAt(WorldId on, DVec3 place, double within) const;
  /// A rig drilled there, so that something can be put on it.
  bool cased(WorldId on, DVec3 place) const;
  EntityId well(Land& in, DVec3 at, const Well& is, EntityId as = {});
  void runWells(double seconds);
  bool oily(const Construct& in) const;
  std::vector<Laid> laid(const Construct& in) const;
  std::vector<Fluid> fluids(std::span<const Laid> parts, int* mixed = nullptr) const;
  const OilLines& oilLines(Construct& in);
  void openLines(double seconds);
  void fillTanks(double seconds);
  double holds(entt::entity e) const;
  /// Of this step: what each wellhead may let out, what it did, m3, and the
  /// constructs with oil in them.
  std::map<entt::entity, double> takes, flows, waters;
  /// The share of water in what the well under a wellhead gives.
  double wetOf(entt::entity head);
  void mixMud();
  void survey(Land& in, DVec3 place);
  double height(const Land& in, DVec3 p) const;
  void lookRound(Land& in, const Seep& s);
  void lookOn(Land& in);
  void soak(Land& in, const Around& round, Seep& s);
  double stands(const Land& in, const Seep& s) const;
  static void drain(Seep& s, double seconds);
  void pitAt(Land& in, const Cut& cut);
  void seep(Land& in);
  void pumpWells(double seconds);
  void listen(Land& in, DVec3 at, Thumper& t);
  void listenOn();
  static void picture(Thumper& t);
  void thump(double seconds);
  std::optional<DVec3> soiledAt(const Land& in, DVec3 well, const std::array<int, 2>& cell) const;
  void layOut(Land& in, entt::entity e);
  bool torch(entt::entity e) const;
  void smother(Land& in, const Cut& cut);
  void burn(double seconds);
  std::string callFor(PartRef part) const;
  uint32_t sheetFor(Land& in, DVec3 at, const char* name);
  std::vector<Beacon> beacons(WorldId where) const;
  void listenRound();
  void receivers();
  double sinceFire = 0;
  std::vector<Fire> fires(WorldId where) const;
  void find(Land& in, Lode& lode);
  void lookForOre();
  /// What of it was ore, m3: iron and copper.
  std::array<double, 2> mine(Land& in, const Cut& cut);
  void crumble(Land& in, const Cut& cut, const std::array<double, 2>& ore);
  void heap(Land& in, entt::entity tank, double from, double to);
  void spill(Land& in, entt::entity well);
  void tradeWater(Land& in);
  std::vector<uint32_t> oilOf;
  std::vector<OilSpot> prospect(WorldId on, DVec3 round);
  const Geology& geology(Land& in);
  /// Where ore and oil are goes by this. Guests are never told.
  uint32_t geologySeed = std::random_device{}();
  /// Over the middle of a loose thing, no less than its reach under it.
  std::pair<float, Vec3> sea(const Land& in, const Loose& loose) const;
  /// Wakes those of `lapped` whose water is not what they fell asleep with,
  /// and leaves the others in it.
  void rouseLapped(Land& in, bool flooded);
  void gatherSleepers(Land& in, std::span<const Ground::Box> boxes);

  // checkpoint.cpp
  std::string write(const std::filesystem::path& folder);
  std::string read(const std::filesystem::path& folder, std::shared_ptr<Compute> compute);
  /// Starts the water among what is built and who is there already, with what
  /// was saved of it.
  std::string flood(Land& in, std::shared_ptr<Compute> compute, const WaterSettings& settings, const Water::Restored* saved,
                    const std::string& file, const std::string& edits);

  // items.cpp
  /// The picture round everything where there is no sky: a file or a folder.
  std::string surrounding;
  std::map<EntityId, std::string> names;
  std::map<EntityId, Guise> guises;
  /// What things hang on (Item::under).
  std::map<EntityId, EntityId> hung;
  std::map<EntityId, Script> scripts;
  /// By file, those that things here are made from.
  mutable std::map<std::string, std::shared_ptr<const Glb>> models;
  std::shared_ptr<const Glb> model(const std::string& file, std::string& error) const;
  std::optional<Item> item(EntityId id) const;
  EntityId arrange(const Item& as, EntityId instead = {});
  // scene_save.cpp
  std::string writeScene(const SceneFile& to);
  // scene.cpp
  std::string open(const SceneSpec& spec, std::shared_ptr<Compute> compute, std::vector<std::string>& skipped, std::vector<Pose>* placed);

  const Changes& step(std::span<const Request> requests);
};

/// Puts it in the place of what is there, once it is on the disk. The reason
/// why it could not, or none.
std::string replaceFile(const std::filesystem::path& path, const std::string& text);
/// Makes sure that what was renamed in a folder is.
bool flushedFolder(const std::filesystem::path& folder);

/// The sides of a box round its own middle; nothing for another shape.
std::optional<Vec3> sidesOf(const std::vector<PackedVec3>& hull);

LooseState looseState(const LFLoose& s, WorldId on);
/// What a body carries of its entity. One more, as 0 is none.
inline uint64_t tagOf(entt::entity e) { return uint64_t(entt::to_integral(e)) + 1; }
inline entt::entity untag(uint64_t tag) { return entt::entity(uint32_t(tag - 1)); }

inline void put(float (&to)[3], Vec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
inline void put(double (&to)[3], DVec3 v) { to[0] = v.x, to[1] = v.y, to[2] = v.z; }
inline void put(float (&to)[4], Quat q) { to[0] = q.x, to[1] = q.y, to[2] = q.z, to[3] = q.w; }
/// So many constructs can have pipes, by how the water knows them.
constexpr uint32_t kMostConstructs = 1 << 13;
/// As the water knows a part that has pipes: the same as in the files of the
/// editor, which name the tanks so.
inline uint32_t pipeOf(PartRef part) { return (part.construct << 16) ^ part.part; }
/// Round a box that is turned, along the world's axes.
Ground::Box round(const Pose& pose, Vec3 middle, Vec3 half);

inline Vec3 vec(const float (&v)[3]) { return {v[0], v[1], v[2]}; }
inline DVec3 vec(const double (&v)[3]) { return {v[0], v[1], v[2]}; }

}  // namespace forge
