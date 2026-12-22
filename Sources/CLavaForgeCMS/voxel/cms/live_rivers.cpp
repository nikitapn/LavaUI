#include "voxel/cms/live_rivers.hpp"

#include <algorithm>
#include <cmath>

namespace cms {
namespace {
using Direction = PlanetAsset::Direction;
// River brought to life on each side of an edit, and by each move upstream.
constexpr double kReach = 120, kGrow = 100;
constexpr size_t kMaxBalls = 48; // of one stretch: about 5 km upstream
constexpr double kColumn = 0.6;  // between filled points, under a 1 m column
constexpr double kBanks = 20;    // metres past the banks where its water may wander
constexpr double kSettle = 5;    // seconds between looks at the balance
constexpr double kSmooth = 4;    // seconds a drain's reading is averaged over

double distance(const Direction& a, const Direction& b) {
  return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}
Direction exact(const vec3& p) { return {double(p.x), double(p.y), double(p.z)}; }
vec3 rounded(const Direction& p) { return vec3(float(p[0]), float(p[1]), float(p[2])); }
} // namespace

LiveRivers::LiveRivers(const RiverNetwork& network) : network_(network) {
  for (const auto& r : network.reaches()) {
    Ball b{position(network.sections()[r.first + r.count / 2]), 0};
    for (u32 i = 0; i < r.count; ++i)
      b.radius = std::max(b.radius, distance(b.centre, position(network.sections()[r.first + i])));
    bounds_.push_back(b);
  }
}

LiveRivers::Direction LiveRivers::position(const RiverNetwork::Section& s) const {
  const double r = network_.radius() + s.level;
  return {s.direction[0] * r, s.direction[1] * r, s.direction[2] * r};
}

bool LiveRivers::inside(const Direction& p) const {
  for (const auto& s : stretches_)
    for (const Ball& b : s.balls)
      if (distance(b.centre, p) < b.radius) return true;
  return false;
}

const LiveRivers::Run* LiveRivers::runAt(const std::vector<Run>& runs, u32 reach, u32 section) const {
  for (const Run& r : runs)
    if (r.reach == reach && r.first <= section && section <= r.last) return &r;
  return nullptr;
}

double LiveRivers::lostAt(u32 reach, u32 section) const {
  double lost = 0;
  for (const auto& s : losses_)
    if (s.reach == reach && s.first <= section && section <= s.last) lost += s.lost;
  return lost;
}

void LiveRivers::clear() {
  stretches_.clear();
  live_.clear();
  sources_.clear();
  drains_.clear();
  losses_.clear();
  tilesThen_.clear();
  wake();
}

void LiveRivers::Stretch::add(const vec3& lo, const vec3& hi) {
  for (const auto& [a, b] : edits)
    if (hlslpp::all(a <= lo) && hlslpp::all(hi <= b)) return;
  if (edits.size() >= 64) {
    // A long stroke. Looking for edits in it gets coarser.
    for (const auto& [a, b] : edits) edits[0].first = hlslpp::min(edits[0].first, a), edits[0].second = hlslpp::max(edits[0].second, b);
    edits.resize(1);
  }
  edits.emplace_back(lo, hi);
}

LiveRivers::Touch LiveRivers::edit(const vec3& lo, const vec3& hi) {
  const Direction a = exact(lo), b = exact(hi);
  const Direction centre{(a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2};
  const double half = distance(a, b) / 2;
  if (!(half < 500)) return Touch::none; // no brush, but the whole volume
  // A stroke is many edits: one that leaves river to spare on both sides
  // belongs to the stretch it is in, whether or not it meets the river.
  Stretch* in = nullptr;
  for (auto& s : stretches_)
    for (const Ball& ball : s.balls) {
      const double d = distance(ball.centre, centre) + half;
      if (d < ball.radius) in = &s;
      if (d + 0.5 * kReach < ball.radius) {
        s.add(lo, hi);
        wake();
        return Touch::known;
      }
    }
  bool touches = false;
  for (u32 k = 0; k < bounds_.size() && !touches; ++k) {
    if (distance(bounds_[k].centre, centre) > bounds_[k].radius + half + 50) continue;
    const auto& r = network_.reaches()[k];
    for (u32 i = 0; i < r.count && !touches; ++i) {
      const auto& s = network_.sections()[r.first + i];
      const Direction p = position(s);
      double d2 = 0;
      for (u32 c = 0; c < 3; ++c) {
        const double d = std::max({a[c] - p[c], p[c] - b[c], 0.0});
        d2 += d * d;
      }
      // The next section is a few metres on: a box between two still counts.
      const double near = std::max(RiverNetwork::halfWidth(s.area), 4.0f) + 2.0;
      touches = d2 < near * near;
    }
  }
  if (!touches && !in) return Touch::none;
  wake();
  if (!touches) {
    in->add(lo, hi);
    return Touch::known;
  }
  stretches_.push_back({{{centre, half + kReach}}, {{lo, hi}}});
  return Touch::fresh;
}

LiveRivers::Orders LiveRivers::update(const Lake& lake) {
  const auto& reaches = network_.reaches();
  const auto& sections = network_.sections();
  std::vector<Run> runs;
  HashMap<u64, bool> lakes; // by section
  const auto underLake = [&](u32 reach, u32 i) {
    const u32 at = reaches[reach].first + i;
    const auto [it, added] = lakes.try_emplace(at, false);
    if (added) it->second = lake && lake(rounded(position(sections[at])));
    return it->second;
  };
  for (u32 k = 0; k < reaches.size(); ++k) {
    bool near = false;
    for (const auto& s : stretches_)
      for (const Ball& b : s.balls) near |= distance(b.centre, bounds_[k].centre) < b.radius + bounds_[k].radius;
    if (!near) continue;
    const auto& r = reaches[k];
    for (u32 i = 0; i < r.count; ++i) {
      if (!inside(position(sections[r.first + i])) || underLake(k, i)) continue;
      const u32 first = i;
      while (i + 1 < r.count && inside(position(sections[r.first + i + 1])) && !underLake(k, i + 1)) ++i;
      // It grazes the ball: a source right above a drain.
      if (i + 1 < r.count && i - first < 4) continue;
      runs.push_back({k, first, i, false});
    }
  }
  for (Run& run : runs) {
    const auto& r = reaches[run.reach];
    if (run.last + 1 < r.count) run.drains = !underLake(run.reach, run.last + 1);
    else run.drains = r.into != RiverNetwork::none && !runAt(runs, r.into, r.at) && !underLake(r.into, r.at);
  }

  std::vector<Source> sources;
  for (const Run& run : runs) {
    const auto& s = sections[reaches[run.reach].first + run.first];
    const double flow = std::min(RiverNetwork::flow(s.area), HybridWater::kMaxSpringFlow);
    Source source{run.reach, run.first, flow, s.level};
    for (const Source& old : sources_)
      if (old.reach == source.reach && old.section == source.section) source = old;
    sources.push_back(source);
  }
  // What each drain gets when all is well: every source upstream of it.
  std::vector<Drain> drains;
  for (const Run& run : runs)
    if (run.drains) drains.push_back({run.reach, run.last, 0, 0});
  for (const Source& s : sources)
    for (const Run* run = runAt(runs, s.reach, s.section); run;) {
      if (run->drains) {
        for (Drain& d : drains)
          if (d.reach == run->reach && d.section == run->last) d.flow += s.flow;
        break;
      }
      const auto& r = reaches[run->reach];
      run = run->last + 1 == r.count && r.into != RiverNetwork::none ? runAt(runs, r.into, r.at) : nullptr;
    }
  for (Drain& d : drains) {
    d.lost = std::min(d.flow, lostAt(d.reach, d.section));
    d.arriving = d.flow - d.lost;
    for (const Drain& old : drains_)
      if (old.reach == d.reach && old.section == d.section)
        d.arriving = std::min(old.arriving, d.flow), d.lost = std::min(old.lost, d.flow);
  }

  Orders out;
  for (const Run& run : runs)
    for (u32 i = run.first; i < run.last; ++i) {
      const Run* old = runAt(live_, run.reach, i);
      if (!old || i + 1 > old->last) cover(run.reach, i, i + 1, out.fill);
    }
  // Closer than a tile is wide, along the river and across.
  for (const Run& run : runs)
    for (u32 i = run.first; i <= run.last; ++i) {
      const auto& s = sections[reaches[run.reach].first + i];
      const Direction p = position(s);
      const double wide = s.half + kBanks;
      for (double x = -wide; x <= wide; x += 8)
        out.streams.push_back(rounded({p[0] + x * float(s.side.x), p[1] + x * float(s.side.y), p[2] + x * float(s.side.z)}));
    }
  for (const Run& old : live_)
    for (u32 i = old.first; i < old.last; ++i) {
      const Run* run = runAt(runs, old.reach, i);
      if (run && i + 1 <= run->last) continue;
      // All of its bed: running water spreads wider than resting.
      const auto &a = sections[reaches[old.reach].first + i], &b = sections[reaches[old.reach].first + i + 1];
      const Direction p = position(a), q = position(b);
      const double wide = std::max(a.half, b.half) + kBanks;
      const int along = std::max(1, int(std::ceil(distance(p, q) / kColumn)));
      for (int j = 0; j < along; ++j)
        for (double x = -wide; x <= wide; x += kColumn) {
          const double t = double(j) / along;
          Direction at;
          const vec3 side = a.side * float(1 - t) + b.side * float(t);
          const double s[3] = {double(side.x), double(side.y), double(side.z)};
          for (u32 c = 0; c < 3; ++c) at[c] = std::lerp(p[c], q[c], t) + x * s[c];
          out.empty.push_back(rounded(at));
        }
    }
  live_ = std::move(runs);
  sources_ = std::move(sources);
  drains_ = std::move(drains);
  spreadLosses();
  tilesThen_.clear();
  wake();

  for (const Source& s : sources_)
    out.springs.push_back({rounded(position(sections[reaches[s.reach].first + s.section])),
                           std::max(1e-6, s.flow - s.lost)}); // one without flow would be dropped
  for (const Drain& d : drains_) out.drains.push_back(drainLine(d));
  return out;
}

void LiveRivers::spreadLosses() {
  losses_.clear();
  for (Source& s : sources_) s.lost = 0;
  const auto& reaches = network_.reaches();
  for (const Drain& d : drains_) {
    if (!(d.lost > 0)) continue;
    for (u32 reach = d.reach, i = d.section; reach != RiverNetwork::none;) {
      const auto& r = reaches[reach];
      const Run* next = nullptr;
      for (const Run& run : live_)
        if (run.reach == reach && run.first > i && (!next || run.first < next->first)) next = &run;
      losses_.push_back({reach, i, next ? next->first : r.count - 1, float(d.lost), false});
      if (next) {
        for (Source& s : sources_)
          if (s.reach == reach && s.section == next->first) s.lost = std::min(s.flow, s.lost + d.lost);
        break;
      }
      if (r.into == RiverNetwork::none || runAt(live_, r.into, r.at)) break;
      reach = r.into, i = r.at;
    }
  }
}

bool LiveRivers::observe(const Readings& r, const Edited& edited) {
  if (!active() || !(r.seconds > 0)) return false;
  bool due = false;
  if (r.levels.size() == sources_.size())
    for (size_t k = 0; k < sources_.size(); ++k) {
      Source& s = sources_[k];
      const auto& reach = network_.reaches()[s.reach];
      const auto& at = network_.sections()[reach.first + s.section];
      const float margin = std::max(0.8f, RiverNetwork::depth(at.area));
      s.over = r.levels[k] > s.level + margin ? s.over + r.seconds : 0;
      if (s.over < 2 || s.section == 0) continue;
      const Direction p = position(at);
      Stretch* nearest = nullptr;
      double best = INFINITY;
      for (Stretch& stretch : stretches_)
        for (const Ball& b : stretch.balls)
          if (const double d = distance(b.centre, p) - b.radius; d < best) best = d, nearest = &stretch;
      if (nearest->balls.size() >= kMaxBalls) continue;
      nearest->balls.push_back({p, kGrow});
      due = true;
    }

  double passing = 0;
  for (const Source& s : sources_) passing += s.flow - s.lost;
  if (r.drained.size() == drains_.size())
    for (size_t k = 0; k < drains_.size(); ++k) {
      Drain& d = drains_[k];
      const double now = std::min(d.flow, r.drained[k] / r.seconds);
      d.arriving += (now - d.arriving) * (1 - std::exp(-r.seconds / kSmooth));
      // Some always soaks into the banks. In steps, as each redraws the rivers.
      const double part = d.flow > 0 ? d.arriving / d.flow : 1;
      const double lost = part > 0.85 ? 0 : part < 0.03 ? 1 : 1 - part;
      if (std::abs(lost - d.lost / std::max(d.flow, 1e-9)) > 0.08 || (lost == 0) != (d.lost == 0) ||
          (lost == 1 && d.lost < d.flow)) {
        d.lost = lost * d.flow;
        due = true;
      }
    }

  clock_ += r.seconds;
  // Tile by tile: while a pit fills from a channel that empties, the flood as
  // a whole holds the same. The waves of a settled river move about a quarter
  // of its flow between tiles, one that finds a new way several times all.
  if (clock_ >= kSettle) {
    double moved = tilesThen_.empty() ? INFINITY : 0;
    for (size_t i = 0; i < r.tiles.size(); ++i)
      moved += std::abs(r.tiles[i] - (i < tilesThen_.size() ? tilesThen_[i] : 0));
    const bool still = !due && !r.splashing && moved < 0.35 * passing * clock_ + 0.2;
    calm_ = still ? calm_ + 1 : 0;
    tilesThen_ = r.tiles;
    clock_ = 0;
  }
  if (steady() && edited)
    due |= std::erase_if(stretches_, [&](const Stretch& s) {
      for (const auto& [lo, hi] : s.edits) {
        const vec3 size = hi - lo;
        const int n[3] = {std::clamp(int(size.x) + 1, 2, 16), std::clamp(int(size.y) + 1, 2, 16),
                          std::clamp(int(size.z) + 1, 2, 16)};
        for (int z = 0; z <= n[2]; ++z)
          for (int y = 0; y <= n[1]; ++y)
            for (int x = 0; x <= n[0]; ++x)
              if (edited(lo + size * vec3(float(x) / n[0], float(y) / n[1], float(z) / n[2]))) return false;
      }
      return true;
    }) > 0;
  return due;
}

RiverChanges LiveRivers::changes() const {
  RiverChanges out{losses_};
  for (const Run& r : live_) {
    // The two surfaces overlap by a section, over the source's boil and the
    // drain's fall. At a shore or a confluence there is neither.
    const u32 first = r.first ? r.first + 1 : 0, last = r.drains ? r.last - 1 : r.last + 1;
    if (last > first) out.spans.push_back({r.reach, first, last, 0, true});
  }
  return out;
}

// Points at the resting water's surface, close enough to meet every column.
void LiveRivers::cover(u32 reach, u32 first, u32 last, std::vector<vec3>& out) const {
  const auto& r = network_.reaches()[reach];
  const auto &a = network_.sections()[r.first + first], &b = network_.sections()[r.first + last];
  const float dropA = RiverNetwork::drop(a.area, float(lostAt(reach, first))),
              dropB = RiverNetwork::drop(b.area, float(lostAt(reach, last)));
  const auto point = [&](const RiverNetwork::Section& s, double x, double h) {
    Direction p;
    const double side[3] = {double(s.side.x), double(s.side.y), double(s.side.z)};
    for (u32 c = 0; c < 3; ++c) p[c] = s.direction[c] + x * s.half / network_.radius() * side[c];
    const double l = (network_.radius() + h) / std::hypot(p[0], p[1], p[2]);
    return Direction{p[0] * l, p[1] * l, p[2] * l};
  };
  constexpr u32 n = RiverNetwork::samples;
  const int along = std::max(1, int(std::ceil(distance(position(a), position(b)) / kColumn)));
  const int across = std::max(1, int(std::ceil(2 * std::max(a.half, b.half) / kColumn)));
  for (int j = 0; j <= across; ++j) {
    const double x = 2.0 * j / across - 1;
    const double at = (x + 1) / 2 * (n - 1);
    const u32 k = std::min(u32(at), n - 2);
    const double f = at - k;
    const auto sample = [&](const RiverNetwork::Section& s, float drop, double& depth) {
      const double h = std::lerp(double(RiverNetwork::surface(s, k)), double(RiverNetwork::surface(s, k + 1)), f) - drop;
      depth = h - std::lerp(double(s.ground[k]), double(s.ground[k + 1]), f);
      return h;
    };
    double depthA, depthB;
    const Direction p = point(a, x, sample(a, dropA, depthA)), q = point(b, x, sample(b, dropB, depthB));
    for (int i = 0; i <= along; ++i) {
      const double t = double(i) / along;
      if (std::lerp(depthA, depthB, t) < 0.02) continue;
      out.push_back(rounded({std::lerp(p[0], q[0], t), std::lerp(p[1], q[1], t), std::lerp(p[2], q[2], t)}));
    }
  }
}

// A strip across the river, wide enough for some of a flood past its banks
// and three columns long, so that fast water cannot step over it.
HybridWater::Drain LiveRivers::drainLine(const Drain& d) const {
  const auto& r = network_.reaches()[d.reach];
  const auto& s = network_.sections()[r.first + d.section];
  const auto& before = network_.sections()[r.first + (d.section ? d.section - 1 : 0)];
  const Direction p = position(s), q = position(before);
  const double l = std::max(1e-6, distance(p, q));
  const double wide = s.half + kBanks;
  const double side[3] = {double(s.side.x), double(s.side.y), double(s.side.z)};
  HybridWater::Drain out;
  for (double y = -2; y <= 2; y += kColumn)
    for (double x = -wide; x <= wide; x += kColumn) {
      Direction at;
      for (u32 c = 0; c < 3; ++c) at[c] = p[c] + x * side[c] + y * (p[c] - q[c]) / l;
      out.push_back(rounded(at));
    }
  return out;
}

} // namespace cms
