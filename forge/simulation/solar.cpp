// How much of the sun a panel has: by how high it stands, what of it is behind
// a moon, and whether a hill or a wall is in the way.
#include <algorithm>
#include <cmath>

#include "world.hpp"

namespace forge {

double Simulation::World::sunlight(const Land& in, DVec3 at) const {
  // Without a sky it is always the same afternoon.
  if (!sky || !in.settings.body) return 1;
  const Sky::State now = sky->state(sky->at(double(tick)), at, *in.settings.body);
  const DVec3 way = now.sun.direction;
  const double rise = dot(way, DVec3(in.up(at)));
  if (rise <= 0.005 || now.sunShown <= 0) return 0;
  // The lower it stands, the more air it comes through.
  const double through = in.settings.airless ? 1 : std::exp(-0.15 * (1 / std::max(rise, 0.02) - 1));

  /// Past the panel itself, which is as wide as that, and as far as somebody
  /// builds, m.
  constexpr double kClear = 2.6, kBuilt = 300;
  const DVec3 from = at + way * kClear;
  const PackedVec3 ray = packed(Vec3(way) * float(kBuilt));
  const double origin[3] = {from.x, from.y, from.z};
  if (lf_physics_ray(in.physics, origin, &ray.x) < 1) return 0;
  if (in.ground && in.ground->along(from, Vec3(way))) return 0;
  return through * now.sunShown;
}

/// Each once a second, and not all at the same time: they take rays.
void Simulation::World::lookAtSun() {
  constexpr Tick kEvery = 60, kStep = 6;
  size_t n = 0;
  for (const auto [e, panel, machine, plumbing] : registry.view<Panel, Machine, Plumbing>().each()) {
    if (panel.sun >= 0 && (tick / kStep + n++) % (kEvery / kStep)) continue;
    const Land& in = on(e);
    panel.sun = sunlight(in, plumbing.spec.at + DVec3(in.up(plumbing.spec.at) * panel.spec.height));
  }
}

}  // namespace forge
