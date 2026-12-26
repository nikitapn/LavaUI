// A world in a folder: world.json, and the files it names for what was dug
// and the water. That one is written last and moved into place, so a folder
// always has either the save from before or all of this one.
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <sstream>

#include "math_json.hpp"
#include "world.hpp"

namespace forge {

/// What world.json says. Kept apart from what the world is made of, so that
/// that can change.
struct Saved {
  template <class T>
  struct Of {
    EntityId id;
    WorldId on = 0;
    T is;
  };
  struct GroundFile {
    std::string recipe, planet, edits;
    float extent = 0;
    int depth = 0;
    std::optional<uint32_t> seed;
  };
  struct WaterFile {
    std::string file;
    uint64_t end = 0;
    uint64_t steps = 0;
    uint8_t late = 0;
    bool gpu = false;
    double giveUpSeconds = 0, spacing = 0, filmSeconds = 0;
    std::optional<double> sea;
    std::vector<uint32_t> heldCells;
    std::vector<double> heldVolumes;
    std::vector<uint32_t> rivers;
  };
  struct LooseThing {
    std::vector<PackedVec3> hull;
    float density = 0, friction = 0;
    LooseState state;
    float sea = 0;
    Vec3 flow;
  };
  struct Flown {
    LooseThing is;
    Flight flight;
    struct Held {
      EntityId id;
      Pose seat;
      bool helm = false;
    };
    std::vector<Held> aboard;
  };
  struct Answer {
    uint32_t request = 0;
    uint8_t outcome = 0;
    Tick tick = 0;
  };
  struct Somebody {
    DVec3 at;
    Vec3 velocity, heading;
    float pitch = 0;
    bool onGround = false, swimming = false;
    EntityId holding;
    Quat turn;
    /// They go on as the same player: what they asked for before is not done
    /// again, and what they held down before does not come back late.
    uint32_t input = 0;
    std::vector<Answer> answers;
  };
  /// Asked for, and not done when it was saved.
  struct Built {
    TurbineSpec spec;
    bool on = true;
  };
  struct Lit {
    LampSpec spec;
    bool on = true;
  };
  /// A construct as it stands: its parts, the machines they are, and the pieces
  /// of its grid.
  struct Town {
    uint32_t id = 0, next = 1;
    std::string name;
    WorldId on = 0;
    Pose pose;
    float cell = 0.25f;
    struct One {
      Piece is;
      EntityId machine;
      bool running = true;
      float open = 0, set = 0, head = 0;
      bool oneWay = false;
      std::optional<double> drilled{}, oil{}, charge{};
      std::optional<std::string> call{};
      struct Does {
        std::string name;
        Controller::Kept program;
      };
      std::optional<Does> does{};
      struct Screen {
        std::optional<ScreenLayout> own{};
        std::vector<Controller::Kept::Channel> sent{};
        uint64_t pressed = 0;
      };
      std::optional<Screen> screen{};
    };
    std::vector<One> parts;
    struct Chunk {
      Cell at;
      EntityId id;
    };
    std::vector<Chunk> chunks;
  };
  template <class T>
  struct Standing {
    T spec;
  };
  struct Tied {
    EntityId a, b;
    float metres = 0;
    int aSide = 0, bSide = 0;
    DVec3 from, to;
  };

  struct Place {
    std::string name;
    float gravity = 0;
    double planetRadius = 0;
    std::optional<int32_t> node;
    bool airless = false;
    std::optional<GroundFile> ground;
    std::optional<WaterFile> water;
  };

