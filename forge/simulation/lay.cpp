#include "forge/lay.hpp"

#include <cmath>
#include <map>
#include <queue>
#include <tuple>
#include <unordered_map>

#include "site.hpp"

namespace forge {

namespace {
constexpr const char* kStraight = "pipe.straight.1";
/// Ports are caught from so far, m, by who names a place.
constexpr double kNamed = 0.33;
/// The way is looked for so far round both ends, cells, and so long.
constexpr int kRound = 24, kFarthest = 400;
constexpr int kMostLooked = 60'000;
/// What a bend costs, and to go through the ground, in cells.
constexpr float kBend = 0.35f, kBuried = 3;

int far(const Cell& a, const Cell& b) { return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]); }
Cell times(const Cell& c, int n) { return {c[0] * n, c[1] * n, c[2] * n}; }

/// The first way of turning that puts `a` there, and `b` there.
std::optional<uint8_t> turned(Way a, Way toA, std::optional<Way> b = {}, Way toB = 0) {
  for (int r = 0; r < Turned::kWays; ++r)
    if (Turned::at(r)(a) == toA && (!b || Turned::at(r)(*b) == toB)) return uint8_t(r);
  return std::nullopt;
}
constexpr Way kPlusX = 0, kPlusZ = 4, kMinusZ = 5;

void straight(Cell from, Way way, int cells, std::vector<Piece>& out) {
  const uint8_t rot = *turned(kPlusZ, way);
  while (cells > 0) {
    const int n = cells >= 4 ? 4 : cells >= 2 ? 2 : 1;
    out.push_back({0, "pipe.straight." + std::to_string(n), from, rot, 0});
    from = from + times(step(way), n), cells -= n;
  }
}

/// `cells` in turn, come into by `in` and left by `out`.
std::vector<Piece> pipeOf(const std::vector<Cell>& cells, Way in, Way out) {
  std::vector<Piece> all;
  const auto wayOf = [&](size_t i) {
    for (Way w = 0; w < 6; ++w)
      if (cells[i] + step(w) == cells[i + 1]) return w;
    return in;
  };
  size_t run = 0;
  for (size_t i = 0; i < cells.size(); ++i) {
    const Way next = i + 1 < cells.size() ? wayOf(i) : out;
    if (next != in) {
      straight(cells[run], in, int(i - run), all);
      all.push_back({0, "pipe.elbow90", cells[i], *turned(kMinusZ, opposite(in), kPlusX, next), 0});
      run = i + 1;
    }
    in = next;
  }
  if (run < cells.size()) straight(cells[run], in, int(cells.size() - run), all);
  return all;
}

/// What stands where a pipe is joined by its side at one of its cells: a tee,
/// or a cross where there was a tee, and what is left of it.
bool tap(PipeEnd& end, const Piece& pipe, const PartDef& def, Cell cell, Way way) {
  const Turned& is = Turned::at(pipe.rot);
  const Way along = is(kPlusZ);
  if (way / 2 == along / 2) return false;
  if (const auto* p = std::get_if<PartDef::Pipe>(&def.plumbing); p && def.ports.size() == 2 && pipe.kind.starts_with("pipe.straight.")) {
    const int cells = def.bounds.hi[2] + 1, before = far(pipe.cell, cell);
    straight(pipe.cell, along, before, end.put);
    end.put.push_back({0, "pipe.tee", cell, *turned(kPlusZ, along, kPlusX, way), 0});
    straight(cell + step(along), along, cells - 1 - before, end.put);
  } else if (pipe.kind == "pipe.tee" && way == opposite(is(kPlusX))) {
    end.put.push_back({0, "pipe.cross", cell, *turned(kPlusZ, along, kPlusX, way), 0});
  } else {
    return false;
  }
  end.away = {pipe.part}, end.way = way;
  return true;
}
}  // namespace

