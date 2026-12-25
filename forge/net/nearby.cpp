#include "forge/net/nearby.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "forge/simulation/flying.hpp"

namespace forge::net {

namespace {
/// From how far off the things of each grid are known, m. What is larger than
/// the last allows for is known everywhere in its world.
constexpr double kEverywhere = std::numeric_limits<double>::infinity();
constexpr std::array<double, 5> kReach{256, 1024, 4096, 16384, kEverywhere};
/// So many cells to a reach. They are let go of that much farther out than they
/// are met, not to come and go with every step, and looked for again once one
/// went such a part of it.
constexpr double kCells = 4, kSlack = 1.25, kStep = 1.0 / 16;
/// Farther off than so many times its radius something is a few pixels wide.
constexpr double kSmall = 250;
/// Somebody, and what shines or stands tall for what it weighs.
constexpr double kTold = 1000;
/// Ground to stand on: it must not end where its middle is too far off.
constexpr double kGround = 4096;

double sizeOf(int level) { return kReach[size_t(level)] / kCells; }

Reach round(DVec3 lo, DVec3 hi, const Pose& pose) {
  const double radius = length(hi - lo) / 2;
  return {pose.at + DVec3(pose.turn.turn(Vec3((lo + hi) * 0.5))), radius > kGround ? kEverywhere : std::min(radius * (1 + kSmall), kReach[3])};
}
}  // namespace

Reach reachOf(const Thing& thing, std::optional<DVec3> at) {
  constexpr double kNone = std::numeric_limits<double>::max();
  DVec3 lo{kNone, kNone, kNone}, hi = lo * -1.0;
  const auto over = [&](DVec3 p) {
    lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
    hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
  };
  if (std::holds_alternative<PersonSpec>(thing)) return {at.value_or(DVec3{}), kTold};
  if (const auto* t = std::get_if<LooseSpec>(&thing)) {
    double radius = 0;
    for (const Vec3 p : t->hull) radius = std::max(radius, double(length(p)));
    return {at.value_or(t->pose.at), std::min(radius * (1 + kSmall), kReach[3])};
  }
  if (const auto* t = std::get_if<ShipSpec>(&thing)) return {at.value_or(t->pose.at), double(shipBody().reach) * (1 + kSmall)};
  if (const auto* t = std::get_if<MeshSpec>(&thing)) {
    for (const Vec3 p : t->vertices) over(DVec3(p));
    return t->vertices.empty() ? Reach{t->pose.at, 0} : round(lo, hi, t->pose);
  }
  if (const auto* t = std::get_if<BlocksSpec>(&thing)) {
    for (const auto& b : t->blocks) over(DVec3(b.middle - b.half)), over(DVec3(b.middle + b.half));
    return t->blocks.empty() ? Reach{t->pose.at, 0} : round(lo, hi, t->pose);
  }
  if (const auto* t = std::get_if<PiecesSpec>(&thing)) {
    // As far as the largest part reaches from where it begins.
    constexpr double kPart = 5;
    for (const Piece& p : t->pieces) over(DVec3(t->grid.middle(p.cell)));
    if (t->pieces.empty()) return {t->grid.pose.at, 0};
    const DVec3 slack{kPart, kPart, kPart};
    return round(lo - slack, hi + slack, t->grid.pose);
  }
  if (const auto* t = std::get_if<GateSpec>(&thing)) return {t->pose.at, kTold};
  if (const auto* t = std::get_if<PlumbingSpec>(&thing)) return {t->at, kTold};
  if (const auto* t = std::get_if<TurbineSpec>(&thing)) return {t->pose.at, kTold};
  if (const auto* t = std::get_if<LampSpec>(&thing)) return {t->at, kTold};
  if (const auto* t = std::get_if<PoleSpec>(&thing)) return {t->at, kTold};
  if (const auto* t = std::get_if<TransformerSpec>(&thing)) return {t->at, kTold};
  if (const auto* t = std::get_if<LightSpec>(&thing)) return {t->pose.at, t->light.kind == Light::Kind::Sun ? kEverywhere : kTold};
  if (const auto* t = std::get_if<CameraSpec>(&thing)) return {t->pose.at, kTold};
  if (const auto* t = std::get_if<WaxSpec>(&thing)) return {t->pose.at, kTold};
  if (const auto* t = std::get_if<GroupSpec>(&thing)) return {t->pose.at, kTold};
  if (const auto* t = std::get_if<SpringSpec>(&thing)) return {t->at, kTold};
  const auto& cable = std::get<CableSpec>(thing);
  return {(cable.from + cable.to) * 0.5, kTold + length(cable.to - cable.from) / 2};
}

size_t Nearby::Hash::operator()(const Name& n) const {
  uint64_t h = uint64_t(uint32_t(n.x)) * 0x9E3779B97F4A7C15u;
  h = (h ^ (h >> 32) ^ uint32_t(n.y)) * 0xC2B2AE3D27D4EB4Fu;
  h = (h ^ (h >> 32) ^ uint32_t(n.z)) * 0x165667B19E3779F9u;
  return size_t(h ^ (h >> 32) ^ n.on);
}
size_t Nearby::Hash::operator()(EntityId id) const {
  const uint64_t h = (uint64_t(id.generation) << 32 | id.index) * 0x9E3779B97F4A7C15u;
  return size_t(h ^ (h >> 32));
}

Nearby::Name Nearby::nameOf(int level, Spot at) {
  if (kReach[size_t(level)] == kEverywhere) return {0, 0, 0, at.on};
  const auto one = [&](double v) { return int32_t(std::floor(std::clamp(v / sizeOf(level), -2e9, 2e9))); };
  return {one(at.at.x), one(at.at.y), one(at.at.z), at.on};
}

/// To the nearest that could be in it.
double Nearby::farOff(const Cell& cell, Spot from) {
  if (cell.name.on != from.on) return kEverywhere;
  if (kReach[size_t(cell.level)] == kEverywhere) return 0;
  const double size = sizeOf(cell.level);
  const auto one = [&](double v, int32_t n) { return std::max({n * size - v, v - (n + 1.0) * size, 0.0}); };
  return length(DVec3{one(from.at.x, cell.name.x), one(from.at.y, cell.name.y), one(from.at.z, cell.name.z)});
}

void Nearby::enter(Watcher& w, Cell& cell) {
  cell.by.push_back(&w);
  w.rings_[size_t(cell.level)].cells.push_back(&cell);
}

Nearby::Cell& Nearby::cellOf(int level, const Name& name) {
  const auto [it, fresh] = levels_[size_t(level)].try_emplace(name, Cell{name, level, {}, {}});
  if (fresh)
    for (Watcher* w : watchers_) {
      const auto& from = w->rings_[size_t(level)].from;
      if (from && farOff(it->second, *from) <= kReach[size_t(level)] && from->on == name.on) enter(*w, it->second);
    }
  return it->second;
}

/// Out of its cell, which goes with the last.
void Nearby::drop(Placed& placed) {
  Cell& cell = *placed.cell;
  const EntityId last = cell.things.back();
  cell.things[placed.slot] = last;
  things_.at(last).slot = placed.slot;
  cell.things.pop_back();
  if (!cell.things.empty()) return;
  for (Watcher* w : cell.by) std::erase(w->rings_[size_t(cell.level)].cells, &cell);
  levels_[size_t(cell.level)].erase(Name(cell.name));
}

void Nearby::put(EntityId id, Spot at, double reach) {
  const auto known = things_.find(id);
  if (known == things_.end()) {
    int level = 0;
    while (size_t(level) + 1 < kReach.size() && kReach[size_t(level)] < reach) ++level;
    Cell& cell = cellOf(level, nameOf(level, at));
    things_[id] = {&cell, cell.things.size(), at};
    cell.things.push_back(id);
    for (Watcher* w : cell.by) w->touched.push_back(id);
    return;
  }
  Placed& placed = known->second;
  placed.at = at;
  const int level = placed.cell->level;
  const Name name = nameOf(level, at);
  if (name == placed.cell->name) return;
  Cell& to = cellOf(level, name);
  for (Watcher* w : placed.cell->by)
    if (std::ranges::find(to.by, w) == to.by.end()) w->touched.push_back(id);
  for (Watcher* w : to.by)
    if (std::ranges::find(placed.cell->by, w) == placed.cell->by.end()) w->touched.push_back(id);
  drop(placed);
  placed.cell = &to, placed.slot = to.things.size();
  to.things.push_back(id);
}

void Nearby::take(EntityId id) {
  const auto known = things_.find(id);
  if (known == things_.end()) return;
  for (Watcher* w : known->second.cell->by) w->touched.push_back(id);
  drop(known->second);
  things_.erase(known);
}

void Nearby::look(Watcher& w, Spot from) {
  if (std::ranges::find(watchers_, &w) == watchers_.end()) watchers_.push_back(&w);
  for (size_t level = 0; level < kReach.size(); ++level) {
    auto& ring = w.rings_[level];
    const double reach = kReach[level];
    if (ring.from && ring.from->on == from.on && (reach == kEverywhere || length(ring.from->at - from.at) < kStep * reach)) continue;
    ring.from = from;
    std::erase_if(ring.cells, [&](Cell* cell) {
      if (cell->name.on == from.on && (reach == kEverywhere || farOff(*cell, from) <= kSlack * reach)) return false;
      w.touched.insert(w.touched.end(), cell->things.begin(), cell->things.end());
      std::erase(cell->by, &w);
      return true;
    });
    const auto meet = [&](Cell& cell) {
      if (cell.name.on != from.on || farOff(cell, from) > reach || std::ranges::find(cell.by, &w) != cell.by.end()) return;
      enter(w, cell);
      w.touched.insert(w.touched.end(), cell.things.begin(), cell.things.end());
    };
    // Those there are, or those there could be, whichever are fewer.
    auto& cells = levels_[level];
    constexpr int kSpan = int(kCells) + 1;
    if (reach == kEverywhere || cells.size() < size_t((2 * kSpan + 1) * (2 * kSpan + 1) * (2 * kSpan + 1))) {
      for (auto& [name, cell] : cells) meet(cell);
      continue;
    }
    const Name at = nameOf(int(level), from);
    for (int x = -kSpan; x <= kSpan; ++x)
      for (int y = -kSpan; y <= kSpan; ++y)
        for (int z = -kSpan; z <= kSpan; ++z)
          if (const auto it = cells.find({at.x + x, at.y + y, at.z + z, at.on}); it != cells.end()) meet(it->second);
  }
}

void Nearby::leave(Watcher& w) {
  for (auto& ring : w.rings_) {
    for (Cell* cell : ring.cells) std::erase(cell->by, &w);
    ring = {};
  }
  std::erase(watchers_, &w);
}

std::span<Nearby::Watcher* const> Nearby::watching(EntityId id) const {
  const auto it = things_.find(id);
  return it == things_.end() ? std::span<Watcher* const>{} : std::span<Watcher* const>(it->second.cell->by);
}
bool Nearby::watches(const Watcher& w, EntityId id) const { return std::ranges::find(watching(id), &w) != watching(id).end(); }
const Spot* Nearby::at(EntityId id) const {
  const auto it = things_.find(id);
  return it == things_.end() ? nullptr : &it->second.at;
}
size_t Nearby::cells() const {
  size_t n = 0;
  for (const auto& level : levels_) n += level.size();
  return n;
}

}  // namespace forge::net
