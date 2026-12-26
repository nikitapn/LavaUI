// What is built: parts on the grids of constructs, put up and taken down while
// the world goes on. A grid is cut into pieces a few metres wide, each of them
// one thing of the world, so that a town does not have to be made again for
// one wall, nor told to who sees only the end of it.
#include <algorithm>
#include <cmath>
#include <numbers>
#include <unordered_map>

#include "site.hpp"
#include "world.hpp"

namespace forge {

namespace {
template <class F>
void eachChunk(const CellBox& box, F f) {
  const Cell a = chunkOf(box.lo), b = chunkOf(box.hi);
  for (int x = a[0]; x <= b[0]; ++x)
    for (int y = a[1]; y <= b[1]; ++y)
      for (int z = a[2]; z <= b[2]; ++z) f(Cell{x, y, z});
}

BlocksSpec::Block blockOf(const Grid& grid, const CellBox& box, bool stopsWater) {
  const auto [middle, half] = metres(grid, box);
  return {middle, half, stopsWater};
}
Vec3 riseOf(const Grid& grid, const Piece& piece, const PartDef::Panel& panel) {
  const Cell up = Turned::at(piece.rot).axes[1];
  return Vec3{float(up[0]), float(up[1]), float(up[2])} * (float(panel.travel) * grid.cell);
}
}  // namespace

Ground::Box round(const Pose& pose, Vec3 middle, Vec3 half) {
  const Vec3 x = pose.turn.turn({half.x, 0, 0}), y = pose.turn.turn({0, half.y, 0}), z = pose.turn.turn({0, 0, half.z});
  const DVec3 far{std::abs(x.x) + std::abs(y.x) + std::abs(z.x), std::abs(x.y) + std::abs(y.y) + std::abs(z.y),
                  std::abs(x.z) + std::abs(y.z) + std::abs(z.z)};
  const DVec3 at = pose.at + DVec3(pose.turn.turn(middle));
  return {at - far, at + far};
}

Cell chunkOf(const Cell& c) {
  const auto down = [](int v) { return v >= 0 ? v / kChunk : -((kChunk - 1 - v) / kChunk); };
  return {down(c[0]), down(c[1]), down(c[2])};
}
bool near(const Grid& grid, const Cell& chunk, DVec3 a, DVec3 b, double within) {
  // No part is longer than another chunk.
  const double side = double(kChunk) * double(grid.cell);
  const DVec3 middle = grid.out(Vec3{float(chunk[0]) + 1, float(chunk[1]) + 1, float(chunk[2]) + 1} * float(side));
  const DVec3 way = b - a;
  const double far = dot(way, way), t = far > 0 ? std::clamp(dot(middle - a, way) / far, 0.0, 1.0) : 0;
  return length(a + way * t - middle) <= side * std::numbers::sqrt3 + within;
}
std::vector<PiecesSpec> Simulation::built(DVec3 a, DVec3 b, double within, WorldId on) const {
  std::vector<PiecesSpec> out;
  for (const auto& [id, in] : world_->constructs) {
    if (in.on != on) continue;
    for (const auto& [at, chunk] : in.chunks)
      if (!chunk.own.empty() && near(in.grid, at, a, b, within)) out.push_back(world_->pieces({id, at}));
  }
  return out;
}

/// What the water's pipes know a machine by that is no tank: one that stands on
/// their end, as high as their pressure lifts the water in it, m.
struct Standpipe {
  double high, holds;
};
static std::optional<Standpipe> standpipe(const PartDef& def) {
  switch (def.oil) {
    case PartDef::Oil::Injector: return Standpipe{Bore::kStandpipe, 1.2};
    case PartDef::Oil::Separator: return Standpipe{1.5, 1};
    case PartDef::Oil::Mud: return Standpipe{2, 1};
    // Pressed as if it stood so high.
    case PartDef::Oil::Water: return Standpipe{12, 1.2};
    default: return std::nullopt;
  }
}

std::vector<BlocksSpec::Block> blocksOf(const PiecesSpec& pieces, const Parts& parts) {
  std::vector<BlocksSpec::Block> out;
  for (const Piece& p : pieces.pieces) {
    const PartDef* def = parts.find(p.kind);
    // The wall of a turbine is its own, and so is the panel of a gate.
    for (size_t i = def && def->turbine ? 1 : 0; def && i < def->solids.size(); ++i)
      out.push_back(blockOf(pieces.grid, p.on(def->solids[i]), def->stopsWater));
  }
  return out;
}

const Construct::Part* Simulation::World::find(PartRef part) const {
  const auto in = constructs.find(part.construct);
  if (in == constructs.end()) return nullptr;
  const auto it = in->second.parts.find(part.part);
  return it == in->second.parts.end() ? nullptr : &it->second;
}

Construct* Simulation::World::construct(uint32_t id, WorldId on, const Grid& grid, std::string name) {
  if (id == 0 || id >= kMostConstructs) return nullptr;
  const auto [it, made] = constructs.try_emplace(id);
  if (!made) return nullptr;
  it->second.id = id, it->second.on = on, it->second.grid = grid, it->second.name = std::move(name);
  lastConstruct = std::max(lastConstruct, id);
  return &it->second;
}

bool Simulation::World::room(const Construct& in, const PartDef& def, const Piece& piece, std::span<const uint32_t> gone) const {
  const CellBox bounds = piece.on(def.bounds);
  bool free = true;
  eachChunk(bounds, [&](const Cell& c) {
    const auto chunk = in.chunks.find(c);
    if (!free || chunk == in.chunks.end()) return;
    for (const uint32_t n : chunk->second.near) {
      const Construct::Part& other = in.parts.at(n);
      if (other.bounds.touches(bounds) && std::ranges::find(gone, n) == gone.end()) free &= !overlap(piece, def, other.piece, *other.def);
    }
  });
  return free;
}

/// It is there, and works. What of it is solid comes with `putUp`.
void Simulation::World::stand(Construct& in, Piece piece, const PartDef& def, const Was& was) {
  Land& land = *lands[in.on];
  const Grid& grid = in.grid;
  const PartRef ref{in.id, piece.part};
  const Pose foot{grid.point(piece, def, {}), grid.turnOf(piece)};
  EntityId made;
  if (def.turbine) {
    const CellBox& wall = def.solids[0];
    TurbineSpec t;
    t.pose = foot;
    t.size = metres(grid, wall).second * 2.0f;
    t.bore = def.turbine->bore, t.height = def.turbine->height, t.volts = def.turbine->volts;
    t.maxWatts = def.turbine->maxWatts, t.efficiency = def.turbine->efficiency;
    made = turbine(land, t, was.on, was.id);
  } else if (def.load) {
    made = lamp(land, {foot.at, def.load->volts, def.load->watts}, was.on && !def.controller, was.id);
    if (made && def.controller) registry.emplace<Controller>(directory.find(made));
    if (made && def.screen) registry.emplace<Touchscreen>(directory.find(made));
    if (made && def.mast) {
      const bool named = was.call.size() == 3 && std::ranges::all_of(was.call, [](char c) { return c >= 'A' && c <= 'Z'; });
      registry.emplace<Mast>(directory.find(made), foot.at + DVec3(foot.turn.turn({0, *def.mast * grid.cell, 0})), named ? was.call : callFor(ref));
    }
  } else if (def.transformer) {
    const auto& t = *def.transformer;
    made = transformer(land, {foot.at, t.low, t.high, t.ohms, t.ironWatts}, was.id);
  } else if (def.pole && def.oil == PartDef::Oil::No) {
    made = pole(land, {foot.at}, was.id);
  } else if (def.panel) {
    const auto [middle, half] = metres(grid, piece.on(def.panel->cells));
    const Vec3 rise = grid.pose.turn.turn(riseOf(grid, piece, *def.panel));
    const GateSpec spec{{grid.out(middle), grid.pose.turn}, half, rise};
    made = machine(land, Gate{spec}, spec.pose.at, true, was.id);
    if (const entt::entity e = directory.find(made); made) {
      MachineState& s = registry.get<Machine>(e).state;
      s.open = std::clamp(was.open.value_or(0), 0.0f, 1.0f), s.set = std::clamp(was.set.value_or(s.open), 0.0f, 1.0f);
      wall(e, {DVec3(half), panelAt(spec, s.open)});
      if (s.open != s.set) moving.push_back(e);
    }
  } else {
    using Is = PlumbingSpec::Is;
    std::optional<Is> is;
    if (std::holds_alternative<PartDef::Pump>(def.plumbing)) is = Is::Pump;
    else if (std::holds_alternative<PartDef::Valve>(def.plumbing)) is = Is::Valve;
    else if (std::holds_alternative<PartDef::Tank>(def.plumbing)) is = Is::Tank;
    else if (def.floats) is = Is::Float;
    else if (def.drill) is = Is::Drill;
    else if (def.board) is = Is::Board;
    else if (def.battery) is = Is::Battery;
    else if (def.solar) is = Is::Panel;
    else if (def.oil != PartDef::Oil::No) is = def.oil == PartDef::Oil::Rig ? Is::Rig : def.oil == PartDef::Oil::Head ? Is::Wellhead : def.oil == PartDef::Oil::Separator ? Is::Separator : def.oil == PartDef::Oil::Generator ? Is::Generator : def.oil == PartDef::Oil::Injector ? Is::Injector : def.oil == PartDef::Oil::Mud ? Is::MudTank : def.oil == PartDef::Oil::Water ? Is::WaterWell : def.oil == PartDef::Oil::Thumper ? Is::Thumper : Is::Preventer;
    if (is) {
      const DVec3 at = def.floats || def.drill || def.board || def.battery || def.solar || def.oil != PartDef::Oil::No ? foot.at : grid.out(metres(grid, piece.on(def.bounds)).first);
      made = machine(land, Plumbing{{*is, at, 0, false}}, at, was.on, was.id);
      if (Plumbing* p = find<Plumbing>(made)) {
        if (const auto* pump = std::get_if<PartDef::Pump>(&def.plumbing)) p->spec.head = was.head.value_or(pump->maxHeadMeters);
        if (const auto* valve = std::get_if<PartDef::Valve>(&def.plumbing)) p->spec.oneWay = was.oneWay.value_or(valve->checkValve);
      }
      if (made && def.drill) {
        Drill& drill = registry.emplace<Drill>(directory.find(made));
        drill.depth = was.drilled, drill.turn = foot.turn;
        drill.oil = oilUnder(land, at);
        logCore(land, at, drill);
        registry.get<Machine>(directory.find(made)).state.head = float(std::round(drill.depth * 10) / 10);
      }
      // A cable may end on it, for a screen to know what to show.
      if (made && def.pole) registry.emplace<Pole>(directory.find(made), PoleSpec{at});
      if (made && def.engine) registry.emplace<Generator>(directory.find(made), def.engine->volts, def.engine->maxWatts);
      if (made && def.battery) {
        const double had = was.charge.value_or(0), held = std::isfinite(had) ? std::clamp(had, 0.0, double(def.battery->joules)) : 0;
        registry.emplace<Battery>(directory.find(made), Battery{.spec = *def.battery, .held = held, .empty = held <= 0});
      }
      if (made && def.solar) registry.emplace<Panel>(directory.find(made), Panel{.spec = *def.solar});
      if (made && *is == Is::Separator) registry.get<Machine>(directory.find(made)).state.on = false;
      if (made && *is == Is::Separator) registry.emplace<Sump>(directory.find(made), 0.0, 0.05, true);
      if (made && *is == Is::Injector) registry.emplace<Sump>(directory.find(made), 0.0, 0.01, false);
      if (made && *is == Is::MudTank) registry.emplace<Sump>(directory.find(made), 0.0, 0.05, false);
      if (made && *is == Is::WaterWell) {
        const entt::entity e = directory.find(made);
        registry.emplace<Sump>(e, 0.0, 0.05, true);
        registry.emplace<WaterWell>(e, was.drilled, foot.turn, Seep{.at = at - DVec3(land.up(at)) * 60, .from = {}});
      }
      // Which sheet it has goes by where it stands.
      if (made && def.board) registry.get<Machine>(directory.find(made)).state.head = float(sheetFor(land, at, "BOARD"));
      if (made && *is == Is::Thumper) {
        const entt::entity e = directory.find(made);
        registry.emplace<Thumper>(e, std::min(int(was.drilled), Thumper::kThumps), foot.turn);
        registry.get<Machine>(e).state.head = float(registry.get<Thumper>(e).thumps);
      }
      // A mud tank is brought full, and it is mud that it has.
      if (made && (*is == Is::MudTank || (was.oil.value_or(0) > 0 && (*is == Is::Tank || *is == Is::Generator)))) {
        const auto* tank = std::get_if<PartDef::Tank>(&def.plumbing);
        const double most = tank ? double(tank->capacityM3) : holds(directory.find(made));
        registry.emplace<OilIn>(directory.find(made), std::min(was.oil.value_or(most), most), most);
      }
      if (made && def.motor) registry.emplace<Motor>(directory.find(made), *def.motor, 0.0, was.saved && was.on);
      if (Machine* m = find<Machine>(made); m && *is == Is::Valve) m->state.open = m->state.set = std::clamp(was.set.value_or(1), 0.0f, 1.0f);
      // Mud a little heavier than water, and a choke that is shut.
      else if (m && (*is == Is::Rig || *is == Is::Wellhead || *is == Is::Injector)) m->state.open = m->state.set = std::clamp(was.set.value_or(*is == Is::Rig ? 0.1f : *is == Is::Injector ? 1.0f : 0.0f), 0.0f, 1.0f);
    }
  }
  land.pipesChanged |= def.pipes(), ++in.version;

  Construct::Part part{std::move(piece), &def, {}, made ? directory.find(made) : entt::null};
  part.bounds = part.piece.on(def.bounds);
  if (Machine* m = find<Machine>(made)) {
    m->part = ref, m->reach = def.reach;
    for (const auto& wires : def.terminals) m->ends.push_back(wires.empty() ? m->at : grid.point(part.piece, def, wires[wires.size() / 2]));
  }
  eachChunk(part.bounds, [&](const Cell& c) { in.chunks[c].near.insert(ref.part); });
  Construct::Chunk& home = in.chunks[chunkOf(part.bounds.lo)];
  home.own.insert(ref.part), home.stale = true;
  stale.insert(in.id);
  in.next = std::max(in.next, ref.part + 1);
  in.parts.insert_or_assign(ref.part, std::move(part));
}

Simulation::Made Simulation::World::build(const Build& how, WorldId on) {
  return build(Assemble{how.construct, how.pose, {}, {Piece{0, how.kind, how.cell, how.rot, how.material}}}, on);
}

Simulation::Made Simulation::World::build(const Assemble& how, WorldId on) {
  Land* land = this->land(on);
  if (!parts || !land || (how.put.empty() && (how.away.empty() || !how.construct)) || how.put.size() > kMostAtOnce) return {Outcome::NoSuchThing};
  auto known = constructs.find(how.construct);
  const auto gone = known == constructs.end() ? emptied.find(how.construct) : emptied.end();
  if (how.construct && gone != emptied.end() && how.away.empty()) {
    // All of it was taken away, and this begins it again.
    if (gone->second + how.put.size() > 0x10000) return {Outcome::NoRoom};
    Construct* again = construct(how.construct, on, Grid{{how.pose.at, normalized(how.pose.turn)}});
    again->next = gone->second;
    emptied.erase(gone);
    stale.insert(how.construct);  // should nothing come of it
    known = constructs.find(how.construct);
  }
  if (how.construct && (known == constructs.end() || known->second.on != on)) return {Outcome::NoSuchThing};
  for (size_t i = 0; i < how.away.size(); ++i)
    if (!find({how.construct, how.away[i]}) || std::ranges::count(how.away, how.away[i]) > 1) return {Outcome::NoSuchThing};
  if (!how.construct && lastConstruct + 1 >= kMostConstructs) return {Outcome::NoRoom};
  // The water names a part by 16 bits.
  if (how.construct && known->second.next + how.put.size() > 0x10000) return {Outcome::NoRoom};

  const Grid grid = how.construct ? known->second.grid : Grid{{how.pose.at, normalized(how.pose.turn)}};
  std::vector<std::pair<const PartDef*, Piece>> all;
  std::vector<BlocksSpec::Block> blocks;
  for (const Piece& p : how.put) {
    const PartDef* def = parts->find(p.kind);
    if (!def || p.rot >= Turned::kWays) return {Outcome::NoSuchThing};
    if (p.part && (!how.construct || p.part >= known->second.next || (find({how.construct, p.part}) && std::ranges::find(how.away, p.part) == how.away.end()) ||
                   std::ranges::count(how.put, p.part, &Piece::part) > 1))
      return {Outcome::NoSuchThing};
    if (std::ranges::any_of(p.cell, [](int c) { return std::abs(c) > kGridEnd; })) return {Outcome::TooFar};
    if (def->onWell() && !cased(on, grid.point(p, *def, {}))) return {Outcome::NoWell};
    if (how.construct && !room(known->second, *def, p, how.away)) return {Outcome::NoRoom};
    for (const auto& [other, piece] : all)
      if (piece.on(other->bounds).touches(p.on(def->bounds)) && overlap(p, *def, piece, *other)) return {Outcome::NoRoom};
    all.push_back({def, p});
    for (const CellBox& b : def->solids) blocks.push_back(blockOf(grid, p.on(b), true));
    if (def->panel) blocks.push_back(blockOf(grid, p.on(def->panel->cells), true));
  }
  // Nobody is walled in.
  for (const entt::entity e : players) {
    if (registry.get<On>(e).on != on || registry.all_of<Aboard>(e)) continue;
    const Walking& walk = registry.get<Player>(e).walk;
    for (float up = LF_WALKER_RADIUS; up <= LF_WALKER_HEIGHT - LF_WALKER_RADIUS + 1e-3f; up += 0.2f) {
      const Vec3 p(grid.inside(walk.at() + DVec3(walk.up * up)));
      for (const auto& b : blocks) {
        const Vec3 d = p - b.middle;
        const Vec3 off{std::max(std::abs(d.x) - b.half.x, 0.0f), std::max(std::abs(d.y) - b.half.y, 0.0f), std::max(std::abs(d.z) - b.half.z, 0.0f)};
        if (length(off) < LF_WALKER_RADIUS - 0.02f) return {Outcome::InTheWay};
      }
    }
  }

  // One line, one fluid. Where there is no oil there is only water.
  if (std::ranges::any_of(all, [](const auto& p) { return p.first->pipes(); }) &&
      ((how.construct && oily(known->second)) || std::ranges::any_of(all, [](const auto& p) { return p.first->oil != PartDef::Oil::No; }))) {
    int before = 0, after = 0;
    std::vector<Laid> then;
    if (how.construct) {
      fluids(laid(known->second), &before);
      for (const auto& [n, part] : known->second.parts)
        if (part.def->pipes() && std::ranges::find(how.away, n) == how.away.end()) then.push_back({part.def, part.piece, part.machine});
    }
    for (const auto& [def, piece] : all)
      if (def->pipes()) then.push_back({def, piece});
    fluids(then, &after);
    if (after > before) return {Outcome::WrongPipe};
  }

  // Nothing can go wrong any more.
  Construct& in = how.construct ? known->second : *construct(lastConstruct + 1, on, grid);
  for (const uint32_t part : how.away) unbuild({in.id, part});
  const PartRef first{in.id, in.next};
  for (auto& [def, piece] : all) {
    const auto [middle, half] = metres(grid, piece.on(def->bounds));
    const PartRef ref{in.id, piece.part ? piece.part : in.next};
    const auto was = piece.part ? attic.find(ref) : attic.end();
    piece.part = ref.part;
    stand(in, std::move(piece), *def, was != attic.end() && was->second.kind == def->id ? was->second.was : Was{});
    rouseIn(*land, round(grid.pose, middle, half));
  }
  // Once all of them stand, for they may be tied to each other.
  for (const Piece& p : how.put)
    if (p.part) bringBack({in.id, p.part});
  return {Outcome::Done, first};
}

Outcome Simulation::World::unbuild(PartRef ref) {
  if (!find(ref)) return Outcome::NoSuchThing;
  Construct& in = constructs.at(ref.construct);
  const Construct::Part part = in.parts.at(ref.part);
  Land& land = *lands[in.on];
  // What lies on it falls. It may lie a little over it.
  const auto [middle, half] = metres(in.grid, part.bounds);
  rouseIn(land, round(in.grid.pose, middle, half + Vec3{0.1f, 0.1f, 0.1f}));
  if (part.machine != entt::null) {
    putAside(ref, part);
    // The water in a tank runs out where it stood.
    if (land.water && (std::holds_alternative<PartDef::Tank>(part.def->plumbing) || standpipe(*part.def))) land.emptied.push_back(pipeOf(ref));
    remove(id(part.machine));
  }
  land.pipesChanged |= part.def->pipes(), ++in.version;
  eachChunk(part.bounds, [&](const Cell& c) { in.chunks[c].near.erase(ref.part); });
  Construct::Chunk& home = in.chunks[chunkOf(part.bounds.lo)];
  home.own.erase(ref.part), home.stale = true;
  stale.insert(in.id);
  in.parts.erase(ref.part);
  return Outcome::Done;
}

void Simulation::World::putAside(PartRef ref, const Construct::Part& part) {
  constexpr size_t kMost = 4096;
  const entt::entity e = part.machine;
  const Machine& m = registry.get<Machine>(e);
  Attic is{.kind = part.def->id, .was = {.id = {}, .on = m.state.on}, .name = {}, .program = {}, .screen = {}, .cables = {}};
  if (registry.any_of<Gate>(e)) is.was.open = m.state.open, is.was.set = m.state.set;
  if (const Plumbing* p = registry.try_get<Plumbing>(e)) is.was.set = m.state.set, is.was.head = p->spec.head, is.was.oneWay = p->spec.oneWay;
  if (const Drill* d = registry.try_get<Drill>(e)) is.was.drilled = d->depth;
  if (const WaterWell* d = registry.try_get<WaterWell>(e)) is.was.drilled = d->depth;
  if (const Thumper* t = registry.try_get<Thumper>(e)) is.was.drilled = t->thumps;
  if (const OilIn* has = registry.try_get<OilIn>(e)) is.was.oil = has->held;
  if (const Battery* b = registry.try_get<Battery>(e)) is.was.charge = b->held;
  if (const Mast* mast = registry.try_get<Mast>(e)) is.was.call = mast->call;
  if (const Controller* c = registry.try_get<Controller>(e)) is.name = c->name, is.program = c->keep();
  if (const Touchscreen* s = registry.try_get<Touchscreen>(e); s && s->own) is.screen = s->layout;
  for (const entt::entity c : cables) {
    const Cable& cable = registry.get<Cable>(c);
    if (cable.a != e && cable.b != e) continue;
    const bool first = cable.a == e;
    if (const PartRef other = registry.get<Machine>(first ? cable.b : cable.a).part; other.construct)
      is.cables.push_back({other, first ? cable.aSide : cable.bSide, first ? cable.bSide : cable.aSide});
  }
  if (attic.insert_or_assign(ref, std::move(is)).second) putAway.push_back(ref);
  if (putAway.size() > kMost) attic.erase(putAway.front()), putAway.pop_front();
}

/// What stands again already, but for how it was set.
void Simulation::World::bringBack(PartRef ref) {
  const auto it = attic.find(ref);
  const Construct::Part* part = find(ref);
  if (it == attic.end() || !part || part->machine == entt::null || it->second.kind != part->def->id) return;
  const Attic is = std::move(it->second);
  attic.erase(it), std::erase(putAway, ref);
  const entt::entity e = part->machine;
  if (Controller* c = registry.try_get<Controller>(e); c && is.program) {
    c->name = is.name;
    c->restore(*is.program);
    registry.get<Machine>(e).state.on = is.was.on;
  }
  if (is.screen) design({id(e), is.screen});
  for (const Attic::End& end : is.cables)
    if (const Construct::Part* other = find(end.other); other && other->machine != entt::null) tie({id(e), id(other->machine), end.side, end.otherSide, true});
}

PiecesSpec Simulation::World::pieces(const Pieces& of) const {
  const Construct& in = constructs.at(of.construct);
  PiecesSpec out{in.id, in.grid, {}};
  for (const uint32_t n : in.chunks.at(of.chunk).own) out.pieces.push_back(in.parts.at(n).piece);
  return out;
}

/// Makes the pieces again that are not what is built any more. `ids`: what they
/// were in a save.
void Simulation::World::putUp(const std::map<std::pair<uint32_t, Cell>, EntityId>* ids) {
  for (const uint32_t number : std::exchange(stale, {})) {
    Construct& in = constructs.at(number);
    Land& land = *lands[in.on];
    for (auto it = in.chunks.begin(); it != in.chunks.end();) {
      auto& [at, chunk] = *it;
      if (chunk.stale) {
        chunk.stale = false;
        if (chunk.pieces != entt::null) remove(id(std::exchange(chunk.pieces, entt::null)));
        if (!chunk.own.empty()) {
          ++work.piecesMade;
          const entt::entity e = chunk.pieces = create(land);
          registry.emplace<Pieces>(e, number, at);
          Structure walls{in.grid.pose, blocksOf(pieces(registry.get<Pieces>(e)), *parts)};
          if (LFPhysicsMesh* mesh = meshOf(walls.blocks)) {
            double place[3];
            float turn[4];
            put(place, walls.pose.at), put(turn, walls.pose.turn);
            registry.emplace<Solid>(e, lf_physics_add(land.physics, mesh, place, turn), mesh);
          }
          land.boxesChanged |= std::ranges::any_of(walls.blocks, &Structure::Block::stopsWater);
          registry.emplace<Structure>(e, std::move(walls));
          const auto known = ids ? ids->find({number, at}) : decltype(ids->find({number, at})){};
          enrol(e, ids && known != ids->end() ? known->second : EntityId{});
        }
      }
      it = chunk.own.empty() && chunk.near.empty() ? in.chunks.erase(it) : std::next(it);
    }
    if (in.parts.empty()) emptied[number] = in.next, constructs.erase(number);
  }
}

// MARK: Cables

std::optional<float> Simulation::World::volts(entt::entity e, int side) const {
  if (const Turbine* t = registry.try_get<Turbine>(e)) return t->spec.volts;
  if (const Lamp* l = registry.try_get<Lamp>(e)) return l->spec.volts;
  if (const Transformer* t = registry.try_get<Transformer>(e)) return side ? t->spec.high : t->spec.low;
  if (const Motor* m = registry.try_get<Motor>(e)) return m->spec.volts;
  if (const Generator* g = registry.try_get<Generator>(e)) return g->volts;
  if (const Battery* b = registry.try_get<Battery>(e)) return b->spec.volts;
  if (const Panel* p = registry.try_get<Panel>(e)) return p->spec.volts;
  return std::nullopt;
}

/// Of the line that somewhere is on, by anything on it that is made for some:
/// none when it is only poles.
std::optional<float> Simulation::World::lineVolts(entt::entity machine, int side) const {
  using End = std::pair<entt::entity, int>;
  std::map<End, std::vector<End>> near;
  for (const entt::entity e : cables) {
    const Cable& c = registry.get<Cable>(e);
    near[{c.a, c.aSide}].push_back({c.b, c.bSide}), near[{c.b, c.bSide}].push_back({c.a, c.aSide});
  }
  std::set<End> seen{{machine, side}};
  std::vector<End> next{{machine, side}};
  while (!next.empty()) {
    const End at = next.back();
    next.pop_back();
    if (const auto v = volts(at.first, at.second)) return v;
    for (const End& other : near[at])
      if (seen.insert(other).second) next.push_back(other);
  }
  return std::nullopt;
}

Outcome Simulation::World::tie(const Tie& how) {
  const entt::entity a = directory.find(how.a), b = directory.find(how.b);
  const auto good = [&](entt::entity e, int side) {
    return e != entt::null && registry.any_of<Turbine, Lamp, Pole, Transformer, Motor, Generator, Battery, Panel>(e) && side >= 0 && side <= (registry.any_of<Transformer, Battery>(e) ? 1 : 0);
  };
  if (a == b || !good(a, how.aSide) || !good(b, how.bSide)) return Outcome::NoSuchThing;
  if (registry.get<On>(a).on != registry.get<On>(b).on) return Outcome::TooFar;
  const auto same = std::ranges::find_if(cables, [&](entt::entity e) {
    const Cable& c = registry.get<Cable>(e);
    return (c.a == a && c.b == b && c.aSide == how.aSide && c.bSide == how.bSide) || (c.a == b && c.b == a && c.aSide == how.bSide && c.bSide == how.aSide);
  });
  if (!how.on) {
    if (same == cables.end()) return Outcome::NoSuchThing;
    remove(id(*same));
    return Outcome::Done;
  }
  if (same != cables.end()) return Outcome::Done;
  const auto end = [&](entt::entity e, int side) {
    const Machine& m = registry.get<Machine>(e);
    return size_t(side) < m.ends.size() ? m.ends[size_t(side)] : m.at;
  };
  const std::pair ends{end(a, how.aSide), end(b, how.bSide)};
  const double metres = length(ends.first - ends.second);
  if (metres > std::min(registry.get<Machine>(a).reach, registry.get<Machine>(b).reach)) return Outcome::CableTooLong;
  const auto v = lineVolts(a, how.aSide), w = lineVolts(b, how.bSide);
  if (v && w && *v != *w) return Outcome::WrongVolts;
  return cable(how.a, how.b, float(std::max(metres, 0.01)), how.aSide, how.bSide, &ends) ? Outcome::Done : Outcome::NoSuchThing;
}

// MARK: Gates and valves

Outcome Simulation::World::set(EntityId id, float open) {
  const entt::entity e = directory.find(id);
  if (e == entt::null || !std::isfinite(open)) return Outcome::NoSuchThing;
  const Plumbing* plumbing = registry.try_get<Plumbing>(e);
  const bool valve = plumbing && plumbing->spec.is == PlumbingSpec::Is::Valve;
  const bool well = plumbing && (plumbing->spec.is == PlumbingSpec::Is::Rig || plumbing->spec.is == PlumbingSpec::Is::Wellhead || plumbing->spec.is == PlumbingSpec::Is::Injector);
  if (!valve && !well && !registry.all_of<Gate>(e)) return Outcome::NoSuchThing;
  MachineState& s = registry.get<Machine>(e).state;
  open = std::clamp(open, 0.0f, 1.0f);
  if (s.set == open) return Outcome::Done;
  s.set = open;
  if (well) s.open = open;
  else if (valve) {
    s.open = open, on(e).pipesChanged = true;
    if (const auto in = constructs.find(registry.get<Machine>(e).part.construct); in != constructs.end()) ++in->second.version;
  }
  else if (std::ranges::find(moving, e) == moving.end()) moving.push_back(e);
  return Outcome::Done;
}

void Simulation::World::moveGates() {
  /// As heavy as it looks, and slow enough to watch, m/s.
  constexpr float kSpeed = 0.5f;
  /// The water is told of so much at once, m: each is an edit it has to work
  /// through.
  constexpr float kTold = 0.125f;
  std::erase_if(moving, [&](entt::entity e) {
    ++work.gates;
    const GateSpec& gate = registry.get<Gate>(e).spec;
    Machine& m = registry.get<Machine>(e);
    Land& in = on(e);
    const float far = std::max(length(gate.rise), 1e-3f), step = kSpeed * kTickSeconds / far, left = m.state.set - m.state.open;
    const bool there = std::abs(left) <= step;
    const Pose was = panelAt(gate, m.state.open);
    m.state.open = there ? m.state.set : m.state.open + std::copysign(step, left);
    const Pose now = panelAt(gate, m.state.open);
    double at[3];
    float turn[4];
    put(at, now.at), put(turn, now.turn);
    lf_physics_move(in.physics, registry.get<Solid>(e).body, at, turn);
    const Ground::Box a = round(was, {}, gate.half), b = round(now, {}, gate.half);
    const DVec3 slack{0.1, 0.1, 0.1};
    rouseIn(in, {DVec3{std::min(a.lo.x, b.lo.x), std::min(a.lo.y, b.lo.y), std::min(a.lo.z, b.lo.z)} - slack,
                 DVec3{std::max(a.hi.x, b.hi.x), std::max(a.hi.y, b.hi.y), std::max(a.hi.z, b.hi.z)} + slack});
    SolidBox& told = registry.get<SolidBox>(e);
    if (there || length(told.pose.at - now.at) >= kTold) told.pose = now, in.boxesChanged = true;
    next.machines.push_back({id(e), m.told = m.state});
    return there;
  });
}

// MARK: Pipes

/// The pipes of a construct: a node for every place where ports meet, and an
/// edge for every part that water goes through.
void Simulation::World::plumb(const Construct& in, const Land& land, Pipes& out) const {
  struct End {
    const Construct::Part* part;
    const PartDef::Port* port;
    size_t with;
  };
  std::vector<End> ends;
  std::map<uint32_t, size_t> first;  // of each part
  std::map<std::pair<Cell, Way>, size_t> faces;
  std::set<uint32_t> oils;  // none of the water's
  if (oily(in)) {
    const std::vector<Fluid> is = fluids(laid(in));
    size_t i = 0;
    for (const auto& [n, part] : in.parts)
      if (part.def->pipes() && is[i++] > Fluid::Water) oils.insert(n);
  }
  for (const auto& [n, part] : in.parts) {
    const auto inside = standpipe(*part.def);
    if ((std::holds_alternative<std::monostate>(part.def->plumbing) && !inside) || oils.contains(n)) continue;
    first[n] = ends.size();
    const Turned& turned = Turned::at(part.piece.rot);
    const bool one = std::holds_alternative<PartDef::Junction>(part.def->plumbing) || std::holds_alternative<PartDef::Tank>(part.def->plumbing) || inside;
    for (const PartDef::Port& port : part.def->ports) {
      if (port.kind != PartDef::Carries::Water || (part.def->oil == PartDef::Oil::Separator && port.id != PartDef::kWaterEnd)) continue;
      const size_t me = ends.size();
      ends.push_back({&part, &port, one ? first[n] : me});
      faces[{part.piece.cell + turned(port.cell), turned(port.dir)}] = me;
    }
  }
  if (ends.empty()) return;
  const auto root = [&](size_t i) {
    while (ends[i].with != i) i = ends[i].with = ends[ends[i].with].with;
    return i;
  };
  for (const auto& [face, i] : faces) {
    const auto other = faces.find({face.first + forge::step(face.second), opposite(face.second)});
    if (other != faces.end() && ends[i].part != ends[other->second].part && ends[i].port->fits(*ends[other->second].port)) ends[root(i)].with = root(other->second);
  }

  const auto cellAt = [&](const Cell& c) { return in.grid.out(in.grid.middle(c)); };
  const auto along = [&](const Construct::Part& p, Way w) {
    const Cell c = forge::step(Turned::at(p.piece.rot)(w));
    return in.grid.pose.turn.turn({float(c[0]), float(c[1]), float(c[2])});
  };
  const auto node = [&](uint32_t id, uint8_t kind, DVec3 at, Vec3 way, double bore) {
    LFCmsPipeNode& n = out.nodes.emplace_back();
    n = {};
    n.id = id, n.kind = kind, n.tank_area = 1, n.nozzle_diameter = bore;
    put(n.pos, Vec3(at)), put(n.nozzle_dir, way);
    return uint32_t(out.nodes.size() - 1);
  };
  std::map<size_t, uint32_t> known;
  const auto place = [&](size_t end) {
    const size_t r = root(end);
    if (const auto it = known.find(r); it != known.end()) return it->second;
    const End& e = ends[r];
    const DVec3 at = cellAt(e.part->piece.cell + Turned::at(e.part->piece.rot)(e.port->cell)) + DVec3(along(*e.part, e.port->dir) * (in.grid.cell / 2));
    return known[r] = node(0x1000'0000 | (in.id << 16) | uint32_t(r), 0, at, {0, 0, 1}, 0.18);
  };
  const auto edge = [&](uint32_t id, uint32_t u, uint32_t v, uint8_t kind, double length, double bore, double roughness, double loss) -> LFCmsPipeEdge& {
    LFCmsPipeEdge& e = out.edges.emplace_back();
    e = {};
    e.id = id, e.u = u, e.v = v, e.kind = kind, e.length = length, e.diameter = bore, e.roughness = roughness, e.minor_loss_k = loss;
    e.open_fraction = 1, e.share = 1;
    return e;
  };
  constexpr double kSmooth = 0.00015;
  constexpr uint32_t kStub = 0x8000'0000;
  const double cell = double(in.grid.cell);
  for (const auto& [n, at] : first) {
    const Construct::Part& part = in.parts.at(n);
    const size_t count = size_t(std::ranges::count(part.def->ports, PartDef::Carries::Water, &PartDef::Port::kind));
    if (count == 0) continue;
    const uint32_t id = pipeOf({in.id, n});
    const MachineState* state = part.machine == entt::null ? nullptr : &registry.get<Machine>(part.machine).state;
    const PlumbingSpec* spec = part.machine == entt::null ? nullptr : &registry.get<Plumbing>(part.machine).spec;
    if (const auto* p = std::get_if<PartDef::Pipe>(&part.def->plumbing); p && count > 1) {
      edge(id, place(at), place(at + 1), 0, double(p->length), double(p->diameter), double(p->roughness), 0.05);
    } else if (const auto* v = std::get_if<PartDef::Valve>(&part.def->plumbing); v && count > 1) {
      LFCmsPipeEdge& e = edge(id, place(at), place(at + 1), 1, cell, double(v->diameter), kSmooth, 0.3);
      e.open_fraction = state ? double(state->open) : 1, e.check_valve = spec ? spec->oneWay : v->checkValve;
    } else if (const auto* u = std::get_if<PartDef::Pump>(&part.def->plumbing); u && count > 1) {
      LFCmsPipeEdge& e = edge(id, place(at), place(at + 1), 2, cell * 3, double(u->diameter), kSmooth, 0.4);
      // It lifts by the square of its speed.
      const Motor* motor = part.machine == entt::null ? nullptr : registry.try_get<Motor>(part.machine);
      const double speed = motor ? motor->speed : 1;
      e.check_valve = 1, e.pump_enabled = (!state || state->on) && speed > 0.05;
      e.pump_max_head = double(spec ? spec->head : u->maxHeadMeters) * speed * speed;
      e.pump_max_flow = double(u->maxFlowM3s) * speed;
      if (motor && e.pump_max_head > 0) {
        // Lifting H (1 - (q / Q)^2) it does most at q = Q / sqrt(3), and that is
        // no more than its motor can: else one could drive a turbine that
        // drives it.
        constexpr double kEfficiency = 0.75, kMost = 2 / (3 * std::numbers::sqrt3);
        const double watts = double(motor->spec.watts) * speed * speed * speed * kEfficiency;
        e.pump_max_flow = std::min(e.pump_max_flow, watts / (kMost * 1000 * double(land.settings.gravity) * e.pump_max_head));
      }
    } else if (const auto* i = std::get_if<PartDef::Intake>(&part.def->plumbing)) {
      const uint32_t inner = place(at), mouth = node(id, 2, cellAt(part.piece.cell), {0, 0, -1}, double(i->diameter));
      edge(id | kStub, mouth, inner, 0, cell * 2, double(i->diameter), kSmooth, 0.5);
    } else if (const auto* o = std::get_if<PartDef::Outlet>(&part.def->plumbing)) {
      const Vec3 way = along(part, 4);
      const DVec3 tip = cellAt(part.piece.cell + Turned::at(part.piece.rot)(Cell{0, 0, 1})) + DVec3(way * (in.grid.cell / 2));
      const uint32_t inner = place(at), mouth = node(id, 3, tip, way, double(o->nozzleDiameter));
      edge(id | kStub, inner, mouth, 0, cell * 2, double(o->nozzleDiameter), kSmooth, 0.4);
    } else if (const auto pipe = standpipe(*part.def)) {
      LFCmsPipeNode& tank = out.nodes[place(at)];
      const DVec3 foot = cellAt(part.piece.cell);
      const double high = land.settings.planetRadius > 0 ? length(foot) - land.settings.planetRadius : foot.y;
      tank.id = id, tank.kind = 1;
      put(tank.pos, Vec3(foot));
      tank.tank_base_elev = high, tank.tank_top_elev = high + pipe->high;
      tank.tank_area = pipe->holds / pipe->high, tank.cap_quanta = uint64_t(std::llround(pipe->holds * 65536));
    } else if (const auto* t = std::get_if<PartDef::Tank>(&part.def->plumbing)) {
      LFCmsPipeNode& tank = out.nodes[place(at)];
      const DVec3 foot = cellAt(part.piece.cell);
      const double high = land.settings.planetRadius > 0 ? length(foot) - land.settings.planetRadius : foot.y;
      tank.id = id, tank.kind = 1;
      put(tank.pos, Vec3(foot));
      tank.tank_base_elev = high + double(t->baseHeight), tank.tank_top_elev = high + double(t->topHeight);
      tank.tank_area = double(t->capacityM3) / std::max(0.1, double(t->topHeight - t->baseHeight));
      tank.cap_quanta = uint64_t(std::llround(double(t->capacityM3) * 65536));
    }
  }
}

}  // namespace forge
