// What stands on a planet before anybody pours any: its lakes, sea and rivers,
// and what they and the flood trade.
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

#include "forge/simulation.hpp"
#include "voxel/cms/erosion_refine.hpp"
#include "voxel/cms/planet_asset.hpp"
#include "voxel/cms/rivers.hpp"

namespace forge {
namespace {

std::shared_ptr<Compute> gpu() {
  static std::string error;
  static const std::shared_ptr<Compute> device = Compute::open("", error);
  return device;
}

/// Gone with the test.
struct Files {
  std::filesystem::path path = std::filesystem::temp_directory_path() / ("forge-lakes-" + std::to_string(getpid()));
  Files() { std::filesystem::create_directories(path); }
  ~Files() { std::filesystem::remove_all(path); }
};
const Files& files() {
  static const Files f;
  return f;
}

struct Wet : testing::TestWithParam<bool> {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::string error;

  void SetUp() override {
    if (GetParam() && !gpu()) GTEST_SKIP() << "no GPU";
  }
  std::shared_ptr<Compute> device() const { return GetParam() ? gpu() : nullptr; }
  void start(const std::filesystem::path& planet, float extent, int depth, WaterSettings settings = {}) {
    ASSERT_TRUE(sim->setGround({{}, planet, extent, depth}, error)) << error;
    if (!settings.sea) settings.sea = 0;
    ASSERT_TRUE(sim->startWater(device(), settings, error)) << error;
  }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
  void save(const std::filesystem::path& folder) {
    sim->save(folder);
    std::string answer = "none";
    for (int i = 0; i < 400 && answer == "none"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    ASSERT_EQ(answer, "");
  }
};

/// A round lake of 40 m on a world of a kilometre, which is land at 100 m but
/// for a sea round its south pole.
struct Lake : Wet {
  static constexpr double kRadius = 1000;
  inline static const DVec3 kMiddle = normalized(DVec3{1, 1, 0.3});

  static const std::filesystem::path& planet() {
    static const std::filesystem::path file = [] {
      const auto path = files().path / "lake.planet";
      cms::PlanetAsset::bake(path, kRadius, 3, [](const cms::PlanetAsset::Direction& d) {
        const DVec3 v = normalized(DVec3{d[0], d[1], d[2]});
        if (v.y < -0.5) return -50.0;
        const double away = std::acos(std::clamp(dot(v, kMiddle), -1.0, 1.0)) * kRadius;
        return away < 40 ? 90.0 : 100.0;
      });
      return path;
    }();
    return file;
  }
  void SetUp() override {
    Wet::SetUp();
    if (!IsSkipped()) start(planet(), 2048, 10);
  }
  static DVec3 at(double height, double aside = 0) {
    return kMiddle * (kRadius + height) + normalized(cross(kMiddle, DVec3{0, 0, 1})) * aside;
  }
  /// Its level, m over the datum.
  static double level(const Simulation& s) { return 91 + s.waterOver(at(91, 10)).value_or(-1000); }

  /// A cave of eight metres under the bed.
  void cave() { sim->dig(at(74), 8); }
  void shaft() {
    for (double h = 81; h <= 91; h += 1.5) sim->dig(at(h), 1.6f);
  }
  /// What the lakes lost is what the flood got, and nothing came twice.
  static void balanced(const Simulation& s, double whole) {
    const WaterReport w = s.water();
    EXPECT_NEAR(w.error, 0, 1e-6);
    EXPECT_NEAR(w.lakesError, 0, 1e-5);
    EXPECT_NEAR(w.exchanged, w.fromLakes, 1e-5);
    EXPECT_NEAR(w.inLakes + w.fromLakes, whole, 1e-5);
  }
};
INSTANTIATE_TEST_SUITE_P(On, Lake, testing::Bool(), [](const auto& p) { return p.param ? "Gpu" : "Cpu"; });

TEST_P(Lake, ItIsThereAndCostsNothing) {
  EXPECT_NEAR(level(*sim), 100, 0.2);
  EXPECT_FALSE(sim->waterOver(at(101, 200))) << "land";
  EXPECT_NEAR(sim->waterOver({0, 10 - kRadius, 0}).value_or(-1), 10, 0.01) << "sea";
  const EntityId boat = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, at(100.2)));
  const EntityId one = sim->join(at(100.3, 5));
  run(300);
  EXPECT_NEAR(length(sim->loose(boat)->pose.at), kRadius + 100.15, 0.2) << "afloat";
  EXPECT_GT(length(sim->player(one)->at), kRadius + 97) << "not on the bed";
  const WaterReport w = sim->water();
  EXPECT_TRUE(w.resting);
  EXPECT_EQ(w.exchanged, 0);
  EXPECT_GT(w.inLakes, 30000);
}

TEST_P(Lake, ItDrainsIntoACaveAndSinksWithNobodyThere) {
  // Out where the flood does not reach.
  const EntityId boat = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, at(100.2, 33)));
  const double whole = sim->water().inLakes, before = level(*sim);
  cave();
  run(400);
  EXPECT_EQ(sim->water().exchanged, 0) << "sealed";
  for (int i = 0; i < 1800 && !sim->loose(boat)->asleep; ++i) sim->step();
  ASSERT_TRUE(sim->loose(boat)->asleep);
  const double floated = length(sim->loose(boat)->pose.at);
  shaft();
  run(20 * kTickRate);
  const WaterReport w = sim->water();
  const double took = 4.0 / 3 * M_PI * 8 * 8 * 8, sank = took / (M_PI * 40 * 40);
  EXPECT_GT(w.exchanged, 0.7 * took);
  EXPECT_NEAR(before - level(*sim), sank, 0.12);
  EXPECT_NEAR(floated - length(sim->loose(boat)->pose.at), sank, 0.15) << "it slept, and sank along";
  EXPECT_EQ(w.drawings, 0u);
  balanced(*sim, whole);
}

