// A world from a scene.json of the editor: its ground with what was dug, its
// water as it was saved, and what is built. What of it cannot be run yet is
// said, never passed over.
#include <algorithm>
#include <fstream>
#include <glaze/glaze.hpp>
#include <sstream>

#include "world.hpp"

namespace forge {

/// The file, as far as it is read (Sources/LavaForgeCore/SceneFile.swift).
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
};
struct Primitive {
  std::string _0;
};
struct Mesh {
  std::optional<Primitive> primitive;
};
struct LooseBody {
  float density = 250;
};
struct Script {
  std::string name;
};
struct Node {
  int32_t id = 0, parent = -1;
  std::string name;
  std::vector<double> position;
  std::vector<float> rotation, scale;
  std::optional<Mesh> mesh;
  std::optional<Voxel> voxel, terrain;
  std::optional<LooseBody> loose;
  std::optional<Script> script;
  std::optional<glz::raw_json> volume;
};
struct PartState {
  std::optional<bool> enabled;
  std::optional<float> openFraction, headMeters;
  std::optional<bool> checkValve;
  std::optional<uint8_t> material;
  std::optional<std::string> program, controllerName;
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
};
}  // namespace scenefile

namespace {

/// What the terrain library makes of its own (VoxelConfig, Scene.swift).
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
    for (const auto& p : v.springs) spring(*w.land, {{p.x, p.y, p.z}, p.flow});
  }
  if (scene.sky && lands[0]->settings.planetRadius > 0) {
    if (const std::string wrong = scene.sky->problem(); !wrong.empty()) return "the sky of the scene: " + wrong;
    sky = std::move(scene.sky);
    settle(*sky);
  }
  seat();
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

  // MARK: Nodes
  for (const auto& n : scene.nodes) {
    if (n.script) left("the script " + n.script->name);
    if (n.volume) left("lava lamps");
    if (!n.mesh) {
      if (n.loose) left("loose things without a shape");
      continue;
    }
    const std::string kind = n.mesh->primitive ? n.mesh->primitive->_0 : "";
    Place at = placeOf(n, nodes);
    const Placed* host = landOf(&n, at.pose.at);
    at.pose = within(host, at.pose);
    if (kind == "ship" && n.loose && length(at.scale - Vec3{1, 1, 1}) < 1e-6f) {
      if (const EntityId made = ship(in(host), {.pose = at.pose, .density = n.loose->density})) authored.things[n.id] = made, names[made] = n.name;
      else left("ships of no weight");
      continue;
    }
    const float side = kind == "cube" ? 1 : kind == "crate" ? 0.6f : 0;
    if (side == 0 || (!n.rotation.empty() && n.rotation.size() != 4)) {
      left(n.loose ? "loose things that are no boxes" : "meshes that are no boxes");
      continue;
    }
    if (n.loose) {
      LooseSpec box = LooseSpec::box(at.scale * side, n.loose->density, at.pose.at);
      box.pose.turn = at.pose.turn;
      if (const EntityId made = loose(in(host), box)) authored.things[n.id] = made, names[made] = n.name;
      else left("loose things of no size");
    } else {
      Structure one{at.pose, {{{}, at.scale * (side / 2), false}}};
      if (const EntityId made = structure(in(host), std::move(one))) authored.things[n.id] = made, names[made] = n.name;
      else left("boxes of no size");
    }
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
            {{}, state.enabled.value_or(true), state.openFraction, state.openFraction, state.headMeters, state.checkValve});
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
  if (!machines.empty()) electrify();
  skipped = left.list();
  return {};
}

}  // namespace forge
