// A world from a scene.json of the editor: its ground with what was dug, its
// water as it was saved, and what is built. What of it cannot be run yet is
// said, never passed over.
#include <algorithm>
#include <fstream>
#include <glaze/glaze.hpp>
#include <sstream>

#include "parts.hpp"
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
  std::optional<float> openFraction;
  std::optional<std::string> program;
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

/// A construct's grid, in the world.
struct Grid {
  Pose pose;
  float cell;

  Vec3 middle(const Cell& c) const { return Vec3{float(c[0]) + 0.5f, float(c[1]) + 0.5f, float(c[2]) + 0.5f} * cell; }
  /// `p` in metres from where the part's model has its origin.
  DVec3 point(const scenefile::Placed& part, const PartDef& def, Vec3 p) const {
    const Vec3 own = Turned::at(part.rot).turn().turn(def.origin() * cell + p);
    return pose.at + DVec3(pose.turn.turn(middle(part.cell) + own));
  }
  /// Boxes stay along the grid's axes, however a part is turned.
  Structure::Block block(const scenefile::Placed& part, const CellBox& box, bool stopsWater, float up = 0) const {
    const Turned& turned = Turned::at(part.rot);
    const Cell a = turned(box.lo), b = turned(box.hi);
    Cell lo, hi;
    for (size_t i = 0; i < 3; ++i) lo[i] = part.cell[i] + std::min(a[i], b[i]), hi[i] = part.cell[i] + std::max(a[i], b[i]);
    const Vec3 half = (middle(hi) - middle(lo)) * 0.5f + Vec3{cell, cell, cell} * 0.5f;
    const Vec3 rise{float(turned.axes[1][0]), float(turned.axes[1][1]), float(turned.axes[1][2])};
    return {(middle(lo) + middle(hi)) * 0.5f + rise * (up * cell), half, stopsWater};
  }
};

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
  if (placed)
    for (const Placed& w : worlds) placed->push_back(w.pose);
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
      if (!ship(in(host), {.pose = at.pose, .density = n.loose->density})) left("ships of no weight");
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
      if (!loose(in(host), box)) left("loose things of no size");
    } else {
      Structure one{at.pose, {{{}, at.scale * (side / 2), false}}, 0};
      if (!structure(in(host), std::move(one))) left("boxes of no size");
    }
  }

  // MARK: Parts
  Parts parts;
  if (!scene.constructs.empty()) {
    parts = readParts(spec.parts, error);
    if (!error.empty()) return error;
  }
  struct Tie {
    EntityId machine;
    std::vector<DVec3> sides;
  };
  std::map<PartRef, Tie> ties;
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
    Land& land = in(host);
    const Grid grid{pose, c.cellSize};
    if (!(c.cellSize > 0)) return "the construct \"" + c.name + "\" has cells of no size";
    Structure walls{grid.pose, {}, c.id};
    for (const auto& p : c.parts) {
      const auto known = parts.find(p.partId);
      if (known == parts.end() || p.rot < 0 || p.rot >= 24) {
        left("unknown parts \"" + p.partId + "\"");
        continue;
      }
      const PartDef& def = known->second;
      const scenefile::PartState state = p.state.value_or(scenefile::PartState{});
      if (def.plumbed) left("pipes, pumps and tanks: they stand there, and run dry");
      if (state.program) left("programs of controllers");
      if (state.hmiLayout) left("touchscreens");

      const PartRef ref{c.id, p.id};
      const Quat turn = grid.pose.turn * Turned::at(p.rot).turn();
      const bool on = state.enabled.value_or(true);
      EntityId machine;
      size_t first = 0;
      if (def.turbine) {
        const CellBox& wall = def.solids[0];
        TurbineSpec t;
        t.pose = {grid.point(p, def, {}), turn};
        t.size = Vec3{float(wall.hi[0] - wall.lo[0] + 1), float(wall.hi[1] - wall.lo[1] + 1), float(wall.hi[2] - wall.lo[2] + 1)} * grid.cell;
        t.bore = def.turbine->bore, t.height = def.turbine->height, t.volts = def.turbine->volts;
        t.maxWatts = def.turbine->maxWatts, t.efficiency = def.turbine->efficiency;
        machine = turbine(land, t, on);
        first = 1;  // that one is its own
      } else if (def.load) {
        machine = lamp(land, {grid.point(p, def, {}), def.load->volts, def.load->watts}, on);
      } else if (def.transformer) {
        const auto& t = *def.transformer;
        machine = transformer(land, {grid.point(p, def, {}), t.low, t.high, t.ohms, t.ironWatts});
      } else if (def.pole) {
        machine = pole(land, {grid.point(p, def, {})});
      }
      if (machine) {
        find<Machine>(machine)->part = ref;
        Tie& tie = ties[ref] = {machine, {}};
        for (const auto& wires : def.terminals)
          tie.sides.push_back(wires.empty() ? find<Machine>(machine)->at : grid.point(p, def, wires[wires.size() / 2]));
      }
      for (size_t i = first; i < def.solids.size(); ++i) walls.blocks.push_back(grid.block(p, def.solids[i], def.stopsWater));
      if (def.panel) {
        const float open = std::clamp(state.openFraction.value_or(0), 0.0f, 1.0f);
        walls.blocks.push_back(grid.block(p, def.panel->cells, def.stopsWater, open * float(def.panel->travel)));
        left("gates: they stay as they are");
      }
    }
    if (!walls.blocks.empty() && !structure(land, std::move(walls))) return "the construct \"" + c.name + "\" could not be made solid";
  }
  for (const auto& c : scene.cables) {
    const auto a = ties.find(c.a), b = ties.find(c.b);
    if (a == ties.end() || b == ties.end() || c.aSide < 0 || c.bSide < 0 || size_t(c.aSide) >= a->second.sides.size() ||
        size_t(c.bSide) >= b->second.sides.size()) {
      left("cables that end nowhere");
      continue;
    }
    const std::pair ends{a->second.sides[size_t(c.aSide)], b->second.sides[size_t(c.bSide)]};
    if (!cable(a->second.machine, b->second.machine, float(std::max(length(ends.first - ends.second), 0.01)), c.aSide, c.bSide, &ends))
      left("cables that end nowhere");
  }

  // MARK: Water
  for (const Placed& w : worlds) {
    const auto& v = *w.voxel;
    WaterSettings how = spec.water;
    how.sea = v.seaLevel;
    std::optional<Water::Restored> saved;
    if (!v.waterFile.empty()) saved = {.end = v.waterEnd, .steps = 0, .heldCells = {}, .heldVolumes = {}, .rivers = {}};
    error = flood(*w.land, compute, how, saved ? &*saved : nullptr, beside(v.waterFile).string(), beside(v.file).string());
    if (!error.empty()) return error;
  }
  if (!machines.empty()) electrify();
  skipped = left.list();
  return {};
}

}  // namespace forge
