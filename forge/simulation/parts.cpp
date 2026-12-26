#include "forge/parts.hpp"

#include <algorithm>
#include <fstream>
#include <glaze/glaze.hpp>
#include <set>
#include <sstream>
#include <variant>

namespace forge {

/// parts.json, as far as it is read.
namespace partfile {
struct Tower {
  int base = 0, top = 0, taper = 1, height = 0;
};
struct Shape {
  std::optional<Cell> box;
  std::optional<Tower> tower;
};
struct Hydraulic {
  struct Turbine {
    float bore = 0, height = 0, depth = 0;
  };
  std::optional<Turbine> turbine;
  std::optional<PartDef::Pipe> pipe;
  std::optional<PartDef::Junction> junction;
  std::optional<PartDef::Valve> valve;
  std::optional<PartDef::Pump> pump;
  std::optional<PartDef::Intake> intake;
  std::optional<PartDef::Outlet> outlet;
  std::optional<PartDef::Tank> tank;
};
struct Port {
  uint8_t id = 0;
  Cell cell{};
  int dir = 0;
  std::string kind;
  float diameter = 0;
};
struct Power {
  struct Turbine {
    float volts = 0, maxWatts = 0, efficiency = 0;
  };
  struct Pole {};
  struct Role {
    std::optional<Turbine> turbine;
    std::optional<PartDef::Load> load;
    std::optional<PartDef::Motor> motor;
    std::optional<PartDef::Transformer> transformer;
    std::optional<Pole> pole;
    std::optional<PartDef::Engine> generator;
    std::optional<PartDef::Battery> battery;
    std::optional<PartDef::Solar> solar;
  };
  Role role;
  float reach = 40;
  std::vector<std::vector<std::array<float, 3>>> terminals;
};
struct Part {
  std::string id, category;
  std::variant<Shape, std::vector<Cell>> footprint;
  std::optional<bool> blocksWater;
  std::vector<CellBox> solids;
  std::optional<PartDef::Panel> panel;
  std::optional<int> footing;
  std::vector<Port> ports;
  std::optional<Hydraulic> hydraulic;
  std::optional<Power> power;
};
}  // namespace partfile

namespace {

/// A square tower that narrows on its way up. Hollow.
std::vector<CellBox> boxesOf(const partfile::Tower& t) {
  std::vector<CellBox> out;
  for (int y = 0; y < t.height; ++y) {
    const int lo = std::min(y, t.taper) * (t.base - t.top) / (2 * t.taper), hi = t.base - 1 - lo;
    for (const CellBox& side : {CellBox{{lo, y, lo}, {hi, y, lo}}, CellBox{{lo, y, hi}, {hi, y, hi}}, CellBox{{lo, y, lo}, {lo, y, hi}},
                                CellBox{{hi, y, lo}, {hi, y, hi}}}) {
      // As high as it stays the same.
      const auto below = std::ranges::find_if(out, [&](const CellBox& b) {
        return b.hi[1] == y - 1 && b.lo[0] == side.lo[0] && b.lo[2] == side.lo[2] && b.hi[0] == side.hi[0] && b.hi[2] == side.hi[2];
      });
      below == out.end() ? out.push_back(side) : void(below->hi[1] = y);
    }
  }
  return out;
}

/// False when there is nothing of it.
bool shape(const partfile::Part& in, PartDef& out) {
  if (const auto* s = std::get_if<partfile::Shape>(&in.footprint)) {
    if (s->box) {
      out.bounds = {{0, 0, 0}, {(*s->box)[0] - 1, (*s->box)[1] - 1, (*s->box)[2] - 1}};
      out.takes = {out.bounds};
      return std::ranges::all_of(*s->box, [](int n) { return n > 0; });
    }
    if (!s->tower || s->tower->taper <= 0) return false;
    out.takes = boxesOf(*s->tower);
  } else {
    const auto& cells = std::get<std::vector<Cell>>(in.footprint);
    for (const Cell& c : std::set(cells.begin(), cells.end())) out.takes.push_back({c, c});
  }
  if (out.takes.empty()) return false;
  out.bounds = out.takes[0];
  for (const CellBox& b : out.takes)
    for (size_t a = 0; a < 3; ++a) out.bounds.lo[a] = std::min(out.bounds.lo[a], b.lo[a]), out.bounds.hi[a] = std::max(out.bounds.hi[a], b.hi[a]);
  size_t room = 1;
  for (size_t a = 0; a < 3; ++a) room *= size_t(out.bounds.hi[a] - out.bounds.lo[a] + 1);
  if (std::holds_alternative<std::vector<Cell>>(in.footprint) && out.takes.size() == room) out.takes = {out.bounds};
  return true;
}

}  // namespace

std::shared_ptr<const Parts> readParts(const std::filesystem::path& file, std::string& error) {
  std::ifstream in(file, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  if (!in) {
    error = "could not read the parts in " + file.string();
    return nullptr;
  }
  const std::string json = std::move(text).str();
  std::vector<partfile::Part> read;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (const auto wrong = glz::read<kLoose>(read, json)) {
    error = file.string() + ": " + glz::format_error(wrong, json);
    return nullptr;
  }
  const auto out = std::make_shared<Parts>();
  out->file = file;
  const std::map<std::string, PartDef::Carries> carried{
      {"water", PartDef::Carries::Water}, {"power", PartDef::Carries::Power}, {"structural", PartDef::Carries::Structural}};
  for (const auto& p : read) {
    PartDef d;
    d.id = p.id;
    if (p.id.empty() || !shape(p, d)) {
      error = file.string() + ": the part \"" + p.id + "\" has no name or no size";
      return nullptr;
    }
    d.solids = p.solids.empty() ? d.takes : p.solids;
    d.stopsWater = p.blocksWater.value_or(p.category == "structural");
    d.footing = p.footing;
    d.panel = p.panel;
    for (const auto& port : p.ports) {
      const auto kind = carried.find(port.kind);
      if (kind == carried.end() || port.dir < 0 || port.dir > 5) {
        error = file.string() + ": the part \"" + p.id + "\" has a port that is none";
        return nullptr;
      }
      d.ports.push_back({port.id, port.cell, Way(port.dir), kind->second, port.diameter});
    }
    if (p.hydraulic) {
      const auto& h = *p.hydraulic;
      const auto is = [&d](const auto& kind) {
        if (kind) d.plumbing = *kind;
      };
      is(h.pipe), is(h.junction), is(h.valve), is(h.pump), is(h.intake), is(h.outlet), is(h.tank);
    }
    // The file knows them by their names alone.
    d.controller = p.id == "logic.plc", d.screen = p.id == "logic.hmi", d.floats = p.id == "logic.float", d.drill = p.id == "drill.core";
    d.oil = p.id == "drill.oil" ? PartDef::Oil::Rig : p.id == "well.head" ? PartDef::Oil::Head : p.id == "well.preventer" ? PartDef::Oil::Preventer
            : p.id == "oil.separator" ? PartDef::Oil::Separator : p.id == "power.generator" ? PartDef::Oil::Generator
            : p.id == "well.injector" ? PartDef::Oil::Injector : p.id == "drill.mud" ? PartDef::Oil::Mud : p.id == "well.water" ? PartDef::Oil::Water : p.id == "seismic.thumper" ? PartDef::Oil::Thumper : PartDef::Oil::No;
    if (p.id == "nav.vor") d.mast = 46.0f;
    d.board = p.id == "prop.map_board";
    if (p.power) {
      const auto& role = p.power->role;
      if (role.turbine && p.hydraulic && p.hydraulic->turbine)
        d.turbine = {role.turbine->volts, role.turbine->maxWatts, role.turbine->efficiency, p.hydraulic->turbine->bore, p.hydraulic->turbine->height};
      d.load = role.load;
      d.motor = role.motor;
      d.engine = role.generator;
      d.battery = role.battery, d.solar = role.solar;
      d.transformer = role.transformer;
      d.pole = role.pole.has_value();
      d.reach = p.power->reach;
      for (const auto& side : p.power->terminals) {
        auto& wires = d.terminals.emplace_back();
        for (const auto& w : side) wires.push_back({w[0], w[1], w[2]});
      }
    }
    out->all.insert_or_assign(p.id, std::move(d));
  }
  if (!out->all.empty()) return out;
  error = file.string() + " has no parts";
  return nullptr;
}

const Turned& Turned::at(int index) {
  // The first is as it is; then by where X goes, and by where Y does.
  static const std::vector<Turned> all = [] {
    const std::array<Cell, 6> ways{{{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}}};
    std::vector<Turned> out{{{ways[0], ways[2], ways[4]}}};
    for (const Cell& x : ways)
      for (const Cell& y : ways) {
        if (x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) continue;
        const Turned t{{x, y, {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]}}};
        if (t.axes != out[0].axes) out.push_back(t);
      }
    return out;
  }();
  return all.at(size_t(index));
}

Cell Turned::operator()(const Cell& c) const {
  Cell out{};
  for (size_t a = 0; a < 3; ++a) out[a] = axes[0][a] * c[0] + axes[1][a] * c[1] + axes[2][a] * c[2];
  return out;
}

CellBox Turned::operator()(const CellBox& b) const {
  const Cell p = (*this)(b.lo), q = (*this)(b.hi);
  CellBox out;
  for (size_t a = 0; a < 3; ++a) out.lo[a] = std::min(p[a], q[a]), out.hi[a] = std::max(p[a], q[a]);
  return out;
}

Way Turned::operator()(Way w) const {
  const Cell c = (*this)(step(w));
  for (Way a = 0; a < 3; ++a)
    if (c[a]) return Way(2 * a + (c[a] < 0));
  return w;
}

DVec3 Grid::inside(DVec3 at) const {
  const DVec3 d = at - pose.at;
  const auto along = [&](Vec3 axis) { return dot(DVec3(pose.turn.turn(axis)), d); };
  return {along({1, 0, 0}), along({0, 1, 0}), along({0, 0, 1})};
}
Cell Grid::cellAt(DVec3 at) const {
  const DVec3 p = inside(at) * (1.0 / double(cell));
  const auto down = [](double x) { return int(std::floor(std::clamp(x, -double(kGridEnd), double(kGridEnd)))); };
  return {down(p.x), down(p.y), down(p.z)};
}

Quat Turned::turn() const {
  const auto v = [](const Cell& c) { return Vec3{float(c[0]), float(c[1]), float(c[2])}; };
  return fromAxes(v(axes[0]), v(axes[1]), v(axes[2]));
}

}  // namespace forge