std::optional<PipeEnd> pipeEnd(const Shown& world, const Pointing& at) {
  const auto p = snap(world, at, {kStraight});
  if (!p) return std::nullopt;
  PipeEnd end{p->build.construct, p->grid, at.on, p->build.cell};
  if (p->by == Placing::By::Port) {
    end.way = opposite(Turned::at(p->build.rot)(world.parts()->find(kStraight)->ports[0].dir));
  } else if (p->by == Placing::By::Part) {
    const DVec3 near = end.grid.out(end.grid.middle(end.cell));
    const Site site(world, *world.parts(), near, near, 1, at.on);
    for (const Built& b : site.built)
      for (Way w = 0; w < 6 && b.construct == p->to.construct && b.piece->part == p->to.part; ++w) {
        const Cell cell = end.cell - step(w);
        if (b.bounds.touches({cell, cell}) && tap(end, *b.piece, *b.def, cell, w)) return end;
      }
  }
  return end;
}

std::optional<PipeEnd> pipeEnd(const Shown& world, DVec3 at, WorldId on) {
  if (!world.parts() || on >= world.worlds()) return std::nullopt;
  const Site site(world, *world.parts(), at, at, kJoins, on);
  const PartDef* pipe = world.parts()->find(kStraight);
  if (!pipe || pipe->ports.empty()) return std::nullopt;
  std::optional<PipeEnd> best;
  double nearest = kNamed;
  for (const Built& b : site.built)
    for (const PartDef::Port& port : b.def->ports) {
      const Turned& is = Turned::at(b.piece->rot);
      const Way way = is(port.dir);
      const Cell cell = b.piece->cell + is(port.cell), next = cell + step(way);
      const double off = length(b.grid->out((b.grid->middle(cell) + b.grid->middle(next)) * 0.5f) - at);
      if (off >= nearest || !port.fits(pipe->ports[0]) || site.taken(b.construct, port, next, way)) continue;
      nearest = off, best = {b.construct, *b.grid, on, next, way, {}, {}};
    }
  if (best) return best;
  const Built* joined = site.joins(at);
  PipeEnd end{joined ? joined->construct : 0, joined ? *joined->grid : begun(at, world.settings(on)), on};
  end.cell = end.grid.cellAt(at);
  return end;
}

std::vector<OpenPort> openPorts(const Shown& world, DVec3 at, double within, WorldId on) {
  if (!world.parts() || on >= world.worlds()) return {};
  const Site site(world, *world.parts(), at, at, within, on);
  // By whose they are, the cell they are in, and the way they look.
  struct End {
    const Built* of;
    const PartDef::Port* port;
  };
  std::map<std::tuple<uint32_t, Cell, Way>, End> ends;
  for (const Built& b : site.built) {
    const Turned& is = Turned::at(b.piece->rot);
    for (const PartDef::Port& port : b.def->ports) ends[{b.construct, b.piece->cell + is(port.cell), is(port.dir)}] = {&b, &port};
  }
  std::vector<OpenPort> out;
  for (const auto& [where, end] : ends) {
    const auto& [construct, cell, way] = where;
    const Grid& grid = *end.of->grid;
    const Cell next = cell + step(way), ahead = step(way);
    const DVec3 face = grid.out((grid.middle(cell) + grid.middle(next)) * 0.5f);
    if (length(face - at) > within) continue;
    if (const auto other = ends.find({construct, next, opposite(way)}); other != ends.end() && other->second.port->fits(*end.port)) continue;
    out.push_back({face, grid.pose.turn.turn({float(ahead[0]), float(ahead[1]), float(ahead[2])})});
  }
  return out;
}

