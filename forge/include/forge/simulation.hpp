#pragma once
// The one world that is right. It is told what players ask for, steps by whole
// ticks, and says what changed. Whoever runs it keeps the time; it draws
// nothing and sends nothing. All calls are made from one thread, and what is
// added or taken away between two ticks shows up in the next one's changes.
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "forge/glb.hpp"
#include "forge/wax.hpp"
#include "forge/compute.hpp"
#include "forge/sky.hpp"
#include "forge/model.hpp"
#include "forge/radio.hpp"

struct LFCmsPlanet;

namespace forge {

struct WaterLook;  // forge/water_look.hpp

/// The flood's own water in 16 by 16 columns, packed for whoever shows it
/// elsewhere, over the same ground.
struct WaterTile {
  uint64_t name;
  DVec3 middle;
  /// Goes up when the bytes change.
  uint64_t version;
  std::span<const uint8_t> bytes;
  /// Or it was, and fell dry.
  bool wet;
};

struct WorldSettings {
  float gravity = 9.81f;
  /// Down is towards the origin when there is a radius, else along -Y. A
  /// ground that is a planet brings its own.
  double planetRadius = 0;
  std::string name{};
  /// The scene's node that it is, by which a sky knows it.
  std::optional<int32_t> node{};
  /// Nobody has weather there, and nothing is blue.
  bool airless = false;
  /// Which body of the sky it is. Without one it is seen from nowhere else.
  std::optional<int> body{};
};

/// Which body each of these is: the first the sky's home, and others by their
/// nodes.
void seat(const std::optional<Sky>& sky, std::span<WorldSettings* const> worlds);

struct Spot {
  DVec3 at;
  WorldId on = 0;
};

/// For who owns the world, and nobody else: where oil is.
struct OilSpot {
  DVec3 at;
  double wide = 0;      ///< m
  double deep = 0;      ///< to the oil from there, m; 0 for a trap with none
  double pressure = 0;  ///< Pa
  double oil = 0;       ///< m3
};

/// The deepest place of what somebody dug, and what water comes in there.
struct Seep {
  DVec3 at;
  double drawn = 0;    ///< so much lower the groundwater is for what it gave, m
  double table = 0;    ///< and stood without that, m over the datum
  DVec3 from;          ///< by the water there
  double through = 0;  ///< what the rock lets in, m3/s for each metre
  double flow = 0;     ///< m3/s
  bool looked = false;
};

/// And of a vein, also of one nobody found yet.
struct OreSpot {
  Vein vein;
  bool known = false;
};

/// Another world whose surface is nearer in the sky than that of its own, by
/// enough not to be passed to and fro half way: where it is in that one.
struct Nearer {
  WorldId on = 0;
  DVec3 at;
  /// Bodies of the sky, to carry over what else there is of it.
  int from = 0, to = 0;
};
std::optional<Nearer> nearer(const Sky& sky, double time, std::span<const WorldSettings* const> worlds, Spot from);

/// Terrain: made from a recipe or a baked planet, and what was dug since.
struct GroundSpec {
  std::filesystem::path recipe;
  std::filesystem::path planet;
  /// Half the size of the cube it is in, m, and how often that is halved.
  float extent = 16384;
  int depth = 13;
  /// With neither: one of the shapes the terrain library makes up itself.
  std::optional<uint32_t> seed{};
};

/// What the world does when a step of the water is not done in time.
enum class LateWater : uint8_t {
  /// Waits: nothing goes on without it. For a server.
  Wait,
  /// Goes on with the water as it was, which runs slower for a moment. For a
  /// player's own machine, which draws on the same GPU.
  Lag,
};

struct WaterSettings {
  LateWater late = LateWater::Wait;
  /// A step that takes longer than this has failed, and the water stops.
  double giveUpSeconds = 60;
  /// Metres of a column's side.
  double spacing = 1;
  /// Moving films thinner than a puddle dry up after so long; 0: never.
  double filmSeconds = 0;
  /// How high the sea stands on a planet, m over its datum. With it a baked
  /// planet has its lakes and rivers, and no other ground has any.
  std::optional<double> sea{};
};

struct LooseSpec {
  Pose pose;
  /// The corners of a convex shape, in its own space.
  std::vector<PackedVec3> hull;
  float density = 250;  ///< kg/m3
  float friction = 0.6f;
  bool awake = true;

