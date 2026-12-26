#include "forge/map.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "forge/radio.hpp"
#include "world.hpp"

namespace forge {

namespace {
bool within(MapPoint p, float span) { return std::abs(p.x) <= span / 2 && std::abs(p.y) <= span / 2; }
template <class T>
bool erase(std::vector<T>& from, uint32_t id) {
  return std::erase_if(from, [&](const T& t) { return t.id == id; }) > 0;
}
}  // namespace

bool sound(const MapEdit& edit, float span) {
  return std::visit([&](const auto& e) {
    using E = std::decay_t<decltype(e)>;
    if constexpr (std::is_same_v<E, MapPin>)
      return within(e.at, span) && size_t(e.is) < MapPin::kKinds && e.label.size() <= MapPin::kLongest && std::ranges::all_of(e.label, [](char c) { return c >= ' ' && c <= '~'; });
    else if constexpr (std::is_same_v<E, MapRay>)
      return within(e.at, span) && e.bearing >= 0 && e.bearing <= 360 && e.length > 0 && e.length <= 10000;
    else if constexpr (std::is_same_v<E, MapStroke>)
      return e.color < MapStroke::kColors && e.points.size() >= 2 && e.points.size() <= MapStroke::kMost &&
             std::ranges::all_of(e.points, [&](const auto& p) { return within({float(p[0]), float(p[1])}, span + 2); });
    else
      return e.id != 0;
  }, edit);
}

bool MapSheet::apply(MapEdit& edit) {
  if (!forge::sound(edit, span)) return false;
  return std::visit([&](auto& e) {
    using E = std::decay_t<decltype(e)>;
    if constexpr (std::is_same_v<E, MapErase>) {
      return erase(pins, e.id) || erase(rays, e.id) || erase(strokes, e.id);
    } else {
      const auto add = [&](auto& to, size_t most) {
        if (to.size() >= most) return false;
        if (e.id == 0) e.id = next;
        next = std::max(next, e.id + 1);
        to.push_back(e);
        return true;
      };
      if constexpr (std::is_same_v<E, MapPin>) return add(pins, kPins);
      else if constexpr (std::is_same_v<E, MapRay>) return add(rays, kRays);
      else return add(strokes, kStrokes);
    }
  }, edit);
}

bool MapSheet::sound() const {
  if (!id || !next || !(span >= 100 && span <= 20000) || !std::isfinite(origin.x + origin.y + origin.z) || pins.size() > kPins || rays.size() > kRays || strokes.size() > kStrokes) return false;
  const auto good = [&](const auto& all) { return std::ranges::all_of(all, [&](const auto& e) { return e.id && e.id < next && forge::sound(MapEdit(e), span); }); };
  return good(pins) && good(rays) && good(strokes);
}

std::optional<MapPoint> onSheet(const MapSheet& s, DVec3 place, double radius) {
  const Compass c = Compass::at(s.origin, radius);
  if (!(radius > 0)) return MapPoint{float(dot(place - s.origin, c.east)), float(dot(place - s.origin, c.north))};
  const DVec3 up = normalized(s.origin), to = normalized(place);
  const double high = dot(to, up);
  if (high < 0.2) return std::nullopt;
  return MapPoint{float(dot(to, c.east) / high * radius), float(dot(to, c.north) / high * radius)};
}

DVec3 offSheet(const MapSheet& s, MapPoint at, double radius) {
  const Compass c = Compass::at(s.origin, radius);
  const DVec3 aside = c.east * double(at.x) + c.north * double(at.y);
  if (!(radius > 0)) return s.origin + aside;
  return normalized(normalized(s.origin) * radius + aside) * length(s.origin);
}

MapPoint endOf(const MapSheet& s, const MapRay& ray, double radius) {
  const DVec3 from = offSheet(s, ray.at, radius);
  const Compass c = Compass::at(from, radius);
  const double a = double(ray.bearing) * std::numbers::pi / 180;
  const DVec3 way = c.north * std::cos(a) + c.east * std::sin(a);
  if (!(radius > 0)) return onSheet(s, from + way * double(ray.length), radius).value_or(ray.at);
  const double round = double(ray.length) / radius;
  return onSheet(s, normalized(from) * std::cos(round) + way * std::sin(round), radius).value_or(ray.at);
}

double metresBetween(const MapSheet& s, MapPoint a, MapPoint b, double radius) {
  const DVec3 p = offSheet(s, a, radius), q = offSheet(s, b, radius);
  if (!(radius > 0)) return length(p - q);
  return std::atan2(length(cross(normalized(p), normalized(q))), dot(normalized(p), normalized(q))) * radius;
}

// MARK: In the world

const MapSheet* sheetOver(const std::vector<MapSheet>& all, DVec3 at, double radius) {
  const MapSheet* best = nullptr;
  double near = 1e30;
  for (const MapSheet& s : all) {
    const auto p = onSheet(s, at, radius);
    const double far = p ? double(std::max(std::abs(p->x), std::abs(p->y))) : 1e30;
    if (far < near && far < double(s.span) * 0.4) near = far, best = &s;
  }
  return best;
}

/// The sheet that has the place well inside, or a new one round it.
uint32_t Simulation::World::sheetFor(Land& in, DVec3 at, const char* name) {
  constexpr size_t kMost = 64;
  if (const MapSheet* s = sheetOver(in.sheets, at, in.settings.planetRadius)) return s->id;
  // No paper is left: the last one, though it is of another place.
  if (in.sheets.size() >= kMost) return in.sheets.back().id;
  MapSheet made{.id = uint32_t(in.sheets.size()) + 1, .origin = at};
  // Where it was begun is the one thing that is known of it.
  MapEdit base = MapPin{.at = {}, .is = MapPin::Is::Base, .label = name};
  made.apply(base);
  next.sheets.push_back({in.id, made.id, std::nullopt});
  in.sheets.push_back(std::move(made));
  return in.sheets.back().id;
}

Outcome Simulation::World::draw(const Draw& how) {
  const entt::entity e = directory.find(how.board);
  const Plumbing* p = e == entt::null ? nullptr : registry.try_get<Plumbing>(e);
  if (!p || p->spec.is != PlumbingSpec::Is::Board) return Outcome::NoSuchThing;
  return draw(on(e), uint32_t(registry.get<Machine>(e).state.head), how.edit);
}

Outcome Simulation::World::draw(Land& in, uint32_t id, MapEdit edit) {
  for (MapSheet& s : in.sheets) {
    if (s.id != id) continue;
    // Nobody but the sheet gives numbers.
    std::visit([](auto& is) {
      if constexpr (!std::is_same_v<std::decay_t<decltype(is)>, MapErase>) is.id = 0;
    }, edit);
    if (!s.apply(edit)) return Outcome::NoRoom;
    next.sheets.push_back({in.id, s.id, std::move(edit)});
    return Outcome::Done;
  }
  return Outcome::NoSuchThing;
}

const MapSheet* Simulation::sheet(WorldId on, uint32_t id) const {
  const Land* in = world_->land(on);
  if (!in) return nullptr;
  const auto it = std::ranges::find(in->sheets, id, &MapSheet::id);
  return it == in->sheets.end() ? nullptr : &*it;
}
std::vector<MapSheet> Simulation::sheets(WorldId on) const {
  const Land* in = world_->land(on);
  return in ? in->sheets : std::vector<MapSheet>{};
}
Outcome Simulation::draw(const Draw& how) { return world_->draw(how); }

const MapSheet* sheetOf(const Shown& world, EntityId board) {
  const auto thing = world.thing(board);
  const auto* p = thing ? std::get_if<PlumbingSpec>(&*thing) : nullptr;
  const auto s = p && p->is == PlumbingSpec::Is::Board ? world.machine(board) : std::nullopt;
  return s ? world.sheet(world.on(board), uint32_t(s->head)) : nullptr;
}

}  // namespace forge