  int version = 1;
  uint64_t serial = 0;
  Tick tick = 0;
  std::optional<Sky> sky;
  std::vector<Place> worlds;
  Directory::Saved ids;
  /// The list of what can be built, from the folder.
  std::string parts;
  std::string surrounding;
  uint32_t lastConstruct = 0;
  std::optional<uint32_t> geology;
  std::optional<std::vector<Of<OilField>>> fields;
  std::optional<std::vector<Of<Lode>>> veins;
  std::optional<std::vector<Of<Seep>>> seeps;
  std::optional<std::vector<Of<MapSheet>>> sheets;
  std::optional<std::vector<Of<Hole>>> wells;
  std::vector<Town> constructs;
  struct Called {
    EntityId id;
    std::string name;
  };
  std::vector<Called> names;
  struct Seen {
    EntityId id;
    Guise guise;
  };
  std::vector<Seen> guises;
  std::vector<Of<LightSpec>> lights;
  std::vector<Of<CameraSpec>> cameras;
  std::vector<Of<WaxSpec>> waxes;
  std::vector<Of<GroupSpec>> groups;
  struct Hung {
    EntityId id, under;
  };
  std::vector<Hung> hung;
  struct Bound {
    EntityId id;
    Script is;
  };
  std::vector<Bound> scripts;
  std::vector<Of<SolidMesh>> meshes;
  std::vector<Of<SolidBox>> boxes;
  std::vector<Of<Structure>> structures;
  std::vector<Of<LooseThing>> loose;
  std::vector<Of<Flown>> ships;
  std::vector<Of<Somebody>> players;
  std::vector<Of<Spring>> springs;
  std::vector<Of<Built>> turbines;
  std::vector<Of<Lit>> lamps;
  std::vector<Of<Standing<PoleSpec>>> poles;
  std::vector<Of<Standing<TransformerSpec>>> transformers;
  std::vector<Of<Tied>> cables;
  /// How the grid ran. In a save from before there was one it starts anew.
  struct Turning {
    EntityId id;
    double ran = 0, gate = 0, hertz = 0, fault = 0;
  };
  struct Motored {
    EntityId id;
    double speed = 0;
    bool ready = false;
  };
  struct Warm {
    EntityId id;
    double heat = 0;
  };
  /// Of batteries, and of panels what they wait and have of the sun.
  struct Stored {
    EntityId id;
    bool empty = false;
    double takes = 0, waits = 0, sun = -1, gate = 0, hertz = 0, fault = 0;
  };
  std::optional<std::vector<Stored>> stored;
  std::optional<std::vector<Turning>> turning;
  std::optional<std::vector<Motored>> motors;
  std::optional<std::vector<Warm>> warm;
};

struct SavedVersion {
  int version = 0;
};

namespace {

/// A drill goes no deeper than its rod is long, whatever a file says.
double drilledSoFar(std::optional<double> depth) { return depth && *depth > 0 ? std::min(*depth, 150.0) : 0; }

constexpr const char* kManifest = "world.json";
constexpr glz::opts kStrict{.error_on_unknown_keys = true, .error_on_missing_keys = true};

bool flushed(const std::filesystem::path& path, int flags) {
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0;
  ::close(fd);
  return ok;
}

/// Nothing when it is not there or cannot be read.
std::optional<std::string> readFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  // An empty file sets the stream it goes into to failed, not this one.
  if (in) text << in.rdbuf();
  return in ? std::optional(std::move(text).str()) : std::nullopt;
}

std::string numbered(uint64_t serial, size_t world) { return std::to_string(serial) + (world ? "-" + std::to_string(world) : ""); }
std::string groundFile(uint64_t serial, size_t world) { return "ground-" + numbered(serial, world) + ".cms"; }
std::string waterFile(uint64_t serial, size_t world) { return "water-" + numbered(serial, world) + ".water"; }

/// The reason why it cannot be gone by, or none.
std::string understand(const std::string& text, Saved& out) {
  // Another version is another version, whatever else is in it.
  SavedVersion is;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (const auto wrong = glz::read<kLoose>(is, text)) return glz::format_error(wrong, text);
  if (is.version != Saved{}.version) return "it is of version " + std::to_string(is.version);
  if (const auto wrong = glz::read<kStrict>(out, text)) return glz::format_error(wrong, text);
  // Its files are its own, by the names they are given here: nothing else in
  // the folder, or out of it, is read or taken away for it.
  if (out.worlds.empty() || out.worlds.size() > kMostWorlds) return "it has no world, or too many";
  for (size_t i = 0; i < out.worlds.size(); ++i) {
    const Saved::Place& w = out.worlds[i];
    if (w.ground && w.ground->edits != groundFile(out.serial, i)) return "its ground is in a file of another name";
    if (w.water && w.water->file != waterFile(out.serial, i)) return "its water is in a file of another name";
    if (w.water && !w.ground) return "it has water and no ground";
    if (w.water && w.water->heldCells.size() != w.water->heldVolumes.size()) return "the water held in its lakes does not add up";
  }
  return {};
}

/// As it is found from the folder, which may move with what it is made from.
std::string from(const std::filesystem::path& folder, const std::filesystem::path& file) {
  return file.empty() ? "" : std::filesystem::proximate(std::filesystem::absolute(file), std::filesystem::absolute(folder)).string();
}
std::filesystem::path to(const std::filesystem::path& folder, const std::string& file) {
  return file.empty() ? std::filesystem::path() : (folder / file).lexically_normal();
}

}  // namespace