  /// A box round its own middle.
  static LooseSpec box(Vec3 size, float density, DVec3 at);
};

/// Stands on the ground at `pose`, its bore along Z: water goes from -Z to +Z.
struct TurbineSpec {
  Pose pose;
  /// It fills this much of a wall, a metre of it below the ground.
  Vec3 size{3, 3, 1};
  float bore = 1.32f;    ///< m
  float height = 0.86f;  ///< of the bore's middle
  float volts = 400;
  float maxWatts = 50000;
  float efficiency = 0.85f;
};

struct LampSpec {
  DVec3 at;
  float volts = 400;
  float watts = 500;
};

/// Holds cables up, whatever their volts.
struct PoleSpec {
  DVec3 at;
};

/// Side 0 is the low one. `ohms` of its windings are seen from there, and the
/// watts go into its core for as long as there are volts on it.
struct TransformerSpec {
  DVec3 at;
  float low = 400;
  float high = 10000;
  float ohms = 0.038f;
  float ironWatts = 150;
};

/// A small ship (forge/ship.hpp). It is a loose thing as well, whose state says
/// where it is.
struct ShipSpec {
  Pose pose;
  float density = 250;
  bool awake = true;
};

struct SpringSpec {
  DVec3 at;
  float flow = 0;  ///< m3/s
};

/// Between two machines, by the sides it is tied to, and where the wire is.
struct CableSpec {
  EntityId a, b;
  float metres = 0;
  int aSide = 0, bSide = 0;
  DVec3 from, to;
};

/// What stays where it is: triangles, or boxes along the axes of one frame.
struct MeshSpec {
  std::vector<PackedVec3> vertices;
  std::vector<uint32_t> indices;
  Pose pose;
};
struct BlocksSpec {
  struct Block {
    Vec3 middle, half;
    bool stopsWater = true;
  };
  Pose pose;
  std::vector<Block> blocks;
};

/// What stands in one piece of a construct's grid, a few metres wide. When a
/// part comes or goes it is taken away, and another one is there in its place.
struct PiecesSpec {
  uint32_t construct = 0;
  Grid grid;
  std::vector<Piece> pieces;
};
/// They are cut from a grid by so many cells.
constexpr int kChunk = 32;
/// Whether anything of one such piece may be as near as `within` to the way
/// from `a` to `b`, m. A part belongs to the piece its lowest cell is in, and
/// may look out of it.
bool near(const Grid& grid, const Cell& chunk, DVec3 a, DVec3 b, double within);
Cell chunkOf(const Cell& cell);
/// What of them stays put, along the axes of their grid.
std::vector<BlocksSpec::Block> blocksOf(const PiecesSpec& pieces, const Parts& parts);

/// The panel of a gate, shut, and the way it goes to be open.
struct GateSpec {
  Pose pose;
  Vec3 half, rise;
};
/// Its pose when it is so far open, 0 to 1.
inline Pose panelAt(const GateSpec& gate, float open) { return {gate.pose.at + DVec3(gate.rise * open), gate.pose.turn}; }

/// Part of the pipes, that can be worked or read.
struct PlumbingSpec {
  /// A float tells how deep the water is where it stands.
  /// And a drill brings up what is below it. A well is a hole that a rig made:
  /// it stays when that goes, and pours out oil when nothing is on it. A
  /// wellhead lets out as much as is wanted, and a preventer shuts one that is
  /// near. A separator takes what comes from it and gives oil, which a
  /// generator burns. An injector presses water into a well, and a mud tank
  /// is what a rig cannot do without.
  enum class Is : uint8_t { Pump, Valve, Tank, Float, Drill, Rig, Wellhead, Preventer, Well, Separator, Generator, Injector, MudTank, WaterWell, Thumper, Board, Battery, Panel };
  Is is = Is::Pump;
  DVec3 at;
  /// How high a pump lifts, m, and whether a valve lets water through one way
  /// only.
  float head = 0;
  bool oneWay = false;
};
struct PersonSpec {};

/// How something is drawn, where what it is does not say.
struct Guise {
  enum class Form : uint8_t { Box, Crate, Ball, Sheet, Model };
  Form form = Form::Box;
  /// Of the box round it; of a model, how much larger it is than in its file.
  Vec3 sides{1, 1, 1};
  Surface surface{};
  /// The file of a model and which of its meshes. Guests draw one of
  /// theirs that is the same, or else only the shape that it has.
  std::string model{};
  uint32_t mesh = 0;
  friend bool operator==(const Guise&, const Guise&) = default;
};
/// Something of the project that moves and paints it, for whoever looks
/// (engine/scripts.hpp). `name = value; …`
struct Script {
  std::string name, parameters;
  friend bool operator==(const Script&, const Script&) = default;
};

/// Shines along its own -Z, as the camera of a scene looks.
struct Light {
  enum class Kind : uint8_t { Sun, Bulb, Spot };
  Kind kind = Kind::Bulb;
  Vec3 color{1, 0.82f, 0.55f};
  float intensity = 4;
  /// How far it goes, 0 for however far, and how large what shines is, m.
  float range = 8, radius = 0.15f;
  /// Of a spot's cone, from its middle, degrees.
  float inner = 20, outer = 35;
  friend bool operator==(const Light&, const Light&) = default;
};
struct LightSpec {
  Pose pose;
  Light light;
};

/// Looks along its own -Z.
struct Lens {
  float fov = 45;  ///< from top to bottom, degrees
  float near = 0.1f, far = 200;
  uint32_t width = 420, height = 760;
  /// Nothing behind what is there, for a picture to be laid over another.
  bool clear = false;
  friend bool operator==(const Lens&, const Lens&) = default;
};
struct CameraSpec {
  Pose pose;
  Lens lens;
};

/// Only a place for what hangs on it: nothing to see.
struct GroupSpec {
  Pose pose;
  Vec3 sides{1, 1, 1};
};
struct WaxSpec {
  Pose pose;
  /// How much larger it is than it says.
  Vec3 sides{1, 1, 1};
  Surface surface{};
  Wax wax{};
};

/// What something is, for whoever shows it or keeps a copy. How it is just
/// now comes with the changes, and when asked for.
using Thing = std::variant<PersonSpec, LooseSpec, MeshSpec, BlocksSpec, TurbineSpec, LampSpec, PoleSpec, TransformerSpec, CableSpec,
                           SpringSpec, ShipSpec, PiecesSpec, GateSpec, PlumbingSpec, LightSpec, CameraSpec, WaxSpec, GroupSpec>;

/// A scene.json of the editor, and the list of what can be built
/// (Sources/LavaForgeCore/Resources/parts.json).
struct SceneSpec {
  std::filesystem::path scene;
  std::filesystem::path parts;
  /// How high the sea stands is the scene's.
  WaterSettings water{.filmSeconds = 3};
};

/// What one arranges in a scene.
struct Item {
  enum class Is : uint8_t { Box, Ship, Crate, Ball, Sheet, Light, Model, Camera, Wax, Group };
  Is is = Is::Box;
  Pose pose;
  Vec3 sides{1, 1, 1};
  /// kg/m3; 0 for what is fixed where it is.
  float density = 250;
  WorldId on = 0;
  std::string name{};
  Surface surface{};
  Light light{};
  Lens lens{};
  forge::Wax wax{};
  /// What it hangs on, in the same world. All places are in the world's space
  /// all the same: who moves one moves what hangs on it.
  EntityId under{};
  Script script{};
  /// As of a Guise.
  std::string model{};
  uint32_t mesh = 0;
  friend bool operator==(const Item&, const Item&) = default;
};

/// Where a world is written to as a scene of the editor.
struct SceneFile {
  std::filesystem::path path;
  /// From where it is to be seen.
  struct Look {
    WorldId on = 0;
    DVec3 target;
    Quat turn;
    float distance = 9;
  };
  std::optional<Look> look{};
};

/// A world of a scene as it is to be: what is not said stays. Other ground
/// than before is without what was dug there, and dry.
struct Reworld {
  /// Of the scene; none for one that is to be added.
  std::optional<int32_t> node{};
  /// It is taken away, and all that is on it.
  bool gone = false;
  /// Another planet or moon like it is added, with what was dug and its water,
  /// but not with what stands on it.
  bool another = false;
  std::optional<std::string> name{};
  /// 9 is a planet and 10 a moon (LFCmsScene).
  std::optional<uint32_t> seed{};
  /// Half the side of the cube that it is in, m, and into how many bricks that is cut.
  std::optional<float> extent{};
  std::optional<int> depth{};
  std::optional<float> gravity{};
  std::optional<std::optional<double>> sea{};
};
/// Changes a scene's file, for it to be opened again. Why it could not, or
/// nothing; and which node it is.
std::string reworld(const std::filesystem::path& scene, const Reworld& how, int32_t& node);

/// Counts of what the last tick touched: what lies still should not be in it.
struct Work {
  uint32_t physicsSteps = 0;
  uint32_t pulled = 0;
  uint32_t moved = 0;
  uint32_t blocksMade = 0;
  uint32_t sleepersAsked = 0;
  /// How many loose things there are, and how many of them move.
  uint32_t loose = 0;
  uint32_t awake = 0;
  /// Ships whose flight was worked out.
  uint32_t flown = 0;
  /// Pieces of constructs that were made again, and gates that moved.
  uint32_t piecesMade = 0;
  uint32_t gates = 0;
  /// Programs that were run through.
  uint32_t scans = 0;
};

/// The water as of its last step that counts, in m3 where it is an amount.
/// Of what a flood simulates: tiles with water that touch. `costly` ones need,
/// each alone, as many smaller steps as a whole step of the flood takes.
struct WaterBody {
  DVec3 at;
  float radius = 0;
  double volume = 0;
  uint32_t tiles = 0, awake = 0, costly = 0;
};
/// To draw.
struct Line {
  Vec3 from, to;
  std::array<float, 4> color;
};

/// Water that falls out of the open end of a pipe, to where it lands.
struct Jet {
  std::vector<Vec3> points;
  std::vector<float> radii;
};

struct WaterReport {
  /// Steps of 50 ms that were taken in, and ticks that found one not done.
  uint64_t steps = 0;
  uint64_t late = 0;
  bool resting = false;
  bool onGpu = false;
  double added = 0;
  double stored = 0;
  /// What the balance is off by; rounding, and nothing else.
  double error = 0;
  /// What lakes, sea and rivers gave the flood; the lakes' side of it, which
  /// leaves out the rivers; what is in the lakes, and what their own balance
  /// is off by.
  double exchanged = 0;
  double fromLakes = 0;
  double inLakes = 0;
  double lakesError = 0;
  /// Meshes and grids made to look at: none, in a world without a picture.
  uint64_t drawings = 0;
  /// What the last step was about, and how long it took, seconds.
  uint32_t bricks = 0;
  uint32_t wetCells = 0;
  float fastest = 0;  ///< m/s
  float took = 0;
};

/// All there is to how somebody on foot moves, to go on from it elsewhere.
struct Gait {
  DVec3 at;
  Vec3 velocity;
  float spring = 0, climb = 0;
  bool onGround = false, swimming = false;
  EntityId standing;
  Vec3 carried;
  /// The water they stood in, over their feet.
  bool wet = false;
  float over = 0;
  Vec3 flow;
  WorldId on = 0;
  /// Where they are held in a ship, in its space.
  EntityId aboard{};
  bool helm = false;
  Vec3 seat{};
};

/// All there is to how a ship flies, to go on from it elsewhere.
struct Flight {
  LooseState body;
  bool engines = false, landing = false;
  /// What was held at its helm: something new stops a landing, and not what one
  /// had not let go of yet.
  uint16_t keys = 0;
  /// It fell over, and turns itself up again: nobody could board it.
  bool righting = false;
  /// The way it is to be turned, and to go, m/s.
  Quat turn;
  Vec3 wish;
  double height = 0;
  /// For how long it has not come further down, or lain on its side, seconds.
  float still = 0;
  float push = 0, lift = 0;
};

/// A world to look at and to be asked about: the one that is right, or a copy
/// of one that runs elsewhere.
class Shown {
 public:
  /// How far along `ray`, a fraction of it and 1 at most, the first solid
  /// thing is, and which when it is loose. What is carried is looked through.
  /// Of the ground it knows what is near players and loose things that move.
  struct Hit {
    float far;
    EntityId loose;
  };
  virtual ~Shown() = default;
  virtual Tick tick() const = 0;
  /// One at least.
  virtual size_t worlds() const = 0;
  virtual const WorldSettings& settings(WorldId on = 0) const = 0;
  /// Where something is, 0 for what is gone.
  virtual WorldId on(EntityId id) const = 0;
  virtual std::vector<EntityId> everything() const = 0;
  virtual std::vector<EntityId> machines() const = 0;
  virtual std::vector<EntityId> ships() const = 0;
  virtual std::optional<Thing> thing(EntityId id) const = 0;
  virtual std::optional<Guise> guise(EntityId id) const = 0;
  /// What can be built there.
  virtual const std::shared_ptr<const Parts>& parts() const = 0;
  /// Which part a machine is, if any, and the machine that a part is.
  virtual PartRef partOf(EntityId machine) const = 0;
  virtual EntityId part(PartRef part) const = 0;
  virtual std::optional<LooseState> loose(EntityId id) const = 0;
  virtual std::optional<PlayerState> player(EntityId id) const = 0;
  virtual std::optional<MachineState> machine(EntityId id) const = 0;
  virtual std::optional<ShipState> ship(EntityId id) const = 0;
  /// Of a controller. One that runs elsewhere has to be asked first, and says so later.
  virtual std::optional<ProgramState> program(EntityId id) const = 0;
  /// Of a touchscreen.
  virtual std::optional<ScreenState> screen(EntityId id) const = 0;
  /// What the ground is made from, the planet of it, and what was dug so far,
  /// in a file: false when nothing was, or with a reason in `error`.
  virtual std::optional<GroundSpec> groundSpec(WorldId on = 0) const = 0;
  virtual std::shared_ptr<const LFCmsPlanet> planet(WorldId on = 0) const = 0;
  virtual bool writeCuts(const std::filesystem::path& file, std::string& error, WorldId on = 0) const = 0;
  /// The ore that was laid bare so far.
  virtual std::vector<Vein> veins(WorldId on = 0) const = 0;
  virtual std::vector<Fire> fires(WorldId on = 0) const = 0;
  /// The maps of a world, and one of them; null when there is none.
  virtual std::vector<MapSheet> sheets(WorldId on = 0) const = 0;
  virtual const MapSheet* sheet(WorldId on, uint32_t id) const = 0;
  /// What somebody's receiver has, in the order of their parts. Of others than
  /// oneself a guest knows nothing.
  virtual std::vector<Station> stations(EntityId player) const = 0;
  /// How high the sea stands, m over the datum.
  virtual std::optional<double> sea(WorldId on = 0) const = 0;
  /// The one over all of them, or none: then the light stands still.
  virtual const std::optional<Sky>& sky() const = 0;
  /// What the time is in it, `between` 0 and 1 of the way from the tick before
  /// to this one.
  virtual double skyTime(double between = 1) const = 0;
  /// Nothing unless its compute is a renderer's.
  virtual WaterLook waterLook(WorldId on = 0) = 0;
  /// Where it is looked at from: the water is finer there.
  virtual void lookFrom(DVec3 eye, WorldId on = 0) = 0;
  virtual WaterReport water(WorldId on = 0) const = 0;
  /// The largest first, of the last step. None where the water runs elsewhere.
  virtual std::vector<WaterBody> waterBodies(WorldId) const { return {}; }
  /// A box round each of their tiles, once it was asked for: blue asleep, green
  /// awake, red costly.
  virtual void markTiles(bool, WorldId) {}
  virtual std::span<const Line> tileMarks(WorldId) const { return {}; }
  /// Of the last step. None where the water runs elsewhere.
  virtual std::span<const Jet> jets(WorldId) const { return {}; }
  virtual Hit cast(DVec3 origin, Vec3 ray, WorldId on = 0) const = 0;
  /// Pieces of what is built as near as that to the way from `a` to `b`, and
  /// maybe a few more.
  virtual std::vector<PiecesSpec> built(DVec3 a, DVec3 b, double within, WorldId on = 0) const = 0;
  /// Where a ray from anywhere meets the ground itself.
  virtual std::optional<DVec3> groundAlong(DVec3 origin, Vec3 direction, WorldId on = 0) const = 0;
  virtual bool inGround(DVec3 at, WorldId on = 0) const = 0;
};

class Simulation : public Shown {
 public:
  /// With its first world.
  explicit Simulation(const WorldSettings& settings = {});
  ~Simulation() override;
  Simulation(const Simulation&) = delete;
  Simulation& operator=(const Simulation&) = delete;