TEST_P(Lake, SavedWhileItDrainsNothingIsTradedTwice) {
  const double whole = sim->water().inLakes;
  cave(), shaft();
  // The levels are worked out for two seconds at a time, and what is traded
  // meanwhile waits.
  for (int ticks : {100, 45, 60}) {
    run(ticks);
    const auto folder = files().path / ("save" + std::string(GetParam() ? "g" : "c"));
    save(folder);
    const WaterReport before = sim->water();
    EXPECT_GT(before.exchanged, 1);
    auto again = Simulation::load(folder, device(), error);
    ASSERT_TRUE(again) << error;
    const WaterReport w = again->water();
    // The lakes are a little further on: what their level no longer covers
    // goes back at once.
    EXPECT_NEAR(w.exchanged, before.exchanged, 100);
    balanced(*again, whole);
    for (int i = 0; i < 300; ++i) again->step();
    EXPECT_GT(again->water().exchanged, 0.9 * before.exchanged);
    balanced(*again, whole);
  }
  run(300);
  balanced(*sim, whole);
}

TEST_P(Lake, ASoloGameGoesOnMeanwhile) {
  sim = std::make_unique<Simulation>();
  start(planet(), 2048, 10, {.late = LateWater::Lag, .giveUpSeconds = 30, .sea = 0});
  const double whole = sim->water().inLakes;
  cave(), shaft();
  for (int i = 0; i < 900; ++i) {
    sim->step();
    if (i % 3 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  EXPECT_GT(sim->water().exchanged, 100);
  balanced(*sim, whole);
}

TEST_P(Lake, WaterHeldThatDoesNotAddUpIsRefused) {
  cave(), shaft();
  run(200);
  const auto folder = files().path / "held", manifest = folder / "world.json";
  save(folder);
  std::ifstream in(manifest, std::ios::binary);
  const std::string good{std::istreambuf_iterator<char>(in), {}};
  for (const std::string key : {"\"heldCells\":[", "\"heldVolumes\":["}) {
    const size_t at = good.find(key) + key.size(), end = good.find(']', at);
    ASSERT_GT(end, at + 2) << "there is some";
    std::string bad = good;
    bad.erase(good.rfind(',', end) , end - good.rfind(',', end));
    std::ofstream(manifest, std::ios::trunc | std::ios::binary) << bad;
    EXPECT_FALSE(Simulation::load(folder, device(), error));
    EXPECT_NE(error.find("add up"), std::string::npos) << error;
  }
  std::ofstream(manifest, std::ios::trunc | std::ios::binary) << good;
  EXPECT_TRUE(Simulation::load(folder, device(), error)) << error;
}

/// A small world with rivers.
struct River : Wet {
  static constexpr double kRadius = 2000;
  struct World {
    std::filesystem::path path = files().path / "rivers.planet";
    /// Below is in what a dig brings to life, and far is not.
    DVec3 at, below, far;
    double level = 0;
    World() {
      using namespace cms;
      const erosion::SphereGrid grid{PlanetAsset::cells << 2, kRadius};
      erosion::Params params;
      params.steps = 60;
      const auto result = erosion::erode(grid, erosion::synthetic(grid, params), params);
      const auto flow = erosion::flowOf(grid, erosion::snapshot(grid, params, result), 2);
      PlanetAsset::bake(path, kRadius, 2, [&](PlanetAsset::Direction d) { return grid.sample(result.elevation, d); },
                        std::cref(flow));
      const PlanetAsset asset(path);
      const RiverNetwork network(asset, 0);
      // The largest that runs all along, in a gentle valley.
      float best = 0;
      for (const auto& r : network.reaches())
        for (uint32_t i = 25; i + 25 < r.count; ++i) {
          bool runs = true;
          for (uint32_t j = i - 25; j <= i + 25; ++j) {
            const auto& q = network.sections()[r.first + j];
            runs &= q.level - *std::min_element(q.ground.begin() + 1, q.ground.end() - 1) < 1.5f * RiverNetwork::depth(q.area) + 0.5f &&
                    q.slope < 0.4f;
          }
          const auto& s = network.sections()[r.first + i];
          if (!runs || s.slope < 0.02f || s.area <= best) continue;
          const auto place = [](const auto& q) {
            return DVec3{q.direction[0], q.direction[1], q.direction[2]} * (kRadius + q.level);
          };
          best = s.area, at = place(s), below = place(network.sections()[r.first + i + 20]);
          for (uint32_t j = i; j < r.count; ++j)
            if (far = place(network.sections()[r.first + j]); length(far - at) > 175) break;
        }
    }
  };
  static const World& world() {
    static const World w;
    return w;
  }
};
INSTANTIATE_TEST_SUITE_P(On, River, testing::Values(true), [](const auto&) { return "Gpu"; });

TEST_P(River, APitSwallowsItAndTheSaveGoesOn) {
  const World& w = world();
  ASSERT_GT(length(w.at), 0);
  start(w.path, 4096, 11);
  const DVec3 up = normalized(w.at), under = w.at - up * 0.1;
  ASSERT_TRUE(sim->waterOver(under)) << "it runs";
  ASSERT_TRUE(sim->waterOver(w.below - normalized(w.below) * 0.1));
  run(30);
  EXPECT_TRUE(sim->water().resting);
  EXPECT_EQ(sim->water().stored, 0);

  sim->dig(w.at - up * 6.0, 15);
  run(10 * kTickRate);
  const WaterReport a = sim->water();
  EXPECT_FALSE(a.resting);
  EXPECT_GT(a.stored, 20);
  EXPECT_NEAR(a.error, 0, 1e-6);
  EXPECT_NEAR(a.lakesError, 0, 1e-5);
  EXPECT_EQ(a.drawings, 0u);

  const auto folder = files().path / "river";
  save(folder);
  const double had = sim->water().stored;
  auto again = Simulation::load(folder, device(), error);
  ASSERT_TRUE(again) << error;
  EXPECT_NEAR(again->water().stored, had, 0.02 * had);
  for (int i = 0; i < 10 * kTickRate; ++i) again->step(), sim->step();
  EXPECT_NEAR(again->water().error, 0, 1e-6);
  std::printf("[river] %.0f m3, then %.0f, and %.0f from the save\n", had, sim->water().stored, again->water().stored);
  EXPECT_NEAR(again->water().stored, sim->water().stored, 0.15 * sim->water().stored);
}

/// Who lies where the water goes hears of it, and nobody anywhere else is
/// asked. (LiveRivers' own tests have the waves of rivers.)
TEST_P(River, OnlyThoseWhereTheWaterGoesAreAsked) {
  const World& w = world();
  ASSERT_GT(length(w.far - w.at), 160) << "past what the dig brings to life";
  uint32_t asked[2]{};
  double slowest[2]{};
  for (int many = 0; many < 2; ++many) {
    sim = std::make_unique<Simulation>();
    start(w.path, 4096, 11);
    LooseSpec crate = LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, w.far + normalized(w.far) * 0.4);
    crate.awake = false;  // its lowest a hand's breadth in the water
    const EntityId near = sim->addLoose(crate);
    // The other side of the world.
    const DVec3 up = normalized(w.at) * -1.0, side = normalized(cross(up, DVec3{0, 1, 0}));
    for (int i = 0; i < (many ? 4000 : 20); ++i) {
      crate.pose.at = up * (kRadius + 500) + side * double(i);
      sim->addLoose(crate);
    }
    sim->dig(w.at - normalized(w.at) * 6.0, 15);
    int woke = 0;
    for (int i = 1; i <= 200 * kTickRate && (!woke || i < woke + 60); ++i) {
      const auto begin = std::chrono::steady_clock::now();
      sim->step();
      if (!woke && !sim->loose(near)->asleep) woke = i;
      asked[many] = std::max(asked[many], sim->work().sleepersAsked);
      if (i % 30 == 0 && i > 300) slowest[many] = std::max(slowest[many], std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
    }
    std::printf("[river] woke after %.1f s, %.0f m away\n", woke / 60.0, length(w.far - w.at));
    EXPECT_GT(woke, 5 * kTickRate) << "the water under it is going";
  }
  std::printf("[river] at most %u and %u asked in a tick, %.1f and %.1f ms\n", asked[0], asked[1], slowest[0], slowest[1]);
  EXPECT_GT(asked[0], 0u);
  EXPECT_LE(asked[0], 2u);
  EXPECT_EQ(asked[0], asked[1]) << "however many sleep elsewhere";
}

}  // namespace
}  // namespace forge
