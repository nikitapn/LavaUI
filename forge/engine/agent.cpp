#include "agent.hpp"

#include "desk.hpp"
#include "forge/lay.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <numbers>
#include <map>
#include <glaze/glaze.hpp>

#include "../simulation/math_json.hpp"
#include <span>
#include <stdexcept>


namespace forge {

/// Every field of every command. One that does not exist is an error, so that
/// a slip of the pen is not passed over.
struct AgentAsk {
  std::string cmd;
  std::optional<std::string> path, player, thing, action, kind, name;
  std::optional<bool> preview, bricks, octree, water;
  std::optional<std::vector<double>> from, at, target, look_from, near, heading;
  std::optional<std::vector<std::string>> keys, content;
  std::optional<float> pixels, size, density, radius, distance, yaw, pitch, roll, nod;
  std::optional<double> patience, within;
  std::optional<uint32_t> ticks, width, height, limit, world;
  std::optional<bool> paused, active, on, enabled;
  std::optional<std::vector<float>> color;
  std::optional<float> gravity, sea;
  std::optional<uint32_t> seed;
  std::optional<int> depth;
  std::optional<std::string> widget;
  std::optional<float> x, y, dx, dy;
  std::optional<bool> hold;
  std::optional<std::string> mode;
  std::optional<float> moved, flow, height_over;
  std::optional<uint32_t> button;
  std::optional<std::vector<int>> cell, to_cell;
  std::optional<uint32_t> construct, rot, material, port;
  std::optional<int> step;
  std::optional<std::string> part, to, source;
  std::optional<int> side, to_side;
  std::optional<float> open;
  std::optional<int> node;
  std::optional<std::string> parameters;
  std::optional<double> day_minutes, tilt_degrees, speed, hour;
  std::optional<std::vector<float>> rotation, sides;
  std::optional<float> emissive, metallic, roughness, bends, intensity, range, inner, outer;
  std::optional<std::string> shines;
  std::optional<uint32_t> debug;
  /// For a pixel (MSAA).
  std::optional<uint32_t> samples;
  std::optional<float> bearing;
  std::optional<uint32_t> mark;
  std::optional<std::vector<std::array<int16_t, 2>>> points;
};

using Point = std::array<double, 3>;
struct AgentPlayer {
  std::string id;
  uint32_t world = 0;
  Point at{};
  std::array<float, 3> velocity{}, heading{}, up{};
  float pitch = 0;
  bool on_ground = false, swimming = false;
  std::string holding, standing, aboard;
  bool helm = false;
  std::optional<double> water_over_feet;
};
struct AgentBed {
  std::string rock;
  float to = 0;
};
struct AgentReading {
  std::string widget;
  float value = 0;
  std::string is;
  /// Of a core.
  std::optional<float> top{};
  std::optional<std::vector<AgentBed>> beds{};
};
struct AgentPiece {
  std::string part, kind;
  std::array<int, 3> cell{};
  int rot = 0;
};
struct AgentThing {
  std::string id, kind;
  uint32_t world = 0;
  Point at{};
  double distance = 0;
  std::optional<bool> asleep, on;
  std::optional<std::string> part;
  std::optional<float> flow, head, level, watts, hertz, pressure;
  /// Of a ship; what is in one that flies says in which.
  std::optional<bool> engines, landing;
  /// Of a gate or a valve: how far it is open.
  std::optional<float> open;
  /// Of a piece of a construct: what is in it.
  std::optional<std::vector<AgentPiece>> pieces;
  std::optional<float> height, speed;
  std::optional<std::string> pilot, aboard;
};
/// Every place is in the space of one of them.
struct AgentWorld {
  uint32_t world = 0;
  std::string name;
  double gravity = 0, planet_radius = 0;
  bool airless = false;
  /// Of the sky.
  std::optional<std::string> body;
  std::optional<double> sea;
};
struct AgentWater {
  uint64_t steps = 0, late = 0;
  bool resting = false, on_gpu = false;
  double added = 0, stored = 0, error = 0, exchanged = 0, in_lakes = 0, lakes_error = 0;
  uint64_t drawings = 0;
  double took = 0;
  uint32_t bricks = 0, wet = 0;
};
/// How it goes with a server.
struct AgentServer {
  double shown_behind_ms = 0;
  uint32_t guessed_ahead = 0, waiting_there = 0, corrections = 0, packets = 0;
  double last_correction = 0, worst_correction = 0;
  uint64_t received = 0;
};
struct AgentBody {
  std::string name;
  Point direction{};
  double degrees_wide = 0, phase = 0, sunlight = 0;
};
struct AgentSky {
  double day_minutes = 0, tilt_degrees = 0, speed = 0, hour = 0, time = 0;
  std::vector<AgentBody> bodies;
};
struct AgentPool {
  Point at{};
  float radius = 0;
  double volume = 0;
  uint32_t tiles = 0, awake = 0, costly = 0;
};
struct AgentNode {
  int node = 0, parent = -1;
  std::string name, kind, thing;
  uint32_t world = 0;
};
struct AgentRadio {
  std::string part, call;
  bool sends = false;
  std::optional<double> bearing, signal;  ///< degrees from it, and 0 to 1; none when it is not heard
};
struct AgentPit {
  Point at{};
  double flow = 0, table = 0, drawn = 0;  ///< m3/s; m over the datum; m
};
struct AgentVein {
  std::string is;
  Point at{}, along{}, across{};
  double length = 0, height = 0, thick = 0;  ///< all of it, m
  bool known = false;
};
struct AgentOil {
  std::array<double, 3> at;
  double wide, deep, bar, m3;
};
struct AgentReply {
  bool ok = true;
  std::optional<std::string> error, device, world, path, player, thing, outcome, png_base64, part;
  std::optional<std::vector<std::string>> kinds, console;
  /// What was put up at once.
  std::optional<std::vector<AgentPiece>> pieces;
  std::optional<std::vector<AgentReading>> readings;
  std::optional<std::vector<AgentOil>> oil;
  std::optional<std::vector<AgentVein>> veins;
  std::optional<std::vector<AgentPit>> pits;
  std::optional<std::vector<AgentRadio>> radio;
  std::optional<MapSheet> map;
  /// What the middle of the picture is on, and where on a touchscreen.
  std::optional<uint32_t> aimed;
  std::optional<float> x, y;
  std::optional<bool> cursor;
  /// Where a part would go.
  std::optional<std::string> by;
  std::optional<std::array<int, 3>> cell;
  std::optional<uint32_t> construct, rot;
  std::optional<bool> fits;
  /// Of a controller.
  std::optional<std::string> state, source, why, name;
  std::optional<uint64_t> scans;
  std::optional<int> selected;
  std::optional<std::vector<AgentNode>> nodes;
  std::optional<bool> water_aging, studio;
  std::optional<std::string> undoes, redoes;
  std::optional<Point> sides;
  std::optional<float> density;
  std::optional<uint64_t> tick;
  std::optional<bool> paused, opening, settled, ray_tracing;
  std::optional<std::vector<std::string>> skipped, scripts, problems;
  std::optional<std::string> parameters;
  /// Where its script has it.
  std::optional<Point> seen;
  std::optional<std::vector<AgentPlayer>> players;
  std::optional<std::vector<AgentThing>> things;
  std::optional<uint32_t> count, width, height, frames, ground_chunks, camera_world, world_pictures, samples;
  std::optional<std::vector<AgentWorld>> worlds;
  std::optional<AgentWater> water;
  std::optional<std::vector<AgentPool>> bodies;
  std::optional<AgentServer> server;
  std::optional<AgentSky> sky;
  std::optional<double> gravity, planet_radius, slowest_tick_ms, slowest_frame_ms;
  /// Of the last picture.
  std::optional<uint32_t> triangles, draw_calls;
  std::optional<Point> target, eye;
  std::optional<float> distance;
};

namespace {

/// Nobody has more to say than this in a line.
constexpr size_t kLongest = 1 << 20;

std::string name(EntityId id) { return id ? std::to_string(id.index) + ":" + std::to_string(id.generation) : ""; }
EntityId idOf(const std::string& text) {
  EntityId id;
  if (std::sscanf(text.c_str(), "%u:%u", &id.index, &id.generation) != 2 || !id) throw std::runtime_error("\"" + text + "\" is no id");
  return id;
}
std::string name(PartRef part) { return part.construct ? std::to_string(part.construct) + ":" + std::to_string(part.part) : ""; }
InHand handOf(const std::string& kind) {
  if (kind == "receiver") return InHand::Receiver;
  if (kind == "map") return InHand::Map;
  if (kind != "none") throw std::runtime_error("a kind is receiver, map or none");
  return InHand::None;
}
PartRef partOf(const std::string& text) {
  PartRef part;
  if (std::sscanf(text.c_str(), "%u:%u", &part.construct, &part.part) != 2) throw std::runtime_error("\"" + text + "\" is no part");
  return part;
}
Point point(DVec3 v) { return {v.x, v.y, v.z}; }
DVec3 place(std::span<const double> p) {
  if (p.size() != 3) throw std::runtime_error("a place has three numbers");
  if (!std::isfinite(p[0] + p[1] + p[2])) throw std::runtime_error("that is nowhere");
  return {p[0], p[1], p[2]};
}
std::array<float, 3> triple(Vec3 v) { return {v.x, v.y, v.z}; }

template <class T>
const T& need(const std::optional<T>& value, const char* what) {
  if (!value) throw std::runtime_error(std::string("missing ") + what);
  return *value;
}

const char* said(Outcome o) {
  switch (o) {
    case Outcome::Done: return "done";
    case Outcome::Forgotten: return "too old to say";
    case Outcome::NoSuchPlayer: return "no such player";
    case Outcome::NoSuchThing: return "no such thing";
    case Outcome::Taken: return "taken";
    case Outcome::TooFar: return "too far";
    case Outcome::TooHeavy: return "too heavy";
    case Outcome::HandsFull: return "hands full";
    case Outcome::HandsEmpty: return "hands empty";
    case Outcome::Aloft: return "not in a ship that flies";
    case Outcome::NotAtHelm: return "not at the helm";
    case Outcome::NoRoom: return "something is built there";
    case Outcome::InTheWay: return "somebody stands there";
    case Outcome::WrongPipe: return "that would join pipes of different fluids";
    case Outcome::NoWell: return "that goes on a well that an oil rig drilled";
    case Outcome::WrongVolts: return "that needs a transformer between";
    case Outcome::CableTooLong: return "too long for a cable";
    case Outcome::NoPower: return "no power";
  }
  return "";
}

uint16_t keysOf(const std::vector<std::string>& names) {
  static const std::map<std::string, uint16_t> known{{"forward", kForward}, {"backward", kBackward}, {"left", kLeft}, {"right", kRight},
                                                     {"up", kUp}, {"down", kDown}, {"boost", kBoost}, {"roll_left", kRollLeft}, {"roll_right", kRollRight}};
  uint16_t keys = 0;
  for (const std::string& n : names) {
    const auto it = known.find(n);
    if (it == known.end()) throw std::runtime_error("\"" + n + "\" is no key");
    keys |= it->second;
  }
  return keys;
}

std::string base64(const std::vector<uint8_t>& bytes) {
  static constexpr char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const size_t n = std::min<size_t>(3, bytes.size() - i);
    uint32_t v = 0;
    for (size_t k = 0; k < 3; ++k) v = v << 8 | (k < n ? bytes[i + k] : 0);
    for (size_t k = 0; k < 4; ++k) out += k <= n ? digits[v >> (18 - 6 * k) & 63] : '=';
  }
  return out;
}

std::string text(const AgentReply& reply) {
  std::string out;
  if (glz::write_json(reply, out)) out = R"({"ok":false,"error":"the answer could not be written"})";
  return out;
}

AgentPlayer describe(const Simulation* here, EntityId id, const PlayerState& p) {
  return {name(id), p.on, point(p.at), triple(p.velocity), triple(p.heading), triple(p.up), p.pitch, p.onGround, p.swimming, name(p.holding),
          name(p.standing), name(p.aboard), p.helm, here ? here->waterOver(p.at, p.on) : std::nullopt};
}

/// Nothing for what is nowhere in particular.
std::optional<AgentThing> describe(const Shown& world, EntityId id) {
  const auto thing = world.thing(id);
  if (!thing) return std::nullopt;
  AgentThing out;
  out.id = name(id), out.world = world.on(id);
  const auto is = [&](const char* kind, DVec3 at) { out.kind = kind, out.at = point(at); };
  if (std::get_if<LooseSpec>(&*thing)) {
    const LooseState s = *world.loose(id);
    is("loose", s.pose.at), out.asleep = s.asleep;
    if (s.aboard) out.aboard = name(s.aboard);
  } else if (std::get_if<ShipSpec>(&*thing)) {
    const LooseState s = *world.loose(id);
    const ShipState how = *world.ship(id);
    is("ship", s.pose.at), out.asleep = s.asleep;
    out.engines = how.engines, out.landing = how.landing, out.height = how.height, out.speed = length(s.velocity), out.pilot = name(how.pilot);
  } else if (const auto* t = std::get_if<TurbineSpec>(&*thing)) {
    is("turbine", t->pose.at);
  } else if (const auto* l = std::get_if<LampSpec>(&*thing)) {
    is("lamp", l->at);
  } else if (const auto* p = std::get_if<PoleSpec>(&*thing)) {
    is("pole", p->at);
  } else if (const auto* t = std::get_if<TransformerSpec>(&*thing)) {
    is("transformer", t->at);
  } else if (const auto* s = std::get_if<SpringSpec>(&*thing)) {
    is("spring", s->at), out.flow = s->flow;
  } else if (const auto* b = std::get_if<BlocksSpec>(&*thing)) {
    is("blocks", b->pose.at);
  } else if (const auto* c = std::get_if<CableSpec>(&*thing)) {
    is("cable", (c->from + c->to) * 0.5);
  } else if (const auto* g = std::get_if<GateSpec>(&*thing)) {
    is("gate", g->pose.at);
  } else if (const auto* p = std::get_if<PlumbingSpec>(&*thing)) {
    static constexpr const char* kNames[] = {"pump", "valve", "tank", "float", "drill", "rig", "wellhead", "preventer", "well", "separator", "generator", "injector", "mudtank", "waterwell", "thumper", "board", "battery", "solar"};
    static_assert(std::size(kNames) == size_t(PlumbingSpec::Is::Panel) + 1, "each has a name");
    is(kNames[size_t(p->is)], p->at);
  } else if (const auto* p = std::get_if<PiecesSpec>(&*thing)) {
    is("pieces", p->pieces.empty() ? p->grid.pose.at : p->grid.out(p->grid.middle(p->pieces[0].cell)));
    out.pieces.emplace();
    for (const Piece& one : p->pieces) out.pieces->push_back({name(PartRef{p->construct, one.part}), one.kind, one.cell, one.rot});
  } else if (const auto* m = std::get_if<MeshSpec>(&*thing)) {
    is("mesh", m->pose.at);
  } else if (const auto* l = std::get_if<LightSpec>(&*thing)) {
    is("light", l->pose.at);
  } else if (const auto* c = std::get_if<CameraSpec>(&*thing)) {
    is("camera", c->pose.at);
  } else if (const auto* w = std::get_if<WaxSpec>(&*thing)) {
    is("lava", w->pose.at);
  } else if (const auto* g = std::get_if<GroupSpec>(&*thing)) {
    is("group", g->pose.at);
  } else {
    return std::nullopt;
  }
  if (const auto m = world.machine(id)) out.on = m->on, out.flow = m->flow, out.head = m->head, out.level = m->level, out.watts = m->watts, out.open = m->open, out.hertz = m->hertz, out.pressure = m->pressure;
  if (const PartRef part = world.partOf(id); part.construct) out.part = name(part);
  return out;
}

}  // namespace

