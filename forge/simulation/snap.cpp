#include "forge/snap.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "site.hpp"

namespace forge {

namespace {
/// Ports catch a part so far along the ray, m.
constexpr double kPorts = 120;
/// But not behind what is pointed at by more than this.
constexpr double kBehind = 0.5;

/// How far from the ray a port still does: farther when it is farther away,
/// as it looks the same then.
double catches(double cell, double far) { return std::max(cell * 1.15, far * 0.025); }

/// The ray in the grid's space, in cells.
struct Line {
  DVec3 from, way;
  Line(const Grid& grid, DVec3 origin, Vec3 ray) : from(grid.inside(origin) * (1.0 / double(grid.cell))), way((grid.inside(origin + DVec3(ray)) - grid.inside(origin)) * (1.0 / double(grid.cell))) {}

  /// How far along the way it goes into the box, and by which side.
  std::optional<std::pair<double, Way>> into(const CellBox& box) const {
    const double o[3] = {from.x, from.y, from.z}, d[3] = {way.x, way.y, way.z};
    double in = -std::numeric_limits<double>::infinity(), out = -in;
    Way side = 0;
    for (size_t a = 0; a < 3; ++a) {
      const double lo = box.lo[a], hi = box.hi[a] + 1;
      if (std::abs(d[a]) < 1e-12) {
        if (o[a] < lo || o[a] > hi) return std::nullopt;
        continue;
      }
      const double s = (lo - o[a]) / d[a], t = (hi - o[a]) / d[a];
      if (std::min(s, t) > in) in = std::min(s, t), side = Way(2 * a + (d[a] > 0));
      out = std::min(out, std::max(s, t));
    }
    if (in > out || in < 0) return std::nullopt;
    return std::pair(in, side);
  }
};

int along(const Cell& a, const Cell& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Cell times(const Cell& c, int n) { return {c[0] * n, c[1] * n, c[2] * n}; }
int down(int v, int step) { return step < 2 ? v : (v >= 0 ? v / step : -((step - 1 - v) / step)) * step; }

/// What a ray meets first, so many metres off and on which side.
struct Hit {
  const Built* on = nullptr;
  double far = 0;
  Way side = 0;
};
Hit firstOf(const std::vector<Built>& built, DVec3 from, Vec3 ray, double reach) {
  Hit first{nullptr, reach, 0};
  for (const Built& b : built) {
    const Line line(*b.grid, from, ray);
    if (!line.into(b.bounds)) continue;
    for (const CellBox& box : b.def->takes)
      if (const auto in = line.into(b.piece->on(box)); in && in->first < first.far) first = {&b, in->first, in->second};
  }
  return first;
}

struct Snapper {
  const Parts& parts;
  const Pointing& at;
  const Wish& wish;
  const PartDef& def;
  Vec3 ray;
  Site site;
  const std::vector<Built>& built = site.built;

  Placing placing(const Built& on, Cell cell, uint8_t rot, Placing::By by) const {
    const Piece piece{0, wish.kind, cell, rot, wish.material};
    return {{on.construct, {}, wish.kind, cell, rot, wish.material}, by, {on.construct, on.piece->part}, *on.grid, site.fits(on.construct, piece, def)};
  }

  Hit hit() const { return firstOf(built, at.from, ray, at.reach); }

  /// Not to one that is behind something by more than `most`.
  std::optional<Placing> toPort(double most) const {
    struct {
      double score = std::numeric_limits<double>::infinity();
      const Built* on = nullptr;
      Cell next{};
      Way dir = 0;
      const PartDef::Port* own = nullptr;
    } best;
    for (const Built& b : built) {
      const Turned& turned = Turned::at(b.piece->rot);
      for (const PartDef::Port& port : b.def->ports) {
        const PartDef::Port* own = nullptr;
        for (size_t i = 0; i < def.ports.size() && !own; ++i)
          if (const auto& p = def.ports[(wish.port + i) % def.ports.size()]; p.fits(port)) own = &p;
        if (!own) continue;
        const Cell cell = b.piece->cell + turned(port.cell);
        const Way dir = turned(port.dir);
        const Cell way = step(dir);
        const Vec3 face = b.grid->middle(cell) + Vec3{float(way[0]), float(way[1]), float(way[2])} * (b.grid->cell / 2);
        const DVec3 to = b.grid->out(face) - at.from;
        const double far = dot(to, DVec3(ray)), off = length(to - DVec3(ray) * far);
        if (far < 0.05 || far > std::min(kPorts, most) || off > catches(b.grid->cell, far)) continue;
        const double score = off + far * 0.002;
        if (score < best.score && !site.taken(b.construct, port, cell + way, dir)) best = {score, &b, cell + way, dir, own};
      }
    }
    if (!best.on) return std::nullopt;
    // Of the four ways round, the one asked for, or the next there is room for.
    std::vector<uint8_t> ways;
    for (int r = 0; r < Turned::kWays; ++r)
      if (Turned::at(r)(best.own->dir) == opposite(best.dir)) ways.push_back(uint8_t(r));
    std::optional<Placing> first;
    for (size_t i = 0; i < ways.size(); ++i) {
      const uint8_t rot = ways[(wish.rot + i) % ways.size()];
      Placing p = placing(*best.on, best.next - Turned::at(rot)(best.own->cell), rot, Placing::By::Port);
      if (p.fits) return p;
      if (!first) first = std::move(p);
    }
    return first;
  }
  std::optional<Placing> toPart(const Hit& first, const std::optional<DVec3>& ground) const {
    const auto [hit, far, side] = first;
    if (!hit) return std::nullopt;
    // The foot of a wall, down in the ground that is pointed at.
    if (hit->def->footing && ground && far > length(*ground - at.from) + 0.25) return std::nullopt;
    const Line line(*hit->grid, at.from, ray);
    const DVec3 p = line.from + line.way * far;
    const double place[3] = {p.x, p.y, p.z};
    Cell cell{};
    for (size_t a = 0; a < 3; ++a) cell[a] = std::clamp(int(std::floor(place[a])), hit->bounds.lo[a], hit->bounds.hi[a]);
    const Cell out = step(side);
    // The cell in front of the side that was hit; on that axis the place is just on the seam.
    const size_t axis = side / 2;
    const int seam = int(std::lround(place[axis]));
    cell[axis] = side % 2 ? seam - 1 : seam;

    const CellBox own = Turned::at(wish.rot)(def.bounds);
    // None of it goes back into what it is put to.
    const int back = std::min({0, along(own.lo, out), along(own.hi, out)});
    Cell to = cell - times(out, back);
    if (def.footing && hit->def->footing) {
      // Walls line up: level, and at whichever end or the middle is nearest.
      const CellBox& wall = hit->bounds;
      for (size_t a = 0; a < 3; ++a) {
        if (a == axis) continue;
        const int first = wall.lo[a] - own.lo[a], last = wall.hi[a] - own.hi[a], wanted = 2 * cell[a] - (own.lo[a] + own.hi[a]);
        to[a] = first;
        if (a != 1)
          for (const int other : {last, (first + last) / 2})
            if (std::abs(2 * other - wanted) < std::abs(2 * to[a] - wanted)) to[a] = other;
      }
    }
    Placing put = placing(*hit, to, wish.rot, Placing::By::Part);
    put.side = side, put.at = at.from + DVec3(ray) * far;
    return put;
  }

  Placing toGround(DVec3 ground, const WorldSettings& settings) const {
    const Built* near = site.joins(ground);
    const Grid grid = near ? *near->grid : begun(ground, settings);
    Cell cell = grid.cellAt(ground);
    cell[0] = down(cell[0], wish.step), cell[2] = down(cell[2], wish.step);
    const Turned& turned = Turned::at(wish.rot);
    // It stands on its lowest cells, but for those that go into the ground.
    cell[1] -= std::min(0, turned(def.bounds).lo[1]);
    if (turned.axes[1] == Cell{0, 1, 0}) cell[1] -= def.footing.value_or(0);
    if (near) {
      Placing p = placing(*near, cell, wish.rot, Placing::By::Ground);
      p.to = {};
      return p;
    }
    return {{0, grid.pose, wish.kind, cell, wish.rot, wish.material}, Placing::By::Ground, {}, grid, true};
  }
};
}  // namespace

std::optional<Placing> snap(const Shown& world, const Pointing& at, const Wish& wish) {
  const auto& parts = world.parts();
  const PartDef* def = parts ? parts->find(wish.kind) : nullptr;
  if (!def || wish.rot >= Turned::kWays || at.on >= world.worlds() || !(length(at.ray) > 1e-6f) || !(at.reach > 0)) return std::nullopt;
  const Vec3 ray = normalized(at.ray);
  auto ground = world.groundAlong(at.from, ray, at.on);
  if (ground && length(*ground - at.from) > at.reach) ground.reset();
  // Nothing behind the ground matters, but what is in it a little.
  const double far = ground ? length(*ground - at.from) + 1 : at.reach;
  const Snapper s{*parts, at, wish, *def, ray, {world, *parts, at.from, at.from + DVec3(ray) * far, kJoins, at.on}};
  // What belongs on a well goes there: a ray that is aimed at a hole goes in.
  if (def->oil == PartDef::Oil::Head || def->oil == PartDef::Oil::Injector || def->oil == PartDef::Oil::Rig) {
    std::optional<DVec3> best;
    double least = 2.5;
    for (const EntityId id : world.everything()) {
      if (world.on(id) != at.on) continue;
      const auto thing = world.thing(id);
      const auto* p = thing ? std::get_if<PlumbingSpec>(&*thing) : nullptr;
      if (!p || p->is != PlumbingSpec::Is::Well) continue;
      const double along = std::clamp(dot(p->at - at.from, DVec3(ray)), 0.0, double(at.reach));
      if (const double off = length(at.from + DVec3(ray) * along - p->at); off < least) least = off, best = p->at;
    }
    if (best) {
      // On a grid of its own, for its middle to be that of the hole.
      Grid grid = begun(*best, world.settings(at.on));
      // It stands, whichever way it was turned.
      const Turned& turned = Turned::at(wish.rot);
      const Quat turn = turned.axes[1] == Cell{0, 1, 0} ? grid.pose.turn * turned.turn() : grid.pose.turn;
      grid.pose.at = *best - DVec3(turn.turn((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * grid.cell));
      grid.pose.turn = turn;
      Placing p{{0, grid.pose, wish.kind, {0, 0, 0}, 0, wish.material}, Placing::By::Ground, {}, grid, true};
      p.at = *best;
      return p;
    }
  }
  const Hit hit = s.hit();
  auto p = def->ports.empty() ? std::nullopt : s.toPort(std::min(hit.far, far) + kBehind);
  if (!p) p = s.toPart(hit, ground);
  if (!p && ground) p = s.toGround(*ground, world.settings(at.on)), p->at = *ground;
  // There is no well there, or it would have gone to that.
  if (p && def->onWell()) p->fits = false;
  return p;
}

std::optional<PartSpot> partAt(const Shown& world, DVec3 from, Vec3 ray, WorldId on) {
  const auto& parts = world.parts();
  const float reach = length(ray);
  if (!parts || !(reach > 0) || on >= world.worlds()) return std::nullopt;
  const Site site(world, *parts, from, from + DVec3(ray), 1, on);
  const Hit hit = firstOf(site.built, from, normalized(ray), double(reach));
  return hit.on ? std::optional(PartSpot{{hit.on->construct, hit.on->piece->part}, hit.on->piece->kind, float(hit.far)}) : std::nullopt;
}

}  // namespace forge
