// A world written back into a scene.json of the editor. What the file has that
// this engine knows nothing of stays in it as it was: only what can have
// changed is replaced.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <sstream>

#include "math_json.hpp"
#include "world.hpp"

namespace forge {
namespace {

using Json = glz::generic_sorted_u64;
using List = Json::array_t;
using Object = Json::object_t;

/// Written as short as a float is.
Json number(float v) {
  char text[32];
  const auto end = std::to_chars(text, text + sizeof text, v).ptr;
  double out = 0;
  std::from_chars(text, end, out);
  Json j;
  j = out;
  return j;
}
template <class T>
Json value(T v) {
  Json j;
  if constexpr (std::is_same_v<T, bool>) j.data = v;
  else j = v;
  return j;
}
template <class... T>
Json list(T... v) {
  Json j;
  j.data = List{};
  (j.get<List>().push_back([&] {
    if constexpr (std::is_same_v<T, float>) return number(v);
    else return value(v);
  }()), ...);
  return j;
}
Json list(DVec3 v) { return list(v.x, v.y, v.z); }
Json list(Quat q) { return list(q.x, q.y, q.z, q.w); }

const Json* under(const Json& in, std::string_view key) {
  const Object* object = in.get_if<Object>();
  if (!object) return nullptr;
  const auto it = object->find(key);
  return it == object->end() || it->second.holds<std::nullptr_t>() ? nullptr : &it->second;
}
Json* under(Json& in, std::string_view key) { return const_cast<Json*>(under(std::as_const(in), key)); }
void drop(Json& in, const std::string& key) {
  if (Object* object = in.get_if<Object>()) object->erase(key);
}
List& all(Json& in, std::string_view key) {
  Json& j = in[key];
  if (!j.holds<List>()) j.data = List{};
  return j.get<List>();
}
int64_t whole(const Json* j, int64_t otherwise = -1) {
  if (!j || !(j->holds<uint64_t>() || j->holds<int64_t>() || j->holds<double>())) return otherwise;
  return j->as<int64_t>();
}
std::string text(const Json* j) {
  const auto* s = j ? j->get_if<std::string>() : nullptr;
  return s ? *s : "";
}

struct Place {
  Pose pose;
  Vec3 scale{1, 1, 1};
};
/// In double: a planet's middle is far from what stands on it.
DVec3 turned(Quat q, DVec3 v) {
  const DVec3 x(q.turn({1, 0, 0})), y(q.turn({0, 1, 0})), z(q.turn({0, 0, 1}));
  return x * v.x + y * v.y + z * v.z;
}
DVec3 turnedBack(Quat q, DVec3 v) { return {dot(DVec3(q.turn({1, 0, 0})), v), dot(DVec3(q.turn({0, 1, 0})), v), dot(DVec3(q.turn({0, 0, 1})), v)}; }

std::vector<double> numbers(const Json* j) {
  std::vector<double> out;
  if (const List* l = j ? j->get_if<List>() : nullptr)
    for (const Json& v : *l) out.push_back(v.holds<std::string>() ? 0 : v.as<double>());
  return out;
}

/// Where a node is, of all it hangs on, as `open` takes it.
Place placeOf(const Json& node, const std::map<int64_t, const Json*>& nodes, int depth = 0) {
  Place own;
  if (const auto p = numbers(under(node, "position")); p.size() == 3) own.pose.at = {p[0], p[1], p[2]};
  if (const auto q = numbers(under(node, "rotation")); q.size() == 4) own.pose.turn = normalized(Quat{float(q[0]), float(q[1]), float(q[2]), float(q[3])});
  if (const auto s = numbers(under(node, "scale")); s.size() == 3) own.scale = {float(s[0]), float(s[1]), float(s[2])};
  const auto over = nodes.find(whole(under(node, "parent")));
  if (over == nodes.end() || depth > 64) return own;
  const Place up = placeOf(*over->second, nodes, depth + 1);
  const DVec3 at = own.pose.at;
  return {{up.pose.at + turned(up.pose.turn, {at.x * up.scale.x, at.y * up.scale.y, at.z * up.scale.z}), normalized(up.pose.turn * own.pose.turn)},
          {up.scale.x * own.scale.x, up.scale.y * own.scale.y, up.scale.z * own.scale.z}};
}

Vec3 scaleOf(const Item& is) {
  if (is.is == Item::Is::Ship || is.is == Item::Is::Light || is.is == Item::Is::Camera) return {1, 1, 1};
  return is.sides * (is.is == Item::Is::Crate ? 1 / 0.6f : 1);
}

/// What it is made of, or how it shines. What is as it was written stays so.
void wear(Json& n, const Item& is) {
  const auto near = [](const std::vector<double>& a, std::initializer_list<float> b) {
    return std::ranges::equal(a, b, [](double x, float y) { return std::abs(x - y) < 1e-6; });
  };
  const auto say = [](Json& in, const char* key, float v, float usual) {
    const Json* was = under(in, key);
    const double now = was && !was->holds<std::nullptr_t>() ? was->as<double>() : usual;
    if (std::abs(now - v) > 1e-6 * (1 + std::abs(v))) in[key] = number(v);
  };
  if (is.script.name.empty()) drop(n, "script");
  else n["script"]["name"] = is.script.name, n["script"]["parameters"] = is.script.parameters;
  if (is.is == Item::Is::Light) {
    const Light& l = is.light;
    Json& to = n["light"];
    to["kind"] = int64_t(l.kind);
    if (!near(numbers(under(to, "color")), {l.color.x, l.color.y, l.color.z})) to["color"] = list(l.color.x, l.color.y, l.color.z);
    // None of them may be missing.
    say(to, "intensity", l.intensity, -1), say(to, "range", l.range, -1), say(to, "radius", l.radius, -1);
    return say(to, "innerAngleDegrees", l.inner, -1), say(to, "outerAngleDegrees", l.outer, -1);
  }
  if (is.is == Item::Is::Camera) {
    const Lens& l = is.lens;
    Json& to = n["camera"];
    say(to, "fovDegrees", l.fov, -1), say(to, "near", l.near, -1), say(to, "far", l.far, -1);
    to["width"] = int64_t(l.width), to["height"] = int64_t(l.height), to["transparent"] = l.clear;
    return;
  }
  if (is.is == Item::Is::Group) return;
  if (is.is == Item::Is::Wax) {
    const Wax& w = is.wax;
    const Wax::Drive& d = w.drive;
    Json& to = n["volume"];
    if (!near(numbers(under(to, "boxMin")), {w.lo.x, w.lo.y, w.lo.z})) to["boxMin"] = list(w.lo.x, w.lo.y, w.lo.z);
    if (!near(numbers(under(to, "boxMax")), {w.hi.x, w.hi.y, w.hi.z})) to["boxMax"] = list(w.hi.x, w.hi.y, w.hi.z);
    to["resolution"] = List{Json(int64_t(w.cells[0])), Json(int64_t(w.cells[1])), Json(int64_t(w.cells[2]))};
    say(to, "threshold", w.threshold, -1), say(to, "bulbIntensity", w.bulb, -1);
    to["model"] = w.lamp ? "lamp" : "fluid";
    Json& f = to["fluid"];
    f["steps"] = int64_t(d.steps);
    say(f, "heaterPower", d.heater, -1), say(f, "glassCooling", d.cooling, -1), say(f, "roomTemp", d.room, -1), say(f, "buoyancy", d.buoyancy, -1);
    say(f, "crossoverTemp", d.crossover, -1), say(f, "surfaceTension", d.tension, -1), say(f, "hotWaxDrag", d.hotDrag, -1), say(f, "viscositySensitivity", d.viscosity, -1);
    say(f, "liquidDrag", d.liquidDrag, -1), say(f, "waxHeatDiffusion", d.diffusion, -1), say(f, "cohesion", d.cohesion, -1);
    Json clips;
    if (w.clips.empty() || glz::read_json(clips, w.clips)) drop(to, "clips");
    else to["clips"] = std::move(clips);
  }
  const Surface& s = is.surface;
  if (!near(numbers(under(n, "color")), {s.color.x, s.color.y, s.color.z, s.opacity})) n["color"] = list(s.color.x, s.color.y, s.color.z, s.opacity);
  say(n, "emissive", s.emissive, 0), say(n, "metallic", s.metallic, 0), say(n, "roughness", s.roughness, 0.45f), say(n, "checker", s.checker, 0);
  if (s.bends <= 0) return drop(n, "glass");
  say(n["glass"], "ior", s.bends, -1), say(n["glass"], "thickness", s.thickness, -1);
}

}  // namespace

std::string Simulation::World::writeScene(const SceneFile& to) {
  namespace fs = std::filesystem;
  if (authored.text.empty()) return "this world was not opened from a scene";
  if (std::ranges::any_of(lands, [](const auto& in) { return in->waterStopped; })) return "the water has stopped, and the scene is left as it was";
  std::error_code failed;
  const fs::path path = fs::absolute(to.path).lexically_normal(), folder = path.parent_path();
  if (!fs::is_directory(folder, failed)) return "there is no folder " + folder.string();
  Json scene;
  if (glz::read_json(scene, authored.text)) return "the scene it came from is not understood";

  // Names nobody has used: what the file that is there now goes by stays good
  // until this one is in its place.
  std::random_device chance;
  char made[17];
  std::snprintf(made, sizeof made, "%08x%08x", chance(), chance());
  std::vector<fs::path> files;
  const auto undo = [&](std::string why) {
    for (const fs::path& f : files) fs::remove(f, failed);
    return why;
  };

  // MARK: Paths
  if (folder != authored.folder) {
    const auto moved = [&](Json* j) {
      if (const std::string old = text(j); !old.empty() && fs::path(old).is_relative()) *j = fs::proximate(authored.folder / old, folder, failed).string();
    };
    for (Json& n : all(scene, "nodes")) {
      if (Json* mesh = under(n, "mesh"))
        if (Json* asset = under(*mesh, "asset")) moved(under(*asset, "path"));
      for (const char* key : {"voxel", "terrain"})
        if (Json* v = under(n, key))
          for (const char* file : {"file", "waterFile", "planet", "procedural"}) moved(under(*v, file));
    }
  }

  // MARK: Worlds
  char why[512]{};
  std::map<int64_t, WorldId> isWorld;
  for (Json& n : all(scene, "nodes")) {
    Json* v = under(n, "voxel");
    if (!v) v = under(n, "terrain");
    if (!v) continue;
    const int64_t node = whole(under(n, "id"));
    const auto it = std::ranges::find_if(lands, [&](const auto& in) { return in->ground && in->settings.node == node; });
    if (it == lands.end()) continue;
    const Land& in = **it;
    isWorld[node] = in.id;
    LFCmsStats stats{};
    lf_cms_stats(in.ground->volume(), &stats);
    if (in.water || stats.edit_count) {
      std::string stem = in.settings.name + "_" + std::to_string(node);
      std::ranges::replace(stem, '/', '_');
      const std::string ground = stem + "-" + made + ".cms", water = stem + "-" + made + ".water";
      files.push_back(folder / ground);
      if (lf_cms_save(in.ground->volume(), files.back().c_str(), why, sizeof why) != 0) return undo(why);
      (*v)["file"] = ground;
      for (const char* key : {"waterFile", "waterEnd", "waterHeldCells", "waterHeldVolumes", "waterRivers"}) drop(*v, key);
      if (in.water) {
        std::string error;
        files.push_back(folder / water);
        const uint64_t end = in.water->save(files.back().string(), (folder / ground).string(), error);
        if (!end) return undo(error);
        (*v)["waterFile"] = water, (*v)["waterEnd"] = end;
        if (const Lakes* lakes = in.water->lakes()) {
          const auto put = [&](const char* key, const auto& from) {
            if (!from.empty())
              for (auto& to = all(*v, key); const auto x : from) to.push_back(value(x));
          };
          put("waterHeldCells", lakes->heldCells()), put("waterHeldVolumes", lakes->heldVolumes()), put("waterRivers", lakes->liveRivers());
        }
      }
    }
    const float usual = whole(under(*v, "seed")) == 10 ? 1.62f : 9.81f, pulls = in.settings.gravity;
    if (const Json* was = under(*v, "gravity"); std::abs((was && !was->holds<std::nullptr_t>() ? was->as<float>() : usual) - pulls) > 1e-5f) {
      if (pulls == usual) drop(*v, "gravity");
      else (*v)["gravity"] = number(pulls);
    }
    drop(*v, "oilFields"), drop(*v, "wells"), drop(*v, "veins"), drop(*v, "seeps"), drop(*v, "sheets");
    const auto put = [&](const char* list, const auto& is) {
      std::string written;
      Json j;
      if (glz::write_json(is, written) || glz::read_json(j, written)) return;
      all(*v, list).push_back(std::move(j));
    };
    for (const OilField& f : in.fields) put("oilFields", f);
    for (const Seep& s : in.seeps) put("seeps", s);
    for (const MapSheet& s : in.sheets) put("sheets", s);
    // Nobody found any: then it is as if nobody had looked.
    if (std::ranges::any_of(in.veins, &Lode::known))
      for (const Lode& l : in.veins) put("veins", l);
    std::map<EntityId, Hole> holes;  // as they came
    for (const auto [e, id, on, machine, well] : registry.view<Id, On, Machine, Well>().each())
      if (on.on == in.id) holes[id.id] = {machine.at, well};
    for (const auto& [id, hole] : holes) put("wells", hole);
    drop(*v, "springs");
    std::map<EntityId, SpringSpec> springs;  // as they came
    for (const auto [e, id, on, spring] : registry.view<Id, On, Spring>().each())
      if (on.on == in.id) springs[id.id] = spring;
    for (const auto& [id, spring] : springs) {
      Json s;
      s["x"] = spring.at.x, s["y"] = spring.at.y, s["z"] = spring.at.z, s["flow"] = number(spring.flow);
      all(*v, "springs").push_back(std::move(s));
    }
  }

  // MARK: Loose things
  // The scene's own space: where it had the worlds.
  const auto inScene = [&](WorldId on, const Pose& pose) -> Pose {
    if (on >= authored.placed.size()) return pose;
    const Pose& w = authored.placed[on];
    if (w.at == DVec3{} && w.turn == Quat{}) return pose;
    return {w.at + turned(w.turn, pose.at), normalized(w.turn * pose.turn)};
  };
  std::map<int32_t, EntityId> things = authored.things;
  {
    struct Change {
      Json* node;
      Item is;
      bool here;
      int depth;
    };
    std::vector<Change> changes;
    List& nodes = all(scene, "nodes");
    // One that is gone, and what hangs on it with it.
    std::set<int64_t> gone;
    for (const auto& [node, thing] : things)
      if (!item(thing)) gone.insert(node);
    for (bool more = !gone.empty(); more;) {
      more = false;
      for (const Json& n : nodes)
        if (const auto live = things.find(int32_t(whole(under(n, "id")))); (live == things.end() || !item(live->second)) && gone.contains(whole(under(n, "parent"))) && gone.insert(whole(under(n, "id"))).second) more = true;
    }
    std::erase_if(nodes, [&](const Json& n) { return gone.contains(whole(under(n, "id"))); });
    std::erase_if(things, [&](const auto& is) { return gone.contains(is.first); });

    nodes.reserve(nodes.size() + registry.view<Id>().size());  // they are pointed at
    std::map<int64_t, const Json*> known;
    std::map<EntityId, int32_t> numbers;
    for (const auto& [node, thing] : things) numbers[thing] = node;
    const auto hangs = [&](const Item& is) {
      const auto it = is.under ? numbers.find(is.under) : numbers.end();
      return int64_t(it == numbers.end() ? -1 : it->second);
    };
    int32_t last = 0;
    for (const Json& n : nodes) known[whole(under(n, "id"))] = &n, last = std::max(last, int32_t(whole(under(n, "id"), 0)));
    std::set<EntityId> had;
    for (Json& n : nodes) {
      const auto it = things.find(int32_t(whole(under(n, "id"))));
      if (it == things.end()) continue;
      had.insert(it->second);
      const Item is = *item(it->second);
      // One that hung on what is gone is on nothing.
      if (const int64_t on = hangs(is), was = whole(under(n, "parent")); on >= 0 ? on != was : gone.contains(was)) n["parent"] = on;
      // What it hangs on, if it is still in the world that is in.
      bool here = true;
      int depth = 0;
      for (auto over = known.find(whole(under(n, "parent"))); over != known.end(); over = known.find(whole(under(*over->second, "parent"))))
        if (const auto w = isWorld.find(over->first); w != isWorld.end() || ++depth > 64) {
          here = w != isWorld.end() && w->second == is.on;
          break;
        }
      changes.push_back({&n, is, here, depth});
    }
    // Where they were, and where they are on what they hang on now: that goes
    // first.
    const List before = nodes;
    std::map<int64_t, const Json*> old;
    for (const Json& n : before) old[whole(under(n, "id"))] = &n;
    std::ranges::stable_sort(changes, {}, &Change::depth);
    for (const Change& c : changes) {
      Json& n = *c.node;
      const Place was = placeOf(*old.at(whole(under(n, "id"))), old), kept = placeOf(n, known);
      if (!c.is.name.empty()) n["name"] = c.is.name;
      if (c.is.density > 0) {
        n["loose"]["density"] = number(c.is.density);
      } else {
        drop(n, "loose");
      }
      if (!c.here) n["parent"] = int64_t(-1);
      const auto over = known.find(whole(under(n, "parent")));
      const Place up = over == known.end() ? Place{} : placeOf(*over->second, known);
      const Pose pose = inScene(c.is.on, c.is.pose);
      const Vec3 scale = c.is.is == Item::Is::Light || c.is.is == Item::Is::Camera ? kept.scale : scaleOf(c.is);
      // Written again only if it is another, or it would creep.
      const bool moved = length(kept.pose.at - was.pose.at) > 0 || std::abs((kept.pose.turn.inverse() * was.pose.turn).w) < 1 - 1e-7f || length(kept.scale - was.scale) > 0;
      if (!c.here || moved || length(pose.at - was.pose.at) > 1e-6 * (1 + length(pose.at)) || std::abs((was.pose.turn.inverse() * pose.turn).w) < 1 - 1e-7f) {
        const DVec3 p = turnedBack(up.pose.turn, pose.at - up.pose.at);
        n["position"] = list(DVec3{p.x / up.scale.x, p.y / up.scale.y, p.z / up.scale.z});
        n["rotation"] = list(normalized(up.pose.turn.inverse() * pose.turn));
      }
      wear(n, c.is);
      if (!c.here || moved || length(scale - was.scale) > 1e-5f * length(scale)) n["scale"] = list(scale.x / up.scale.x, scale.y / up.scale.y, scale.z / up.scale.z);
    }
    // Those that came since, as they came.
    std::set<EntityId> came;
    for (const auto [e, id] : registry.view<Id>().each())
      if (!had.contains(id.id) && item(id.id)) came.insert(id.id);
    // What others hang on first.
    std::vector<EntityId> order;
    const std::function<void(EntityId)> visit = [&](EntityId id) {
      if (came.erase(id)) visit(item(id)->under), order.push_back(id);
    };
    while (!came.empty()) visit(*came.begin());
    for (const EntityId id : order) {
      const Item is = *item(id);
      const int64_t on = hangs(is);
      const auto over = known.find(on);
      const Place up = over == known.end() ? Place{} : placeOf(*over->second, known);
      const Vec3 scale = scaleOf(is);
      const Pose pose = inScene(is.on, is.pose);
      static constexpr const char *shape[] = {"cube", "ship", "crate", "sphere", "plane"}, *called[] = {"Box", "Ship", "Crate", "Sphere", "Plane", "Light", "Model", "Camera", "Wax", "Group"};
      Json n;
      n["id"] = int64_t(++last), n["parent"] = on;
      n["name"] = !is.name.empty() ? is.name : called[size_t(is.is)];
      const DVec3 p = turnedBack(up.pose.turn, pose.at - up.pose.at);
      n["position"] = list(DVec3{p.x / up.scale.x, p.y / up.scale.y, p.z / up.scale.z}), n["rotation"] = list(normalized(up.pose.turn.inverse() * pose.turn));
      n["scale"] = list(scale.x / up.scale.x, scale.y / up.scale.y, scale.z / up.scale.z);
      if (is.is == Item::Is::Model) n["mesh"]["asset"]["path"] = fs::proximate(is.model, folder, failed).string(), n["mesh"]["asset"]["index"] = int64_t(is.mesh);
      else if (is.is < Item::Is::Light) n["mesh"]["primitive"]["_0"] = shape[size_t(is.is)];
      wear(n, is);
      if (!under(n, "color")) n["color"] = list(0.8, 0.8, 0.8, 1.0);
      if (is.density > 0) n["loose"]["density"] = number(is.density);
      nodes.push_back(std::move(n));
      things[last] = id, numbers[id] = last, known[last] = &nodes.back();
    }
  }

  // MARK: Parts
  {
    std::map<int64_t, Json> old;
    List out;
    if (const Json* was = under(scene, "constructs"); was && was->holds<List>())
      for (const Json& c : was->get<List>()) {
        const int64_t id = whole(under(c, "id"), 0);
        // On something that is no world: this engine left it out.
        if (const int64_t host = whole(under(c, "hostNodeId")); host >= 0 && !isWorld.contains(host)) out.push_back(c);
        else old[id] = c;
      }
    for (const auto& [id, c] : constructs) {
      Json now = old.contains(id) ? old[id] : Json{};
      std::map<int64_t, Json> parts;
      if (Json* was = under(now, "parts"); was && was->holds<List>())
        for (Json& p : was->get<List>()) parts[whole(under(p, "id"), 0)] = std::move(p);
      const Land& land = *lands[c.on];
      const int32_t node = land.settings.node.value_or(-1);
      now["id"] = id, now["name"] = c.name, now["cellSize"] = number(c.grid.cell);
      if (!isWorld.contains(node)) now["hostNodeId"] = int64_t(-1);
      else now["hostNodeId"] = int64_t(node);
      const Pose pose = isWorld.contains(node) ? c.grid.pose : inScene(c.on, c.grid.pose);
      now["origin"] = list(pose.at), now["orientation"] = list(pose.turn);
      now["nextPartId"] = std::max<int64_t>(whole(under(now, "nextPartId"), 1), c.next);
      List& to = all(now, "parts");
      to.clear();
      // Kinds the catalogue here does not have stay for who has them.
      for (auto& [part, p] : parts)
        if (!c.parts.contains(uint32_t(part)) && !this->parts->find(text(under(p, "partId")))) to.push_back(std::move(p));
      for (const auto& [part, is] : c.parts) {
        Json p = parts.contains(part) ? std::move(parts[part]) : Json{};
        const Piece& piece = is.piece;
        p["id"] = part, p["partId"] = piece.kind, p["rot"] = int64_t(piece.rot);
        p["cell"] = list(int64_t(piece.cell[0]), int64_t(piece.cell[1]), int64_t(piece.cell[2]));
        Json state = under(p, "state") ? p["state"] : Json{};
        if (!state.holds<Object>()) state.data = Object{};
        // What is as it would be anyway is not said.
        const auto say = [&](const char* key, bool usual, Json is) {
          if (usual) drop(state, key);
          else state[key] = std::move(is);
        };
        say("material", piece.material == 0, value(uint64_t(piece.material)));
        if (is.machine != entt::null) {
          const Machine& m = registry.get<Machine>(is.machine);
          if (const Controller* controller = registry.try_get<Controller>(is.machine)) {
            const ProgramState program = controller->state();
            const bool runs = controller->keep().running;
            say("program", program.source.empty(), value(program.source));
            say("programRunning", program.source.empty(), value(runs));
            say("controllerName", controller->name.empty(), value(controller->name));
          } else {
            // A separator is on when there is something to burn.
            const Plumbing* p = registry.try_get<Plumbing>(is.machine);
            say("enabled", m.state.on || (p && p->spec.is == PlumbingSpec::Is::Separator), value(false));
          }
          if (registry.all_of<Gate>(is.machine)) say("openFraction", m.state.set == 0, number(m.state.set));
          if (const Plumbing* p = registry.try_get<Plumbing>(is.machine)) {
            using Is = PlumbingSpec::Is;
            if (p->spec.is == Is::Rig) say("openFraction", m.state.set == 0.1f, number(m.state.set));
            if (p->spec.is == Is::Injector) say("openFraction", m.state.set == 1, number(m.state.set));
            if (p->spec.is == Is::Wellhead) say("openFraction", m.state.set == 0, number(m.state.set));
            if (p->spec.is == Is::Valve) {
              say("openFraction", m.state.set == 1, number(m.state.set));
              const auto* valve = std::get_if<PartDef::Valve>(&is.def->plumbing);
              say("checkValve", valve && valve->checkValve == p->spec.oneWay, value(p->spec.oneWay));
            } else if (p->spec.is == Is::Pump) {
              const auto* pump = std::get_if<PartDef::Pump>(&is.def->plumbing);
              say("headMeters", pump && pump->maxHeadMeters == p->spec.head, number(p->spec.head));
            }
          }
          if (const OilIn* has = registry.try_get<OilIn>(is.machine)) say("oil", !(has->held > 0) && !registry.all_of<Sump>(is.machine), number(float(has->held)));
          if (const Battery* b = registry.try_get<Battery>(is.machine)) say("charge", !(b->held > 0), number(float(b->held)));
          if (const Drill* d = registry.try_get<Drill>(is.machine)) say("drilled", d->depth == 0, number(float(d->depth)));
          if (const WaterWell* d = registry.try_get<WaterWell>(is.machine)) say("drilled", d->depth == 0, number(float(d->depth)));
          if (const Thumper* t = registry.try_get<Thumper>(is.machine)) say("drilled", t->thumps == 0, number(float(t->thumps)));
          if (const Mast* mast = registry.try_get<Mast>(is.machine)) say("callsign", false, value(mast->call));
          if (const Touchscreen* screen = registry.try_get<Touchscreen>(is.machine)) {
            Json layout;
            if (screen->own && glz::read_json(layout, screen->layout.written())) return undo("a touchscreen cannot be written down");
            say("hmiLayout", !screen->own, std::move(layout));
          }
        }
        if (state.get<Object>().empty()) drop(p, "state");
        else p["state"] = std::move(state);
        to.push_back(std::move(p));
      }
      out.push_back(std::move(now));
    }
    drop(scene, "constructs");
    if (!out.empty()) all(scene, "constructs") = std::move(out);
  }
  drop(scene, "cables");
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    const PartRef a = registry.get<Machine>(c.a).part, b = registry.get<Machine>(c.b).part;
    if (!a.construct || !b.construct) continue;
    Json j;
    j["a"]["construct"] = a.construct, j["a"]["part"] = a.part;
    j["b"]["construct"] = b.construct, j["b"]["part"] = b.part;
    if (c.aSide) j["aSide"] = int64_t(c.aSide);
    if (c.bSide) j["bSide"] = int64_t(c.bSide);
    all(scene, "cables").push_back(std::move(j));
  }

