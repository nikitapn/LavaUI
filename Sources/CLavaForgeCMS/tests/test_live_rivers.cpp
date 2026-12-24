// Rivers coming to life around an edit (live_rivers.hpp), on a small baked
// planet with the flood solver running them.

#include "headless_gpu.hpp"

#include "voxel/cms/erosion_refine.hpp"
#include "voxel/cms/live_rivers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <unistd.h>

using namespace cms;

namespace {
constexpr double kRadius = 2000;

struct World {
  std::string path = std::filesystem::temp_directory_path() / ("live_rivers_" + std::to_string(getpid()) + ".planet");
  std::optional<PlanetAsset> asset;
  std::optional<RiverNetwork> network;
  u32 reach = 0, section = 0; // where the pit goes
  World() {
    const erosion::SphereGrid grid{PlanetAsset::cells << 2, kRadius};
    erosion::Params params;
    params.steps = 60;
    const auto result = erosion::erode(grid, erosion::synthetic(grid, params), params);
    const auto flow = erosion::flowOf(grid, erosion::snapshot(grid, params, result), 2);
    PlanetAsset::bake(path, kRadius, 2, [&](PlanetAsset::Direction d) { return grid.sample(result.elevation, d); },
                      std::cref(flow));
    asset.emplace(path);
    network.emplace(*asset, 0, 2e4);
    // The largest river in a gentle valley.
    float best = 0;
    for (u32 k = 0; k < network->reaches().size(); ++k) {
      const auto& r = network->reaches()[k];
      if (r.count < 50) continue;
      for (u32 i = 25; i + 25 < r.count; ++i) {
        // Running water all along: where it backs up behind a lip it is a
        // lake, which these tests have none of.
        float steepest = 0;
        bool runs = true;
        for (u32 j = i - 25; j <= i + 25; ++j) {
          const auto& q = network->sections()[r.first + j];
          const float low = *std::min_element(q.ground.begin() + 1, q.ground.end() - 1);
          runs &= q.level - low < 1.5f * RiverNetwork::depth(q.area) + 0.5f;
          if (j + 8 >= i && j <= i + 8) steepest = std::max(steepest, q.slope);
        }
        if (!runs) continue;
        const float area = network->sections()[r.first + i].area;
        if (steepest < 0.3f && network->sections()[r.first + i].slope > 0.02f && area > best) best = area, reach = k, section = i;
      }
    }
  }
  // for the log
  void print() const {
    const auto& s = at(reach, section);
    std::printf("[live] %zu reaches; digging in a river of %.2f km^2, slope %.3f, %.0f m up\n", network->reaches().size(),
                s.area * 1e-6, s.slope, s.level);
  }
  ~World() { std::filesystem::remove(path); }
  const RiverNetwork::Section& at(u32 r, u32 i) const { return network->sections()[network->reaches()[r].first + i]; }
  vec3 point(const RiverNetwork::Section& s, double up = 0) const {
    const double l = kRadius + s.level + up;
    return vec3(float(s.direction[0] * l), float(s.direction[1] * l), float(s.direction[2] * l));
  }
  float ground(const vec3& p) const {
    const double d[3] = {double(p.x), double(p.y), double(p.z)}, l = std::hypot(d[0], d[1], d[2]);
    if (!(l > 1)) return -float(kRadius);
    u32 axis = std::abs(d[1]) > std::abs(d[0]) ? 1 : 0;
    if (std::abs(d[2]) > std::abs(d[axis])) axis = 2;
    const double m = std::abs(d[axis]);
    return float(l - kRadius - asset->elevation(2 * axis + (d[axis] < 0), std::clamp(d[(axis + 1) % 3] / m, -1.0, 1.0),
                                                std::clamp(d[(axis + 2) % 3] / m, -1.0, 1.0), asset->levels() - 1));
  }
};
const World& world() {
  static const World w;
  return w;
}

// What the engine does with a LiveRivers, without its threads.
struct Host {
  const World& w = world();
  LiveRivers live{*w.network};
  std::optional<vec3> dug;
  float radius = 1;
  HybridWater water;
  u32 updates = 0;