std::optional<Assemble> layPipe(const Shown& world, const PipeEnd& a, const PipeEnd& b) {
  if (!world.parts() || a.on != b.on) return std::nullopt;
  PipeEnd from = a, to = b;
  // One in the open goes by the other's grid.
  const auto onto = [](PipeEnd& end, const PipeEnd& other) {
    end.cell = other.grid.cellAt(end.grid.out(end.grid.middle(end.cell)));
    end.construct = other.construct, end.grid = other.grid;
  };
  if (from.construct != to.construct || !from.construct) {
    if (!to.way && (from.construct || !to.construct)) onto(to, from);
    else if (!from.way) onto(from, to);
    else return std::nullopt;
  }
  if (far(from.cell, to.cell) > kFarthest || (!from.away.empty() && from.away == to.away)) return std::nullopt;

  const Grid& grid = from.grid;
  const PartDef& pipe = *world.parts()->find(kStraight);
  const Site site(world, *world.parts(), grid.out(grid.middle(from.cell)), grid.out(grid.middle(to.cell)), (kRound + 2) * double(grid.cell), from.on);
  CellBox bounds{from.cell, from.cell};
  for (size_t k = 0; k < 3; ++k)
    bounds.lo[k] = std::min(from.cell[k], to.cell[k]) - kRound, bounds.hi[k] = std::max(from.cell[k], to.cell[k]) + kRound;
  const uint64_t wide = uint64_t(bounds.hi[0] - bounds.lo[0] + 1), high = uint64_t(bounds.hi[1] - bounds.lo[1] + 1);
  const auto nameOf = [&](const Cell& c) {
    return (uint64_t(c[2] - bounds.lo[2]) * high + uint64_t(c[1] - bounds.lo[1])) * wide + uint64_t(c[0] - bounds.lo[0]);
  };
  // What it costs to go there: nothing goes where something stands.
  std::unordered_map<uint64_t, float> costs;
  const auto cost = [&](const Cell& c) {
    const auto [it, fresh] = costs.try_emplace(nameOf(c), 0.0f);
    if (fresh) {
      const Piece one{0, kStraight, c, 0, 0};
      if (!site.fits(from.construct, one, pipe)) it->second = -1;
      else it->second = world.inGround(grid.out(grid.middle(c)), from.on) ? 1 + kBuried : 1;
    }
    return it->second;
  };
  if (cost(from.cell) < 0 || cost(to.cell) < 0) return std::nullopt;

  // By the cell and the way it was come into; 6 is none yet.
  struct Seen {
    float cost;
    uint64_t before;
    Cell cell;
  };
  struct Next {
    float whole, cost;
    uint64_t name;
    bool operator<(const Next& o) const { return whole != o.whole ? whole > o.whole : name > o.name; }
  };
  std::unordered_map<uint64_t, Seen> seen;
  std::priority_queue<Next> open;
  const auto key = [&](const Cell& c, Way way) { return nameOf(c) * 7 + way; };
  const uint64_t first = key(from.cell, from.way.value_or(6));
  seen[first] = {0, first, from.cell};
  open.push({float(far(from.cell, to.cell)), 0, first});
  std::optional<uint64_t> found;
  for (int looked = 0; !open.empty() && looked < kMostLooked; ++looked) {
    const Next now = open.top();
    open.pop();
    const Seen at = seen.at(now.name);
    if (now.cost > at.cost) continue;
    const Way in = Way(now.name % 7);
    // In one cell it can turn aside, and not back.
    if (at.cell == to.cell && !(to.way && in == *to.way)) {
      found = now.name;
      break;
    }
    for (Way w = 0; w < 6; ++w) {
      const Cell cell = at.cell + step(w);
      if ((in < 6 && w == opposite(in)) || !bounds.touches({cell, cell})) continue;
      const float more = cost(cell);
      if (more < 0) continue;
      // The last bend, into what it is joined to, counts as well.
      const bool bent = in < 6 && w != in;
      const float whole = at.cost + more + (bent ? kBend : 0) + (cell == to.cell && to.way && w != opposite(*to.way) ? kBend : 0);
      const auto [it, fresh] = seen.try_emplace(key(cell, w), Seen{whole, now.name, cell});
      if (!fresh && it->second.cost <= whole) continue;
      it->second = {whole, now.name, cell};
      open.push({whole + float(far(cell, to.cell)), whole, it->first});
    }
  }
  if (!found) return std::nullopt;
  std::vector<Cell> cells;
  for (uint64_t at = *found;; at = seen.at(at).before) {
    cells.push_back(seen.at(at).cell);
    if (at == first) break;
  }
  std::ranges::reverse(cells);

  Way out = to.way ? opposite(*to.way) : Way(*found % 7), in = from.way.value_or(6);
  if (in == 6) {
    // It begins the way it goes.
    in = out == 6 ? kPlusZ : out;
    for (Way w = 0; w < 6 && cells.size() > 1; ++w)
      if (cells[0] + step(w) == cells[1]) in = w;
  }
  if (out == 6) out = in;
  Assemble all{from.construct, grid.pose, from.away, pipeOf(cells, in, out)};
  all.away.insert(all.away.end(), to.away.begin(), to.away.end());
  for (const PipeEnd* end : {&from, &to}) all.put.insert(all.put.end(), end->put.begin(), end->put.end());
  if (all.put.size() > kMostAtOnce) return std::nullopt;
  return all;
}