bool flushedFolder(const std::filesystem::path& folder) { return flushed(folder, O_RDONLY | O_DIRECTORY); }

std::string replaceFile(const std::filesystem::path& path, const std::string& text) {
  std::filesystem::path fresh = path;
  fresh += ".new";
  {
    std::ofstream file(fresh, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (!file || !flushed(fresh, O_RDONLY)) return "could not write " + fresh.string();
  }
  std::error_code failed;
  std::filesystem::rename(fresh, path, failed);
  if (failed) return "could not put " + fresh.string() + " in place";
  return {};
}

std::string Simulation::World::write(const std::filesystem::path& folder) {
  std::error_code failed;
  std::filesystem::create_directories(folder, failed);
  if (failed) return "could not make " + folder.string();
  if (std::ranges::any_of(lands, [](const auto& in) { return in->waterStopped; })) return "the water has stopped: " + folder.string() + " is left as it was";

  // Never the names a save before used: those files are good until this one is.
  Saved before;
  const bool known = std::filesystem::exists(folder / kManifest, failed);
  if (failed) return "could not look into " + folder.string();
  if (known) {
    const auto old = readFile(folder / kManifest);
    const std::string wrong = old ? understand(*old, before) : "it cannot be read";
    if (!wrong.empty()) return folder.string() + " holds a save that is not understood, and is left as it was: " + wrong;
  }
  serial = std::max(serial, before.serial) + 1;
  const auto used = [&](size_t i) {
    return std::filesystem::exists(folder / groundFile(serial, i), failed) || std::filesystem::exists(folder / waterFile(serial, i), failed);
  };
  for (size_t i = 0; i < lands.size();) used(i) ? (++serial, i = 0) : ++i;

  Saved out;
  out.serial = serial;
  out.tick = tick - 1;  // this one has not begun
  out.sky = sky;
  out.ids = directory.save();
  for (const auto& [id, name] : names) out.names.push_back({id, name});
  for (const auto& [id, guise] : guises) out.guises.push_back({id, guise}), out.guises.back().guise.model = from(folder, guise.model);
  char why[256]{};
  for (const auto& in : lands) {
    const WorldSettings& w = in->settings;
    Saved::Place& to = out.worlds.emplace_back(Saved::Place{w.name, w.gravity, w.planetRadius, w.node, w.airless, {}, {}});
    if (in->ground) {
      const GroundSpec& spec = in->ground->spec();
      to.ground = {from(folder, spec.recipe), from(folder, spec.planet), groundFile(serial, in->id), spec.extent, spec.depth, spec.seed};
      if (lf_cms_save(in->ground->volume(), (folder / to.ground->edits).c_str(), why, sizeof why) != 0) return why;
    }
    if (in->water) {
      const WaterSettings& s = in->water->settings();
      const WaterReport r = in->water->report();
      to.water = {waterFile(serial, in->id), 0, r.steps, uint8_t(s.late), r.onGpu, s.giveUpSeconds, s.spacing, s.filmSeconds, s.sea, {}, {}, {}};
      if (const Lakes* lakes = in->water->lakes())
        to.water->heldCells = lakes->heldCells(), to.water->heldVolumes = lakes->heldVolumes(), to.water->rivers = lakes->liveRivers();
      std::string error;
      to.water->end = in->water->save((folder / to.water->file).string(), (folder / to.ground->edits).string(), error);
      if (!to.water->end) return error;
    }
  }
  const auto at = [this](entt::entity e) { return registry.get<On>(e).on; };
  for (const auto [e, id, mesh] : registry.view<Id, SolidMesh>().each()) out.meshes.push_back({id.id, at(e), mesh});
  for (const auto [e, id, light] : registry.view<Id, LightSpec>().each()) out.lights.push_back({id.id, at(e), light});
  for (const auto [e, id, camera] : registry.view<Id, CameraSpec>().each()) out.cameras.push_back({id.id, at(e), camera});
  for (const auto [e, id, wax] : registry.view<Id, WaxSpec>().each()) out.waxes.push_back({id.id, at(e), wax});
  for (const auto [e, id, group] : registry.view<Id, GroupSpec>().each()) out.groups.push_back({id.id, at(e), group});
  for (const auto& [id, on] : hung) out.hung.push_back({id, on});
  for (const auto& [id, is] : scripts) out.scripts.push_back({id, is});
  for (const auto [e, id, box] : registry.view<Id, SolidBox>(entt::exclude<Turbine, Gate>).each()) out.boxes.push_back({id.id, at(e), box});
  for (const auto [e, id, built] : registry.view<Id, Structure>(entt::exclude<Pieces>).each()) out.structures.push_back({id.id, at(e), built});
  for (const auto [e, id, l] : registry.view<Id, Loose>().each()) {
    Saved::LooseThing is{l.isShip ? std::vector<PackedVec3>{} : l.spec.hull, l.spec.density, l.spec.friction, l.state, std::max(l.sea, -l.reach), l.flow};
    const Ship* ship = registry.try_get<Ship>(e);
    if (!ship) {
      out.loose.push_back({id.id, at(e), std::move(is)});
      continue;
    }
    auto& flown = out.ships.emplace_back(id.id, at(e), Saved::Flown{std::move(is), ship->flight, {}}).is;
    for (const entt::entity other : ship->aboard) {
      const Aboard& a = registry.get<Aboard>(other);
      flown.aboard.push_back({this->id(other), a.seat, a.helm});
    }
  }
  for (const entt::entity e : players) {
    const PlayerState s = playerState(e);
    const Hold* hold = registry.try_get<Hold>(e);
    out.players.push_back({id(e), at(e), {s.at, s.velocity, s.heading, s.pitch, s.onGround, s.swimming, s.holding, hold ? hold->turn : Quat{}, s.input, {}}});
    for (const Result& a : registry.get<Player>(e).answers)
      if (a.request) out.players.back().is.answers.push_back({a.request, uint8_t(a.outcome), a.tick});
  }
  for (const auto [e, id, spring] : registry.view<Id, Spring>().each()) out.springs.push_back({id.id, at(e), spring});
  for (const entt::entity e : machines) {
    const Machine& m = registry.get<Machine>(e);
    if (m.part.construct) continue;  // it comes with that
    if (const Well* w = registry.try_get<Well>(e)) {
      if (!out.wells) out.wells.emplace();
      out.wells->push_back({id(e), at(e), {m.at, *w}});
      continue;
    }
    if (const Turbine* t = registry.try_get<Turbine>(e)) out.turbines.push_back({id(e), at(e), {t->spec, m.state.on}});
    else if (const Pole* p = registry.try_get<Pole>(e)) out.poles.push_back({id(e), at(e), {p->spec}});
    else if (const Transformer* f = registry.try_get<Transformer>(e)) out.transformers.push_back({id(e), at(e), {f->spec}});
    else out.lamps.push_back({id(e), at(e), {registry.get<Lamp>(e).spec, m.state.on}});
  }
  if (parts) out.parts = from(folder, parts->file);
  out.surrounding = from(folder, surrounding);
  out.lastConstruct = lastConstruct, out.geology = geologySeed;
  for (const auto& in : lands) {
    for (const MapSheet& s : in->sheets) {
      if (!out.sheets) out.sheets.emplace();
      out.sheets->push_back({{}, in->id, s});
    }
    for (const Seep& s : in->seeps) {
      if (!out.seeps) out.seeps.emplace();
      out.seeps->push_back({{}, in->id, s});
    }
    for (const Lode& l : in->veins) {
      if (!out.veins) out.veins.emplace();
      out.veins->push_back({{}, in->id, l});
    }
    for (const OilField& f : in->fields) {
      if (!out.fields) out.fields.emplace();
      out.fields->push_back({{}, in->id, f});
    }
  }
  for (const auto& [number, c] : constructs) {
    Saved::Town& to = out.constructs.emplace_back(Saved::Town{number, c.next, c.name, c.on, c.grid.pose, c.grid.cell, {}, {}});
    for (const auto& [n, part] : c.parts) {
      Saved::Town::One& one = to.parts.emplace_back(Saved::Town::One{part.piece, {}});
      if (part.machine == entt::null) continue;
      const MachineState& s = registry.get<Machine>(part.machine).state;
      one.machine = id(part.machine), one.running = s.on, one.open = s.open, one.set = s.set;
      if (const Plumbing* p = registry.try_get<Plumbing>(part.machine)) one.head = p->spec.head, one.oneWay = p->spec.oneWay;
      if (const Drill* d = registry.try_get<Drill>(part.machine)) one.drilled = d->depth;
      if (const WaterWell* d = registry.try_get<WaterWell>(part.machine)) one.drilled = d->depth;
      if (const Thumper* t = registry.try_get<Thumper>(part.machine)) one.drilled = t->thumps;
      if (const Battery* b = registry.try_get<Battery>(part.machine)) one.charge = b->held;
      if (const Mast* mast = registry.try_get<Mast>(part.machine)) one.call = mast->call;
      if (const OilIn* has = registry.try_get<OilIn>(part.machine)) one.oil = has->held;
      if (const Controller* c = registry.try_get<Controller>(part.machine)) one.does = {c->name, c->keep()};
      if (const Touchscreen* t = registry.try_get<Touchscreen>(part.machine)) {
        auto& kept = one.screen.emplace();
        if (t->own) kept.own = t->layout;
        for (const auto& [channel, value] : t->sent) kept.sent.push_back({channel, value.real, value.number});
        kept.pressed = t->pressed;
      }
    }
    for (const auto& [at, chunk] : c.chunks)
      if (chunk.pieces != entt::null) to.chunks.push_back({at, id(chunk.pieces)});
  }
  out.stored.emplace(), out.turning.emplace(), out.motors.emplace(), out.warm.emplace();
  for (const entt::entity e : machines) {
    if (const Turbine* t = registry.try_get<Turbine>(e)) out.turning->push_back({id(e), t->ran, t->gate, t->hertz, t->fault});
    if (const Generator* g = registry.try_get<Generator>(e)) out.turning->push_back({id(e), g->ran, g->gate, g->hertz, g->fault});
    if (const Battery* b = registry.try_get<Battery>(e)) out.stored->push_back({.id = id(e), .empty = b->empty, .takes = b->takes, .gate = b->gate, .hertz = b->hertz, .fault = b->fault});
    if (const Panel* p = registry.try_get<Panel>(e)) out.stored->push_back({.id = id(e), .waits = p->waits, .sun = p->sun, .gate = p->gate, .hertz = p->hertz, .fault = p->fault});
    if (const Motor* m = registry.try_get<Motor>(e)) out.motors->push_back({id(e), m->speed, m->ready});
  }
  for (const entt::entity e : cables)
    if (const double heat = registry.get<Cable>(e).heat; heat > 0) out.warm->push_back({id(e), heat});
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    out.cables.push_back({id(e), at(e), {id(c.a), id(c.b), c.metres, c.aSide, c.bSide, c.from, c.to}});
  }

  std::string text;
  if (glz::write_json(out, text)) return "could not write down the world";
  if (const std::string wrong = replaceFile(folder / kManifest, text); !wrong.empty()) return wrong;
  // Until the folder is on the disk, the save from before may be what is found
  // there after a power cut: its files stay.
  if (!flushedFolder(folder)) return "could not make sure that " + folder.string() + " is written";
  for (size_t i = 0; known && i < before.worlds.size(); ++i) {
    if (before.worlds[i].ground) std::filesystem::remove(folder / groundFile(before.serial, i), failed);
    if (before.worlds[i].water) std::filesystem::remove(folder / waterFile(before.serial, i), failed);
  }
  return {};
}