  static HybridWater::Settings settings() {
    HybridWater::Settings s;
    s.planet = true;
    s.planetRadius = kRadius;
    s.scanMinY = -200;
    s.scanMaxY = 400;
    s.localSteps = true;
    s.filmLifetime = 3; // as the engine has it
    return s;
  }
  Host() : water([this](const vec3& p) { return density(p); }, settings(), &test::headless().ctx) {}
  float density(const vec3& p) const {
    const float g = w.ground(p);
    return dug ? std::max(g, radius - float(hlslpp::length(p - *dug))) : g;
  }
  // A round pit there, or none any more.
  void dig(std::optional<vec3> at) {
    const vec3 where = at ? *at : *dug;
    dug = at;
    const vec3 lo = where - vec3(radius), hi = where + vec3(radius);
    water.setDensity([this](const vec3& p) { return density(p); },
                     {double(lo.x) - 2, double(lo.y) - 2, double(lo.z) - 2},
                     {double(hi.x) + 2, double(hi.y) + 2, double(hi.z) + 2});
    if (live.edit(lo, hi) == LiveRivers::Touch::fresh) update();
  }
  // A thin wall across the river there, or none any more. Its middle is
  // `rise` over the river's bed: past 8 m it is a gate, open underneath.
  std::shared_ptr<const Solids> built;
  void wall(const RiverNetwork::Section& s, const RiverNetwork::Section& next, bool stands, float rise = 0) {
    const vec3 at = w.point(s), up = hlslpp::normalize(at);
    const vec3 across = hlslpp::normalize(hlslpp::cross(up, w.point(next) - at));
    Solids::Box b;
    for (int k = 0; k < 3; ++k) b.centre[k] = double(at[k]) + double(up[k]) * rise;
    b.axes = {across, up, hlslpp::normalize(hlslpp::cross(across, up))};
    b.half = {40, 8, 0.125f};
    const auto r = Solids::bounds(b);
    built = stands ? std::make_shared<const Solids>(std::vector<Solids::Box>{b}) : nullptr;
    water.setSolids(built);
    water.setDensity([this](const vec3& p) { return density(p); }, {{r[0] - 2, r[1] - 2, r[2] - 2, r[3] + 2, r[4] + 2, r[5] + 2}});
    if (live.edit(vec3(float(r[0]), float(r[1]), float(r[2])), vec3(float(r[3]), float(r[4]), float(r[5]))) ==
        LiveRivers::Touch::fresh)
      update();
  }
  void update() {
    ++updates;
    auto orders = live.update({});
    water.drainAt(orders.empty);
    water.fillTo(orders.fill);
    water.setStreams(orders.streams);
    water.setSprings(orders.springs);
    water.setDrains(orders.drains);
  }
  // Runs until it is steady; the seconds that took, or -1.
  double run(double seconds) {
    for (double t = 0; t < seconds; t += 0.25) {
      water.advance(5);
      const auto& s = water.stats();
      if (live.advance(0.25).due) update();
      if (live.observe({0.25, water.springLevels(), water.takeDrained(), water.swe().tileWater(), s.mpmParticles > 0},
                       [&](const vec3& p) {
                         return std::abs(density(p) - w.ground(p)) > 0.05f || (built && built->distance(p, 0.5f) < 0.5f);
                       }))
        update();
      if (!live.active() || live.steady()) return t + 0.25;
    }
    return -1;
  }
  double arriving() const {
    double q = 0;
    for (const auto& d : live.drains()) q += d.arriving;
    return q;
  }
  double expected() const {
    double q = 0;
    for (const auto& d : live.drains()) q += d.flow;
    return q;
  }
};
} // namespace