  // MARK: The rest
  // Whoever has the file can work out where the oil is. Without it what the
  // drills found would be something else the next time.
  if (!registry.storage<Drill>().empty() || !registry.storage<Thumper>().empty() || std::ranges::any_of(lands, [](const auto& in) { return !in->fields.empty() || !in->seeps.empty() || std::ranges::any_of(in->veins, &Lode::known); }) || !registry.storage<Well>().empty()) scene["geology"]["seed"] = int64_t(geologySeed);
  if (surrounding.empty()) drop(scene, "environment");
  else if (const std::string old = text(under(scene, "environment")); old.empty() || (authored.folder / old).lexically_normal() != fs::path(surrounding) || (folder != authored.folder && fs::path(old).is_relative()))
    scene["environment"] = fs::proximate(surrounding, folder, failed).string();
  if (sky) {
    // Its time is counted from when the scene is opened.
    Sky now = *sky;
    now.time = sky->at(double(tick));
    std::string written;
    Json j;
    if (glz::write_json(now, written) || glz::read_json(j, written)) return undo("the sky could not be written down");
    drop(j, "since");
    Json& is = scene["sky"];
    if (!is.holds<Object>()) is.data = Object{};
    for (auto& [key, value] : j.get<Object>()) is[key] = std::move(value);
  } else if (lands[0]->settings.planetRadius > 0) {
    drop(scene, "sky");
  }
  if (to.look) {
    const SceneFile::Look& look = *to.look;
    const Pose at = inScene(look.on, {look.target, look.turn});
    const Vec3 ahead = at.turn.turn({0, 0, -1});
    Json camera = under(scene, "camera") ? scene["camera"] : Json{};
    camera["target"] = list(at.at), camera["rotation"] = list(at.turn), camera["distance"] = number(look.distance);
    camera["yaw"] = number(std::atan2(-ahead.x, -ahead.z)), camera["pitch"] = number(std::asin(std::clamp(-ahead.y, -1.0f, 1.0f)));
    drop(camera, "world");
    if (const Land* on = land(look.on); on && isWorld.contains(on->settings.node.value_or(-1))) camera["world"] = int64_t(*on->settings.node);
    scene["camera"] = std::move(camera);
  }

