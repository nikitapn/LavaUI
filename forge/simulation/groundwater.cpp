// Water in the ground: how high it stands, and how it comes into what was dug.
#include <algorithm>
#include <cmath>
#include <numbers>

#include "world.hpp"

namespace forge {

namespace {
/// How far from a river the ground is wet by it, and how much lower the water
/// stands for each metre on the way.
constexpr double kReach = 160, kFalls = 0.04;
/// Everywhere else it stands so far down, where there is rain, m.
constexpr double kRain = 35;
/// How deep a water well can be, how far it goes into the water, m; the most
/// its pump gives, m3/s; and how little of what a pit gets comes into a narrow
/// hole.
constexpr double kDeepest = 60, kInto = 10, kPumps = 0.05, kNarrow = 0.3;
/// Less is a puddle, m.
constexpr double kDeep = 0.3;
/// Two that were dug so near are one pit, m.
constexpr double kOnePit = 5;
constexpr size_t kMostPits = 200;
/// Taking water out of the ground lowers it there: by a metre for so many m3,
/// so many seconds until most of it is back, and so far off it is felt.
constexpr double kStores = 12, kReturns = 300, kFelt = 25;
constexpr double kMostFlow = 0.15;
/// Where none is, m over the datum.
constexpr double kDry = -1e6;

/// How easily water comes through, m3/s for each metre that it stands higher.
double soaks(Rock is) {
  switch (is) {
    case Rock::Sandstone: return 0.048;
    case Rock::Soil: return 0.036;
    case Rock::Limestone: return 0.030;
    case Rock::Clay: return 0.009;
    case Rock::Granite: return 0.004;
    default: return 0.0025;
  }
}
}  // namespace

bool sound(const Seep& s) {
  const auto within = [](double v, double lo, double hi) { return v >= lo && v <= hi; };
  return within(length(s.at), 0, 1e8) && within(s.drawn, 0, 1000) && within(s.table, -1e8, 1e8) && within(s.through, 0, 1) && within(s.flow, 0, kMostFlow);
}

double Simulation::World::height(const Land& in, DVec3 p) const { return in.settings.planetRadius > 0 ? length(p) - in.settings.planetRadius : p.y; }

/// The top of the ground round about. Water that runs is only known where
/// somebody watches it, so these are watched for a second before they count.
void Simulation::World::lookRound(Land& in, const Seep& s) {
  Around& a = in.around.emplace(Around{s.at, {}, {}});
  const DVec3 up(in.up(s.at));
  const DVec3 side = normalized(cross(std::abs(up.x) < 0.9 ? DVec3{1, 0, 0} : DVec3{0, 0, 1}, up)), front = cross(up, side);
  const auto look = [&](DVec3 off) {
    if (length(off) <= kReach) a.asked.push_back(off);
  };
  constexpr int kWays = 20;
  // Turned a little each time, for a river is easily missed.
  const double turned = std::fmod(double(tick / kTickRate) * 0.618034, 1);
  int ring = 0;
  for (const double far : {7.0, 11.0, 16.0, 23.0, 32.0, 45.0, 64.0, 90.0, 125.0, kReach}) {
    for (int k = 0; k < kWays; ++k) {
      const double way = (k + turned + 0.5 * (ring & 1)) * 2 * std::numbers::pi / kWays;
      look((side * std::cos(way) + front * std::sin(way)) * far);
    }
    ++ring;
  }
  // Where water was the last time, and whether there is some nearer that way.
  if (const DVec3 to = s.from - s.at; s.looked && length(to) > 1) {
    const DVec3 flat = to - up * dot(to, up), aside = cross(up, flat);
    for (int k = 0; k < 10; ++k)
      for (const double lean : {-0.3, 0.0, 0.3})
        if (k || lean == 0) look((flat + aside * lean) * (1 - 0.06 * k));
  }
}

/// Some of them each tick: all in one would take as long as a tick may.
void Simulation::World::lookOn(Land& in) {
  if (!in.around || !in.ground) return;
  Around& a = *in.around;
  const double here = height(in, a.at);
  for (int k = 0; k < 8 && !a.asked.empty(); ++k) {
    const DVec3 off = a.asked.back();
    a.asked.pop_back();
    DVec3 over = a.at + off;
    over = over + DVec3(in.up(over)) * (here + 150 - height(in, over));
    if (const auto top = in.ground->along(over, in.up(over) * -1.0f)) a.tops.push_back({*top + DVec3(in.up(over)) * 0.05, length(off)});
  }
}

/// How high the water stands by all that, and what the rock lets through.
void Simulation::World::soak(Land& in, const Around& round, Seep& s) {
  s.table = kDry, s.through = 0, s.from = s.at;
  const DVec3 up(in.up(s.at));
  const double here = height(in, s.at);
  std::vector<double> tops;
  for (const auto& [top, far] : round.tops) {
    const double high = height(in, top);
    if (far <= 64 && tops.size() < 140) tops.push_back(high);
    const auto wet = in.water->at(top);
    if (!wet || wet->over < kDeep) continue;
    if (const double by = high + wet->over - far * kFalls; by > s.table) s.table = by, s.from = top;
  }
  if (tops.empty()) return;
  // As high as the ground round about it is, and no higher: over that it runs
  // off. Up to half of the places may be in a pit or in a river.
  std::ranges::nth_element(tops, tops.begin() + long(tops.size() / 2));
  const double ground = tops[tops.size() / 2];
  s.table = std::min(s.table, ground - 0.3);
  if (!in.settings.airless) s.table = std::max(s.table, ground - kRain);
  const Geology& rock = geology(in);
  int looks = 0;
  for (double h = here; h < s.table && looks < 200; h += 0.5, ++looks) s.through += soaks(rock.at(s.at + up * (h - here), std::max(ground - h, 0.0)));
  if (looks) s.through /= looks;
}

/// How high the water stands there, with what all others took.
double Simulation::World::stands(const Land& in, const Seep& s) const {
  double high = s.table;
  const DVec3 up(in.up(s.at));
  const auto took = [&](const Seep& other) {
    // However deep.
    const DVec3 off = other.at - s.at;
    if (const double far = length(off - up * dot(off, up)); other.drawn > 0 && length(off) < 5 * kFelt + kDeepest) high -= other.drawn * std::exp(-far / kFelt);
  };
  for (const Seep& other : in.seeps) took(other);
  for (const auto [e, well, is] : registry.view<WaterWell, On>().each())
    if (is.on == in.id) took(well.round);
  return high;
}

void Simulation::World::drain(Seep& s, double seconds) { s.drawn = std::max(0.0, s.drawn + (s.flow / kStores - s.drawn / kReturns) * seconds); }

/// What somebody dug is a pit from now on, by its deepest place.
void Simulation::World::pitAt(Land& in, const Cut& cut) {
  const DVec3 up(in.up(cut.at));
  if (cut.add || cut.undo) {
    // Filled a little it is less deep, and filled up it is none.
    const double far = cut.undo ? 1e9 : cut.radius * 1.7321 + 2;
    std::erase_if(in.seeps, [&](Seep& s) {
      if (length(s.at - cut.at) > far || !in.ground->solid(s.at)) return false;
      in.springsChanged = true;
      for (double h = 0.5; h <= 4; h += 0.5)
        if (const DVec3 p = s.at + DVec3(in.up(s.at)) * h; !in.ground->solid(p)) return s.at = p, s.looked = false, false;
      return true;
    });
    return;
  }
  if (cut.paint || in.ground->solid(cut.at)) return;
  const auto bottom = in.ground->along(cut.at, Vec3(up) * -1.0f);
  if (!bottom || length(*bottom - cut.at) > 60) return;
  const DVec3 at = *bottom + up * 0.2;
  for (Seep& s : in.seeps) {
    const DVec3 off = at - s.at;
    const double higher = dot(off, up);
    if (length(off - up * higher) > kOnePit || std::abs(higher) > 30) continue;
    if (higher < -0.1) s.at = at, s.looked = false;
    return;
  }
  if (in.seeps.size() < kMostPits) in.seeps.emplace_back().at = at;
}

/// Once a second. One place a time looks round, those first that never did.
void Simulation::World::seep(Land& in) {
  if (!in.water || in.waterStopped || !in.ground) return;
  std::vector<Seep*> all;
  for (Seep& s : in.seeps) all.push_back(&s);
  for (const auto [e, well, is] : registry.view<WaterWell, On>().each())
    if (is.on == in.id) all.push_back(&well.round);
  if (in.around)
    for (Seep* s : all)
      if (s->at == in.around->at) soak(in, *in.around, *s), s->looked = true;
  in.around.reset();
  if (!all.empty()) {
    const auto anew = std::ranges::find(all, false, &Seep::looked);
    const size_t turn = size_t(tick / kTickRate) % std::max<size_t>(all.size(), 10);
    if (anew != all.end()) lookRound(in, **anew);
    else if (turn < all.size()) lookRound(in, *all[turn]);
  }
  for (Seep& s : in.seeps) {
    const double bottom = height(in, s.at);
    // What was dug a moment ago the water does not know yet.
    const auto wet = in.water->at(s.at);
    const double head = stands(in, s) - bottom - std::max(wet ? wet->over : 0.0, 0.0);
    // Once full it is left alone until some is missing, or the water would
    // never rest.
    double flow = head > (s.flow > 0 ? 0.03 : 0.15) ? std::min(s.through * head, kMostFlow) : 0;
    if (flow < 0.0005) flow = 0;
    if ((flow > 0) != (s.flow > 0) || std::abs(flow - s.flow) > 0.05 * s.flow) s.flow = flow, in.springsChanged = true;
    drain(s, 1);
  }
}

/// It drills until it stands well in the water, and pumps from then on, into a
/// tank of its own that presses it into the pipes.
void Simulation::World::pumpWells(double seconds) {
  constexpr double kSpeed = PartDef::kDrills;
  for (const auto [e, well, sump, plumbing, machine] : registry.view<WaterWell, Sump, Plumbing, Machine>().each()) {
    Land& in = on(e);
    Seep& s = well.round;
    MachineState& m = machine.state;
    const Motor* motor = registry.try_get<Motor>(e);
    const DVec3 top = plumbing.spec.at;
    const double ground = height(in, top);
    const bool runs = m.on && in.water && (!motor || motor->speed >= 0.9);
    s.flow = 0;
    if (s.looked) {
      const double high = stands(in, s), end = s.table > kDry ? std::clamp(ground - s.table + kInto, kInto, kDeepest) : kDeepest;
      if (runs && well.depth < end) {
        const double before = std::exchange(well.depth, std::min(well.depth + kSpeed * seconds, end));
        bite(in, top, well.turn, before, well.depth);
      } else if (runs) {
        // The last metre is for the pump itself.
        const double head = high - (ground - well.depth) - 1;
        s.flow = std::clamp(s.through * kNarrow * head, 0.0, kPumps);
        s.flow = std::min(s.flow, std::max(0.0, sump.holds - sump.held) / seconds);
        sump.held += s.flow * seconds;
      }
      const double down = ground - high;
      m.pressure = float(down < kDeepest ? std::round(std::max(down, 0.0) * 10) / 10 : 0);
    }
    drain(s, seconds);
    // Smooth, for it is given by the litre and taken in gulps.
    well.gives += (s.flow - well.gives) * std::min(1.0, seconds / 2);
    m.flow = float(std::round(well.gives * 1e4) / 1e4);
    m.head = float(std::round(well.depth * 10) / 10);
  }
}

std::vector<Seep> Simulation::seeps(WorldId on) const {
  const Land* in = world_->land(on);
  return in ? in->seeps : std::vector<Seep>{};
}

}  // namespace forge