  /// Before the first tick. They have nothing in common but the time and the
  /// sky: each has its own ground, water and solver.
  std::optional<WorldId> addWorld(const WorldSettings& settings);
  /// Both once for each, before the first tick. False with a reason in `error`.
  bool setGround(const GroundSpec& ground, std::string& error, WorldId on = 0);
  /// Without `compute` on the CPU, which has no splashes: for tests. Never
  /// one instead of the other by itself.
  bool startWater(std::shared_ptr<Compute> compute, const WaterSettings& settings, std::string& error, WorldId on = 0);

  /// Something that stays where it is: triangles, counter-clockwise from
  /// their front.
  EntityId addSolid(std::span<const PackedVec3> vertices, std::span<const uint32_t> indices, const Pose& at = {}, WorldId on = 0);
  /// A box round its own middle, `half` to each side. It holds water.
  EntityId addSolidBox(DVec3 half, const Pose& at, WorldId on = 0);
  /// Nothing when the shape has no room in it.
  EntityId addLoose(const LooseSpec& spec, WorldId on = 0);
  EntityId addShip(const ShipSpec& spec, WorldId on = 0);
  /// Nothing for what is neither, and for shapes that are no boxes.
  std::optional<Item> item(EntityId id) const;
  /// Is the same world, by a save: it goes on in the scene.json of that one,
  /// which is of no use after.
  void cameFrom(Simulation& before);
  /// Any that has a script.
  bool scripted() const;
  /// One that something here is made from, or could be.
  std::shared_ptr<const Glb> model(const std::string& file, std::string& error) const;
  /// `instead`: of that one, which keeps its id if only its place is another.
  /// Nothing, with all as it was, when there can be no such thing.
  EntityId arrange(const Item& item, EntityId instead = {});
  EntityId addSpring(DVec3 at, float cubicMetresPerSecond, WorldId on = 0);
  bool setSpring(EntityId spring, float cubicMetresPerSecond);
  EntityId addTurbine(const TurbineSpec& spec, WorldId on = 0);
  EntityId addLamp(const LampSpec& spec, WorldId on = 0);
  EntityId addPole(const PoleSpec& spec, WorldId on = 0);
  EntityId addTransformer(const TransformerSpec& spec, WorldId on = 0);
  /// Between two machines of one world, `metres` long, by the sides it is tied to.
  EntityId addCable(EntityId a, EntityId b, float metres, int aSide = 0, int bSide = 0);
  /// What can be built, once and before anything is.
  bool setParts(const std::filesystem::path& file, std::string& error);
  /// As a player asks for it, from wherever.
  struct Made {
    Outcome outcome = Outcome::Done;
    PartRef part{};
  };
  Made build(const Build& how, WorldId on = 0);
  /// Says of the first of them which it is.
  Made build(const Assemble& how, WorldId on = 0);
  Outcome unbuild(PartRef part);
  Outcome tie(const Tie& how);
  Outcome set(const Set& how);
  Outcome program(const Program& how);
  /// A controller that is nowhere and always has power, for whoever has the
  /// world to try things with: `machine` is of no account. Not in a save.
  void laptop(const Program& how);
  std::optional<ProgramState> laptop() const;
  /// Whether what is left of water in a thin film dries up. What has come to rest
  /// does so only once it is stirred.
  void ageWater(bool ages);
  Outcome design(const Design& how);
  Outcome draw(const Draw& how);
  Outcome press(const Press& how);
  Outcome flip(const Switch& how);
  EntityId join(DVec3 at, Vec3 heading = {0, 0, 1}, WorldId on = 0);
  /// False for an id of something that is gone. A player lets go of everything.
  bool remove(EntityId id);