  std::string out;
  if (glz::write<glz::opts{.prettify = true}>(scene, out)) return undo("the scene could not be written down");
  if (const std::string wrong = replaceFile(path, out); !wrong.empty()) return undo(wrong);
  // What was written there by a save before this one is of no use now. What the
  // scene was opened with stays: others may have it from there.
  if (path == authored.saved && flushedFolder(folder))
    for (const fs::path& f : authored.files) fs::remove(f, failed);
  authored.text = std::move(out), authored.folder = folder, authored.saved = path, authored.files = std::move(files), authored.things = std::move(things);
  return {};
}

// MARK: Worlds of a scene that is not open

std::string reworld(const std::filesystem::path& file, const Reworld& how, int32_t& node) {
  std::ostringstream was;
  was << std::ifstream(file, std::ios::binary).rdbuf();
  Json scene;
  if (glz::read_json(scene, was.str())) return "the scene is not understood";
  constexpr int64_t kPlanet = 9, kMoon = 10;
  List& nodes = all(scene, "nodes");
  const auto isWorld = [](const Json& n) { return under(n, "voxel") || under(n, "terrain"); };
  Json* bodies = under(scene, "sky") ? under(scene["sky"], "bodies") : nullptr;
  if (bodies && !bodies->holds<List>()) bodies = nullptr;

  if (how.gone) {
    // With what is on it.
    std::set<int64_t> gone{*how.node};
    for (bool more = true; more;) {
      more = false;
      for (const Json& n : nodes)
        if (gone.contains(whole(under(n, "parent"))) && gone.insert(whole(under(n, "id"))).second) more = true;
    }
    std::erase_if(nodes, [&](const Json& n) { return gone.contains(whole(under(n, "id"))); });
    std::set<int64_t> fallen;
    std::erase_if(all(scene, "constructs"), [&](const Json& c) { return gone.contains(whole(under(c, "hostNodeId"))) && fallen.insert(whole(under(c, "id"))).second; });
    std::erase_if(all(scene, "cables"), [&](const Json& c) {
      const auto ends = [&](const char* end) { return under(c, end) && fallen.contains(whole(under(*under(c, end), "construct"))); };
      return ends("a") || ends("b");
    });
    // The body it was goes on round, as one that is only seen.
    if (bodies)
      for (Json& b : bodies->get<List>())
        if (whole(under(b, "node")) == *how.node) drop(b, "node");
  } else {
    Json* is = nullptr;
    const auto source = [&]() -> const Json* {
      const auto it = std::ranges::find_if(nodes, [&](const Json& n) { return whole(under(n, "id")) == *how.node && isWorld(n); });
      return it == nodes.end() ? nullptr : &*it;
    };
    if (how.another && !source()) return "the scene has no such world";
    if (how.node && !how.another) {
      const auto it = std::ranges::find_if(nodes, [&](const Json& n) { return whole(under(n, "id")) == *how.node && isWorld(n); });
      if (it == nodes.end()) return "the scene has no such world";
      is = &*it;
    } else {
      // Apart from the others, as far as floats hold.
      int64_t last = 0;
      double along = -60000;
      std::set<std::string> taken;
      for (const Json& n : nodes) {
        last = std::max(last, whole(under(n, "id"), 0)), taken.insert(text(under(n, "name")));
        if (const auto p = numbers(under(n, "position")); isWorld(n) && p.size() == 3) along = std::max(along, p[0]);
      }
      Json n;
      if (how.another) n = *source();
      std::string base = how.another ? text(under(n, "name")) : how.name.value_or("World");
      // The third of them is no "Moon 2 2".
      if (const size_t cut = base.find_last_not_of("0123456789"); how.another && cut != std::string::npos && cut + 1 < base.size() && base[cut] == ' ') base.resize(cut);
      std::string name = base;
      for (int i = 2; taken.contains(name); ++i) name = base + " " + std::to_string(i);
      n["id"] = last + 1, n["parent"] = int64_t(-1), n["name"] = name;
      n["position"] = list(std::max(0.0, along + 60000), 0.0, 0.0), n["rotation"] = list(Quat{}), n["scale"] = list(1.0, 1.0, 1.0);
      if (how.another) {
        // Files of its own: each of them goes on by itself, and a save may take
        // away what one no longer needs.
        Json& v = under(n, "voxel") ? n["voxel"] : n["terrain"];
        for (const char* key : {"file", "waterFile"}) {
          const std::string from = text(under(v, key));
          if (from.empty()) continue;
          const std::filesystem::path at = from;
          const std::string to = (at.parent_path() / (at.stem().string() + "-" + std::to_string(last + 1) + at.extension().string())).string();
          std::error_code failed;
          std::filesystem::copy_file(file.parent_path() / from, file.parent_path() / to, failed);
          if (failed) return "what was dug there could not be copied: " + failed.message();
          v[key] = to;
        }
      } else {
      n["color"] = list(1.0, 1.0, 1.0, 1.0), n["roughness"] = number(0.88f);
      n["voxel"]["seed"] = kPlanet, n["voxel"]["extent"] = 16384.0, n["voxel"]["brickDepth"] = int64_t(13);
      }
      nodes.push_back(std::move(n));
      is = &nodes.back();
    }
    node = int32_t(whole(under(*is, "id")));
    if (how.name) (*is)["name"] = how.node && !how.another ? *how.name : text(under(*is, "name"));
    Json& v = under(*is, "voxel") ? (*is)["voxel"] : (*is)["terrain"];
    const int64_t seed = whole(under(v, "seed"), 0);
    const double extent = under(v, "extent") ? v["extent"].as<double>() : 32;
    const bool baked = !text(under(v, "planet")).empty(), recipe = !text(under(v, "procedural")).empty();
    const auto pulls = [&] { return under(v, "gravity") && !v["gravity"].holds<std::nullptr_t>() ? v["gravity"].as<double>() : whole(under(v, "seed"), 0) == kMoon ? 1.62 : 9.81; };
    const double pulled = pulls();
    const bool other = (how.seed && int64_t(*how.seed) != seed) || (how.extent && *how.extent != extent) || (how.depth && *how.depth != whole(under(v, "brickDepth")));
    if (how.seed && int64_t(*how.seed) != seed) {
      if (baked || recipe) return "it is made from a file, and stays what it is";
      v["seed"] = int64_t(*how.seed);
      drop(v, "gravity");
      if (*how.seed != kPlanet) drop(v, "seaLevel");
    }
    if (how.extent) v["extent"] = double(*how.extent);
    if (how.depth) v["brickDepth"] = int64_t(*how.depth);
    // What was dug, and the water, is of the ground as it was; and the water
    // also of the sea that it ran into.
    const Json* sea = under(v, "seaLevel");
    const std::optional<double> stood = sea && !sea->holds<std::nullptr_t>() ? std::optional(sea->as<double>()) : std::nullopt;
    if (other)
      for (const char* key : {"file", "springs", "oilFields", "wells", "veins", "seeps", "sheets"}) drop(v, key);
    if (other || (how.sea && *how.sea != stood))
      for (const char* key : {"waterFile", "waterEnd", "waterHeldCells", "waterHeldVolumes", "waterRivers"}) drop(v, key);
    if (how.gravity) v["gravity"] = number(*how.gravity);
    if (how.sea && *how.sea) v["seaLevel"] = **how.sea;
    else if (how.sea) drop(v, "seaLevel");
    if (bodies)
      for (Json& b : bodies->get<List>()) {
        if (whole(under(b, "node")) != node || !under(b, "radius") || !under(b, "mu")) continue;
        const double had = b["radius"].as<double>(), now = how.extent && !baked ? had * *how.extent / extent : had;
        b["radius"] = now;
        b["mu"] = b["mu"].as<double>() * (pulls() / pulled) * (now / had) * (now / had);
      }
  }
  std::string out;
  if (glz::write<glz::opts{.prettify = true}>(scene, out)) return "the scene could not be written down";
  return replaceFile(file, out);
}

}  // namespace forge
