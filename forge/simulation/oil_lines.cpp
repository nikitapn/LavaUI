// What goes from wells through separators into tanks and generators. A few
// litres a second hardly need a push in pipes this wide, and a well has more
// than enough: so there is no pressure here, only what is joined to what. It
// is no part of the water, which counts every drop of its own.
#include <algorithm>
#include <cmath>

#include "world.hpp"

namespace forge {

namespace {
using Is = PlumbingSpec::Is;
/// What a separator does at most, and a generator or a tank takes from another
/// tank, m3/s.
constexpr double kSeparates = 0.01, kDraws = 0.001, kLevels = 0.02;

Fluid both(Fluid a, Fluid b) { return a == Fluid::Any ? b : b == Fluid::Any || a == b ? a : Fluid::Mixed; }

/// Which ends of parts are one place: `through` says whether what comes in at
/// one end of a part gets out at the others.
struct Joined {
  struct End {
    size_t part;
    const PartDef::Port* port;
    size_t with;
  };
  std::vector<End> ends;
  std::vector<size_t> first;  // of each part, and one more

  size_t root(size_t i) {
    while (ends[i].with != i) i = ends[i].with = ends[ends[i].with].with;
    return i;
  }
  template <class Through>
  Joined(std::span<const Laid> parts, Through&& through) {
    std::map<std::pair<Cell, Way>, size_t> faces;
    for (size_t p = 0; p < parts.size(); ++p) {
      first.push_back(ends.size());
      const Turned& turned = Turned::at(parts[p].piece.rot);
      const bool one = through(parts[p]);
      for (const PartDef::Port& port : parts[p].def->ports) {
        if (port.kind != PartDef::Carries::Water) continue;
        const size_t me = ends.size();
        ends.push_back({p, &port, one ? first[p] : me});
        faces[{parts[p].piece.cell + turned(port.cell), turned(port.dir)}] = me;
      }
    }
    first.push_back(ends.size());
    for (const auto& [face, i] : faces) {
      const auto other = faces.find({face.first + step(face.second), opposite(face.second)});
      if (other != faces.end() && ends[i].part != ends[other->second].part && ends[i].port->fits(*ends[other->second].port)) ends[root(i)].with = root(other->second);
    }
  }
};
}  // namespace

bool Simulation::World::oily(const Construct& in) const {
  return std::ranges::any_of(in.parts, [&](const auto& p) {
    using Oil = PartDef::Oil;
    const PartDef& part = *p.second.def;
    const Oil oil = part.oil;
    if (oil != Oil::No && part.pipes()) return true;
    const OilIn* has = p.second.machine == entt::null ? nullptr : registry.try_get<OilIn>(p.second.machine);
    return has && has->held > 0;
  });
}

std::vector<Laid> Simulation::World::laid(const Construct& in) const {
  std::vector<Laid> out;
  for (const auto& [n, part] : in.parts)
    if (part.def->pipes()) out.push_back({part.def, part.piece, part.machine});
  return out;
}

/// What each part's line is for, also behind valves that are shut: of a
/// separator the water that comes out of it.
std::vector<Fluid> Simulation::World::fluids(std::span<const Laid> parts, int* mixed) const {
  using Oil = PartDef::Oil;
  Joined all(parts, [](const Laid& p) { return p.def->oil != Oil::Separator; });
  std::map<size_t, Fluid> lines;
  for (size_t i = 0; i < all.ends.size(); ++i) {
    const Laid& p = parts[all.ends[i].part];
    Fluid is = Fluid::Any;
    if (p.def->oil == Oil::Head) is = Fluid::Raw;
    else if (p.def->oil == Oil::Separator) is = all.ends[i].port->id == 0 ? Fluid::Raw : all.ends[i].port->id == PartDef::kWaterEnd ? Fluid::Water : Fluid::Oil;
    else if (p.def->oil == Oil::Injector || p.def->oil == Oil::Mud || p.def->oil == Oil::Water) is = Fluid::Water;
    else if (p.def->oil == Oil::Generator) is = Fluid::Oil;
    else if (std::holds_alternative<PartDef::Intake>(p.def->plumbing) || std::holds_alternative<PartDef::Outlet>(p.def->plumbing)) is = Fluid::Water;
    else if (std::holds_alternative<PartDef::Tank>(p.def->plumbing) && p.machine != entt::null) {
      const OilIn* has = registry.try_get<OilIn>(p.machine);
      is = has && has->held > 0 ? Fluid::Oil : registry.get<Machine>(p.machine).state.level > 0 ? Fluid::Water : Fluid::Any;
    }
    Fluid& line = lines.try_emplace(all.root(i), Fluid::Any).first->second;
    line = both(line, is);
  }
  if (mixed) *mixed = int(std::ranges::count(lines, Fluid::Mixed, [](const auto& l) { return l.second; }));
  std::vector<Fluid> out(parts.size(), Fluid::Any);
  for (size_t p = 0; p < parts.size(); ++p)
    if (all.first[p] < all.first[p + 1]) out[p] = lines.at(all.root(all.first[p + 1] - 1));
  return out;
}

/// What is joined to what, by the valves that are open. Made again when
/// something was built or a valve turned.
const OilLines& Simulation::World::oilLines(Construct& in) {
  if (in.lines && in.linesOf == in.version) return *in.lines;
  OilLines& out = in.lines.emplace();
  in.linesOf = in.version;
  const std::vector<Laid> parts = laid(in);
  using Oil = PartDef::Oil;
  // Water in one of them is none of ours, and neither is what is mixed.
  const std::vector<Fluid> is = fluids(parts);
  Joined open(parts, [&](const Laid& p) {
    if (p.def->oil == Oil::Separator) return false;
    return !std::holds_alternative<PartDef::Valve>(p.def->plumbing) || p.machine == entt::null || registry.get<Machine>(p.machine).state.open > 0;
  });
  std::map<size_t, size_t> raw, oil;
  const auto line = [&](std::map<size_t, size_t>& known, auto& all, size_t end) -> auto& {
    const auto [it, made] = known.try_emplace(open.root(end), all.size());
    if (made) all.emplace_back();
    return all[it->second];
  };
  for (size_t p = 0; p < parts.size(); ++p) {
    const size_t from = open.first[p], to = open.first[p + 1];
    if (from == to || parts[p].machine == entt::null || is[p] == Fluid::Mixed) continue;
    const entt::entity e = parts[p].machine;
    if (parts[p].def->oil == Oil::Head) line(raw, out.raw, from).heads.push_back(e);
    else if (parts[p].def->oil == Oil::Generator) line(oil, out.oil, from).generators.push_back(e);
    else if (std::holds_alternative<PartDef::Tank>(parts[p].def->plumbing) && is[p] == Fluid::Oil) line(oil, out.oil, from).tanks.push_back(e);
    else if (parts[p].def->oil == Oil::Separator) {
      size_t in0 = from, out0 = from;
      for (size_t i = from; i < to; ++i)
        if (const int end = open.ends[i].port->id; end != PartDef::kWaterEnd) (end == 0 ? in0 : out0) = i;
      line(oil, out.oil, out0);
      line(raw, out.raw, in0).separators.push_back({e, oil.at(open.root(out0))});
    }
  }
  return out;
}

/// How much each wellhead may let out in so long: what there is room for at
/// the other end.
void Simulation::World::openLines(double seconds) {
  takes.clear(), flows.clear(), waters.clear();
  std::set<uint32_t> which;
  for (const auto [e, plumbing, machine] : registry.view<Plumbing, Machine>().each())
    if (const Is is = plumbing.spec.is; machine.part.construct && (is == Is::Wellhead || is == Is::Separator || is == Is::Generator)) which.insert(machine.part.construct);
  for (const auto [e, has, machine] : registry.view<OilIn, Machine>().each())
    if (machine.part.construct) which.insert(machine.part.construct);
  const auto roomIn = [&](entt::entity e) {
    const OilIn& has = registry.get_or_emplace<OilIn>(e, 0.0, holds(e));
    return std::max(0.0, has.holds - has.held);
  };
  for (const uint32_t n : which) {
    Construct& in = constructs.at(n);
    const OilLines& lines = oilLines(in);
    std::vector<double> room(lines.oil.size());
    for (size_t i = 0; i < room.size(); ++i) {
      const OilLines::Oil& line = lines.oil[i];
      double all = 0, held = 0;
      for (const entt::entity e : line.tanks) all += roomIn(e), held += registry.get<OilIn>(e).held;
      for (const entt::entity e : line.generators) {
        // What a generator has room for it draws from the tanks.
        OilIn& has = (roomIn(e), registry.get<OilIn>(e));
        double wants = std::min(has.holds - has.held, kDraws * seconds);
        for (const entt::entity t : line.tanks) {
          OilIn& from = registry.get<OilIn>(t);
          const double goes = std::min(from.held, wants);
          from.held -= goes, has.held += goes, wants -= goes, all += goes, held -= goes;
        }
        all += roomIn(e);
      }
      room[i] = all;
      // They stand as high as each other, before long.
      double holdsAll = 0;
      for (const entt::entity t : line.tanks) holdsAll += registry.get<OilIn>(t).holds;
      if (line.tanks.size() > 1 && holdsAll > 0) {
        const double share = std::min(1.0, kLevels * seconds / std::max(held * 0.05, 1e-6));
        for (const entt::entity t : line.tanks) {
          OilIn& has = registry.get<OilIn>(t);
          has.held += (has.holds * held / holdsAll - has.held) * share;
        }
      }
    }
    for (const OilLines::Raw& line : lines.raw) {
      double can = 0, wet = 0;
      for (const entt::entity h : line.heads) wet = std::max(wet, wetOf(h));
      for (const auto& [separator, to] : line.separators) {
        // Water that cannot get out of it leaves no room either.
        const Sump& out = registry.get<Sump>(separator);
        double takes = std::min(kSeparates * seconds, room[to] / std::max(1 - wet, 1e-6));
        if (wet > 0) takes = std::min(takes, (out.holds - out.held) / wet);
        room[to] -= takes * (1 - wet), can += takes;
      }
      const auto open = std::ranges::count_if(line.heads, [&](entt::entity h) { return registry.get<Machine>(h).state.open > 0; });
      for (const entt::entity h : line.heads) takes[h] = open ? can / double(open) : 0;
    }
  }
  oilOf.assign(which.begin(), which.end());
}

/// And where what they let out goes.
void Simulation::World::fillTanks(double seconds) {
  for (const uint32_t n : oilOf) {
    const OilLines& lines = oilLines(constructs.at(n));
    for (const OilLines::Raw& line : lines.raw) {
      double comes = 0, water = 0;
      for (const entt::entity h : line.heads)
        if (const auto it = flows.find(h); it != flows.end()) comes += it->second - waters[h], water += waters[h];
      for (const auto& [separator, to] : line.separators) {
        const OilLines::Oil& oil = lines.oil[to];
        std::vector<entt::entity> into = oil.generators;
        into.insert(into.end(), oil.tanks.begin(), oil.tanks.end());
        double goes = std::min(comes, kSeparates * seconds);
        const double before = goes;
        for (const entt::entity e : into) {
          OilIn& has = registry.get<OilIn>(e);
          const double takes = std::min(goes, has.holds - has.held);
          has.held += takes, goes -= takes;
        }
        comes -= before - goes;
        Sump& wet = registry.get<Sump>(separator);
        const double runs = std::min(water, wet.holds - wet.held);
        wet.held += runs, water -= runs;
        // Where there is no water in the world it is gone.
        if (!on(separator).water) wet.held = 0;
        MachineState& s = registry.get<Machine>(separator).state;
        s.flow = float(std::round((before - goes) / seconds * 1e4) / 1e4), s.on = s.flow > 0;
        s.level = float(std::round(wet.level * 1e3) / 1e3);
      }
    }
  }
  for (const auto [e, plumbing, machine] : registry.view<Plumbing, Machine>().each())
    if (plumbing.spec.is == Is::Generator)
      if (const OilIn* has = registry.try_get<OilIn>(e)) machine.state.head = float(std::round(has->held * 1e4) / 10);
}

/// Of a machine, m3.
double Simulation::World::holds(entt::entity e) const {
  if (registry.all_of<Generator>(e)) return Generator::kHolds;
  if (const Plumbing* p = registry.try_get<Plumbing>(e); p && p->spec.is == Is::MudTank) return 12;
  const Construct::Part* part = find(registry.get<Machine>(e).part);
  const auto* tank = part ? std::get_if<PartDef::Tank>(&part->def->plumbing) : nullptr;
  return tank ? double(tank->capacityM3) : 0;
}

}  // namespace forge