  /// With the water's next step, as it must not run while the ground changes.
  void dig(DVec3 at, float radius, WorldId on = 0);
  void fill(DVec3 at, float radius, WorldId on = 0);
  /// Any stroke, or one taken back.
  void sculpt(const Cut& cut);
  void pour(DVec3 at, float radius, WorldId on = 0);

  /// The number that decides where which rock and oil is. Another one before
  /// anybody drills.
  void setGeology(uint32_t seed);
  /// The nearest traps, by looking them up.
  std::vector<OilSpot> prospect(DVec3 round, WorldId on = 0);
  std::vector<OreSpot> lodes(DVec3 round, WorldId on = 0);
  std::vector<Seep> seeps(WorldId on = 0) const;

  /// What a player holds down from the next tick on. Older than what is known
  /// already, it is left out.
  void input(EntityId player, const Input& input);

  /// One tick: the requests in the order given, then everything that moves.
  /// The answer is good until the next call.
  const Changes& step(std::span<const Request> requests = {});
  /// What was done from outside since the last tick, for who looks at a world
  /// that stands still.
  const Changes& catchUp();

  /// Writes the world into a folder at the next tick where all of it agrees;
  /// Changes::saves says how it went. What was saved there before stays good
  /// until all of this is written.
  void save(const std::filesystem::path& folder);
  /// The same into a scene.json, for a world that was opened from one. What it
  /// says of things that are not in here stays as it was.
  void save(const SceneFile& scene);
  static std::unique_ptr<Simulation> load(const std::filesystem::path& folder, std::shared_ptr<Compute> compute,
                                          std::string& error);

