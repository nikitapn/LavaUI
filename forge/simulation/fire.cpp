// Spilled oil that burns, and gushers that do.
#include <algorithm>
#include <cmath>

#include "world.hpp"

namespace forge {

namespace {
using Is = PlumbingSpec::Is;
constexpr double kLook = 0.5;     ///< s from one look round to the next
constexpr double kBurns = 45;     ///< s that a place does
constexpr double kCatches = 3;    ///< s until its neighbours do
constexpr double kSparks = 30;    ///< s that a rig may run in what gushes up round it
constexpr size_t kMostFires = 256;  ///< in a world at once
/// How near a flame, or an engine, has to be, and what a fire stops, m.
constexpr double kFlame = 12, kEngine = 4, kHeat = 3, kTorchHeat = 9;
constexpr double kPuts = 5;  ///< how far round where it lands a jet puts it out, m
}  // namespace

/// Every place once, some a tick: it takes a ray to know how high one is.
void Simulation::World::layOut(Land& in, entt::entity e) {
  const Well& well = registry.get<Well>(e);
  Blaze& blaze = registry.get_or_emplace<Blaze>(e);
  const DVec3 at = registry.get<Plumbing>(e).spec.at;
  for (int k = 0; k < 24 && blaze.places.size() < well.soiled.size(); ++k) {
    const auto& cell = well.soiled[blaze.places.size()];
    blaze.numbers[cell] = blaze.places.size();
    blaze.places.push_back(soiledAt(in, at, cell).value_or(at));
    blaze.left.push_back(kBurns);
  }
}

bool Simulation::World::torch(entt::entity e) const {
  const Well& well = registry.get<Well>(e);
  const MachineState& s = registry.get<Machine>(e).state;
  return s.on && s.flow > 0 && !well.fire.empty() && well.fire[0] == Well::Fire::Burns;
}

std::vector<Fire> Simulation::World::fires(WorldId where) const {
  std::vector<Fire> out;
  for (const auto [e, well, blaze, machine, is] : registry.view<Well, Blaze, Machine, On>().each())
    for (size_t i = 0; is.on == where && i < std::min(well.fire.size(), blaze.places.size()); ++i)
      if (well.fire[i] == Well::Fire::Burns) out.push_back({blaze.places[i], i == 0 && torch(e) ? std::clamp(9 * std::sqrt(machine.state.flow * 1000), 4.0f, 40.0f) : 1.0f});
  return out;
}

/// What lies under earth now, or was dug away, burns no more.
void Simulation::World::smother(Land& in, const Cut& cut) {
  for (const auto [e, well, blaze, is] : registry.view<Well, Blaze, On>().each()) {
    if (is.on != in.id) continue;
    // Oil that still comes up finds its way through.
    for (size_t i = torch(e) ? 1 : 0; i < std::min(well.fire.size(), blaze.places.size()); ++i)
      if (well.fire[i] != Well::Fire::Gone && length(blaze.places[i] - cut.at) < double(cut.radius)) well.fire[i] = Well::Fire::Gone;
  }
}

void Simulation::World::burn(double seconds) {
  if (registry.storage<Well>().empty()) return;
  using Fire = Well::Fire;
  sinceFire += seconds;
  const bool look = sinceFire >= kLook - 1e-6;
  for (const auto [e, well, plumbing, machine, is] : registry.view<Well, Plumbing, Machine, On>().each()) {
    if (well.soiled.empty()) continue;
    Land& in = *lands[is.on];
    well.fire.resize(well.soiled.size(), Fire::Oil);
    layOut(in, e);
    if (!look) continue;
    Blaze& blaze = registry.get<Blaze>(e);
    const size_t count = blaze.places.size();
    const bool gushes = machine.state.on && machine.state.flow > 0;
    if (gushes && well.fire[0] == Fire::Gone) well.fire[0] = Fire::Oil;
    if (gushes) blaze.left[0] = kBurns;

    const auto wet = [&](DVec3 p) {
      if (!in.water) return false;
      if (const auto w = in.water->at(p); w && w->over > 0.1) return true;
      return std::ranges::any_of(in.water->jets(), [&](const Jet& j) { return length(DVec3(j.points.back()) - p) < kPuts; });
    };
    size_t burning = size_t(std::ranges::count(well.fire, Fire::Burns));
    const auto light = [&](size_t i) {
      if (i >= count || well.fire[i] != Fire::Oil || burning >= kMostFires || wet(blaze.places[i])) return;
      // Somebody may have dug there since.
      blaze.places[i] = soiledAt(in, plumbing.spec.at, well.soiled[i]).value_or(blaze.places[i]);
      well.fire[i] = Fire::Burns, blaze.left[i] = kBurns, ++burning;
    };
    const auto lightNear = [&](DVec3 from, double far) {
      for (size_t i = 0; i < count; ++i) {
        const DVec3 d = blaze.places[i] - from;
        const DVec3 up(in.up(from));
        if (well.fire[i] == Fire::Oil && length(d - up * dot(d, up)) < far && std::abs(dot(d, up)) < 2 * far) light(i);
      }
    };

    // What sets it on fire: the flame of a separator, an engine that runs, and
    // in the end the motor of a rig that nobody stopped.
    if (std::ranges::find(well.fire, Fire::Oil) != well.fire.end())
      for (const auto [s, other, state, there] : registry.view<Plumbing, Machine, On>().each()) {
        if (there.on != in.id || !state.state.on || (other.spec.is != Is::Separator && other.spec.is != Is::Generator && other.spec.is != Is::Rig)) continue;
        if (other.spec.is == Is::Rig) {
          const Motor* motor = registry.try_get<Motor>(s);
          if (!gushes || length(other.spec.at - plumbing.spec.at) > 1.5 || (motor && motor->speed < 0.5)) continue;
          if ((blaze.sparks += sinceFire) >= kSparks) light(0);
        } else if (state.state.flow > 0) {
          lightNear(other.spec.at, other.spec.is == Is::Separator ? kFlame : kEngine + wide(state));
        }
      }
    if (!gushes) blaze.sparks = 0;
    if (burning == 0) continue;

    // It goes from one place to the next, and out where water is.
    std::vector<size_t> next;
    for (size_t i = 0; i < count; ++i) {
      if (well.fire[i] != Fire::Burns) continue;
      if (wet(blaze.places[i])) {
        well.fire[i] = Fire::Oil;
        continue;
      }
      if (!(i == 0 && gushes)) blaze.left[i] -= sinceFire;
      if (blaze.left[i] <= 0) well.fire[i] = Fire::Gone;
      if (kBurns - blaze.left[i] < kCatches && !(i == 0 && gushes)) continue;
      for (int k = 0; k < 9; ++k)
        if (const auto it = blaze.numbers.find({well.soiled[i][0] + k / 3 - 1, well.soiled[i][1] + k % 3 - 1}); it != blaze.numbers.end()) next.push_back(it->second);
    }
    for (const size_t i : next) light(i);
  }
  if (!look) return;
  sinceFire = 0;

  for (auto& in : lands) {
    const auto now = fires(in->id);
    // Nothing with a motor runs in it.
    if (!now.empty())
      for (const auto [e, machine, is] : registry.view<Machine, On>().each()) {
        const Plumbing* p = registry.try_get<Plumbing>(e);
        if (is.on != in->id || !machine.state.on || !(registry.any_of<Motor, Generator>(e) || (p && p->spec.is == Is::Rig))) continue;
        const double far = wide(machine);
        const DVec3 at = p ? p->spec.at : machine.at;
        if (std::ranges::any_of(now, [&](const forge::Fire& f) { return length(f.at - at) < far + (f.size > 1 ? kTorchHeat : kHeat); })) {
          machine.state.on = false;
          if (Motor* m = registry.try_get<Motor>(e)) m->ready = false;
        }
      }
    if (now != in->fires) in->fires = now, next.fires.push_back(in->id);
  }
}

std::vector<Fire> Simulation::fires(WorldId on) const {
  const Land* in = world_->land(on);
  return in ? in->fires : std::vector<Fire>{};
}

}  // namespace forge
