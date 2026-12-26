#include "forge/radio.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "world.hpp"

namespace forge {

Compass Compass::at(DVec3 place, double radius) {
  if (!(radius > 0)) return {{1, 0, 0}, {0, 0, -1}};
  const DVec3 up = normalized(place);
  // At a pole every way is south, or north, and any will do.
  const DVec3 side = cross(DVec3{0, 1, 0}, up);
  const DVec3 east = length(side) > 1e-9 ? normalized(side) : DVec3{1, 0, 0};
  return {east, cross(up, east)};
}

double Compass::degrees(DVec3 way) const {
  const double a = std::atan2(dot(way, east), dot(way, north)) * 180 / std::numbers::pi;
  return a < 0 ? a + 360 : a;
}

double bearing(DVec3 from, DVec3 to, double radius) { return Compass::at(from, radius).degrees(to - from); }

double radioSignal(DVec3 top, DVec3 ear, double radius, const std::function<std::optional<DVec3>(DVec3, Vec3)>& ground) {
  /// How far something has to reach over the line to leave a third of it, m.
  constexpr double kBends = 120;
  constexpr int kLooks = 32;
  const double far = length(ear - top);
  if (far >= kRadioReach) return 0;
  double over = 0;
  for (int k = 1; k < kLooks; ++k) {
    const DVec3 on = top + (ear - top) * (double(k) / kLooks);
    const DVec3 up = radius > 0 ? normalized(on) : DVec3{0, 1, 0};
    constexpr double kFrom = 3000;
    if (const auto lies = ground(on + up * kFrom, Vec3(up) * -1.0f)) over = std::max(over, dot(*lies - on, up));
  }
  return (1 - far / kRadioReach) * std::exp(-over / kBends);
}

// MARK: In the world

/// Three letters nobody else has, the same each time for the same mast.
std::string Simulation::World::callFor(PartRef part) const {
  for (uint32_t n = part.construct * 2654435761u + part.part * 40503u;; n += 7919) {
    // A vowel in the middle can be said aloud.
    const std::string call{char('A' + n / 5 % 26), "AEIOU"[n % 5], char('A' + n / 130 % 26)};
    size_t taken = 0, all = 0;
    for (const auto [e, b] : registry.view<Mast>().each()) ++all, taken += b.call == call;
    if (!taken || all > 3000) return call;
  }
}

std::vector<Beacon> Simulation::World::beacons(WorldId where) const {
  std::vector<Beacon> out;
  for (const auto [e, b, machine, is] : registry.view<Mast, Machine, On>().each())
    if (is.on == where) out.push_back({machine.part, b.top, b.call, machine.state.on && machine.state.level >= kEnough});
  std::ranges::sort(out, {}, [](const Beacon& b) { return std::pair(b.part.construct, b.part.part); });
  return out;
}

/// What masts hear of each other, one pair at a time: each takes some thirty
/// rays, and none of them walks about.
void Simulation::World::listenRound() {
  constexpr Tick kEvery = 4;
  if (tick % kEvery) return;
  const auto view = registry.view<Mast, Machine, On>();
  std::vector<entt::entity> all;
  for (const entt::entity e : view) all.push_back(e);
  if (all.size() < 2) {
    for (const entt::entity e : all) registry.get<Mast>(e).hears.clear();
    return;
  }
  const size_t n = tick / kEvery % (all.size() * all.size());
  const entt::entity here = all[n / all.size()], there = all[n % all.size()];
  Mast& ear = registry.get<Mast>(here);
  if (n % all.size() == 0) std::erase_if(ear.hears, [&](const auto& h) { return !find(h.first) || find(h.first)->machine == entt::null; });
  if (here == there) return;
  const Land& in = on(here);
  const Mast& of = registry.get<Mast>(there);
  const Machine& sender = registry.get<Machine>(there);
  double signal = 0;
  if (on(there).id == in.id && sender.state.on && sender.state.level >= kEnough && in.ground)
    signal = radioSignal(of.top, ear.top, in.settings.planetRadius, [&](DVec3 from, Vec3 way) { return in.ground->along(from, way); });
  if (signal < kRadioLeast) ear.hears.erase(sender.part);
  else ear.hears[sender.part] = {bearing(of.top, ear.top, in.settings.planetRadius), signal};
}

/// What the receivers of players have. Each tries all beacons in a quarter of a
/// second, and hears of what changed after that.
void Simulation::World::receivers() {
  constexpr Tick kRound = 15;
  for (const entt::entity e : players) {
    Player& p = registry.get<Player>(e);
    if (p.carries != InHand::Receiver) {
      if (std::exchange(p.news, false)) next.heard.push_back(id(e));
      continue;
    }
    const Land& in = on(e);
    std::vector<entt::entity> all;
    for (const auto [mast, radio, is] : registry.view<Mast, On>().each())
      if (is.on == in.id) all.push_back(mast);
    const DVec3 ear = p.walk.head();
    for (size_t k = 0; k < (all.size() + kRound - 1) / kRound; ++k) {
      const entt::entity mast = all[p.tries++ % all.size()];
      const Mast& of = registry.get<Mast>(mast);
      const Machine& sender = registry.get<Machine>(mast);
      double signal = 0;
      if (sender.state.on && sender.state.level >= kEnough && in.ground)
        signal = radioSignal(of.top, ear, in.settings.planetRadius, [&](DVec3 from, Vec3 way) { return in.ground->along(from, way); });
      if (signal < kRadioLeast) {
        p.news |= p.hears.erase(sender.part) > 0;
        continue;
      }
      // As fine as anybody can read it.
      const Station now{sender.part, of.call, float(std::round(bearing(of.top, ear, in.settings.planetRadius) * 10) / 10), float(std::round(signal * 100) / 100)};
      if (Station& was = p.hears[sender.part]; was != now) was = now, p.news = true;
    }
    if (tick % kRound) continue;
    // What is not there any more, or not in this world.
    p.news |= std::erase_if(p.hears, [&](const auto& h) {
      return std::ranges::none_of(all, [&](entt::entity m) { return registry.get<Machine>(m).part == h.first; });
    }) > 0;
    if (std::exchange(p.news, false)) next.heard.push_back(id(e));
  }
}

std::vector<Station> Simulation::stations(EntityId player) const {
  std::vector<Station> out;
  if (const Player* p = world_->find<Player>(player))
    for (const auto& [part, s] : p->hears) out.push_back(s);
  return out;
}

std::vector<Beacon> Simulation::beacons(WorldId on) const { return world_->beacons(on); }

std::optional<Simulation::HeardRadio> Simulation::hear(PartRef beacon, DVec3 ear, WorldId on) const {
  const Land* in = world_->land(on);
  if (!in || !in->ground) return std::nullopt;
  for (const Beacon& b : world_->beacons(on)) {
    if (b.part != beacon || !b.sends) continue;
    const double signal = radioSignal(b.top, ear, in->settings.planetRadius, [&](DVec3 from, Vec3 way) { return in->ground->along(from, way); });
    if (signal >= kRadioLeast) return HeardRadio{bearing(b.top, ear, in->settings.planetRadius), signal};
  }
  return std::nullopt;
}

}  // namespace forge