  /// A new one from a scene. `skipped` says what of it is not in there, and
  /// `placed` where the scene had each of its worlds, which means nothing here.
  static std::unique_ptr<Simulation> open(const SceneSpec& spec, std::shared_ptr<Compute> compute, std::vector<std::string>& skipped,
                                          std::string& error, std::vector<Pose>* placed = nullptr);

  Tick tick() const override;
  EntityId part(PartRef part) const override;
  PartRef partOf(EntityId machine) const override;
  const std::shared_ptr<const Parts>& parts() const override;
  std::optional<LooseState> loose(EntityId id) const override;
  std::optional<PlayerState> player(EntityId id) const override;
  std::optional<Gait> gait(EntityId player) const;
  std::optional<MachineState> machine(EntityId id) const override;
  std::optional<ShipState> ship(EntityId id) const override;
  std::optional<ProgramState> program(EntityId id) const override;
  std::optional<ScreenState> screen(EntityId id) const override;
  std::optional<Flight> flight(EntityId ship) const;
  /// How high the terrain is under or over `at`, along up: m from it.
  std::optional<double> ground(DVec3 at, WorldId on = 0) const;
  /// How high the water stands over `at`, whoever's it is; none in the dry.
  std::optional<double> waterOver(DVec3 at, WorldId on = 0) const;
  WaterReport water(WorldId on = 0) const override;
  std::vector<WaterBody> waterBodies(WorldId on) const override;
  void markTiles(bool shown, WorldId on) override;
  std::span<const Line> tileMarks(WorldId on) const override;
  std::span<const Jet> jets(WorldId on) const override;

