// A world in a folder: world.json, and the files it names for what was dug
// and the water. That one is written last and moved into place, so a folder
// always has either the save from before or all of this one.
#include <fcntl.h>
#include <unistd.h>

#include <fstream>
#include <glaze/glaze.hpp>
#include <sstream>

#include "world.hpp"

namespace forge {

/// What world.json says. Kept apart from what the world is made of, so that
/// that can change.
struct Saved {
  template <class T>
  struct Of {
    EntityId id;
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
    std::vector<Vec3> hull;
    float density = 0, friction = 0;
    LooseState state;
    float sea = 0;
    Vec3 flow;
  };
  struct Somebody {
    DVec3 at;
    Vec3 velocity, heading;
    float pitch = 0;
    bool onGround = false, swimming = false;
    EntityId holding;
    Quat turn;
  };
  struct Built {
    TurbineSpec spec;
    bool on = true;
    PartRef part;
  };
  struct Lit {
    LampSpec spec;
    bool on = true;
    PartRef part;
  };
  template <class T>
  struct Standing {
    T spec;
    PartRef part;
  };
  struct Tied {
    EntityId a, b;
    float metres = 0;
    int aSide = 0, bSide = 0;
  };

  int version = 1;
  uint64_t serial = 0;
  Tick tick = 0;
  float gravity = 0;
  double planetRadius = 0;
  std::optional<GroundFile> ground;
  std::optional<WaterFile> water;
  Directory::Saved ids;
  std::vector<Of<SolidMesh>> meshes;
  std::vector<Of<SolidBox>> boxes;
  std::vector<Of<Structure>> structures;
  std::vector<Of<LooseThing>> loose;
  std::vector<Of<Somebody>> players;
  std::vector<Of<Spring>> springs;
  std::vector<Of<Built>> turbines;
  std::vector<Of<Lit>> lamps;
  std::vector<Of<Standing<PoleSpec>>> poles;
  std::vector<Of<Standing<TransformerSpec>>> transformers;
  std::vector<Of<Tied>> cables;
};

namespace {

constexpr const char* kManifest = "world.json";
constexpr glz::opts kStrict{.error_on_unknown_keys = true, .error_on_missing_keys = true};

bool flushed(const std::filesystem::path& path, int flags) {
  const int fd = ::open(path.c_str(), flags);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0;
  ::close(fd);
  return ok;
}

std::string readFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return in ? std::move(text).str() : std::string();
}

/// As it is found from the folder, which may move with what it is made from.
std::string from(const std::filesystem::path& folder, const std::filesystem::path& file) {
  return file.empty() ? "" : std::filesystem::proximate(std::filesystem::absolute(file), std::filesystem::absolute(folder)).string();
}
std::filesystem::path to(const std::filesystem::path& folder, const std::string& file) {
  return file.empty() ? std::filesystem::path() : (folder / file).lexically_normal();
}

}  // namespace