std::string Simulation::World::flood(Land& in, std::shared_ptr<Compute> compute, const WaterSettings& how, const Water::Restored* saved,
                                     const std::string& file, const std::string& edits) {
  std::string error;
  in.water = Water::make(*in.ground, std::move(compute), how, in.settings.gravity, saved != nullptr, error);
  if (!in.water || !saved) return error;
  // Its walls and pipes are there before it is, and so is whoever is in it.
  std::vector<DVec3> eyes;
  for (const entt::entity e : players)
    if (registry.get<On>(e).on == in.id) eyes.push_back(registry.get<Player>(e).walk.at());
  for (const auto [e, l, on] : registry.view<Loose, On>().each())
    if (on.on == in.id) eyes.push_back(l.middle);
  in.water->setPipes(pipes(in));
  in.pipesChanged = false;
  in.water->setSolids(solids(in));
  in.boxesChanged = false;
  in.water->watch(eyes);
  in.water->follow(true);
  in.water->restore(file, *saved, edits, error);
  return error;
}

std::string Simulation::World::read(const std::filesystem::path& folder, std::shared_ptr<Compute> compute) {
  const auto text = readFile(folder / kManifest);
  if (!text) return "no world in " + folder.string();
  Saved in;
  if (const std::string wrong = understand(*text, in); !wrong.empty()) return "world.json: " + wrong;
  for (const Saved::Place& w : in.worlds)
    if (w.water && w.water->gpu != (compute != nullptr)) return w.water->gpu ? "its water ran on a GPU, and there is none" : "its water ran on the CPU";

  tick = in.tick;
  serial = in.serial;
  geologySeed = in.geology.value_or(geologySeed);
  if (in.sky) {
    if (const std::string wrong = in.sky->problem(); !wrong.empty()) return "world.json: its sky: " + wrong;
    sky = std::move(in.sky);
  }
  std::string error;
  lands.clear();
  for (Saved::Place& w : in.worlds) {
    Land& land = *lands.emplace_back(std::make_unique<Land>(WorldId(lands.size()), WorldSettings{w.gravity, w.planetRadius, w.name, w.node, w.airless, {}}));
    if (!w.ground) continue;
    const GroundSpec spec{to(folder, w.ground->recipe), to(folder, w.ground->planet), w.ground->extent, w.ground->depth, w.ground->seed};
    land.ground = Ground::make(spec, (folder / w.ground->edits).string(), land.physics, error);
    if (!land.ground) return error;
  }
  seat();

  directory.restore(in.ids);
  // What others lie on comes before them.
  bool good = true;
  const auto there = [&](const auto& things) { return std::ranges::all_of(things, [&](const auto& s) { return s.on < lands.size(); }); };
  if (!there(in.meshes) || !there(in.boxes) || !there(in.structures) || !there(in.loose) || !there(in.ships) || !there(in.players) || !there(in.springs) ||
      !there(in.turbines) || !there(in.lamps) || !there(in.poles) || !there(in.transformers) || !there(in.lights) || !there(in.cameras) || !there(in.waxes) || !there(in.groups))
    return "world.json: something is in a world that is not there";
  if ((in.fields && !there(*in.fields)) || (in.wells && !there(*in.wells))) return "world.json: an oil field is in a world that is not there";
  if (in.veins && !there(*in.veins)) return "world.json: a vein is in a world that is not there";
  if (in.sheets && !there(*in.sheets)) return "world.json: a map is of a world that is not there";
  if (in.sheets)
    for (const auto& s : *in.sheets) good &= s.is.sound(), lands[s.on]->sheets.push_back(s.is);
  if (in.seeps && !there(*in.seeps)) return "world.json: a pit is in a world that is not there";
  if (in.seeps)
    for (const auto& s : *in.seeps) good &= sound(s.is), lands[s.on]->seeps.push_back(s.is), lands[s.on]->springsChanged = true;
  if (in.veins)
    for (const auto& s : *in.veins) good &= sound(s.is), lands[s.on]->veins.push_back(s.is);
  if (in.fields)
    for (const auto& s : *in.fields) good &= sound(s.is), lands[s.on]->fields.push_back(s.is);
  if (in.wells)
    for (const auto& s : *in.wells) good &= sound(s.is.is) && bool(well(*lands[s.on], s.is.at, s.is.is, s.id));
  for (auto& s : in.meshes) good &= bool(solid(*lands[s.on], std::move(s.is), s.id));
  for (const auto& s : in.lights) good &= bool(light(*lands[s.on], s.is, s.id));
  for (const auto& s : in.cameras) good &= bool(camera(*lands[s.on], s.is, s.id));
  for (const auto& s : in.waxes) good &= bool(lava(*lands[s.on], s.is, s.id));
  for (const auto& s : in.groups) good &= bool(group(*lands[s.on], s.is, s.id));
  for (const auto& h : in.hung) hung[h.id] = h.under;
  for (const auto& s : in.scripts) scripts[s.id] = s.is;
  for (const auto& s : in.boxes) good &= bool(box(*lands[s.on], s.is, s.id));
  for (auto& s : in.structures) good &= bool(structure(*lands[s.on], std::move(s.is), s.id));
  for (const auto& s : in.turbines) good &= bool(turbine(*lands[s.on], s.is.spec, s.is.on, s.id));
  for (const auto& s : in.lamps) good &= bool(lamp(*lands[s.on], s.is.spec, s.is.on, s.id));
  for (const auto& s : in.poles) good &= bool(pole(*lands[s.on], s.is.spec, s.id));
  for (const auto& s : in.transformers) good &= bool(transformer(*lands[s.on], s.is.spec, s.id));
  surrounding = to(folder, in.surrounding).string();
  if (!in.parts.empty() && !(parts = readParts(to(folder, in.parts), error))) return error;
  std::map<std::pair<uint32_t, Cell>, EntityId> chunks;
  for (const Saved::Town& c : in.constructs) {
    Construct* made = parts && c.on < lands.size() && c.cell > 0 ? construct(c.id, c.on, Grid{c.pose, c.cell}, c.name) : nullptr;
    if (!made) return "world.json: a construct cannot be";
    for (const auto& one : c.parts) {
      const PartDef* def = parts->find(one.is.kind);
      if (!def) return "world.json: there is no part \"" + one.is.kind + "\" any more in " + parts->file.string();
      // Whether there is room was asked when it was built. A part that is larger
      // since then is no reason to lose the world.
      if (one.is.rot >= Turned::kWays || one.is.part == 0 || one.is.part > 0xffff || std::ranges::any_of(one.is.cell, [](int v) { return std::abs(v) > kGridEnd; }) ||
          made->parts.contains(one.is.part))
        return "world.json: a part cannot stand where it does";
      stand(*made, one.is, *def, {one.machine, one.running, one.open, one.set, one.head, one.oneWay, drilledSoFar(one.drilled), one.oil ? std::optional(std::clamp(*one.oil, 0.0, 1e6)) : std::nullopt, one.charge, true, one.call.value_or("")});
      const entt::entity machine = made->parts.at(one.is.part).machine;
      good &= (machine != entt::null) == bool(one.machine);
      Controller* c = machine == entt::null ? nullptr : registry.try_get<Controller>(machine);
      if (c && one.does) {
        if (!c->restore(one.does->program)) return "world.json: a program cannot be run any more";
        c->name = one.does->name, registry.get<Machine>(machine).state.on = one.running;
      }
      if (Touchscreen* t = machine == entt::null ? nullptr : registry.try_get<Touchscreen>(machine); t && one.screen) {
        if (design({one.machine, one.screen->own}) != Outcome::Done) return "world.json: a touchscreen makes no sense";
        for (const auto& s : one.screen->sent) t->sent.insert_or_assign(s.number, Signals::Value{s.real, s.value});
        t->pressed = one.screen->pressed, presses = std::max(presses, t->pressed);
      }
    }
    made->next = std::max(made->next, c.next);
    for (const auto& chunk : c.chunks) chunks[{c.id, chunk.at}] = chunk.id;
  }
  lastConstruct = std::max(lastConstruct, in.lastConstruct);
  putUp(&chunks);
  for (const auto& s : in.cables) {
    const std::pair ends{s.is.from, s.is.to};
    good &= bool(cable(s.is.a, s.is.b, s.is.metres, s.is.aSide, s.is.bSide, &ends, s.id));
  }
  const auto part = [](double v) { return std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 0.0; };
  if (in.turning)
    for (const auto& s : *in.turning) {
      if (Turbine* t = find<Turbine>(s.id); t && std::isfinite(s.ran) && std::isfinite(s.hertz) && std::isfinite(s.fault))
        t->ran = s.ran, t->gate = part(s.gate), t->hertz = std::clamp(s.hertz, 0.0, 100.0), t->fault = s.fault;
      else if (Generator* g = find<Generator>(s.id); g && std::isfinite(s.ran) && std::isfinite(s.hertz) && std::isfinite(s.fault))
        g->ran = std::clamp(s.ran, 0.0, Generator::kRunUp), g->gate = part(s.gate), g->hertz = std::clamp(s.hertz, 0.0, 100.0), g->fault = s.fault;
    }
  if (in.stored)
    for (const auto& s : *in.stored) {
      if (!std::isfinite(s.takes) || !std::isfinite(s.waits) || !std::isfinite(s.sun) || !std::isfinite(s.hertz) || !std::isfinite(s.fault)) continue;
      const double hertz = std::clamp(s.hertz, 0.0, 100.0);
      if (Battery* b = find<Battery>(s.id)) b->empty = s.empty, b->takes = std::clamp(s.takes, 0.0, double(b->spec.watts)), b->gate = part(s.gate), b->hertz = hertz, b->fault = s.fault;
      if (Panel* p = find<Panel>(s.id)) p->waits = std::clamp(s.waits, 0.0, 60.0), p->sun = std::min(s.sun, 1.0), p->gate = part(s.gate), p->hertz = hertz, p->fault = s.fault;
    }
  if (in.motors)
    for (const auto& s : *in.motors)
      if (Motor* m = find<Motor>(s.id)) m->speed = part(s.speed), m->ready = s.ready;
  if (in.warm)
    for (const auto& s : *in.warm)
      if (Cable* c = find<Cable>(s.id); c && std::isfinite(s.heat)) c->heat = s.heat;
  for (const auto& s : in.springs) good &= bool(spring(*lands[s.on], s.is, s.id));
  for (const auto& s : in.loose) {
    LooseSpec spec;
    spec.hull = s.is.hull, spec.density = s.is.density, spec.friction = s.is.friction;
    good &= bool(loose(*lands[s.on], spec, s.id, &s.is.state));
    if (Loose* l = find<Loose>(s.id)) l->sea = s.is.sea, l->flow = s.is.flow;
  }
  for (const auto& s : in.players) {
    good &= bool(player(*lands[s.on], s.is.at, s.is.heading, s.id));
    Player* p = find<Player>(s.id);
    if (!p) continue;
    put(p->walk.body.velocity, s.is.velocity);
    p->walk.pitch = p->input.pitch = s.is.pitch;
    p->walk.body.on_ground = s.is.onGround;
    p->walk.body.swimming = s.is.swimming;
    p->input.sequence = s.is.input;
    for (const auto& a : s.is.answers) {
      good &= a.request != 0 && a.outcome <= uint8_t(kLastOutcome);
      p->answers[a.request % p->answers.size()] = {s.id, a.request, Outcome(a.outcome), a.tick};
    }
    if (!s.is.holding) continue;
    const entt::entity thing = directory.find(s.is.holding), who = directory.find(s.id);
    if (thing == entt::null || !registry.all_of<Loose>(thing) || registry.all_of<HeldBy>(thing) ||
        registry.get<On>(thing).on != s.on) {
      good = false;
      continue;
    }
    take(who, thing);
    registry.get<Hold>(who).turn = s.is.turn;
  }
  // Whoever is in one is there by now.
  for (const auto& s : in.ships) {
    const EntityId made = ship(*lands[s.on], {{}, s.is.is.density, true}, s.id, &s.is.is.state);
    good &= bool(made);
    if (!made) continue;
    const entt::entity e = directory.find(made);
    Loose& l = registry.get<Loose>(e);
    l.sea = s.is.is.sea, l.flow = s.is.is.flow;
    registry.get<Ship>(e).flight = s.is.flight;
    for (const auto& held : s.is.aboard) {
      const entt::entity other = directory.find(held.id);
      if (other == entt::null || registry.all_of<Aboard>(other) || registry.any_of<Ship, Hold, HeldBy>(other) || registry.get<On>(other).on != s.on ||
          !(registry.all_of<Player>(other) || (registry.all_of<Loose>(other) && !held.helm)) || (held.helm && registry.get<Ship>(e).pilot != entt::null)) {
        good = false;
        continue;
      }
      seat(e, other, held.seat, held.helm);
    }
    registry.get<Ship>(e).told = shipState(e);
  }
  for (Saved::Called& n : in.names)
    if (directory.find(n.id) != entt::null) names[n.id] = std::move(n.name);
  for (const Saved::Seen& l : in.guises)
    if (directory.find(l.id) != entt::null) guises[l.id] = l.guise, guises[l.id].model = to(folder, l.guise.model).string();
  if (!good || !directory.whole()) return "world.json names something twice, or that cannot be";
  for (size_t i = 0; i < lands.size(); ++i) {
    const Saved::Place& w = in.worlds[i];
    if (!w.water) continue;
    const WaterSettings s{LateWater(w.water->late), w.water->giveUpSeconds, w.water->spacing, w.water->filmSeconds, w.water->sea};
    const Water::Restored saved{w.water->end, w.water->steps, w.water->heldCells, w.water->heldVolumes, w.water->rivers};
    error = flood(*lands[i], compute, s, &saved, (folder / w.water->file).string(), (folder / w.ground->edits).string());
    if (!error.empty()) return error;
  }
  // The lamps were lit, and nobody has to hear of it again.
  if (!machines.empty()) electrify(1e-9);
  next.clear();
  return {};
}

}  // namespace forge
