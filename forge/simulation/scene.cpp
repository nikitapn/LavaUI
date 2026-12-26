// A world from a scene.json of the editor: its ground with what was dug, its
// water as it was saved, and what is built. What of it cannot be run yet is
// said, never passed over.
#include <algorithm>
#include <fstream>
#include <sstream>

#include "math_json.hpp"
#include "world.hpp"

namespace forge {

/// The file, as far as it is read.
namespace scenefile {
struct Spring {
  double x = 0, y = 0, z = 0;
  float flow = 0;
};
struct Voxel {
  uint32_t seed = 9;
  float extent = 0;
  int brickDepth = 0;
  std::string file, planet, procedural, waterFile;
  uint64_t waterEnd = 0;
  /// Of the lakes and rivers, from this engine only.
  std::vector<uint32_t> waterHeldCells, waterRivers;
  std::vector<double> waterHeldVolumes;
  std::optional<double> seaLevel;
  std::optional<float> gravity;
  std::vector<Spring> springs;
  std::vector<OilField> oilFields;
  std::vector<Lode> veins;
  std::vector<Seep> seeps;
  std::vector<MapSheet> sheets;
  std::vector<Hole> wells;
};
struct Primitive {
  std::string _0;
};
struct Asset {
  std::string path;
  uint32_t index = 0;
};
struct Mesh {
  std::optional<Primitive> primitive;
  std::optional<Asset> asset;
};
struct Glass {
  float ior = 1.5f, thickness = 0.5f;
};
struct Lamp {
  uint32_t kind = 1;
  std::array<float, 3> color{1, 0.82f, 0.55f};
  float intensity = 4, range = 8, radius = 0.15f, innerAngleDegrees = 20, outerAngleDegrees = 35;
};
struct LooseBody {
  float density = 250;
};
struct Script {
  std::string name, parameters;
};
struct Volume {
  struct Fluid {
    float heaterPower = 0.85f, glassCooling = 0.95f, roomTemp = 0.1f, buoyancy = 3.2f, crossoverTemp = 0.48f, surfaceTension = 0.55f, hotWaxDrag = 0.65f, viscositySensitivity = 2,
          liquidDrag = 1.1f, waxHeatDiffusion = 0.05f, cohesion = 0.45f;
    uint32_t steps = 2;
  };
  std::vector<float> boxMin, boxMax;
  std::vector<uint32_t> resolution;
  float threshold = 0.25f;
  std::optional<Fluid> fluid;
  /// "lamp", or it is a fluid.
  std::optional<std::string> model;
  std::optional<glz::raw_json> clips;
  std::optional<float> bulbIntensity;
};
struct Lens {
  float fovDegrees = 45, near = 0.1f, far = 200;
  uint32_t width = 420, height = 760;
  bool transparent = false;
};
struct Node {
  int32_t id = 0, parent = -1;
  std::string name;
  std::vector<double> position;
  std::vector<float> rotation, scale;
  std::optional<Mesh> mesh;
  std::optional<Voxel> voxel, terrain;
  std::optional<LooseBody> loose;
  std::vector<float> color;
  float emissive = 0, metallic = 0, roughness = 0.45f, checker = 0;
  std::optional<Glass> glass;
  std::optional<Lamp> light;
  std::optional<Lens> camera;
  std::optional<Script> script;
  std::optional<Volume> volume;
};
struct PartState {
  std::optional<bool> enabled;
  std::optional<float> openFraction, headMeters, drilled, oil, charge;
  std::optional<bool> checkValve;
  std::optional<uint8_t> material;
  std::optional<std::string> program, controllerName, callsign;
  std::optional<bool> programRunning;
  std::optional<glz::raw_json> hmiLayout;
};
struct Placed {
  uint32_t id = 0;
  std::string partId;
  Cell cell{};
  int rot = 0;
  std::optional<PartState> state;
};
struct Construct {
  uint32_t id = 0;
  std::string name;
  int32_t hostNodeId = -1;
  std::array<double, 3> origin{};
  std::array<float, 4> orientation{0, 0, 0, 1};
  float cellSize = 0.25f;
  /// Programs know parts by number: that of one gone is not given again.
  uint32_t nextPartId = 1;
  std::vector<Placed> parts;
};
struct Cable {
  PartRef a, b;
  int aSide = 0, bSide = 0;
};
struct Scene {
  int version = 1;
  std::vector<Node> nodes;
  std::vector<Construct> constructs;
  std::vector<Cable> cables;
  std::optional<Sky> sky;
  std::string environment;
  struct Geology {
    uint32_t seed = 0;
  };
  std::optional<Geology> geology;
};
}  // namespace scenefile

namespace {

/// What the terrain library makes of its own.
constexpr uint32_t kPlanetSeed = 9, kMoonSeed = 10;

/// Counted by what they are, so that a town of pipes is one line.
struct Left {
  std::map<std::string, int> what;
  void operator()(const std::string& kind) { ++what[kind]; }
  std::vector<std::string> list() const {
    std::vector<std::string> out;
    for (const auto& [kind, n] : what) out.push_back(n == 1 ? kind : kind + " (" + std::to_string(n) + ")");
    return out;
  }
};

/// Where a node is, of all it hangs on. Scales go along the axes.
struct Place {
  Pose pose;
  Vec3 scale{1, 1, 1};
};
Place placeOf(const scenefile::Node& node, const std::map<int32_t, const scenefile::Node*>& nodes, int depth = 0) {
  Place own;
  if (node.position.size() == 3) own.pose.at = {node.position[0], node.position[1], node.position[2]};
  if (node.rotation.size() == 4) own.pose.turn = normalized(Quat{node.rotation[0], node.rotation[1], node.rotation[2], node.rotation[3]});
  if (node.scale.size() == 3) own.scale = {node.scale[0], node.scale[1], node.scale[2]};
  const auto over = nodes.find(node.parent);
  if (over == nodes.end() || depth > 64) return own;
  const Place up = placeOf(*over->second, nodes, depth + 1);
  const Vec3 at(own.pose.at);
  return {{up.pose.at + DVec3(up.pose.turn.turn({at.x * up.scale.x, at.y * up.scale.y, at.z * up.scale.z})), up.pose.turn * own.pose.turn},
          {up.scale.x * own.scale.x, up.scale.y * own.scale.y, up.scale.z * own.scale.z}};
}

}  // namespace

std::string Simulation::World::open(const SceneSpec& spec, std::shared_ptr<Compute> compute, std::vector<std::string>& skipped,
                                    std::vector<Pose>* placed) {
  std::ifstream file(spec.scene, std::ios::binary);
  std::ostringstream text;
  text << file.rdbuf();
  if (!file) return "could not read " + spec.scene.string();
  const std::string json = std::move(text).str();
  scenefile::Scene scene;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (const auto wrong = glz::read<kLoose>(scene, json)) return spec.scene.string() + ": " + glz::format_error(wrong, json);
  if (scene.version != 1) return spec.scene.string() + " is of version " + std::to_string(scene.version);
  const auto beside = [&](const std::string& file) {
    return file.empty() ? std::filesystem::path() : (spec.scene.parent_path() / file).lexically_normal();
  };
  std::string error;
  Left left;

  // MARK: Worlds
  struct Placed {
    const scenefile::Node* node;
    const scenefile::Voxel* voxel;
    Pose pose;
    Land* land = nullptr;
  };
  std::vector<Placed> worlds;
  std::map<int32_t, const scenefile::Node*> nodes;
  for (const auto& n : scene.nodes) nodes[n.id] = &n;
  for (const auto& n : scene.nodes) {
    if (!n.voxel && !n.terrain) continue;
    const Place at = placeOf(n, nodes);
    if (length(at.scale - Vec3{1, 1, 1}) > 1e-6f) return "the world \"" + n.name + "\" is scaled, which cannot be run";
    worlds.push_back({&n, n.voxel ? &*n.voxel : &*n.terrain, at.pose});
  }
  if (worlds.size() > kMostWorlds) return "the scene has more worlds than can be run";
  const auto moon = [](const Placed& w) { return w.voxel->seed == kMoonSeed; };
  // The one the sky is of comes first: a planet, and no moon if there is another.
  std::ranges::stable_sort(worlds, {}, [&](const Placed& w) { return moon(w) ? 1 : w.voxel->seed == kPlanetSeed ? 0 : 2; });
  for (Placed& w : worlds) {
    const auto& v = *w.voxel;
    const WorldSettings how{v.gravity.value_or(moon(w) ? 1.62f : 9.81f), 0, w.node->name, w.node->id, moon(w), {}};
    if (&w == &worlds[0]) lands[0]->settings = how;
    else lands.push_back(std::make_unique<Land>(WorldId(lands.size()), how));
    w.land = lands.back().get();
    GroundSpec made{beside(v.procedural), beside(v.planet), v.extent, v.brickDepth};
    if (made.recipe.empty() && made.planet.empty()) made.seed = v.seed;
    w.land->ground = Ground::make(made, beside(v.file).string(), w.land->physics, error);
    if (!w.land->ground) return worlds.size() > 1 ? w.node->name + ": " + error : error;
    w.land->settings.planetRadius = w.land->ground->radius();
    for (const OilField& f : v.oilFields) {
      if (!sound(f)) return "an oil field of the scene makes no sense";
      w.land->fields.push_back(f);
    }
    for (const MapSheet& s : v.sheets) {
      if (!s.sound()) return "a map of the scene makes no sense";
      w.land->sheets.push_back(s);
    }
    for (const Seep& s : v.seeps) {
      if (!sound(s)) return "a pit of the scene makes no sense";
      w.land->seeps.push_back(s), w.land->springsChanged = true;
    }
    for (const Lode& l : v.veins) {
      if (!sound(l)) return "a vein of the scene makes no sense";
      w.land->veins.push_back(l);
    }
    for (const auto& h : v.wells)
      if (!sound(h.is) || !well(*w.land, h.at, h.is)) return "a well of the scene makes no sense";
    for (const auto& p : v.springs) spring(*w.land, {{p.x, p.y, p.z}, p.flow});
  }
  if (scene.sky && lands[0]->settings.planetRadius > 0) {
    if (const std::string wrong = scene.sky->problem(); !wrong.empty()) return "the sky of the scene: " + wrong;
    sky = std::move(scene.sky);
    settle(*sky);
  }
  seat();
  surrounding = beside(scene.environment).string();
  authored.text = json, authored.folder = std::filesystem::absolute(spec.scene).lexically_normal().parent_path();
  for (const Placed& w : worlds) authored.placed.push_back(w.pose);
  if (placed) *placed = authored.placed;
  if (lands.size() > 1 && std::ranges::any_of(lands, [](const auto& in) { return !in->settings.body; }))
    left("the way between the worlds, as they are in no sky together");

  // Where a thing of the scene is in its world: the one it hangs on, or else
  // the nearest, by their radii. How far apart a scene has them means nothing.
  const auto landOf = [&](const scenefile::Node* n, DVec3 at) -> const Placed* {
    for (int depth = 0; n && depth < 64; ++depth) {
      for (const Placed& w : worlds)
        if (w.node == n) return &w;
      const auto over = nodes.find(n->parent);
      n = over == nodes.end() ? nullptr : over->second;
    }
    const Placed* nearest = nullptr;
    double least = std::numeric_limits<double>::max();
    for (const Placed& w : worlds) {
      const double radius = w.land->settings.planetRadius, far = length(at - w.pose.at) / (radius > 0 ? radius : double(w.voxel->extent));
      if (far < least) least = far, nearest = &w;
    }
    return nearest;
  };
  const auto within = [](const Placed* w, const Pose& pose) -> Pose {
    if (!w) return pose;
    const Quat back = w->pose.turn.inverse();
    if (w->pose.at == DVec3{} && w->pose.turn == Quat{}) return pose;
    const DVec3 p = pose.at - w->pose.at;
    const auto along = [&](Vec3 axis) { return dot(DVec3(w->pose.turn.turn(axis)), p); };
    return {{along({1, 0, 0}), along({0, 1, 0}), along({0, 0, 1})}, back * pose.turn};
  };
  const auto in = [&](const Placed* w) -> Land& { return w ? *w->land : *lands[0]; };

  if (scene.geology) geologySeed = scene.geology->seed;

  // MARK: Nodes
  for (const auto& n : scene.nodes) {
    if (n.script && (n.voxel || n.terrain)) left("the script " + n.script->name);
    const std::string kind = n.mesh && n.mesh->primitive ? n.mesh->primitive->_0 : "";
    static const std::map<std::string, std::pair<Item::Is, float>> known{{"cube", {Item::Is::Box, 1}}, {"crate", {Item::Is::Crate, 0.6f}},
        {"sphere", {Item::Is::Ball, 1}}, {"plane", {Item::Is::Sheet, 1}}, {"ship", {Item::Is::Ship, 1}}};
    const auto is = known.find(kind);
    if (n.voxel || n.terrain) continue;
    const bool group = !n.mesh && !n.light && !n.camera && !n.volume;
    if (group && n.loose) left("loose things without a shape");
    const scenefile::Asset* asset = n.mesh && n.mesh->asset ? &*n.mesh->asset : nullptr;
    if ((n.mesh && !asset && is == known.end()) || (!n.rotation.empty() && n.rotation.size() != 4)) {
      left("meshes of an unknown shape");
      continue;
    }
    Place at = placeOf(n, nodes);
    const Placed* host = landOf(&n, at.pose.at);
    Item item{.is = group ? Item::Is::Group : asset ? Item::Is::Model : n.mesh ? is->second.first : n.volume ? Item::Is::Wax : n.light ? Item::Is::Light : Item::Is::Camera, .pose = within(host, at.pose), .density = n.loose && !group ? n.loose->density : 0, .on = in(host).id, .name = n.name};
    if (asset) {
      item.sides = at.scale, item.model = beside(asset->path).string(), item.mesh = asset->index;
      if (std::string why; !model(item.model, why)) {
        left("the model " + why);
        continue;
      }
    } else if (n.mesh) {
      item.sides = at.scale * is->second.second;
    }
    if (group) item.sides = at.scale;
    if (n.script) item.script = {n.script->name, n.script->parameters};
    if (item.is == Item::Is::Wax) {
      const scenefile::Volume& v = *n.volume;
      Wax& w = item.wax;
      item.sides = at.scale;
      w.lo = v.boxMin.size() == 3 ? Vec3{v.boxMin[0], v.boxMin[1], v.boxMin[2]} : Vec3{-0.5f, 0, -0.5f};
      w.hi = v.boxMax.size() == 3 ? Vec3{v.boxMax[0], v.boxMax[1], v.boxMax[2]} : Vec3{0.5f, 1, 0.5f};
      if (v.resolution.size() == 3) std::ranges::copy(v.resolution, w.cells.begin());
      w.threshold = v.threshold, w.lamp = v.model == "lamp", w.bulb = v.bulbIntensity.value_or(w.bulb);
      if (const auto& f = v.fluid)
        w.drive = {f->heaterPower, f->glassCooling, f->roomTemp, f->buoyancy, f->crossoverTemp, f->surfaceTension, f->hotWaxDrag, f->viscositySensitivity,
                   f->liquidDrag, f->waxHeatDiffusion, f->cohesion, f->steps};
      if (v.clips && v.clips->str != "null") {
        std::string text = v.clips->str;
        w.clips = glz::minify_json(text);
      }
      if (w.clips == "[]") w.clips.clear();
    }
    // A ship is as large as it is.
    if (item.is == Item::Is::Ship && (!n.loose || length(at.scale - Vec3{1, 1, 1}) > 1e-6f)) {
      left("ships that are not loose, or of another size");
      continue;
    }
    if (item.is == Item::Is::Ship) item.sides = {1, 1, 1}, item.surface = shipPaint();
    if (n.color.size() == 4) item.surface.color = {n.color[0], n.color[1], n.color[2]}, item.surface.opacity = n.color[3];
    item.surface.emissive = n.emissive, item.surface.metallic = n.metallic, item.surface.roughness = n.roughness, item.surface.checker = n.checker;
    if (n.glass) item.surface.bends = n.glass->ior, item.surface.thickness = n.glass->thickness;
    if (n.light && n.light->kind <= 2)
      item.light = {Light::Kind(n.light->kind), {n.light->color[0], n.light->color[1], n.light->color[2]}, n.light->intensity, n.light->range, n.light->radius,
                    n.light->innerAngleDegrees, n.light->outerAngleDegrees};
    if (n.camera) item.lens = {n.camera->fovDegrees, n.camera->near, n.camera->far, n.camera->width, n.camera->height, n.camera->transparent};
    if (const EntityId made = arrange(item)) authored.things[n.id] = made;
    else if (!group) left(n.loose ? "loose things that cannot be so" : "things of no size");
  }

  // They may come in any order.
  for (const auto& n : scene.nodes) {
    const auto thing = authored.things.find(n.id), over = authored.things.find(n.parent);
    if (thing == authored.things.end() || over == authored.things.end()) continue;
    Item is = *item(thing->second);
    is.under = over->second;
    arrange(is, thing->second);
  }

  // MARK: Parts
  if (!spec.parts.empty() || !scene.constructs.empty()) {
    parts = readParts(spec.parts, error);
    if (!parts) return error;
  }
  for (const auto& c : scene.constructs) {
    Pose pose{{c.origin[0], c.origin[1], c.origin[2]},
              normalized(Quat{c.orientation[0], c.orientation[1], c.orientation[2], c.orientation[3]})};
    // Its place is in its host's space, or without one in the scene's.
    const auto known = std::ranges::find(worlds, c.hostNodeId, [](const Placed& w) { return w.node->id; });
    const Placed* host = known == worlds.end() ? nullptr : &*known;
    if (c.hostNodeId >= 0 && !host) {
      left("constructs on something that is no world");
      continue;
    }
    if (!host) host = landOf(nullptr, pose.at), pose = within(host, pose);
    if (!(c.cellSize > 0)) return "the construct \"" + c.name + "\" has cells of no size";
    Construct* made = construct(c.id, in(host).id, Grid{pose, c.cellSize}, c.name);
    if (!made) return "the construct \"" + c.name + "\" has a number that is no good, " + std::to_string(c.id);
    for (const auto& p : c.parts) {
      const PartDef* def = parts->find(p.partId);
      if (!def || p.rot < 0 || p.rot >= Turned::kWays || std::ranges::any_of(p.cell, [](int v) { return std::abs(v) > kGridEnd; })) {
        left("unknown parts \"" + p.partId + "\"");
        continue;
      }
      if (p.id == 0 || p.id > 0xffff || made->parts.contains(p.id)) return "the construct \"" + c.name + "\" has two parts of one number";
      const scenefile::PartState state = p.state.value_or(scenefile::PartState{});
      stand(*made, {p.id, p.partId, p.cell, uint8_t(p.rot), state.material.value_or(0)}, *def,
            {{}, state.enabled.value_or(true), state.openFraction, state.openFraction, state.headMeters, state.checkValve, std::clamp(double(state.drilled.value_or(0)), 0.0, 150.0), state.oil ? std::optional(std::max(0.0, double(*state.oil))) : std::nullopt, state.charge ? std::optional(std::max(0.0, double(*state.charge))) : std::nullopt, true, state.callsign.value_or("")});
      const entt::entity e = made->parts.at(p.id).machine;
      if (state.hmiLayout && e != entt::null && registry.all_of<Touchscreen>(e)) {
        if (auto layout = ScreenLayout::read(state.hmiLayout->str)) design({id(e), std::move(*layout)});
        else left("touchscreens that make no sense");
      }
      if (e != entt::null && registry.all_of<Controller>(e)) {
        Controller& c = registry.get<Controller>(e);
        c.name = state.controllerName.value_or("");
        if (state.program) c.restore({.source = *state.program, .running = state.programRunning.value_or(false)});
        registry.get<Machine>(e).state.on = state.program && state.programRunning.value_or(false);
      }
    }
    made->next = std::max(made->next, std::min(c.nextPartId, 0x10000u));
    // One emptied by the editor is still there in the file.
    if (made->parts.empty()) constructs.erase(c.id);
  }
  putUp();
  for (const auto& c : scene.cables) {
    const auto end = [this](PartRef ref, int side) -> const DVec3* {
      const Construct::Part* part = find(ref);
      const Machine* m = part && part->machine != entt::null ? &registry.get<Machine>(part->machine) : nullptr;
      return m && side >= 0 && size_t(side) < m->ends.size() ? &m->ends[size_t(side)] : nullptr;
    };
    const DVec3 *a = end(c.a, c.aSide), *b = end(c.b, c.bSide);
    const std::pair ends{a ? *a : DVec3{}, b ? *b : DVec3{}};
    if (!a || !b || !cable(id(find(c.a)->machine), id(find(c.b)->machine), float(std::max(length(ends.first - ends.second), 0.01)), c.aSide, c.bSide, &ends))
      left("cables that end nowhere");
  }

  // MARK: Water
  for (const Placed& w : worlds) {
    const auto& v = *w.voxel;
    WaterSettings how = spec.water;
    how.sea = v.seaLevel;
    std::optional<Water::Restored> saved;
    if (!v.waterFile.empty()) saved = {.end = v.waterEnd, .steps = 0, .heldCells = v.waterHeldCells, .heldVolumes = v.waterHeldVolumes, .rivers = v.waterRivers};
    error = flood(*w.land, compute, how, saved ? &*saved : nullptr, beside(v.waterFile).string(), beside(v.file).string());
    if (!error.empty()) return error;
  }
  if (!machines.empty()) electrify(1e-9);
  skipped = left.list();
  return {};
}

}  // namespace forge