Cell alongRow(const Placing& first, const Pointing& at, Way across) {
  const DVec3 began = first.grid.inside(first.at), from = first.grid.inside(at.from), way = first.grid.inside(at.from + DVec3(normalized(at.ray))) - from;
  const double m[3] = {began.x, began.y, began.z}, o[3] = {from.x, from.y, from.z}, d[3] = {way.x, way.y, way.z};
  const size_t axis = across / 2;
  Cell out = first.build.cell;
  const double t = (m[axis] - o[axis]) / d[axis];
  if (std::abs(d[axis]) < 1e-4 || !(t > 0.05) || t > at.reach) return out;
  for (size_t k = 0; k < 3; ++k)
    if (k != axis) out[k] += int(std::lround((o[k] + d[k] * t - m[k]) / double(first.grid.cell)));
  return out;
}

Assemble row(const Shown& world, const Placing& first, const Cell& to, WorldId on) {
  Assemble out{first.build.construct, first.build.pose, {}, {}};
  const PartDef* def = world.parts() ? world.parts()->find(first.build.kind) : nullptr;
  if (!def) return out;
  const Piece one{0, first.build.kind, first.build.cell, first.build.rot, first.build.material};
  const CellBox own = one.on(def->bounds);
  Cell wide{}, times{};
  for (size_t k = 0; k < 3; ++k) {
    wide[k] = own.hi[k] - own.lo[k] + 1;
    times[k] = std::clamp(int(std::lround(double(to[k] - one.cell[k]) / wide[k])), 1 - int(kMostAtOnce), int(kMostAtOnce) - 1);
  }
  const auto many = [&] { return size_t(std::abs(times[0]) + 1) * size_t(std::abs(times[1]) + 1) * size_t(std::abs(times[2]) + 1); };
  while (many() > kMostAtOnce) {
    int& most = *std::ranges::max_element(times, {}, [](int n) { return std::abs(n); });
    most -= most > 0 ? 1 : -1;
  }
  const Cell last{one.cell[0] + times[0] * wide[0], one.cell[1] + times[1] * wide[1], one.cell[2] + times[2] * wide[2]};
  const DVec3 a = first.grid.out(metres(first.grid, own).first), b = first.grid.out(metres(first.grid, Piece{0, "", last, one.rot, 0}.on(def->bounds)).first);
  const auto [middle, half] = metres(first.grid, own);
  const Site site(world, *world.parts(), a, b, length(b - a) / 2 + double(length(half)) + 1, on);
  for (int y = 0; y <= std::abs(times[1]); ++y)
    for (int z = 0; z <= std::abs(times[2]); ++z)
      for (int x = 0; x <= std::abs(times[0]); ++x) {
        Piece p = one;
        const Cell n{x, y, z};
        for (size_t k = 0; k < 3; ++k) p.cell[k] += (times[k] < 0 ? -n[k] : n[k]) * wide[k];
        if (!out.construct || site.fits(out.construct, p, *def)) out.put.push_back(std::move(p));
      }
  return out;
}

}  // namespace forge
