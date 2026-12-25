#include "builder.hpp"

#include <algorithm>
#include <cmath>

#include "engine.hpp"

namespace forge {

namespace {
using Mode = Builder::Tool::Mode;
constexpr Vec3 kGood{0.25f, 0.88f, 0.52f}, kBad{0.95f, 0.25f, 0.22f}, kPipe{0.22f, 0.85f, 0.95f}, kUse{0.98f, 0.78f, 0.2f};
constexpr size_t kMostSteps = 200;
/// Open ports are marked so far round where one points, m.
constexpr double kMarks = 16;

/// Nothing but walls, which are dragged out in rows.
bool rows(const PartDef& def) {
  return !def.solids.empty() && def.ports.empty() && def.terminals.empty() && !def.panel && !def.turbine && !def.load && !def.transformer && !def.pole;
}

void outline(const Grid& grid, const CellBox& box, Vec3 color, std::vector<View::Ghost::Line>& into) {
  const auto [middle, half] = metres(grid, box);
  const auto corner = [&](int i) {
    return grid.out(middle + Vec3{i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z} * 1.01f);
  };
  for (int i = 0; i < 8; ++i)
    for (const int bit : {1, 2, 4})
      if (!(i & bit)) into.push_back({corner(i), corner(i | bit), color});
}

const char* why(Outcome o) {
  switch (o) {
    case Outcome::TooFar: return "That is too far off.";
    case Outcome::NoRoom: return "Something is built there.";
    case Outcome::InTheWay: return "Somebody stands there.";
    case Outcome::WrongVolts: return "Those are made for different voltages: a transformer goes between them.";
    case Outcome::CableTooLong: return "No cable is that long: put a pole between.";
    case Outcome::NoPower: return "It has no power.";
    default: return "That cannot be done.";
  }
}
}  // namespace

void Builder::set(Tool tool) {
  tool.step = std::clamp(tool.step, 1, 8), tool.rot = uint8_t(tool.rot % Turned::kWays);
  Tool other = tool;
  other.port = tool_.port;
  if (drag_ && other == tool_ && tool.port != tool_.port) {
    // From lying to standing, one way and then the other.
    drag_->across = drag_->across / 2 == 1 ? 4 : drag_->across / 2 == 2 ? 0 : 2;
  } else {
    drag_.reset(), from_.reset(), lift_.reset();
    if (!tool.active || tool.mode != Mode::Route) start_.reset();
  }
  tool_ = std::move(tool), touch_ = {};
  changed();
}

void Builder::reset() {
  drag_.reset(), from_.reset(), over_.reset(), lift_.reset(), start_.reset(), hit_.reset(), placed_.reset(), pipe_.reset();
  undo_.clear(), redo_.clear(), named_.clear(), marks_.clear();
  ghost_ = {}, busy_ = false;
  changed();
}

// MARK: The pointer

void Builder::hover(float x, float y) {
  if (x != x_ || y != y_) x_ = x, y_ = y, stale_ = true;
}

void Builder::down(float x, float y) {
  hover(x, y);
  drag_.reset(), lift_.reset();
  if (!tool_.active || !engine_.shown()) return;
  stale_ = true, refresh();
  click();
}

void Builder::move(float x, float y) {
  hover(x, y);
  if (!lift_) return;
  const auto now = height();
  if (!now) return;
  const float open = std::clamp(std::round((lift_->open + float((*now - lift_->height) / lift_->travel)) * 20) / 20, 0.0f, 1.0f);
  if (std::exchange(lift_->asked, open) != open) engine_.act(Set{lift_->gate, open}, {});
}

void Builder::up(float x, float y, float moved) {
  hover(x, y);
  // One that was not drawn along opens, or shuts.
  if (const auto lift = std::exchange(lift_, {}); lift && moved < 4) engine_.act(Set{lift->gate, lift->open > 0 ? 0.0f : 1.0f}, {});
  if (!drag_) return;
  stale_ = true, refresh();
  const auto drag = std::exchange(drag_, {});
  if (!drag->row.put.empty()) build(drag->row, drag->on);
}

Pointing Builder::pointing() const {
  const Camera& c = engine_.camera();
  return {c.eye(), c.ray(x_, y_, engine_.aspect()), c.on, 250};
}

// MARK: What it would do

void Builder::frame() {
  if (!tool_.active || !engine_.shown() || !engine_.shown()->parts()) return;
  const Camera& c = engine_.camera();
  if (c.eye() != seen_.eye() || !(c.turn == seen_.turn) || c.on != seen_.on) stale_ = true;
  if (stale_) refresh();
}

void Builder::refresh() {
  stale_ = false, seen_ = engine_.camera();
  ghost_ = {}, ghost_.on = seen_.on, fits_ = false;
  hit_.reset(), placed_.reset(), pipe_.reset(), over_.reset(), touch_ = {};
  const Shown& world = *engine_.shown();
  if (!world.parts()) return;
  switch (tool_.mode) {
    case Mode::Place: place(); break;
    case Mode::Route: route(); break;
    case Mode::Cable: cable(); break;
    case Mode::Remove:
    case Mode::Operate: {
      const Pointing at = pointing();
      hit_ = partAt(world, at.from, at.ray * float(at.reach), at.on);
      if (!hit_ || (tool_.mode == Mode::Operate && !engine_.usable(*hit_))) {
        hit_.reset();
        break;
      }
      fits_ = true;
      if (const auto spot = tool_.mode == Mode::Operate ? screenAt(world, at.from, at.ray * (hit_->far + 1), at.on) : std::nullopt; spot && spot->machine == world.part(hit_->part))
        touch_ = {.screen = spot->machine, .x = spot->x, .y = spot->y};
      for (const PiecesSpec& all : world.built(at.from, at.from + DVec3(at.ray * hit_->far), 1, at.on))
        if (all.construct == hit_->part.construct)
          for (const Piece& p : all.pieces)
            if (p.part == hit_->part.part) outline(all.grid, p.on(world.parts()->find(p.kind)->bounds), tool_.mode == Mode::Remove ? kBad : kUse, ghost_.lines);
      break;
    }
  }
  if (tool_.mode == Mode::Place || tool_.mode == Mode::Route) marks();
}

void Builder::place() {
  const Shown& world = *engine_.shown();
  if (drag_) {
    drag_->row = row(world, drag_->first, alongRow(drag_->first, pointing(), drag_->across), drag_->on);
    ghost_.grid = drag_->first.grid, ghost_.pieces = drag_->row.put, ghost_.color = kGood;
    fits_ = !ghost_.pieces.empty();
    return;
  }
  placed_ = snap(world, pointing(), {tool_.kind, tool_.rot, tool_.port, tool_.step, tool_.material});
  if (!placed_) return;
  const Build& b = placed_->build;
  fits_ = placed_->fits;
  ghost_.grid = placed_->grid, ghost_.color = fits_ ? kGood : kBad;
  ghost_.pieces = {{0, b.kind, b.cell, b.rot, b.material}};
  outline(ghost_.grid, ghost_.pieces[0].on(world.parts()->find(b.kind)->bounds), ghost_.color, ghost_.lines);
}

void Builder::route() {
  const Shown& world = *engine_.shown();
  const Pointing at = pointing();
  auto end = pipeEnd(world, at);
  if (!start_) {
    // Where it would begin.
    if (end) outline(end->grid, {end->cell, end->cell}, kPipe, ghost_.lines);
    fits_ = end.has_value();
    return;
  }
  ghost_.grid = start_->grid, ghost_.color = kPipe;
  outline(start_->grid, {start_->cell, start_->cell}, kPipe, ghost_.lines);
  if (at.on != start_->on) return;
  if (!end || !end->way) {
    // As high as it began.
    const DVec3 from = start_->grid.out(start_->grid.middle(start_->cell));
    const Vec3 up = start_->grid.pose.turn.turn({0, 1, 0});
    const double down = dot(at.ray, up), far = dot(from - at.from, DVec3(up)) / down;
    end = *start_, end->way.reset(), end->away.clear(), end->put.clear();
    if (std::abs(down) > 1e-4 && far > 0.1 && far < 120) end->cell = start_->grid.cellAt(at.from + DVec3(at.ray) * far), end->cell[1] = start_->cell[1];
  }
  pipe_ = layPipe(world, *start_, *end);
  fits_ = pipe_.has_value();
  if (pipe_) ghost_.pieces = pipe_->put, ghost_.grid.pose = pipe_->pose;
}

std::optional<Builder::Terminal> Builder::terminal(const PartSpot& hit) const {
  const Shown& world = *engine_.shown();
  const PartDef* def = world.parts()->find(hit.kind);
  const EntityId machine = world.part(hit.part);
  if (!def || def->terminals.empty() || !machine) return std::nullopt;
  const Pointing at = pointing();
  const DVec3 point = at.from + DVec3(at.ray * hit.far);
  std::optional<Terminal> best;
  for (const PiecesSpec& all : world.built(at.from, point, 1, at.on))
    for (const Piece& p : all.pieces)
      if (PartRef{all.construct, p.part} == hit.part)
        for (size_t side = 0; side < def->terminals.size(); ++side) {
          const auto& wires = def->terminals[side];
          if (wires.empty()) continue;
          const DVec3 end = all.grid.point(p, *def, wires[wires.size() / 2]);
          if (!best || length(end - point) < length(best->at - point)) best = {machine, int(side), end};
        }
  return best;
}

bool Builder::tied(const Terminal& a, const Terminal& b) const {
  const Shown& world = *engine_.shown();
  return std::ranges::any_of(world.everything(), [&](EntityId id) {
    const auto thing = world.thing(id);
    const auto* c = thing ? std::get_if<CableSpec>(&*thing) : nullptr;
    return c && ((c->a == a.machine && c->b == b.machine && c->aSide == a.side && c->bSide == b.side) ||
                 (c->a == b.machine && c->b == a.machine && c->aSide == b.side && c->bSide == a.side));
  });
}

void Builder::cable() {
  const Pointing at = pointing();
  hit_ = partAt(*engine_.shown(), at.from, at.ray * float(at.reach), at.on);
  if (hit_) over_ = terminal(*hit_);
  if (!over_) hit_.reset();
  const Vec3 up = engine_.upAt(at.from, at.on);
  const auto cross = [&](const Terminal& t) {
    for (const Vec3 way : {Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{0, 0, 1}}) ghost_.lines.push_back({t.at - DVec3(way * 0.15f), t.at + DVec3(way * 0.15f), kUse});
  };
  if (from_) cross(*from_);
  if (!over_) return;
  cross(*over_), fits_ = true;
  if (!from_ || from_->machine == over_->machine) return;
  const Vec3 color = tied(*from_, *over_) ? kBad : kGood;
  const DVec3 a = from_->at, b = over_->at, sag = DVec3(up) * (length(b - a) * 0.08);
  constexpr int kPieces = 16;
  const auto hangs = [&](double t) { return a + (b - a) * t - sag * (t * (1 - t)); };
  for (int i = 0; i < kPieces; ++i) ghost_.lines.push_back({hangs(double(i) / kPieces), hangs(double(i + 1) / kPieces), color});
}

/// Crosses on the open ports, to see where a part snaps to.
void Builder::marks() {
  const Pointing at = pointing();
  const auto ground = engine_.shown()->groundAlong(at.from, at.ray, at.on);
  const DVec3 middle = at.from + DVec3(at.ray) * (ground ? std::min(length(*ground - at.from), 40.0) : 12.0);
  if (std::exchange(marksStale_, false) || length(middle - marked_) > kMarks / 4) {
    marked_ = middle, marks_.clear();
    for (const OpenPort& p : openPorts(*engine_.shown(), middle, kMarks, at.on)) {
      const Vec3 u = normalized(cross(p.way, std::abs(p.way.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0})) * 0.07f, v = cross(p.way, u);
      marks_.push_back({p.at - DVec3(u), p.at + DVec3(u), kPipe}), marks_.push_back({p.at - DVec3(v), p.at + DVec3(v), kPipe});
    }
  }
  ghost_.lines.insert(ghost_.lines.end(), marks_.begin(), marks_.end());
}

// MARK: What it does

void Builder::click() {
  switch (tool_.mode) {
    case Mode::Place:
      if (!placed_ || !placed_->fits) return;
      if (const PartDef* def = engine_.shown()->parts()->find(tool_.kind); def && rows(*def)) {
        drag_ = Drag{*placed_, seen_.on, placed_->side, {}};
        stale_ = true;
        return;
      }
      build({placed_->build.construct, placed_->grid.pose, {}, ghost_.pieces}, seen_.on);
      return;
    case Mode::Route:
      if (start_) {
        if (!pipe_) return;
        build(*pipe_, start_->on);
        start_.reset();
      } else {
        start_ = pipeEnd(*engine_.shown(), pointing());
      }
      stale_ = true;
      return;
    case Mode::Remove:
      if (hit_) build({hit_->part.construct, {}, {hit_->part.part}, {}}, seen_.on);
      return;
    case Mode::Operate: {
      if (!hit_) return;
      const Shown& world = *engine_.shown();
      const EntityId machine = world.part(hit_->part);
      const auto thing = world.thing(machine);
      if (const auto* gate = thing ? std::get_if<GateSpec>(&*thing) : nullptr) {
        const Pointing at = pointing();
        lift_ = Lift{machine, at.from + DVec3(at.ray * hit_->far), normalized(gate->rise), double(length(gate->rise)), 0, world.machine(machine)->set, 0};
        lift_->asked = lift_->open;
        if (const auto h = height()) lift_->height = *h;
        return;
      }
      const Pointing at = pointing();
      engine_.work(*hit_, at.from, at.ray);
      return;
    }
    case Mode::Cable: {
      stale_ = true;
      if (!over_ || !from_ || over_->machine == from_->machine) {
        from_ = over_ == from_ ? std::nullopt : over_;
        return;
      }
      const Tie tie{from_->machine, over_->machine, from_->side, over_->side, !tied(*from_, *over_)};
      engine_.act(tie, [this, tie, to = *over_](Outcome o, PartRef) {
        if (o != Outcome::Done) return engine_.say(why(o));
        undo_.push_back({.tie = tie}), redo_.clear();
        // On to the next pole.
        from_ = tie.on ? std::optional(to) : std::nullopt, changed();
      });
      return;
    }
  }
}

/// How far up its axis a gate is pointed at, from where it was first touched, m.
std::optional<double> Builder::height() const {
  const Pointing at = pointing();
  const DVec3 up(lift_->up), ray(at.ray), off = lift_->at - at.from;
  const double along = dot(ray, up), across = 1 - along * along;
  if (across < 1e-3) return std::nullopt;  // looking down it
  return (dot(off, ray) * along - dot(off, up)) / across;
}

std::vector<Piece> Builder::piecesOf(uint32_t construct, const std::vector<uint32_t>& parts) const {
  const Shown& world = *engine_.shown();
  std::vector<Piece> out;
  for (const EntityId id : world.everything())
    if (const auto thing = world.thing(id))
      if (const auto* p = std::get_if<PiecesSpec>(&*thing); p && p->construct == construct)
        for (const Piece& piece : p->pieces)
          if (std::ranges::find(parts, piece.part) != parts.end()) out.push_back(piece);
  return out;
}

Builder::Token Builder::tokenOf(PartRef part) {
  for (const auto& [token, is] : named_)
    if (is == part) return token;
  named_[++last_] = part;
  return last_;
}

void Builder::build(Assemble how, WorldId on) {
  if (busy_) return;
  Step back{how.construct, how.pose, on, {}, {}};
  for (Piece& p : piecesOf(how.construct, how.away)) back.gone.push_back({tokenOf({how.construct, p.part}), std::move(p)});
  // In case nothing is left of it when this is taken back.
  if (how.construct)
    for (const EntityId id : engine_.shown()->everything())
      if (const auto thing = engine_.shown()->thing(id))
        if (const auto* p = std::get_if<PiecesSpec>(&*thing); p && p->construct == how.construct) back.pose = p->grid.pose;
  const uint32_t many = uint32_t(how.put.size());
  busy_ = true;
  engine_.act(std::move(how), [this, back = std::move(back), many](Outcome o, PartRef first) mutable {
    busy_ = false, changed();
    if (o != Outcome::Done) return engine_.say(why(o));
    if (many) back.construct = first.construct;
    for (const auto& [token, piece] : back.gone) named_.erase(token);
    for (uint32_t i = 0; i < many; ++i) back.here.push_back(tokenOf({first.construct, first.part + i}));
    undo_.push_back(std::move(back)), redo_.clear();
    if (undo_.size() > kMostSteps) undo_.erase(undo_.begin());
  }, on);
}

void Builder::goBack(std::vector<Step>& from, std::vector<Step>& to) {
  if (busy_ || from.empty() || !engine_.shown()) return;
  Step step = std::move(from.back());
  from.pop_back();
  if (step.tie) {
    Tie back = *step.tie;
    back.on = !back.on;
    return engine_.act(back, [this, back, &to](Outcome o, PartRef) {
      changed();
      if (o != Outcome::Done) return engine_.say("That cable cannot be brought back or taken away any more.");
      to.push_back({.tie = back});
    });
  }
  const Shown& world = *engine_.shown();
  Assemble how{0, step.pose, {}, {}};
  for (const EntityId id : world.everything())
    if (const auto thing = world.thing(id))
      if (const auto* p = std::get_if<PiecesSpec>(&*thing); p && p->construct == step.construct) how.construct = step.construct;
  Step back{step.construct, step.pose, step.on, {}, {}};
  for (const Token token : step.here) {
    const auto is = named_.find(token);
    if (is == named_.end()) return engine_.say("What was built there is no more.");
    how.away.push_back(is->second.part);
    for (Piece& p : piecesOf(step.construct, {is->second.part})) back.gone.push_back({token, std::move(p)});
  }
  for (const auto& [token, piece] : step.gone) how.put.push_back(piece);
  busy_ = true;
  engine_.act(std::move(how), [this, step = std::move(step), back = std::move(back), &to](Outcome o, PartRef first) mutable {
    busy_ = false, changed();
    if (o != Outcome::Done) return engine_.say(o == Outcome::NoRoom || o == Outcome::NoSuchThing ? "Something else was built or taken away there since." : why(o));
    for (const Token token : step.here) named_.erase(token);
    uint32_t next = first.part;
    for (const auto& [token, piece] : step.gone) named_[token] = {first.construct, next++}, back.here.push_back(token);
    if (!step.gone.empty() && first.construct != step.construct) {
      // It was begun anew.
      back.construct = first.construct;
      for (auto* steps : {&undo_, &redo_})
        for (Step& s : *steps)
          if (s.construct == step.construct) s.construct = first.construct;
    }
    to.push_back(std::move(back));
  }, back.on);
}

}  // namespace forge