std::string Simulation::World::write(const std::filesystem::path& folder) {
  std::error_code failed;
  std::filesystem::create_directories(folder, failed);
  if (failed) return "could not make " + folder.string();
  if (waterStopped) return "the water has stopped: " + folder.string() + " is left as it was";

  // Never the names a save before used: those files are good until this one is.
  Saved before;
  const std::string old = readFile(folder / kManifest);
  const bool known = !old.empty() && !glz::read<kStrict>(before, old);
  if (!old.empty() && !known) return folder.string() + " holds a save this cannot read, and is left as it was";
  serial = std::max(serial, before.serial) + 1;

  Saved out;
  out.serial = serial;
  out.tick = tick - 1;  // this one has not begun
  out.gravity = settings.gravity;
  out.planetRadius = settings.planetRadius;
  out.ids = directory.save();
  char why[256]{};
  if (ground) {
    const GroundSpec& spec = ground->spec();
    out.ground = {from(folder, spec.recipe), from(folder, spec.planet), "ground-" + std::to_string(serial) + ".cms", spec.extent, spec.depth, spec.seed};
    if (lf_cms_save(ground->volume(), (folder / out.ground->edits).c_str(), why, sizeof why) != 0) return why;
  }
  if (water) {
    const WaterSettings& s = water->settings();
    const WaterReport r = water->report();
    out.water = {"water-" + std::to_string(serial) + ".water", 0, r.steps, uint8_t(s.late), r.onGpu, s.giveUpSeconds, s.spacing, s.filmSeconds, s.sea, {}, {}, {}};
    if (const Lakes* lakes = water->lakes())
      out.water->heldCells = lakes->heldCells(), out.water->heldVolumes = lakes->heldVolumes(), out.water->rivers = lakes->liveRivers();
    std::string error;
    out.water->end = water->save((folder / out.water->file).string(), (folder / out.ground->edits).string(), error);
    if (!out.water->end) return error;
  }
  for (const auto [e, id, mesh] : registry.view<Id, SolidMesh>().each()) out.meshes.push_back({id.id, mesh});
  for (const auto [e, id, box] : registry.view<Id, SolidBox>(entt::exclude<Turbine>).each()) out.boxes.push_back({id.id, box});
  for (const auto [e, id, built] : registry.view<Id, Structure>().each()) out.structures.push_back({id.id, built});
  for (const auto [e, id, l] : registry.view<Id, Loose>().each())
    out.loose.push_back({id.id, {l.spec.hull, l.spec.density, l.spec.friction, l.state, std::max(l.sea, -l.reach), l.flow}});
  for (const entt::entity e : players) {
    const PlayerState s = playerState(e);
    const Hold* hold = registry.try_get<Hold>(e);
    out.players.push_back({id(e), {s.at, s.velocity, s.heading, s.pitch, s.onGround, s.swimming, s.holding, hold ? hold->turn : Quat{}}});
  }
  for (const auto [e, id, spring] : registry.view<Id, Spring>().each()) out.springs.push_back({id.id, spring});
  for (const entt::entity e : machines) {
    const Machine& m = registry.get<Machine>(e);
    if (const Turbine* t = registry.try_get<Turbine>(e)) out.turbines.push_back({id(e), {t->spec, m.state.on, m.part}});
    else if (const Pole* p = registry.try_get<Pole>(e)) out.poles.push_back({id(e), {p->spec, m.part}});
    else if (const Transformer* f = registry.try_get<Transformer>(e)) out.transformers.push_back({id(e), {f->spec, m.part}});
    else out.lamps.push_back({id(e), {registry.get<Lamp>(e).spec, m.state.on, m.part}});
  }
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    out.cables.push_back({id(e), {id(c.a), id(c.b), c.metres, c.aSide, c.bSide}});
  }

  std::string text;
  if (glz::write_json(out, text)) return "could not write down the world";
  const std::filesystem::path fresh = folder / (std::string(kManifest) + ".new");
  {
    std::ofstream file(fresh, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (!file || !flushed(fresh, O_RDONLY)) return "could not write " + fresh.string();
  }
  std::filesystem::rename(fresh, folder / kManifest, failed);
  if (failed) return "could not put " + fresh.string() + " in place";
  flushed(folder, O_RDONLY | O_DIRECTORY);
  // Only what the save before named, and nothing else in there.
  if (known && before.ground) std::filesystem::remove(folder / before.ground->edits, failed);
  if (known && before.water) std::filesystem::remove(folder / before.water->file, failed);
  return {};
}

std::string Simulation::World::flood(std::shared_ptr<Compute> compute, const WaterSettings& how, const Water::Restored* saved,
                                     const std::string& file, const std::string& edits) {
  std::string error;
  water = Water::make(*ground, std::move(compute), how, settings.gravity, error);
  if (!water || !saved) return error;
  // Its walls and pipes are there before it is, and so is whoever is in it.
  std::vector<DVec3> eyes;
  for (const entt::entity e : players) eyes.push_back(registry.get<Player>(e).walk.at());
  for (const auto [e, l] : registry.view<Loose>().each()) eyes.push_back(l.middle);
  water->setPipes(pipes());
  pipesChanged = false;
  water->setSolids(solids());
  boxesChanged = false;
  water->watch(eyes);
  water->follow(true);
  water->restore(file, *saved, edits, error);
  return error;
}