TEST(CmsLiveRivers, ReachesKnowWhereTheyJoin) {
  const auto& n = *world().network;
  u32 joins = 0;
  for (const auto& r : n.reaches()) {
    if (r.into == RiverNetwork::none) continue;
    ++joins;
    const auto& last = n.sections()[r.first + r.count - 1];
    const auto& to = n.sections()[n.reaches()[r.into].first + r.at];
    for (u32 c = 0; c < 3; ++c) ASSERT_EQ(last.direction[c], to.direction[c]);
    EXPECT_GT(to.area, last.area * 0.8f);
  }
  EXPECT_GT(joins, 10u);
}

TEST(CmsLiveRivers, OnlyAnEditAtARiverBringsItToLife) {
  const auto& w = world();
  LiveRivers live(*w.network);
  const auto& s = w.at(w.reach, w.section);
  const vec3 r(5.0f);
  EXPECT_EQ(live.edit(w.point(s, 60) - r, w.point(s, 60) + r), LiveRivers::Touch::none) << "in the air";
  EXPECT_FALSE(live.active());
  EXPECT_EQ(live.edit(w.point(s) - r, w.point(s) + r), LiveRivers::Touch::fresh);
  EXPECT_EQ(live.edit(w.point(s) - r, w.point(s) + r), LiveRivers::Touch::known) << "the same place again";
  const auto orders = live.update({});
  EXPECT_FALSE(orders.fill.empty());
  EXPECT_TRUE(orders.empty.empty());
  ASSERT_FALSE(live.sources().empty());
  ASSERT_FALSE(live.drains().empty());
  double in = 0, out = 0;
  for (const auto& q : live.sources()) in += q.flow;
  for (const auto& d : live.drains()) out += d.flow;
  EXPECT_NEAR(in, out, 1e-6);
  // Its sections leave the drawing, and only they.
  const vec3 eye = w.point(s);
  const auto rest = w.network->mesh(eye, 1e6), cut = w.network->mesh(eye, 1e6, live.changes());
  EXPECT_LT(cut.vertices.size(), rest.vertices.size());
  EXPECT_GT(cut.vertices.size(), rest.vertices.size() * 8 / 10);
  // Under a lake there is nothing to simulate.
  LiveRivers drowned(*w.network);
  drowned.edit(w.point(s) - r, w.point(s) + r);
  EXPECT_TRUE(drowned.update([](const vec3&) { return true; }).springs.empty());
}