// MARK: What can be asked

void Agent::handle(const std::string& line, Answer answer) {
  AgentAsk ask;
  AgentReply reply;
  const auto fail = [&answer](const std::string& why) {
    AgentReply no;
    no.ok = false, no.error = why;
    answer(text(no));
  };
  if (const auto wrong = glz::read_json(ask, line)) {
    // It quotes the line, which may be anything.
    std::string why = glz::format_error(wrong, line);
    std::ranges::replace_if(why, [](char c) { return c < ' ' || c > '~'; }, '?');
    return fail(why);
  }
  const auto world = [this]() -> Simulation& {
    if (engine_.remote()) throw std::runtime_error("this world runs on a server, which decides about that");
    if (!engine_.world()) throw std::runtime_error("there is no world open");
    return *engine_.world();
  };
  const auto shown = [this]() -> Shown& {
    if (!engine_.shown()) throw std::runtime_error("there is no world open");
    return *engine_.shown();
  };
  // Which world a place is in: the camera's, unless it is said.
  const auto on = [&]() -> WorldId {
    const uint32_t which = ask.world.value_or(engine_.camera().on);
    if (which >= shown().worlds()) throw std::runtime_error("there is no world " + std::to_string(which));
    return WorldId(which);
  };
  // What a part would be put to, that somebody points at from there.
  const auto pointing = [&]() -> Placing {
    const DVec3 from = place(need(ask.look_from, "look_from"));
    const auto p = snap(shown(), {from, Vec3(place(need(ask.target, "target")) - from), on()},
                        {need(ask.kind, "kind"), uint8_t(std::min(ask.rot.value_or(0), 255u)), uint8_t(std::min(ask.port.value_or(0), 255u)), ask.step.value_or(1),
                         uint8_t(ask.material.value_or(0))});
    if (!p) throw std::runtime_error("nothing is there to build on, or there is no such part");
    return *p;
  };
  // A pipe between two places, by the ports that are there; or a row of one part.
  const auto laying = [&]() -> Assemble {
    const auto a = pipeEnd(shown(), place(need(ask.from, "from")), on()), b = pipeEnd(shown(), place(need(ask.target, "target")), on());
    const auto way = a && b ? layPipe(shown(), *a, *b) : std::nullopt;
    if (!way) throw std::runtime_error("there is no way for a pipe");
    return *way;
  };
  // On the grid of a construct, or the first of one at a place, up from the ground.
  const auto building = [&]() -> Build {
    if (ask.look_from) return pointing().build;
    Build b{.construct = ask.construct.value_or(0), .kind = need(ask.kind, "kind"), .rot = uint8_t(ask.rot.value_or(0)), .material = uint8_t(ask.material.value_or(0))};
    if (ask.rot.value_or(0) >= uint32_t(Turned::kWays)) throw std::runtime_error("there are 24 ways to turn a part");
    if (ask.cell) {
      if (ask.cell->size() != 3) throw std::runtime_error("a cell has three numbers");
      std::ranges::copy(*ask.cell, b.cell.begin());
    }
    if (!b.construct) {
      b.pose.at = place(need(ask.at, "at"));
      const WorldId in = on();
      const Vec3 up = shown().settings(in).planetRadius > 0 ? Vec3(normalized(b.pose.at)) : Vec3{0, 1, 0};
      const Vec3 way = ask.heading ? Vec3(place(*ask.heading)) : std::abs(up.y) < 0.99f ? Vec3{0, 1, 0} : Vec3{0, 0, 1};
      const Vec3 side = cross(up, way);
      if (!(length(side) > 1e-3f)) throw std::runtime_error("a heading goes along the ground");
      b.pose.turn = fromAxes(normalized(side), up, cross(normalized(side), up));
    }
    return b;
  };
  const auto standing = [&]() -> Assemble {
    Placing first{building(), Placing::By::Ground, {}, {}, true};
    if (const auto id = first.build.construct) {
      for (const EntityId e : shown().everything())
        if (const auto thing = shown().thing(e))
          if (const auto* p = std::get_if<PiecesSpec>(&*thing); p && p->construct == id) first.grid = p->grid;
    } else {
      first.grid.pose = first.build.pose;
    }
    const auto& last = need(ask.to_cell, "to_cell");
    if (last.size() != 3) throw std::runtime_error("a cell has three numbers");
    Assemble all = row(shown(), first, {last[0], last[1], last[2]}, on());
    if (all.put.empty()) throw std::runtime_error("there is no room for any of them");
    return all;
  };
  const auto tying = [&]() -> Tie {
    const auto machine = [&](const std::optional<std::string>& part, const char* what) {
      const EntityId id = shown().part(partOf(need(part, what)));
      if (!id) throw std::runtime_error("\"" + *part + "\" is no machine");
      return id;
    };
    return {machine(ask.part, "part"), machine(ask.to, "to"), ask.side.value_or(0), ask.to_side.value_or(0), ask.on.value_or(true)};
  };
  const auto controller = [&] {
    const EntityId id = ask.part ? shown().part(partOf(*ask.part)) : idOf(need(ask.thing, "thing"));
    if (!id) throw std::runtime_error("that is no machine");
    return id;
  };
  const auto programming = [&]() -> Program { return {controller(), ask.on.value_or(true), ask.source.value_or(""), ask.name}; };
  // By a point of it, or by the name of a button there.
  const auto pressing = [&]() -> Press {
    const EntityId id = controller();
    if (!ask.widget) return {id, need(ask.x, "x"), need(ask.y, "y")};
    if (const auto screen = shown().screen(id))
      for (const auto& w : screen->layout.widgets)
        if (w.id == *ask.widget) return {id, w.x + w.w / 2, w.y + w.h / 2};
    throw std::runtime_error("there is no \"" + *ask.widget + "\" on it");
  };
  const auto designing = [&]() -> Design {
    if (!ask.source || ask.source->empty()) return {controller()};
    auto layout = ScreenLayout::read(*ask.source);
    if (!layout) throw std::runtime_error("that is no layout of a touchscreen");
    return {controller(), std::move(layout)};
  };
  const auto drawing = [&]() -> Draw {
    // Without a part it is the map in the hands of whoever walks here.
    const bool ours = !ask.part && !ask.thing;
    const EntityId id = ours ? EntityId{} : controller();
    const uint32_t held = ours ? engine_.held().sheet : 0;
    const MapSheet* sheet = ours ? shown().sheet(engine_.held().on, held) : sheetOf(shown(), id);
    if (!sheet) throw std::runtime_error(ours ? "nobody has a map here" : "that is no survey board");
    const std::string& what = need(ask.kind, "kind");
    if (what == "erase") return {id, MapErase{need(ask.mark, "mark")}, held};
    if (what == "line") return {id, MapStroke{.color = uint8_t(ask.material.value_or(0)), .points = need(ask.points, "points")}, held};
    MapPoint at{ask.x.value_or(0), ask.y.value_or(0)};
    if (ask.mark) {
      const auto pin = std::ranges::find(sheet->pins, *ask.mark, &MapPin::id);
      if (pin == sheet->pins.end()) throw std::runtime_error("there is no such pin");
      at = pin->at;
    }
    if (what == "bearing") return {id, MapRay{.at = at, .bearing = need(ask.bearing, "bearing")}, held};
    static constexpr std::array<const char*, MapPin::kKinds> kPins{"base", "vor", "core", "oil", "ore", "mark"};
    const auto is = std::ranges::find(kPins, what, [](const char* s) { return std::string(s); });
    if (is == kPins.end()) throw std::runtime_error("a kind is base, vor, core, oil, ore, mark, bearing, line or erase");
    return {id, MapPin{.at = at, .is = MapPin::Is(is - kPins.begin()), .label = ask.name.value_or("")}, held};
  };
  const auto later = [answer](const std::string& error) {
    AgentReply out;
    out.ok = error.empty();
    if (!out.ok) out.error = error;
    answer(text(out));
  };
  try {
    const std::string& cmd = ask.cmd;
    if (cmd == "ping") {
      if (engine_.view()) reply.device = engine_.view()->device();
      reply.world = engine_.name(), reply.opening = engine_.opening() || engine_.toCome(), reply.paused = engine_.paused();
      if (engine_.shown()) reply.tick = engine_.shown()->tick();

    } else if (cmd == "load_scene") {
      return engine_.openScene(need(ask.path, "path"), later);
    } else if (cmd == "load_world") {
      return engine_.openSave(need(ask.path, "path"), later);
    } else if (cmd == "connect") {
      std::vector<std::filesystem::path> content;
      if (ask.content) content.assign(ask.content->begin(), ask.content->end());
      else content = content_;
      return engine_.connect(need(ask.path, "path"), ask.name.value_or(""), std::move(content), later);
    } else if (cmd == "close") {
      engine_.close();
    } else if (cmd == "save_scene") {
      engine_.saveScene(need(ask.path, "path"));
    } else if (cmd == "save_world") {
      engine_.save(need(ask.path, "path"), later);
      // A paused world does not come to a tick where it can be saved.
      for (int i = 0; engine_.paused() && i < 6; ++i) engine_.tick(1);
      return;

    } else if (cmd == "get_scene") {
      const Shown& w = shown();
      reply.world = engine_.name(), reply.path = engine_.path().string(), reply.skipped = engine_.skipped();
      reply.tick = w.tick(), reply.paused = engine_.paused();
      reply.gravity = w.settings(on()).gravity, reply.planet_radius = w.settings(on()).planetRadius;
      reply.camera_world = engine_.camera().on;
      reply.worlds.emplace();
      for (size_t i = 0; i < w.worlds(); ++i) {
        const WorldSettings& is = w.settings(WorldId(i));
        const auto body = is.body && w.sky() ? std::optional(w.sky()->bodies[size_t(*is.body)].name) : std::nullopt;
        reply.worlds->push_back({uint32_t(i), is.name, is.gravity, is.planetRadius, is.airless, body, w.sea(WorldId(i))});
      }
      const WaterReport r = w.water(on());
      reply.water = AgentWater{r.steps, r.late, r.resting, r.onGpu, r.added, r.stored, r.error, r.exchanged, r.inLakes, r.lakesError, r.drawings, r.took, r.bricks, r.wetCells};
      reply.count = uint32_t(w.everything().size());
      reply.players.emplace();
      for (const EntityId id : w.everything())
        if (const auto p = w.player(id)) reply.players->push_back(describe(engine_.world(), id, *p));
      if (const net::Remote* there = engine_.remote()) {
        const auto s = there->report();
        reply.player = name(there->you());
        reply.server = AgentServer{(double(s.heard) - s.shown) * 1000 / kTickRate, s.ahead, s.waiting, s.corrections, s.packets, s.off, s.worst, s.received};
      }

    } else if (cmd == "radio") {
      // How the beacons are heard there, or at the camera.
      const Simulation& w = world();
      reply.radio.emplace();
      for (const Beacon& b : w.beacons(on())) {
        const auto heard = w.hear(b.part, ask.near ? place(*ask.near) : engine_.camera().eye(), on());
        AgentRadio& to = reply.radio->emplace_back(AgentRadio{name(b.part), b.call, b.sends, {}, {}});
        if (heard) to.bearing = heard->bearing, to.signal = heard->signal;
      }
    } else if (cmd == "prospect") {
      // Where the oil is: for films and tests, and only of a world of one's own.
      Simulation& w = world();
      if (ask.seed) w.setGeology(uint32_t(*ask.seed));
      reply.oil.emplace();
      for (const OilSpot& s : w.prospect(ask.near ? place(*ask.near) : engine_.camera().eye(), on())) reply.oil->push_back({{s.at.x, s.at.y, s.at.z}, s.wide, s.deep, s.pressure / 1e5, s.oil});
      reply.pits.emplace();
      for (const Seep& s : w.seeps(on())) reply.pits->push_back({{s.at.x, s.at.y, s.at.z}, s.flow, s.table, s.drawn});
      reply.veins.emplace();
      for (const OreSpot& s : w.lodes(ask.near ? place(*ask.near) : engine_.camera().eye(), on())) {
        const Vein& v = s.vein;
        reply.veins->push_back({nameOf(v.is), {v.middle.x, v.middle.y, v.middle.z}, {v.along.x, v.along.y, v.along.z}, {v.across.x, v.across.y, v.across.z}, v.halfLength * 2.0, v.halfHeight * 2.0, v.halfThick * 2.0, s.known});
      }
    } else if (cmd == "things") {
      // The nearest first: of a kind, round a place.
      const Shown& w = shown();
      DVec3 round = ask.near ? place(*ask.near) : engine_.camera().eye();
      WorldId here = on();
      if (ask.player && !ask.near) {
        const PlayerState p = need(w.player(idOf(*ask.player)), "player");
        round = p.at, here = p.on;
      }
      reply.things.emplace();
      for (const EntityId id : w.everything()) {
        if (w.on(id) != here) continue;
        auto t = describe(w, id);
        if (!t || (ask.kind && t->kind != *ask.kind)) continue;
        t->distance = length(place(t->at) - round);
        if (!ask.within || t->distance <= *ask.within) reply.things->push_back(std::move(*t));
      }
      std::ranges::sort(*reply.things, {}, &AgentThing::distance);
      reply.count = uint32_t(reply.things->size());
      if (reply.things->size() > ask.limit.value_or(50)) reply.things->resize(ask.limit.value_or(50));

    } else if (cmd == "set_paused") {
      engine_.setPaused(need(ask.paused, "paused"));
      reply.paused = engine_.paused();
    } else if (cmd == "tick") {
      const uint32_t count = ask.ticks.value_or(1);
      if (count > 3600) throw std::runtime_error("no more than 3600 ticks at once");
      engine_.tick(count);
      reply.tick = world().tick();

    } else if (cmd == "join") {
      DVec3 at = engine_.camera().target;
      if (ask.at) at = place(*ask.at);
      const Vec3 heading = ask.heading ? Vec3(place(*ask.heading)) : engine_.camera().forward();
      reply.player = name(engine_.join(at, heading, on()));
    } else if (cmd == "leave") {
      engine_.leave(idOf(need(ask.player, "player")));
    } else if (cmd == "crate") {
      reply.thing = name(engine_.crate(place(need(ask.at, "at")), ask.size.value_or(0.6f), ask.density.value_or(250), on()));
    } else if (cmd == "remove") {
      if (!world().remove(idOf(need(ask.thing, "thing")))) throw std::runtime_error("there is no such thing to take away");
      engine_.changed();
    } else if (cmd == "ship") {
      const Vec3 heading = ask.heading ? Vec3(place(*ask.heading)) : engine_.camera().forward();
      reply.thing = name(engine_.ship(place(need(ask.at, "at")), heading, on()));
    } else if (cmd == "steer") {
      const EntityId id = idOf(need(ask.player, "player"));
      const auto state = shown().player(id);
      if (!state) throw std::runtime_error("there is no such player");
      Input input{.keys = keysOf(ask.keys.value_or(std::vector<std::string>{})), .heading = state->heading, .pitch = ask.pitch.value_or(state->pitch)};
      if (ask.heading) input.heading = Vec3(place(*ask.heading));
      if (ask.target) input.heading = Vec3(place(*ask.target) - state->at);
      // At a helm, by how much it turns each tick.
      input.yaw = ask.yaw.value_or(0), input.nod = ask.nod.value_or(0);
      engine_.steer(id, input);
    } else if (cmd == "act") {
      const std::string& what = need(ask.action, "action");
      const auto thing = [&] { return idOf(need(ask.thing, "thing")); };
      const Action action = what == "lift"     ? Action(Lift{thing()})
                            : what == "put"    ? Action(LetGo{false})
                            : what == "throw"  ? Action(LetGo{true})
                            : what == "switch" ? Action(Switch{thing(), need(ask.on, "on")})
                            : what == "helm"   ? Action(Helm{thing()})
                            : what == "take_out" ? Action(TakeOut{handOf(ask.kind.value_or("none"))})
                            : what == "leave_helm" ? Action(LeaveHelm{})
                            : what == "land"   ? Action(SetDown{ask.on.value_or(true)})
                            : what == "set"    ? Action(Set{thing(), need(ask.open, "open")})
                            : what == "build"  ? Action(building())
                            : what == "unbuild" ? Action(Unbuild{partOf(need(ask.part, "part"))})
                            : what == "tie"    ? Action(tying())
                            : what == "pipe" ? Action(laying())
                            : what == "row" ? Action(standing())
                            : what == "program" ? Action(programming())
                            : what == "press" ? Action(pressing())
                            : what == "design" ? Action(designing())
                            : what == "draw" ? Action(drawing())
                                               : throw std::runtime_error("an action is lift, put, throw, switch, helm, leave_helm, land, set, build, unbuild, tie, pipe, row, program, press, design or draw");
      engine_.ask(idOf(need(ask.player, "player")), action, [answer](const Result& r) {
        AgentReply out;
        out.ok = r.outcome == Outcome::Done, out.outcome = said(r.outcome), out.tick = r.tick;
        if (!out.ok) out.error = said(r.outcome);
        if (r.part.construct) out.part = name(r.part);
        answer(text(out));
      });
      if (engine_.paused()) engine_.tick(1);
      return;

    } else if (cmd == "build" || cmd == "unbuild" || cmd == "tie" || cmd == "set") {
      // By nobody in particular, from wherever: for who owns the world.
      Simulation& w = world();
      Simulation::Made made;
      if (cmd == "build") made = w.build(building(), on());
      else if (cmd == "unbuild") made.outcome = w.unbuild(partOf(need(ask.part, "part")));
      else if (cmd == "tie") made.outcome = w.tie(tying());
      else made.outcome = w.set({idOf(need(ask.thing, "thing")), need(ask.open, "open")});
      if (made.outcome != Outcome::Done) throw std::runtime_error(said(made.outcome));
      if (made.part.construct) reply.part = name(made.part);
      if (const EntityId machine = w.part(made.part)) reply.thing = name(machine);
    } else if (cmd == "pipe" || cmd == "row") {
      const Assemble all = cmd == "pipe" ? laying() : standing();
      const Simulation::Made made = world().build(all, on());
      if (made.outcome != Outcome::Done) throw std::runtime_error(said(made.outcome));
      reply.part = name(made.part), reply.pieces.emplace();
      for (size_t i = 0; i < all.put.size(); ++i)
        reply.pieces->push_back({name(PartRef{made.part.construct, made.part.part + uint32_t(i)}), all.put[i].kind, all.put[i].cell, all.put[i].rot});
    } else if (cmd == "snap") {
      const Placing p = pointing();
      reply.by = p.by == Placing::By::Port ? "port" : p.by == Placing::By::Part ? "part" : "ground";
      reply.cell = p.build.cell, reply.construct = p.build.construct, reply.rot = p.build.rot, reply.fits = p.fits;
      if (p.to.construct) reply.part = name(p.to);
    } else if (cmd == "program") {
      if (const Outcome o = world().program(programming()); o != Outcome::Done) throw std::runtime_error(said(o));
    } else if (cmd == "desk") {
      reply.source = controllerDesk(engine_, need(ask.action, "action"), ask.part.value_or(""), ask.source.value_or(""));
    } else if (cmd == "get_program") {
      // From a server it is as it was when last asked for.
      const EntityId id = controller();
      if (net::Remote* there = engine_.remote()) there->look(id);
      const auto p = shown().program(id);
      if (!p) throw std::runtime_error(engine_.remote() ? "nothing is known of it yet" : "that is no controller");
      constexpr std::array<const char*, 5> kIs{"empty", "stopped", "compiling", "running", "broken"};
      reply.state = kIs[size_t(p->is)], reply.source = p->source, reply.why = p->why, reply.console = p->console, reply.scans = p->scans, reply.name = p->name;
    } else if (cmd == "press") {
      if (const Outcome o = world().press(pressing()); o != Outcome::Done) throw std::runtime_error(said(o));
    } else if (cmd == "design") {
      if (const Outcome o = world().design(designing()); o != Outcome::Done) throw std::runtime_error(said(o));
    } else if (cmd == "draw") {
      if (const Outcome o = world().draw(drawing()); o != Outcome::Done) throw std::runtime_error(said(o));
    } else if (cmd == "map") {
      const MapSheet* sheet = ask.part || ask.thing ? sheetOf(shown(), controller()) : shown().sheet(engine_.held().on, engine_.held().sheet);
      if (!sheet) throw std::runtime_error("that is no survey board");
      reply.map = *sheet;
    } else if (cmd == "get_screen") {
      const auto screen = shown().screen(controller());
      if (!screen) throw std::runtime_error("that is no touchscreen");
      reply.source = screen->layout.written(), reply.readings.emplace();
      const auto& widgets = screen->layout.widgets;
      for (size_t i = 0; i < widgets.size() && i < screen->readings.size(); ++i)
        if (widgets[i].reads != ScreenLayout::Widget::Reads::Nothing) {
          const Reading& r = screen->readings[i];
          reply.readings->push_back({widgets[i].id, r.value, r.is == Reading::Is::Good ? "good" : r.is == Reading::Is::Offline ? "offline" : "none"});
          if (widgets[i].reads == ScreenLayout::Widget::Reads::Core) {
            AgentReading& to = reply.readings->back();
            to.top = r.top, to.beds.emplace();
            for (const Bed& b : r.beds) to.beds->push_back({nameOf(b.is), b.to});
          }
        }
    } else if (cmd == "parts") {
      reply.kinds.emplace();
      if (const auto& all = shown().parts())
        for (const auto& [id, def] : all->all) reply.kinds->push_back(id);

    } else if (cmd == "dig" || cmd == "fill" || cmd == "pour") {
      const DVec3 at = place(need(ask.at, "at"));
      const float radius = need(ask.radius, "radius");
      if (!(radius > 0) || radius > 64) throw std::runtime_error("a radius is over 0 and at most 64 m");
      if (cmd == "dig") world().dig(at, radius, on());
      else if (cmd == "fill") world().fill(at, radius, on());
      else world().pour(at, radius, on());

    } else if (cmd == "set_walking") {
      engine_.setWalking(need(ask.active, "active"));
      reply.player = name(engine_.me());
    } else if (cmd == "tool") {
      static const std::map<std::string, Builder::Tool::Mode> known{{"place", Builder::Tool::Mode::Place}, {"route", Builder::Tool::Mode::Route}, {"remove", Builder::Tool::Mode::Remove},
                                                                   {"operate", Builder::Tool::Mode::Operate}, {"cable", Builder::Tool::Mode::Cable}};
      const auto mode = known.find(ask.mode.value_or("place"));
      if (mode == known.end()) throw std::runtime_error("a mode is place, route, remove, operate or cable");
      engine_.builder().set({ask.active.value_or(true), mode->second, ask.kind.value_or(""), int(ask.step.value_or(1)), uint8_t(ask.material.value_or(0)),
                             uint8_t(ask.rot.value_or(0)), uint8_t(ask.port.value_or(0))});
    } else if (cmd == "pointer") {
      // Over the picture, 0 to 1 from the top left.
      const float x = need(ask.x, "x"), y = need(ask.y, "y");
      const std::string what = ask.action.value_or("hover");
      if (what == "hover") engine_.hover(x, y);
      else if (what == "down") engine_.pointerDown(x, y);
      else if (what == "move") engine_.pointerMove(x, y);
      else if (what == "up") engine_.pointerUp(x, y, ask.moved.value_or(10));
      else if (what == "click") engine_.pointerDown(x, y), engine_.pointerUp(x, y, 0);
      else throw std::runtime_error("a pointer does hover, down, move, up or click");
      Builder& tool = engine_.builder();
      if (!tool.tool().active) return answer(text(reply));
      tool.frame();
      reply.fits = tool.fits();
      if (const auto part = tool.pointed()) reply.part = name(*part);
      if (const View::Ghost* ghost = tool.ghost()) {
        reply.pieces.emplace();
        for (const Piece& p : ghost->pieces) reply.pieces->push_back({"", p.kind, p.cell, p.rot});
      }
    } else if (cmd == "brush") {
      static const std::map<std::string, Brush::Tool::Op> ops{{"carve", Brush::Tool::Op::Carve}, {"add", Brush::Tool::Op::Add}, {"paint", Brush::Tool::Op::Paint},
                                                             {"water", Brush::Tool::Op::Water}, {"spring", Brush::Tool::Op::Spring}};
      static const std::map<std::string, Cut::Shape> shapes{{"ball", Cut::Shape::Ball}, {"box", Cut::Shape::Box}, {"stamp", Cut::Shape::Stamp}};
      const auto op = ops.find(ask.mode.value_or("carve"));
      const auto shape = shapes.find(ask.kind.value_or("ball"));
      if (op == ops.end() || shape == shapes.end()) throw std::runtime_error("a brush does carve, add, paint, water or spring, with a ball, box or stamp");
      if (ask.active.value_or(true)) engine_.builder().set({});
      engine_.brush().set({ask.active.value_or(true), op->second, shape->second, ask.radius.value_or(3), uint8_t(ask.material.value_or(0)), ask.yaw.value_or(0),
                           ask.pitch.value_or(0), ask.roll.value_or(0), ask.distance.has_value(), ask.distance.value_or(20), ask.height_over.value_or(0)});
      if (ask.flow) engine_.brush().setFlow(*ask.flow);
      if (ask.path) return engine_.brush().load(*ask.path, 64, [later](const std::string& error, float) { later(error); });
    } else if (cmd == "world") {
      // One of the scene, by the number the app has for it: added, taken away,
      // or made another.
      const std::string what = ask.action.value_or("change");
      Reworld how{.gone = what == "delete", .another = what == "duplicate", .name = ask.name, .gravity = ask.gravity};
      if (ask.seed) how.seed = uint32_t(*ask.seed);
      if (ask.size) how.extent = *ask.size;
      if (ask.depth) how.depth = *ask.depth;
      if (ask.sea) how.sea = std::optional<double>(*ask.sea);
      if (what != "add") {
        const Shown* shown = engine_.shown();
        const size_t on = size_t(ask.world.value_or(engine_.camera().on));
        if (!shown || on >= shown->worlds() || !shown->settings(WorldId(on)).node) throw std::runtime_error("the scene has no such world");
        how.node = shown->settings(WorldId(on)).node;
        // That needs no other ground.
        if (ask.gravity) engine_.arranger().pull(int(on), *ask.gravity), how.gravity.reset();
      }
      if (!how.node || how.gone || how.another || how.name || how.seed || how.extent || how.depth || how.sea) engine_.reworld(how, what == "add" ? "Add world" : what == "delete" ? "Delete world" : what == "duplicate" ? "Duplicate world" : "Change world");
    } else if (cmd == "surround") {
      engine_.surround(ask.path.value_or(""));
    } else if (cmd == "new_scene") {
      return engine_.newScene(later);
    } else if (cmd == "set_ray_tracing") {
      if (ask.enabled) engine_.setRayTracing(*ask.enabled);
      LFRendererStats stats{};
      if (engine_.view()) lf_renderer_stats(engine_.view()->renderer(), &stats);
      reply.ray_tracing = stats.ray_tracing != 0;
    } else if (cmd == "set_msaa") {
      if (ask.samples) engine_.setSamples(*ask.samples);
      reply.samples = engine_.samples();
    } else if (cmd == "studio") {
      if (ask.debug && engine_.view()) lf_renderer_set_debug_view(engine_.view()->renderer(), uint8_t(std::min(*ask.debug, 255u)));
      if (ask.on || !ask.debug) engine_.setStudio(ask.on.value_or(!engine_.studio()));
    } else if (cmd == "set_water_aging") {
      if (ask.enabled) engine_.ageWater(*ask.enabled);
      reply.water_aging = engine_.ages();
    } else if (cmd == "reset_scene") {
      const std::filesystem::path path = engine_.path();
      if (path.empty() || !std::filesystem::is_regular_file(path)) throw std::runtime_error("this is not out of a scene's file");
      return engine_.openScene(path, [later](const std::string& error) { later(error); });
    } else if (cmd == "arrange") {
      // As the app does it: what is chosen, and what is done to it.
      Arranger& things = engine_.arranger();
      engine_.builder().set({}), engine_.brush().set({});
      const std::string what = ask.action.value_or("");
      if (ask.mode) {
        static const std::map<std::string, Arranger::Handles> known{{"move", Arranger::Handles::Move}, {"turn", Arranger::Handles::Turn}, {"scale", Arranger::Handles::Scale}};
        if (!known.contains(*ask.mode)) throw std::runtime_error("handles are to move, turn or scale");
        things.set(known.at(*ask.mode));
      }
      if (ask.thing) things.choose(things.nodeOf(idOf(*ask.thing)));
      if (ask.node) things.choose(*ask.node);
      if (what == "add") {
        static const std::map<std::string, Item::Is> known{{"cube", Item::Is::Box}, {"crate", Item::Is::Crate}, {"ship", Item::Is::Ship}, {"sphere", Item::Is::Ball}, {"plane", Item::Is::Sheet}, {"light", Item::Is::Light}, {"camera", Item::Is::Camera}, {"lava", Item::Is::Wax}, {"group", Item::Is::Group}};
        if (!known.contains(ask.kind.value_or("cube"))) throw std::runtime_error("one adds a cube, a crate, a sphere, a plane, a light, a camera, a lava lamp, a group or a ship");
        const auto on = things.item(things.chosen());
        things.add(known.at(ask.kind.value_or("cube")), on && on->is == Item::Is::Group ? things.chosen() : -1);
      } else if (what == "import") {
        reply.skipped.emplace();
        things.import(need(ask.path, "path"), *reply.skipped);
      } else if (what == "duplicate") {
        things.duplicate(things.chosen());
      } else if (what == "delete") {
        things.remove(things.chosen());
      } else if (what == "frame") {
        engine_.lookAtChosen();
      } else if (what == "list") {
        constexpr std::array<const char*, 10> kKinds{"cube", "ship", "crate", "sphere", "plane", "light", "model", "camera", "lava", "group"};
        reply.nodes.emplace();
        for (const Arranger::Node& n : things.nodes()) {
          const EntityId id = things.thing(n.id);
          reply.nodes->push_back({n.id, n.parent, n.name, n.item ? kKinds[size_t(n.item->is)] : "world", id ? name(id) : "", n.item ? n.item->on : uint32_t(n.id)});
        }
      } else if (what == "preview") {
        engine_.preview(ask.on.value_or(true) ? things.chosen() : -1);
      }
      auto is = things.item(things.chosen());
      if (is && (ask.at || ask.size || ask.density || ask.name || ask.color || ask.target || ask.rotation || ask.sides || ask.emissive || ask.metallic || ask.roughness || ask.bends ||
                 ask.shines || ask.intensity || ask.range || ask.radius || ask.inner || ask.outer)) {
        const auto three = [](const std::vector<float>& v) {
          if (v.size() != 3) throw std::runtime_error("that takes three numbers");
          return Vec3{v[0], v[1], v[2]};
        };
        if (ask.at) is->pose.at = place(*ask.at);
        if (ask.target) {
          // Its -Z is ahead, as of a light and a camera.
          Camera c;
          const Vec3 way(place(*ask.target) - is->pose.at);
          if (!(length(way) > 0)) throw std::runtime_error("that is nowhere to look");
          c.follow({}, normalized(way), engine_.upAt(is->pose.at, is->on), 1), is->pose.turn = c.turn;
        }
        if (ask.size) is->sides = {*ask.size, *ask.size, *ask.size};
        if (ask.sides) is->sides = three(*ask.sides);
        if (ask.rotation) {
          const Vec3 by = three(*ask.rotation) * (std::numbers::pi_v<float> / 180);
          is->pose.turn = normalized(Camera::about({0, 1, 0}, by.y) * Camera::about({1, 0, 0}, by.x) * Camera::about({0, 0, 1}, by.z));
        }
        Surface& s = is->surface;
        s.emissive = ask.emissive.value_or(s.emissive), s.metallic = ask.metallic.value_or(s.metallic), s.roughness = ask.roughness.value_or(s.roughness), s.bends = ask.bends.value_or(s.bends);
        if (ask.bends && s.bends > 0 && !(s.thickness > 0)) s.thickness = 0.5f;
        Light& l = is->light;
        if (ask.shines) {
          static const std::map<std::string, Light::Kind> known{{"directional", Light::Kind::Sun}, {"point", Light::Kind::Bulb}, {"spot", Light::Kind::Spot}};
          if (!known.contains(*ask.shines)) throw std::runtime_error("a light is directional, point or spot");
          l.kind = known.at(*ask.shines);
        }
        l.intensity = ask.intensity.value_or(l.intensity), l.range = ask.range.value_or(l.range), l.radius = ask.radius.value_or(l.radius);
        l.inner = ask.inner.value_or(l.inner), l.outer = ask.outer.value_or(l.outer);
        if (ask.density) is->density = *ask.density;
        if (ask.name) is->name = *ask.name;
        if (ask.color) {
          const std::vector<float>& c = *ask.color;
          if (c.size() != 3 && c.size() != 4) throw std::runtime_error("a colour is red, green, blue and how solid it is");
          is->surface.color = is->light.color = {c[0], c[1], c[2]}, is->surface.opacity = c.size() == 4 ? c[3] : 1;
        }
        if (!things.change(things.chosen(), *is, "Change")) throw std::runtime_error("that cannot be so");
        is = things.item(things.chosen());
      }
      reply.selected = things.chosen(), reply.undoes = things.undone(), reply.redoes = things.redone();
      if (is) reply.name = is->name, reply.target = point(is->pose.at), reply.sides = point(DVec3(is->sides)), reply.density = is->density;
    } else if (cmd == "load_scripts" || cmd == "set_script") {
      ScriptHost& scripts = engine_.scripts();
      Arranger& things = engine_.arranger();
      if (cmd == "load_scripts") {
        scripts.load(need(ask.path, "path"));
      } else {
        const int node = ask.node ? *ask.node : ask.thing ? things.nodeOf(idOf(*ask.thing)) : things.chosen();
        auto is = things.item(node);
        if (!is) throw std::runtime_error("there is no such thing here");
        if (ask.name) {
          is->script = {*ask.name, ask.name->empty() ? "" : ask.parameters.value_or("")};
          if (!things.change(node, *is, "Script of")) throw std::runtime_error("that cannot be so");
        }
        reply.name = is->script.name, reply.parameters = is->script.parameters;
        // What is wrong with it shows with the next frame.
        reply.seen = point(is->pose.at);
        if (const View* view = engine_.view())
          if (const auto by = view->played().find(things.thing(node)); by != view->played().end()) reply.seen = point(by->second.pose.at);
      }
      reply.scripts = scripts.names(), reply.problems.emplace();
      for (const auto& [node, why] : scripts.problems()) reply.problems->push_back(why);
    } else if (cmd == "brush_undo") {
      engine_.brush().undo();
    } else if (cmd == "undo") {
      engine_.undo();
    } else if (cmd == "redo") {
      engine_.redo();
    } else if (cmd == "mouse") {
      // Of who walks here, as it is while the app holds the pointer.
      if (!engine_.walking()) throw std::runtime_error("nobody walks here");
      if (ask.hold) engine_.setAiming(*ask.hold);
      if (ask.dx || ask.dy) engine_.look(ask.dx.value_or(0), ask.dy.value_or(0));
      if (ask.step) engine_.zoom(float(*ask.step));
      // A click, or only one half of it, for something to be drawn between.
      if (ask.button && ask.on.value_or(true)) engine_.button(uint8_t(*ask.button), true);
      if (ask.button && !ask.on.value_or(false)) engine_.button(uint8_t(*ask.button), false);
      if (ask.source) engine_.type(*ask.source);
      reply.aimed = engine_.aimedAt();
      if (const auto& t = engine_.touch(); t.screen) reply.thing = name(t.screen), reply.x = t.x, reply.y = t.y, reply.cursor = t.cursor;
      if (engine_.held().touch.cursor && engine_.held().what == Held::What::Map) reply.x = engine_.held().touch.x, reply.y = engine_.held().touch.y, reply.cursor = true;
    } else if (cmd == "hold") {
      // What whoever walks here has in their hands, or takes out now.
      if (!engine_.walking()) throw std::runtime_error("nobody walks here");
      using What = Held::What;
      if (ask.kind) {
        const What what = handOf(*ask.kind);
        if (what != engine_.held().what) engine_.hold(what == What::None ? engine_.held().what : what);
      }
      if (ask.step) engine_.nextStation(*ask.step);
      const Held& h = engine_.held();
      reply.state = h.what == What::Receiver ? "receiver" : h.what == What::Map ? "map" : "none";
      if (h.what == What::Map) reply.scans = h.sheet;
      if (h.what == What::Receiver) reply.radio.emplace();
      if (h.what == What::Receiver)
        for (const Station& s : shown().stations(engine_.me())) reply.radio->push_back({name(s.part), s.call, true, s.bearing, s.signal});
    } else if (cmd == "set_orbit_camera") {
      Camera& c = engine_.camera();
      engine_.follow({}, 0);
      if (engine_.shown()) c.on = on();
      if (ask.pixels && engine_.view()) engine_.view()->coarse(c.on, *ask.pixels);
      if (ask.look_from) {
        // From here to there, with the horizon level.
        const DVec3 to = place(need(ask.target, "target")), from = place(*ask.look_from);
        const double radius = shown().settings(c.on).planetRadius;
        const float far = float(length(to - from));
        if (!(far > 0)) throw std::runtime_error("that is nowhere to look");
        c.follow(to, Vec3(to - from) * (1 / far), radius > 0 ? Vec3(normalized(from)) : Vec3{0, 1, 0}, far);
      } else {
        if (ask.target) c.target = place(*ask.target);
        if (ask.distance) c.distance = std::max(*ask.distance, 0.2f);
        if (ask.yaw || ask.pitch || ask.roll) c.setAngles(ask.yaw.value_or(0), ask.pitch.value_or(0), ask.roll.value_or(0));
      }
      reply.target = point(c.target), reply.eye = point(c.eye()), reply.distance = c.distance, reply.camera_world = c.on;
    } else if (cmd == "inspect") {
      if (!engine_.view()) throw std::runtime_error("nothing is drawn");
      engine_.view()->mark(on(), {ask.bricks.value_or(false), ask.octree.value_or(false), ask.water.value_or(false)});
      reply.bodies.emplace();
      for (const WaterBody& b : shown().waterBodies(on())) reply.bodies->push_back({point(b.at), b.radius, b.volume, b.tiles, b.awake, b.costly});
    } else if (cmd == "follow") {
      engine_.follow(ask.player ? idOf(*ask.player) : EntityId{}, ask.distance.value_or(4));

    } else if (cmd == "resize") {
      engine_.resize(need(ask.width, "width"), need(ask.height, "height"));
    } else if (cmd == "screenshot") {
      return engine_.takePicture(ask.patience.value_or(20), [answer](const Engine::Picture& p, const std::string& error) {
        AgentReply out;
        out.ok = error.empty();
        if (out.ok) out.png_base64 = base64(p.png), out.width = p.width, out.height = p.height, out.settled = p.settled;
        else out.error = error;
        answer(text(out));
      }, ask.preview.value_or(false));
    } else if (cmd == "set_sky") {
      engine_.setSky(ask.enabled.value_or(true), {ask.day_minutes, ask.tilt_degrees, ask.speed});
      if (ask.hour && ask.enabled.value_or(true)) engine_.setHour(*ask.hour);
    } else if (cmd == "get_settings") {
      if (Shown* world = engine_.shown(); world && world->sky()) {
        const Sky& sky = *world->sky();
        const double time = world->skyTime(), degree = std::numbers::pi / 180;
        AgentSky& s = reply.sky.emplace();
        s.day_minutes = sky.dayLength / 60, s.tilt_degrees = sky.tilt / degree, s.speed = sky.speed, s.hour = engine_.hour().value_or(-1), s.time = time;
        const Sky::State now = sky.state(time, engine_.camera().eye(), world->settings(engine_.camera().on).body.value_or(sky.home));
        const auto add = [&](const Sky::Seen& b) {
          s.bodies.push_back({sky.bodies[size_t(b.body)].name, point(b.direction), 2 * b.angularRadius / degree, b.phase(), b.sunlight});
        };
        add(now.sun);
        for (const auto& b : now.others) add(b);
      }
      if (engine_.view()) reply.device = engine_.view()->device(), reply.ground_chunks = engine_.view()->groundChunks(), reply.world_pictures = engine_.view()->worldPictures();
      if (engine_.view()) {
        LFRendererStats stats{};
        lf_renderer_stats(engine_.view()->renderer(), &stats);
        reply.triangles = stats.triangles, reply.draw_calls = stats.draw_calls;
      }
      reply.camera_world = engine_.camera().on;
      reply.paused = engine_.paused(), reply.frames = engine_.frames(), reply.water_aging = engine_.ages(), reply.studio = engine_.studio();
      const auto [tick, frame] = engine_.slowest();
      reply.slowest_tick_ms = tick, reply.slowest_frame_ms = frame;

    } else {
      throw std::runtime_error("the C++ engine does not know \"" + cmd + "\"");
    }
  } catch (const std::exception& wrong) {
    return fail(wrong.what());
  }
  answer(text(reply));
}

