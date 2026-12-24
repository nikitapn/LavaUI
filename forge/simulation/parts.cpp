#include "parts.hpp"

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
};
struct Power {
  struct Turbine {
    float volts = 0, maxWatts = 0, efficiency = 0;
  };
  struct Pole {};
  struct Role {
    std::optional<Turbine> turbine;
    std::optional<PartDef::Load> load;
    std::optional<PartDef::Transformer> transformer;
    std::optional<Pole> pole;
  };
  Role role;
  std::vector<std::vector<std::array<float, 3>>> terminals;
};
struct Part {
  std::string id, category;
  std::variant<Shape, std::vector<Cell>> footprint;
  std::optional<bool> blocksWater;
  std::vector<CellBox> solids;
  std::optional<PartDef::Panel> panel;
  int footing = 0;
  std::optional<Hydraulic> hydraulic;
  std::optional<Power> power;
};
}  // namespace partfile

namespace {

/// A square tower that narrows on its way up. Hollow.
std::vector<Cell> cellsOf(const partfile::Tower& t) {
  std::vector<Cell> out;
  for (int y = 0; y < t.height; ++y) {
    const int lo = std::min(y, t.taper) * (t.base - t.top) / (2 * t.taper), hi = t.base - 1 - lo;
    for (int x = lo; x <= hi; ++x)
      for (int z = lo; z <= hi; ++z)
        if (x == lo || x == hi || z == lo || z == hi) out.push_back({x, y, z});
  }
  return out;
}

/// False when there is nothing of it.
bool shape(const partfile::Part& in, PartDef& out) {
  std::vector<Cell> cells;
  if (const auto* s = std::get_if<partfile::Shape>(&in.footprint)) {
    if (s->box) {
      out.bounds = {{0, 0, 0}, {(*s->box)[0] - 1, (*s->box)[1] - 1, (*s->box)[2] - 1}};
      out.solids = {out.bounds};
      return std::ranges::all_of(*s->box, [](int n) { return n > 0; });
    }
    if (!s->tower || s->tower->taper <= 0) return false;
    cells = cellsOf(*s->tower);
  } else {
    cells = std::get<std::vector<Cell>>(in.footprint);
  }
  if (cells.empty()) return false;
  out.bounds = {cells[0], cells[0]};
  size_t room = 1;
  for (const Cell& c : cells)
    for (size_t a = 0; a < 3; ++a) out.bounds.lo[a] = std::min(out.bounds.lo[a], c[a]), out.bounds.hi[a] = std::max(out.bounds.hi[a], c[a]);
  for (size_t a = 0; a < 3; ++a) room *= size_t(out.bounds.hi[a] - out.bounds.lo[a] + 1);
  if (std::set(cells.begin(), cells.end()).size() == room) out.solids = {out.bounds};
  else
    for (const Cell& c : cells) out.solids.push_back({c, c});
  return true;
}

}  // namespace

Parts readParts(const std::filesystem::path& file, std::string& error) {
  std::ifstream in(file, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  if (!in) {
    error = "could not read the parts in " + file.string();
    return {};
  }
  const std::string json = std::move(text).str();
  std::vector<partfile::Part> read;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (const auto wrong = glz::read<kLoose>(read, json)) {
    error = file.string() + ": " + glz::format_error(wrong, json);
    return {};
  }
  Parts out;
  for (const auto& p : read) {
    PartDef d;
    d.id = p.id;
    if (p.id.empty() || !shape(p, d)) {
      error = file.string() + ": the part \"" + p.id + "\" has no name or no size";
      return {};
    }
    if (!p.solids.empty()) d.solids = p.solids;
    d.stopsWater = p.blocksWater.value_or(p.category == "structural");
    d.footing = p.footing;
    d.panel = p.panel;
    d.plumbed = p.hydraulic && !p.hydraulic->turbine;
    if (p.power) {
      const auto& role = p.power->role;
      if (role.turbine && p.hydraulic && p.hydraulic->turbine)
        d.turbine = {role.turbine->volts, role.turbine->maxWatts, role.turbine->efficiency, p.hydraulic->turbine->bore, p.hydraulic->turbine->height};
      d.load = role.load;
      d.transformer = role.transformer;
      d.pole = role.pole.has_value();
      for (const auto& side : p.power->terminals) {
        auto& wires = d.terminals.emplace_back();
        for (const auto& w : side) wires.push_back({w[0], w[1], w[2]});
      }
    }
    out.insert_or_assign(p.id, std::move(d));
  }
  if (out.empty()) error = file.string() + " has no parts";
  return out;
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

Quat Turned::turn() const {
  const auto v = [](const Cell& c) { return Vec3{float(c[0]), float(c[1]), float(c[2])}; };
  return fromAxes(v(axes[0]), v(axes[1]), v(axes[2]));
}

}  // namespace forge