// Water backing up to a source moves it upstream, and a drain that gets less
// leaves less in the river below it.
TEST(CmsLiveRivers, ReadingsMoveSourcesAndDryTheRiverBelow) {
  const auto& w = world();
  LiveRivers live(*w.network);
  const auto& s = w.at(w.reach, w.section);
  live.edit(w.point(s) - vec3(5.0f), w.point(s) + vec3(5.0f));
  live.update({});
  const auto source = [&] {
    for (const auto& q : live.sources())
      if (q.reach == w.reach) return q.section;
    return RiverNetwork::none;
  };
  const u32 before = source();
  ASSERT_GT(before, 0u);
  LiveRivers::Readings r;
  r.seconds = 0.5;
  r.tiles = {100};
  for (const auto& q : live.sources()) r.levels.push_back(q.level + (q.reach == w.reach ? 3 : 0));
  for (const auto& d : live.drains()) r.drained.push_back(d.flow * r.seconds);
  bool due = false;
  for (int i = 0; i < 6 && !due; ++i) due = live.observe(r, {});
  ASSERT_TRUE(due);
  const auto orders = live.update({});
  EXPECT_LT(source(), before);
  EXPECT_FALSE(orders.fill.empty()) << "the new stretch gets its water";
  EXPECT_TRUE(orders.empty.empty());

  r.levels.clear();
  for (const auto& q : live.sources()) r.levels.push_back(q.level);
  r.drained.assign(live.drains().size(), 0);
  for (int i = 0; i < 60; ++i) EXPECT_FALSE(live.observe(r, {})) << "the flood goes on as it was";
  double flow = 0, lost = 0;
  for (const auto& d : live.drains()) flow += d.flow, lost += d.lost;
  EXPECT_DOUBLE_EQ(lost, flow);

  // The river below dries from the drain down, at the pace of a flood wave.
  const auto drain = *std::find_if(live.drains().begin(), live.drains().end(), [&](const auto& d) { return d.reach == w.reach; });
  const auto& reach = w.network->reaches()[w.reach];
  const auto dryTo = [&] { // the first section below with over half its water
    for (const auto& l : live.changes().losses)
      if (l.reach == w.reach)
        for (u32 i = drain.section; i < reach.count; ++i)
          if (l.lost[i] < 0.5 * drain.flow) return i;
    return drain.section;
  };
  const auto metres = [&](u32 from, u32 to) {
    double sum = 0;
    for (u32 i = from; i < to; ++i) sum += hlslpp::length(w.point(w.at(w.reach, i + 1)) - w.point(w.at(w.reach, i)));
    return sum;
  };
  u32 redraws = 0;
  for (int i = 0; i < 32; ++i) redraws += live.advance(0.25).redraw;
  const u32 early = dryTo();
  // Who lies in it is told where the wave has been, and nowhere else.
  const auto told = [&](const std::vector<std::array<float, 6>>& boxes, u32 section) {
    const vec3 p = w.point(w.at(w.reach, section));
    return std::any_of(boxes.begin(), boxes.end(), [&](const auto& b) {
      return b[0] <= float(p.x) && float(p.x) <= b[3] && b[1] <= float(p.y) && float(p.y) <= b[4] && b[2] <= float(p.z) && float(p.z) <= b[5];
    });
  };
  auto boxes = live.moved(0.04f);
  EXPECT_TRUE(told(boxes, (drain.section + early) / 2));
  EXPECT_FALSE(told(boxes, reach.count - 1));
  EXPECT_FALSE(told(boxes, before / 2)) << "upstream";
  EXPECT_TRUE(live.moved(0.04f).empty()) << "told once";
  u32 ideal = drain.section;
  for (double t = 0; t < 8 && ideal + 1 < reach.count; ++ideal)
    t += metres(ideal, ideal + 1) / (5.0 / 3 * RiverNetwork::speed(w.at(w.reach, ideal + 1)));
  std::printf("[live] after 8 s the river is dry for %.0f m, of %.0f m to its end; ideally %.0f m; %u redraws\n",
              metres(drain.section, early), metres(drain.section, reach.count - 1), metres(drain.section, ideal), redraws);
  EXPECT_GT(early, drain.section);
  EXPECT_LT(ideal, reach.count - 1) << "the river is long enough to tell";
  EXPECT_NEAR(metres(drain.section, early), metres(drain.section, ideal), 0.25 * metres(drain.section, ideal) + 10);
  EXPECT_LE(redraws, 32u);
  for (int i = 0; i < 40000; ++i) live.advance(0.25);
  EXPECT_FALSE(live.advance(0.25).redraw) << "it has arrived";
  EXPECT_TRUE(told(live.moved(0.04f), reach.count - 1));
  // Down to the sea, drawn at the bottom of its bed.
  const auto changes = live.changes();
  const vec3 eye = w.point(s);
  const auto dry = w.network->mesh(eye, 1e6, changes), rest = w.network->mesh(eye, 1e6);
  const auto wet = [](const RiverMesh& m) {
    return std::count_if(m.vertices.begin(), m.vertices.end(), [](const auto& v) { return v.depth > 0; });
  };
  EXPECT_LT(wet(dry), wet(rest));

  // The water comes back the same way, and leaves nothing behind.
  r.drained.clear();
  for (const auto& d : live.drains()) r.drained.push_back(d.flow * r.seconds);
  for (int i = 0; i < 200; ++i) live.observe(r, {});
  for (int i = 0; i < 80; ++i) live.advance(0.25);
  EXPECT_FALSE(live.changes().losses.empty()) << "still on its way";
  for (int i = 0; i < 40000; ++i) live.advance(0.25);
  EXPECT_TRUE(live.changes().losses.empty());
  boxes = live.moved(0.04f);
  EXPECT_TRUE(told(boxes, reach.count - 1) && told(boxes, early)) << "though no wave is left";
  EXPECT_TRUE(live.moved(0.04f).empty());
}

