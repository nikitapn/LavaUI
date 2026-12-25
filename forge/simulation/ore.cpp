// Veins of ore: who finds them, and what comes out of them.
#include <algorithm>
#include <cmath>

#include "world.hpp"

namespace forge {

namespace {
/// From so far one sees that there is ore in a hillside, m.
constexpr double kSeen = 250;
constexpr size_t kIron = 0, kCopper = 1;
size_t kindOf(const Vein& v) { return v.is == Rock::Copper ? kCopper : kIron; }
}  // namespace

bool sound(const Lode& lode) { return lode.is.sound(); }

/// Makes the veins round a place, as high as the ground is there. They are
/// kept from then on, for the ground may be dug away.
void Simulation::World::survey(Land& in, DVec3 place) {
  if (!in.ground) return;
  const Geology& rock = geology(in);
  for (const Geology::Lode& lode : rock.lodes(place)) {
    if (std::ranges::any_of(in.veins, [&](const Lode& l) { return l.cell == lode.cell; })) continue;
    const Vec3 up = in.up(lode.middle);
    const auto top = in.ground->along(lode.middle + DVec3(up) * 3000.0, up * -1.0f);
    if (!top) continue;
    Lode& made = in.veins.emplace_back(Lode{lode.cell, {}});
    made.is = rock.vein(lode, *top, up, &made.open);
  }
}

void Simulation::World::find(Land& in, Lode& lode) {
  if (std::exchange(lode.known, true)) return;
  next.veins.push_back({in.id, lode.is});
}

/// Once a second: what can be seen without digging.
void Simulation::World::lookForOre() {
  const auto look = [&](Land& in, DVec3 from) {
    survey(in, from);
    for (Lode& l : in.veins)
      if (l.open && !l.known && length(l.is.middle - from) < kSeen) find(in, l);
  };
  for (const entt::entity e : players) look(on(e), registry.get<Player>(e).walk.at());
  for (auto& in : lands)
    if (in->watched) look(*in, *in->watched);
}

/// Before it is dug: goes through what the cut will take in small steps. Only
/// natural rock counts, and rock that a cut left standing.
std::array<double, 2> Simulation::World::mine(Land& in, const Cut& cut) {
  std::array<double, 2> out{};
  if (cut.add || cut.paint || cut.undo || !in.ground) return out;
  const double reach = double(cut.radius) * (cut.shape == Cut::Shape::Ball ? 1 : 1.7321) + 0.5;
  survey(in, cut.at);
  std::vector<Lode*> near;
  for (Lode& l : in.veins)
    if (length(l.is.middle - cut.at) < l.is.reach() + reach) near.push_back(&l);
  if (near.empty()) return out;
  const int n = std::clamp(int(std::ceil(2 * reach / 0.25)), 4, 32);
  const double step = 2 * reach / n;
  const Vec3 axes[3] = {cut.turn.turn({1, 0, 0}), cut.turn.turn({0, 1, 0}), cut.turn.turn({0, 0, 1})};
  for (int i = 0; i < n * n * n; ++i) {
    const DVec3 off = DVec3{(i % n + 0.5) * step - reach, (i / n % n + 0.5) * step - reach, (i / n / n + 0.5) * step - reach};
    // How far outside of it. A stamp is taken as a ball.
    double outside = length(off) - cut.radius;
    if (cut.shape == Cut::Shape::Box) {
      outside = -1e9;
      for (const Vec3& a : axes) outside = std::max(outside, std::abs(dot(off, DVec3(a))) - cut.radius);
    }
    if (outside > 0.45) continue;
    const DVec3 at = cut.at + off;
    for (Lode* l : near) {
      if (l->is.share(at) < 0.5 || !in.ground->solid(at) || !in.ground->natural(at)) continue;
      find(in, *l);
      if (outside <= 0) out[kindOf(l->is)] += step * step * step;
      break;
    }
  }
  return out;
}

/// Most of a vein is poor rock. What is left are lumps that one can carry.
void Simulation::World::crumble(Land& in, const Cut& cut, const std::array<double, 2>& ore) {
  constexpr double kEach = 0.5;
  constexpr size_t kAtOnce = 12, kMost = 400;
  for (size_t kind = 0; kind < ore.size(); ++kind) {
    double& left = in.crumbs[kind];
    left = std::min(left + ore[kind], kEach * kAtOnce);
    for (size_t k = 0; left >= kEach && k < kAtOnce && registry.storage<Loose>().size() < kMost; ++k) {
      left -= kEach;
      const float turn = float(k) * 2.39996f, wide = 0.2f + 0.05f * std::sin(turn * 3);
      LooseSpec lump;
      const float far = std::min(cut.radius * 0.5f, 1.5f) * std::sqrt((float(k) + 0.5f) / float(kAtOnce));
      const Vec3 up = in.up(cut.at), side = normalized(cross(std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}, up)), front = cross(up, side);
      lump.pose = {cut.at + DVec3((side * std::cos(turn) + front * std::sin(turn)) * far), Quat{}};
      const Vec3 half{wide, wide * 0.8f, wide * 1.15f};
      constexpr float kGolden = 1.618f, kUnit = 0.5257f;
      for (int s = 0; s < 4; ++s) {
        const float a = s & 1 ? kUnit : -kUnit, b = (s & 2 ? kUnit : -kUnit) * kGolden;
        for (const Vec3& p : {Vec3{0, a, b}, Vec3{a, b, 0}, Vec3{b, 0, a}}) lump.hull.push_back({p.x * half.x, p.y * half.y, p.z * half.z});
      }
      lump.density = 1100, lump.friction = 0.9f;
      const EntityId id = loose(in, lump);
      if (!id) return;
      Guise look{.form = Guise::Form::Ball, .sides = half * 2.0f};
      look.surface.color = kind == kCopper ? Vec3{0.09f, 0.24f, 0.18f} : Vec3{0.21f, 0.09f, 0.05f};
      look.surface.metallic = 0.1f, look.surface.roughness = 0.88f;
      guises[id] = look;
    }
  }
}

std::vector<Vein> Simulation::veins(WorldId on) const {
  std::vector<Vein> out;
  if (const Land* in = world_->land(on))
    for (const Lode& l : in->veins)
      if (l.known) out.push_back(l.is);
  return out;
}

std::vector<OreSpot> Simulation::lodes(DVec3 round, WorldId on) {
  std::vector<OreSpot> out;
  Land* in = world_->land(on);
  if (!in) return out;
  world_->survey(*in, round);
  for (const Lode& l : in->veins) out.push_back({l.is, l.known});
  std::ranges::sort(out, {}, [&](const OreSpot& s) { return length(s.vein.middle - round); });
  return out;
}

}  // namespace forge