// MARK: The line

std::unique_ptr<Agent> Agent::listen(Engine& engine, uint16_t port, std::string& error) {
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in at{};
  at.sin_family = AF_INET;
  at.sin_port = htons(port);
  at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (fd < 0 || ::bind(fd, reinterpret_cast<const sockaddr*>(&at), sizeof at) != 0 || ::listen(fd, 8) != 0) {
    error = std::error_code(errno, std::generic_category()).message();
    if (fd >= 0) ::close(fd);
    return nullptr;
  }
  return std::unique_ptr<Agent>(new Agent(engine, fd));
}

Agent::~Agent() { ::close(listener_); }
Agent::Peer::~Peer() { ::close(fd); }

void Agent::watch(std::vector<pollfd>& into) const {
  into.push_back({listener_, POLLIN, 0});
  for (const auto& p : peers_) {
    const short events = short((p->over ? 0 : POLLIN) | (p->out.empty() ? 0 : POLLOUT));
    if (events) into.push_back({p->fd, events, 0});
  }
}

void Agent::serve() {
  for (int fd; (fd = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0;) {
    peers_.push_back(std::make_shared<Peer>());
    peers_.back()->fd = fd;
  }
  // By a copy: what is asked may take a while, and the list is ours.
  for (const auto& p : std::vector(peers_)) {
    char some[65536];
    ssize_t n = 0;
    while (!p->over && (n = ::read(p->fd, some, sizeof some)) > 0) p->in.append(some, size_t(n));
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) p->over = true;
    if (p->in.size() > kLongest && p->in.find('\n') == std::string::npos) p->over = true, p->in.clear();
    for (size_t end; (end = p->in.find('\n')) != std::string::npos;) {
      const std::string line = p->in.substr(0, end);
      p->in.erase(0, end + 1);
      ++p->owed;
      handle(line, [peer = std::weak_ptr(p)](std::string answer) {
        if (const auto to = peer.lock()) to->out += answer + "\n", --to->owed;
      });
    }
  }
  std::erase_if(peers_, [](const std::shared_ptr<Peer>& p) {
    while (!p->out.empty()) {
      const ssize_t n = ::send(p->fd, p->out.data(), p->out.size(), MSG_NOSIGNAL);
      if (n > 0) p->out.erase(0, size_t(n));
      else if (n < 0 && errno == EINTR) continue;
      else if (n < 0 && errno == EAGAIN) return false;
      else return true;
    }
    // It may have closed its end and still wait for an answer.
    return p->over && p->owed == 0;
  });
}

}  // namespace forge