TEST(CmsLiveRivers, APitSwallowsTheRiverUntilItIsFilledIn) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  const auto& w = world();
  w.print();
  Host host;
  const auto& s = w.at(w.reach, w.section);
  // A dimple first: the river runs on as if nothing had happened.
  host.dig(w.point(s, -1));
  ASSERT_TRUE(host.live.active());
  // Time for the hollows on this coarse ground to fill and run over.
  double seconds = host.run(600);
  std::printf("[live] dimple: steady after %.1f s, %.2f of %.2f m^3/s arrive, %zu tiles, %.0f m^3, %.0f soaked in, %u updates\n",
              seconds, host.arriving(), host.expected(), host.water.stats().sweTiles, host.water.stored(),
              host.water.dispersed(), host.updates);
  EXPECT_GT(seconds, 0);
  EXPECT_TRUE(host.live.active()) << "it is still there";
  EXPECT_GT(host.arriving(), 0.85 * host.expected());

  host.dig(std::nullopt);
  host.radius = 25;
  host.dig(w.point(s, -10));
  const double before = host.water.stored();
  host.run(400); // the channel below holds minutes of its flow
  std::printf("[live] pit: %.2f of %.2f m^3/s arrive, %.0f -> %.0f m^3\n", host.arriving(), host.expected(), before,
              host.water.stored());
  EXPECT_LT(host.arriving(), 0.5 * host.expected());
  double lost = 0;
  for (const auto& l : host.live.changes().losses)
    for (const float v : l.lost) lost = std::max(lost, double(v));
  EXPECT_GT(lost, 0) << "the river below runs dry";

  host.dig(std::nullopt);
  seconds = host.run(300);
  std::printf("[live] filled in: at rest after %.1f s, %s, %.1f m^3 left\n", seconds,
              host.live.active() ? "still live" : "a resting river again", host.water.stored());
  EXPECT_FALSE(host.live.active());
  EXPECT_TRUE(host.live.changes().hidden.empty());
  const auto& hw = host.water;
  EXPECT_EQ(i64(hw.addedQuanta()) + hw.exchangedQuanta(),
            i64(hw.storedQuanta() + hw.pendingQuanta() + hw.dispersedQuanta()));
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A wall a quarter of a metre thick, built rather than dug or heaped up, dams
// the river; taken away, the river rests again.
TEST(CmsLiveRivers, AThinWallDamsTheRiver) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  const auto& w = world();
  const auto &s = w.at(w.reach, w.section), &next = w.at(w.reach, w.section + 1);
  Host host;
  host.wall(s, next, true);
  ASSERT_TRUE(host.live.active());
  const double before = host.water.stored();
  host.run(400); // the channel below holds minutes of its flow
  std::printf("[live] walled: %.2f of %.2f m^3/s arrive, %.0f -> %.0f m^3\n", host.arriving(), host.expected(), before,
              host.water.stored());
  EXPECT_LT(host.arriving(), 0.5 * host.expected());
  // Lifted as the engine lifts a gate, a metre and a half clear in 3 s.
  const double shut = host.arriving(), dammed = host.water.stored();
  for (float rise = 7.5f; rise <= 9.5f; rise += 0.125f) {
    host.wall(s, next, true, rise);
    host.water.advance(5);
  }
  host.run(60);
  std::printf("[live] lifted: %.2f m^3/s arrive, %.0f -> %.0f m^3\n", host.arriving(), dammed, host.water.stored());
  EXPECT_GT(host.arriving(), shut + 0.25 * host.expected());
  host.wall(s, next, false);
  const double seconds = host.run(300);
  std::printf("[live] wall gone: at rest after %.1f s, %s\n", seconds, host.live.active() ? "still live" : "a resting river");
  EXPECT_FALSE(host.live.active());
  EXPECT_EQ(test::gValidationErrors, 0);
}