std::string Simulation::World::read(const std::filesystem::path& folder, std::shared_ptr<Compute> compute) {
  const std::string text = readFile(folder / kManifest);
  if (text.empty()) return "no world in " + folder.string();
  Saved in;
  if (const auto wrong = glz::read<kStrict>(in, text)) return "world.json: " + glz::format_error(wrong, text);
  if (in.version != 1) return "world.json is of version " + std::to_string(in.version);
  if (in.water && !in.ground) return "world.json has water and no ground";
  if (in.water && in.water->gpu != (compute != nullptr))
    return in.water->gpu ? "its water ran on a GPU, and there is none" : "its water ran on the CPU";

  tick = in.tick;
  serial = in.serial;
  settings = {in.gravity, in.planetRadius};
  std::string error;
  if (in.ground) {
    const GroundSpec spec{to(folder, in.ground->recipe), to(folder, in.ground->planet), in.ground->extent, in.ground->depth, in.ground->seed};
    ground = Ground::make(spec, (folder / in.ground->edits).string(), physics, error);
    if (!ground) return error;
  }

  directory.restore(in.ids);
  // What others lie on comes before them.
  bool good = true;
  for (auto& s : in.meshes) good &= bool(solid(std::move(s.is), s.id));
  for (const auto& s : in.boxes) good &= bool(box(s.is, s.id));
  for (auto& s : in.structures) good &= bool(structure(std::move(s.is), s.id));
  const auto name = [&](EntityId made, PartRef part) {
    if (Machine* m = find<Machine>(made)) m->part = part;
    good &= bool(made);
  };
  for (const auto& s : in.turbines) name(turbine(s.is.spec, s.is.on, s.id), s.is.part);
  for (const auto& s : in.lamps) name(lamp(s.is.spec, s.is.on, s.id), s.is.part);
  for (const auto& s : in.poles) name(pole(s.is.spec, s.id), s.is.part);
  for (const auto& s : in.transformers) name(transformer(s.is.spec, s.id), s.is.part);
  for (const auto& s : in.cables) good &= bool(cable(s.is.a, s.is.b, s.is.metres, s.is.aSide, s.is.bSide, s.id));
  for (const auto& s : in.springs) good &= bool(spring(s.is, s.id));
  for (const auto& s : in.loose) {
    LooseSpec spec;
    spec.hull = s.is.hull, spec.density = s.is.density, spec.friction = s.is.friction;
    good &= bool(loose(spec, s.id, &s.is.state));
    if (Loose* l = find<Loose>(s.id)) l->sea = s.is.sea, l->flow = s.is.flow;
  }
  for (const auto& s : in.players) {
    good &= bool(player(s.is.at, s.is.heading, s.id));
    Player* p = find<Player>(s.id);
    if (!p) continue;
    put(p->walk.body.velocity, s.is.velocity);
    p->walk.pitch = p->input.pitch = s.is.pitch;
    p->walk.body.on_ground = s.is.onGround;
    p->walk.body.swimming = s.is.swimming;
    const entt::entity thing = directory.find(s.is.holding), who = directory.find(s.id);
    if (thing == entt::null || !registry.all_of<Loose>(thing) || registry.all_of<HeldBy>(thing)) continue;
    take(who, thing);
    registry.get<Hold>(who).turn = s.is.turn;
  }
  if (!good) return "world.json names something twice, or that cannot be";

  if (in.water) {
    const WaterSettings s{LateWater(in.water->late), in.water->giveUpSeconds, in.water->spacing, in.water->filmSeconds, in.water->sea};
    const Water::Restored saved{in.water->end, in.water->steps, in.water->heldCells, in.water->heldVolumes, in.water->rivers};
    error = flood(std::move(compute), s, &saved, (folder / in.water->file).string(), (folder / in.ground->edits).string());
    if (!error.empty()) return error;
  }
  for (const auto [e, l] : registry.view<Loose>(entt::exclude<Awake>).each()) l.still = still(l);
  // The lamps were lit, and nobody has to hear of it again.
  if (!machines.empty()) electrify();
  next.clear();
  return {};
}

}  // namespace forge