  size_t worlds() const override;
  const WorldSettings& settings(WorldId on = 0) const override;
  WorldId on(EntityId id) const override;
  std::vector<EntityId> everything() const override;
  std::vector<EntityId> machines() const override;
  std::vector<EntityId> ships() const override;
  std::optional<Thing> thing(EntityId id) const override;
  std::optional<Guise> guise(EntityId id) const override;
  std::optional<GroundSpec> groundSpec(WorldId on = 0) const override;
  std::shared_ptr<const LFCmsPlanet> planet(WorldId on = 0) const override;
  bool writeCuts(const std::filesystem::path& file, std::string& error, WorldId on = 0) const override;
  std::vector<Vein> veins(WorldId on = 0) const override;
  std::vector<Fire> fires(WorldId on = 0) const override;
  std::vector<MapSheet> sheets(WorldId on = 0) const override;
  const MapSheet* sheet(WorldId on, uint32_t id) const override;
  std::vector<Station> stations(EntityId player) const override;
  /// The radio masts of a world, and how one of them is heard at a place: from
  /// which side of it that is, in degrees, and how well. None when it is not.
  std::vector<Beacon> beacons(WorldId on = 0) const;
  struct HeardRadio {
    double bearing = 0, signal = 0;
  };
  std::optional<HeardRadio> hear(PartRef beacon, DVec3 ear, WorldId on = 0) const;
  /// What a thumper has heard so far.
  std::optional<Section> heard(EntityId thumper) const;
  std::optional<double> sea(WorldId on = 0) const override;
  const std::optional<Sky>& sky() const override;
  double skyTime(double between = 1) const override;
  /// Another one, whose `time` is now, or none. The first world is its home, and
  /// the others that it does not know become moons. False when it cannot be.
  bool setSky(std::optional<Sky> sky, std::string& error);
  /// The picture round everything where there is no sky: an .hdr all round, or
  /// a folder of six. Nothing for none. Whoever shows the world reads it.
  const std::string& surrounding() const;
  void surround(std::string file);
  /// How hard a planet pulls, m/s2, and with it how fast its moons go round.
  /// Guests that are there already are not told.
  bool setGravity(float gravity, WorldId on = 0);
  WaterLook waterLook(WorldId on = 0) override;
  /// What it was started with, when there is any.
  std::optional<WaterSettings> waterSettings(WorldId on = 0) const;
  /// For others to see it: from its next step on, its tiles within `reach` of
  /// these points are kept packed.
  void shareWater(const std::vector<Spot>& points, float reach);
  /// Of its last step that counts, until the next tick. Empty when `since` is
  /// of that step already; it is then of this one.
  std::vector<WaterTile> sharedWater(uint64_t& since, WorldId on = 0) const;
  /// How high all lakes stand, packed: `Changes::levels` go on from there.
  std::vector<uint8_t> sharedLevels(WorldId on = 0) const;
  /// How the rivers differ from when they rest, packed. Nothing when `since` is
  /// of that already; it is then of this.
  std::optional<std::vector<uint8_t>> sharedRivers(uint64_t& since, WorldId on = 0) const;
  void lookFrom(DVec3 eye, WorldId on = 0) override;
  Hit cast(DVec3 origin, Vec3 ray, WorldId on = 0) const override;
  std::vector<PiecesSpec> built(DVec3 a, DVec3 b, double within, WorldId on = 0) const override;
  std::optional<DVec3> groundAlong(DVec3 origin, Vec3 direction, WorldId on = 0) const override;
  bool inGround(DVec3 at, WorldId on = 0) const override;
  /// With LateWater::Lag, for whoever ticks faster than time goes by: waits
  /// until the water's step is done, so that it is not late for the next tick.
  void awaitWater();
  const Work& work() const;

 private:
  struct World;
  std::unique_ptr<World> world_;
};

}  // namespace forge
