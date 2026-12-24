// Forge Planetary Water v2 (Phase H1): CPU & GPU tests and benchmarks for
// LayeredFlow (2.5D Multi-Layer SWE + Preissmann slot).

#include "headless_gpu.hpp"

#include "voxel/cms/gpu_layered_flow.hpp"
#include "voxel/cms/layered_flow.hpp"
#include "voxel/cms/water_tiles.hpp"
#include "voxel/cms/water_view.hpp"
#include "voxel/sdf.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

using namespace cms;

namespace {

struct Box {
  vec3 lo, hi;
  float sdf(const vec3& p) const { return sdf::box(p, 0.5f * (lo + hi), 0.5f * (hi - lo)); }
};

// Negative in rock, positive in open air (CMS convention).
DensityFn carveOpen(std::vector<Box> open) {
  return [open = std::move(open)](const vec3& p) {
    float d = 1e9f;
    for (const auto& b : open) d = std::min(d, b.sdf(p));
    return -d;
  };
}

// Solid ground below y = 0 plus optional solid obstacles minus carved openings.
DensityFn terrainWithBlocks(std::vector<Box> solids, std::vector<Box> carves) {
  return [solids = std::move(solids), carves = std::move(carves)](const vec3& p) {
    // Ground is rock for y <= 0, open air for y > 0.
    float d = p.y;
    // Union rock solids (minimum of signed distance to rock, where rock is negative).
    for (const auto& s : solids) d = std::min(d, s.sdf(p));
    // Carve open cavities (take max with -sdf so cavity becomes positive/open).
    for (const auto& c : carves) d = std::max(d, -c.sdf(p));
    return d;
  };
}

void checkExactBudget(const LayeredFlow& flow) {
  const i64 expected = i64(flow.addedQuanta()) + flow.exchangedQuanta();
  const i64 held =
      i64(flow.storedQuanta() + flow.pendingQuanta() + flow.droppedQuanta() + flow.dispersedQuanta());
  EXPECT_EQ(held, expected);
}

class CmsLayeredFlow : public ::testing::Test {
protected:
  static inline std::unique_ptr<GpuLayeredFlow> solver;
  static GpuLayeredFlow& gpu() {
    if (!solver) solver = std::make_unique<GpuLayeredFlow>(test::headless().ctx);
    return *solver;
  }
  static void TearDownTestSuite() { solver.reset(); }
};

} // namespace

TEST_F(CmsLayeredFlow, RestingPoolStaysStillAndSleeps) {
  auto tank = carveOpen({{vec3(0, 0, 0), vec3(16, 40, 16)}});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 30.0;
  s.sleepTicks = 5;

  LayeredFlow cpu(tank, s);
  const double poured = cpu.fillBox({0, 0, 0}, {16, 10, 16});
  ASSERT_NEAR(poured, 16.0 * 16.0 * 10.0, 1e-3);
  cpu.advance(10);
  checkExactBudget(cpu);
  EXPECT_LT(cpu.stats().maxSpeed, 1e-6);
  EXPECT_GT(cpu.stats().sleepingTiles, 0u);
}

// Where somebody stands in it: how deep, and which way it runs.
TEST_F(CmsLayeredFlow, ViewAnswersAfterTheFlowMovedOnCpuAndGpu) {
  for (const bool onGpu : {false, true}) {
    LayeredFlow::Settings s;
    s.scanMinY = -2.0;
    s.scanMaxY = 30.0;
    LayeredFlow flow(carveOpen({{vec3(0, 0, 0), vec3(40, 20, 16)}}), s);
    if (onGpu) flow.useGpu(&gpu());
    flow.fillBox({0, 0, 0}, {16, 8, 16});
    flow.advance(4);
    const vec3 wet(10.5f, 2, 8.5f), dry(27.5f, 0.1f, 8.5f);
    const auto near = WaterView::near(flow, std::span(&wet, 1));
    ASSERT_TRUE(near->at(wet));
    EXPECT_NEAR(near->at(wet)->floor, 0, 0.05);
    EXPECT_NEAR(near->at(wet)->surface, 8, 2.5);
    EXPECT_GT(float(near->at(vec3(15.5f, 1, 8.5f))->velocity.x), 1.0f) << "out of the tank";
    EXPECT_FALSE(near->at(vec3(10.5f, 15, 8.5f))) << "above the water";
    EXPECT_TRUE(near->covers(dry));
    EXPECT_FALSE(near->at(dry));
    EXPECT_FALSE(near->covers(vec3(500, 0, 0)));
    const float before = near->at(wet)->surface;
    flow.advance(400);
    EXPECT_EQ(near->at(wet)->surface, before);
    const auto all = WaterView::all(flow);
    EXPECT_NEAR(all->at(vec3(36.5f, 1, 8.5f))->surface, 3.2, 0.8) << "it spread";
  }
}

// The same water elsewhere: a flood that only shows the tiles it is given.
TEST_F(CmsLayeredFlow, TilesShowTheSameWaterElsewhereOnCpuAndGpu) {
  for (const bool onGpu : {false, true}) {
    LayeredFlow::Settings s;
    s.scanMinY = -2.0;
    s.scanMaxY = 30.0;
    const auto ground = carveOpen({{vec3(-32, 0, -32), vec3(64, 20, 32)}});
    std::unique_ptr<GpuLayeredFlow> other;
    LayeredFlow flow(ground, s), copy(ground, s);
    if (onGpu) flow.useGpu(&gpu()), other = std::make_unique<GpuLayeredFlow>(test::headless().ctx), copy.useGpu(other.get());
    WaterShare share;
    WaterShown shown;
    HashMap<u64, u64> told;
    const vec3 eye(8, 1, 8);
    size_t sent = 0, most = 0;
    const auto carry = [&] {
      share.copy(flow, std::span(&eye, 1), 100);
      size_t bytes = 0;
      for (const auto& [name, tile] : share.tiles()) {
        if (std::exchange(told[name], tile.version) == tile.version) continue;
        const auto water = TileWater::unpacked(tile.bytes);
        ASSERT_TRUE(water);
        ASSERT_LE(tile.bytes.size(), TileWater::kMostBytes);
        bytes += tile.bytes.size(), most = std::max(most, tile.bytes.size());
        shown.put(*tileOf(name, s), *water);
      }
      sent = bytes;
      for (int i = 0; i < 40 && shown.advance(copy); ++i) {}
    };
    const auto same = [&](float within) {
      const auto a = WaterView::all(flow), b = WaterView::all(copy);
      for (float z = -31.5f; z < 32; z += 1)
        for (float x = -31.5f; x < 64; x += 1) {
          const auto p = a->at(vec3(x, 0.02f, z)), q = b->at(vec3(x, 0.02f, z));
          const float here = p ? p->surface - p->floor : 0, there = q ? q->surface - q->floor : 0;
          ASSERT_NEAR(here, there, within) << onGpu << " " << x << " " << z;
        }
    };
    flow.fillBox({0, 0, 0}, {16, 4, 16});
    flow.advance(10);
    carry();
    EXPECT_GT(most, 200u);
    same(0.05f);
    const auto p = WaterView::all(flow)->at(vec3(17.5f, 0.1f, 8.5f)), q = WaterView::all(copy)->at(vec3(17.5f, 0.1f, 8.5f));
    ASSERT_TRUE(p && q);
    EXPECT_NEAR(float(p->velocity.x), float(q->velocity.x), 1.5f) << "and runs the same way";
    flow.advance(4000);
    carry();
    same(0.02f);
    // At rest there is nothing to say.
    flow.advance(100);
    carry();
    EXPECT_LT(sent, 400u);
    // It is let out, all of it, and that is said as well.
    std::vector<vec3> everywhere;
    for (float z = -31.5f; z < 32; z += 1)
      for (float x = -31.5f; x < 64; x += 1) everywhere.push_back(vec3(x, 0.02f, z));
    flow.drainAt(everywhere);
    carry();
    same(0.011f);
    EXPECT_FALSE(copy.hasAnyWater());
  }
}

TEST(CmsTileWater, AnythingFitsAndNonsenseIsRefused) {
  std::mt19937 dice(3);
  std::uniform_real_distribution<float> depth(0, 40);
  TileWater rough;
  rough.there = 15;
  for (auto& sheet : rough.sheets) {
    for (float& d : sheet.depth) d = depth(dice);
    for (i8& v : sheet.vx) v = i8(dice());
  }
  const auto bytes = rough.packed();
  EXPECT_LE(bytes.size(), TileWater::kMostBytes);
  ASSERT_TRUE(TileWater::unpacked(bytes));
  TileWater calm;
  calm.there = 1;
  calm.sheets[0].depth.fill(2.0f);
  EXPECT_LT(calm.packed().size(), 45u);
  EXPECT_EQ(TileWater::unpacked(calm.packed())->sheets[0].depth[77], 2.0f);
  EXPECT_EQ(TileWater{}.packed().size(), 2u);
  for (int i = 0; i < 20000; ++i) {
    auto spoilt = i % 2 ? bytes : calm.packed();
    for (u32 k = dice() % 4 + 1; k; --k) spoilt[dice() % spoilt.size()] = u8(dice());
    if (i % 3 == 0) spoilt.resize(dice() % spoilt.size());
    if (const auto w = TileWater::unpacked(spoilt))
      for (const auto& sheet : w->sheets)
        for (const float d : sheet.depth) ASSERT_TRUE(d >= 0 && d < 2e6f);
  }
}

// A quarter of the pull: the same dam break, twice as slow.
TEST_F(CmsLayeredFlow, RunsAsItsPlanetPullsOnCpuAndGpu) {
  for (const bool onGpu : {false, true}) {
    std::vector<float> levels[2];
    for (const int slow : {0, 1}) {
      LayeredFlow::Settings s;
      s.scanMinY = -2.0;
      s.scanMaxY = 30.0;
      LayeredFlow flow(carveOpen({{vec3(0, 0, 0), vec3(80, 20, 16)}}), s);
      if (onGpu) flow.useGpu(&gpu());
      flow.fillBox({0, 0, 0}, {24, 8, 16});
      flow.setGravity(slow ? 9.81 / 4 : 9.81);
      flow.advance(slow ? 80 : 40);
      const auto view = WaterView::all(flow);
      for (float x = 2.5f; x < 60; x += 6) {
        const auto at = view->at(vec3(x, 0.2f, 8.5f));
        levels[slow].push_back(at ? at->surface : 0.0f);
      }
    }
    EXPECT_GT(levels[0][5], 1.0f) << "it got out of the tank";
    for (size_t i = 0; i < levels[0].size(); ++i) EXPECT_NEAR(levels[0][i], levels[1][i], 0.9f) << onGpu << " " << i;
  }
}

TEST_F(CmsLayeredFlow, RestingPoolGpu) {
  REQUIRE_GPU();
  auto tank = carveOpen({{vec3(0, 0, 0), vec3(16, 40, 16)}});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 30.0;
  s.sleepTicks = 5;

  LayeredFlow flow(tank, s);
  flow.useGpu(&gpu(), true);
  ASSERT_NEAR(flow.fillBox({0, 0, 0}, {16, 10, 16}), 2560.0, 1e-3);
  flow.advance(10);
  checkExactBudget(flow);
  EXPECT_LT(flow.stats().maxSpeed, 1e-6);
  EXPECT_GT(flow.stats().sleepingTiles, 0u);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST_F(CmsLayeredFlow, UPipeEqualizesViaPreissmannSlotCpuAndGpu) {
  // Left shaft x in [2,6], right shaft x in [18,22], connected by a roofed
  // submerged tunnel y in [0,4], x in [2,22], z in [4,8].
  auto pipe = carveOpen({
      {vec3(2, 0, 4), vec3(6, 40, 8)},
      {vec3(18, 0, 4), vec3(22, 40, 8)},
      {vec3(2, 0, 4), vec3(22, 4, 8)},
  });
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.drag = 0.5; // match test_volume_gpu.cpp so the U-tube oscillation damps within 30 s
  s.scanMinY = -2.0;
  s.scanMaxY = 30.0;
  s.sleepTicks = 0;

  auto run = [&](bool useGpu) {
    LayeredFlow flow(pipe, s);
    if (useGpu) flow.useGpu(&gpu(), true);
    const double left = flow.fillBox({2, 0, 4}, {6, 12, 8});
    const double tun = flow.fillBox({6, 0, 4}, {18, 4, 8});
    const double right = flow.fillBox({18, 0, 4}, {22, 2, 8});
    ASSERT_GT(left, 150.0);
    ASSERT_GT(tun, 150.0);
    ASSERT_GT(right, 20.0);
    // Advance 30 simulated seconds (600 ticks), matching docs/forge-water.md U-pipe check.
    flow.advance(600);
    checkExactBudget(flow);
    const double vLeft = flow.volumeInBox(2, 4, 6, 8);
    const double vRight = flow.volumeInBox(18, 4, 22, 8);
    const double hLeft = flow.surfaceAt(4.0, 6.0, 7.0);
    const double hRight = flow.surfaceAt(20.0, 6.0, 7.0);
    EXPECT_NEAR(hLeft, hRight, 0.25) << "useGpu=" << useGpu;
    EXPECT_NEAR(vLeft, vRight, 4.0) << "useGpu=" << useGpu;
    EXPECT_GT(hRight, 6.0) << "water must rise uphill in far arm via Preissmann slot";
  };

  run(false);
  if (test::headless().ok) {
    run(true);
    EXPECT_EQ(test::gValidationErrors, 0);
  }
}

TEST_F(CmsLayeredFlow, TankWithWallHoleDrainsOntoFloorCpuAndGpu) {
  // Screenshot 2 scenario: raised stone block [0..60] x [0..24] x [0..60] on
  // ground y=0, hollowed inside [8..52] x [0..24] x [8..52], with a submerged
  // 4 m wide x 3 m tall tunnel punched through the +X wall at x in [52..60],
  // y in [4..7], z in [28..32].
  auto scene = terrainWithBlocks(
      {{vec3(0, 0, 0), vec3(60, 24, 60)}},
      {{vec3(8, 0, 8), vec3(52, 30, 52)}, {vec3(51, 4, 28), vec3(61, 7, 32)}});

  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.drag = 0.5; // match test_volume_gpu.cpp so the U-tube oscillation damps within 30 s
  s.scanMinY = -2.0;
  s.scanMaxY = 30.0;
  s.sleepTicks = 0;

  auto run = [&](bool useGpu, bool emitDrops) {
    s.emitDrops = emitDrops;
    LayeredFlow flow(scene, s);
    if (useGpu) flow.useGpu(&gpu(), true);
    flow.activateBox(-4, -4, 76, 64);

    // Wall column above the tunnel must have 2 layers: tunnel [4,7] + roof [24,+inf].
    ASSERT_EQ(flow.layerCountAt(56.5, 30.5), 2u);
    // Tank interior has 1 open-sky layer.
    ASSERT_EQ(flow.layerCountAt(30.5, 30.5), 1u);

    const double filled = flow.fillBox({8, 0, 8}, {52, 18, 52});
    ASSERT_NEAR(filled, 44.0 * 44.0 * 18.0, 200.0);

    flow.advance(100); // 5 simulated seconds (fills 8 m wall tunnel, then pours outside)
    checkExactBudget(flow);

    if (emitDrops) {
      auto drops = flow.takeDropEvents();
      EXPECT_GT(drops.size(), 10u);
      EXPECT_GT(flow.dropped(), 100.0);
    } else {
      const double outside = flow.volumeInBox(60.0, -16.0, 96.0, 76.0);
      EXPECT_GT(outside, 200.0) << "water must drain through wall hole onto outside floor";
      EXPECT_LT(flow.surfaceAt(30.5, 30.5, 18.0), 17.90);
    }
  };

  run(false, false);
  run(false, true);
  if (test::headless().ok) {
    run(true, false);
    run(true, true);
    EXPECT_EQ(test::gValidationErrors, 0);
  }
}

TEST_F(CmsLayeredFlow, TerrainEditOpensShaftIntoDryCave) {
  // Dry cave y in [0, 6] under a 4 m rock slab y in [6, 10], with a lake above y in [10, 20].
  auto sealed = terrainWithBlocks(
      {{vec3(0, 0, 0), vec3(16, 20, 16)}},
      {{vec3(2, 0, 2), vec3(14, 6, 14)}, {vec3(2, 10, 2), vec3(14, 24, 14)}});

  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 24.0;
  s.sleepTicks = 0;

  LayeredFlow flow(sealed, s);
  if (test::headless().ok) flow.useGpu(&gpu(), true);
  const double added = flow.fillBox({2, 10, 2}, {14, 16, 14});
  ASSERT_GT(added, 700.0);
  ASSERT_EQ(flow.layerCountAt(8.5, 8.5), 2u);

  flow.advance(10);
  checkExactBudget(flow);
  // Cave below stays completely dry while slab is intact!
  EXPECT_EQ(flow.depthAt(8.5, 8.5, 0), 0.0);

  // Carve a 2x2 vertical shaft at x,z in [7,9] through the slab.
  auto opened = terrainWithBlocks(
      {{vec3(0, 0, 0), vec3(16, 20, 16)}},
      {{vec3(2, 0, 2), vec3(14, 6, 14)},
       {vec3(2, 10, 2), vec3(14, 24, 14)},
       {vec3(7, 5, 7), vec3(9, 11, 9)}});
  flow.setDensity(opened, {6, 5, 6}, {10, 11, 10});
  flow.advance(80);
  checkExactBudget(flow);
  // Water has poured down into the cave layer!
  EXPECT_GT(flow.depthAt(4.5, 4.5, 0), 0.5);
}

TEST_F(CmsLayeredFlow, ReservoirExchangeKeepsExactBudget) {
  REQUIRE_GPU();
  auto channel = carveOpen({{vec3(0, 0, 0), vec3(32, 40, 16)}});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 20.0;
  s.sleepTicks = 0;

  LayeredFlow flow(channel, s);
  flow.useGpu(&gpu(), true);
  flow.activateBox(0, 0, 32, 16);
  flow.setReservoir([](double x, double) -> std::optional<LayeredFlow::Standing> {
    if (x < 8.0) return LayeredFlow::Standing{7, 6.0, -1.0};
    return std::nullopt;
  });
  flow.advance(40);
  checkExactBudget(flow);
  auto ex = flow.takeExchange();
  ASSERT_TRUE(ex.contains(7));
  EXPECT_GT(ex.at(7), 200.0);
  EXPECT_NEAR(flow.stored(), flow.exchanged(), 1e-6);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST_F(CmsLayeredFlow, CpuAndGpuProduceMatchingResultsAndDropCoords) {
  REQUIRE_GPU();
  // Elevated tank [8..24] x [6..20] x [8..24] with a -Z overfall at z=8 and -X overfall at x=8
  // onto floor y=0, exercising both -X and -Z owned portals for DropEvent position parity.
  auto ledge = terrainWithBlocks(
      {{vec3(8, 0, 8), vec3(24, 6, 24)}},
      {});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 24.0;
  s.sleepTicks = 0;
  s.emitDrops = true;

  LayeredFlow cpu(ledge, s);
  LayeredFlow dev(ledge, s);
  dev.useGpu(&gpu(), true);
  cpu.activateBox(0, 0, 32, 32);
  dev.activateBox(0, 0, 32, 32);

  ASSERT_NEAR(cpu.fillBox({8, 6, 8}, {24, 10, 24}), dev.fillBox({8, 6, 8}, {24, 10, 24}), 1e-6);
  cpu.advance(20);
  dev.advance(20);
  checkExactBudget(cpu);
  checkExactBudget(dev);

  EXPECT_NEAR(cpu.stored(), dev.stored(), 2.0);
  EXPECT_NEAR(cpu.dropped(), dev.dropped(), 2.0);
  EXPECT_NEAR(cpu.surfaceAt(16.5, 16.5, 10.0), dev.surfaceAt(16.5, 16.5, 10.0), 0.05);

  const auto cDrops = cpu.takeDropEvents();
  const auto gDrops = dev.takeDropEvents();
  ASSERT_FALSE(cDrops.empty());
  ASSERT_FALSE(gDrops.empty());

  // Check mean z of -Z edge drops (vel.z < 0): must lie directly on z = 8.0 on both CPU and GPU.
  auto meanNegZ = [](const std::vector<LayeredFlow::DropEvent>& ev) {
    double sumZ = 0.0;
    size_t n = 0;
    for (const auto& d : ev) {
      if (float(d.vel.z) < -0.01f) {
        sumZ += double(d.pos.z);
        ++n;
      }
    }
    return n ? sumZ / double(n) : -1.0;
  };
  EXPECT_NEAR(meanNegZ(cDrops), 8.0, 1e-3);
  EXPECT_NEAR(meanNegZ(gDrops), 8.0, 1e-3);

  // Verify sum of emitted GPU drop quanta equals droppedQuanta() exactly.
  u64 gDropSum = 0;
  for (const auto& d : gDrops) gDropSum += d.waterQ;
  EXPECT_EQ(gDropSum, dev.droppedQuanta());
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST_F(CmsLayeredFlow, DropBufferOverflowPreservesExactVolume) {
  REQUIRE_GPU();
  auto ledge = terrainWithBlocks({{vec3(8, 0, 8), vec3(24, 6, 24)}}, {});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 24.0;
  s.sleepTicks = 0;
  s.emitDrops = true;

  // Tiny drop buffer (maxDrops = 4) forces overflow on every tick.
  GpuLayeredFlow smallDrops(test::headless().ctx, 4);
  LayeredFlow flow(ledge, s);
  flow.useGpu(&smallDrops, true);
  flow.activateBox(0, 0, 32, 32);
  flow.fillBox({8, 6, 8}, {24, 10, 24});
  flow.advance(10);

  checkExactBudget(flow);
  const auto drops = flow.takeDropEvents();
  EXPECT_GT(drops.size(), 0u);
  EXPECT_LE(drops.size(), 40u); // at most 4 per tick * 10 ticks
  u64 emittedQ = 0;
  for (const auto& d : drops) emittedQ += d.waterQ;
  EXPECT_EQ(emittedQ, flow.droppedQuanta()) << "overflowed drops must stay in donor, not vanish";
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST_F(CmsLayeredFlow, ShallowOverdrawnBoundaryPreservesBudgetCpuAndGpu) {
  // Shallow boundary reservoir (0.5 m deep) perched on a 10 m cliff with a large
  // substep so single-step outflow exceeds the boundary cell's own targetQ (testing
  // signed trade accounting without zero-clamping).
  auto cliff = terrainWithBlocks({{vec3(0, 0, 0), vec3(8, 10, 16)}}, {});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.tick = 0.4;
  s.cfl = 2.0; // force 1 substep so outflow > boundaryTargetQ in a single step
  s.scanMinY = -2.0;
  s.scanMaxY = 20.0;
  s.sleepTicks = 0;

  auto run = [&](bool useGpu) {
    LayeredFlow flow(cliff, s);
    if (useGpu) flow.useGpu(&gpu(), true);
    flow.activateBox(0, 0, 24, 16);
    flow.setReservoir([](double x, double) -> std::optional<LayeredFlow::Standing> {
      if (x < 8.0) return LayeredFlow::Standing{11, 10.5, 9.5};
      return std::nullopt;
    });
    flow.advance(10);
    checkExactBudget(flow);
    EXPECT_GT(flow.exchanged(), 50.0) << "useGpu=" << useGpu;
    EXPECT_EQ(flow.storedQuanta(), u64(flow.exchangedQuanta())) << "useGpu=" << useGpu;
  };
  run(false);
  if (test::headless().ok) {
    run(true);
    EXPECT_EQ(test::gValidationErrors, 0);
  }
}

TEST_F(CmsLayeredFlow, SetAndClearReservoirOverExistingWaterKeepsLedgerExact) {
  auto pool = carveOpen({{vec3(0, 0, 0), vec3(32, 40, 16)}});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 30.0;
  s.sleepTicks = 3;

  auto run = [&](bool useGpu) {
    LayeredFlow flow(pool, s);
    if (useGpu) flow.useGpu(&gpu(), true);
    flow.fillBox({0, 0, 0}, {32, 4, 16});
    flow.advance(6); // let tiles settle and sleep
    checkExactBudget(flow);

    // Apply reservoir over x < 16 on top of sleeping solver water.
    flow.setReservoir([](double x, double) -> std::optional<LayeredFlow::Standing> {
      if (x < 16.0) return LayeredFlow::Standing{5, 6.0, -1.0};
      return std::nullopt;
    });
    checkExactBudget(flow);
    flow.advance(10);
    checkExactBudget(flow);

    // Clear reservoir: boundary water must not become phantom solver water.
    flow.setReservoir({});
    checkExactBudget(flow);
    flow.advance(10);
    checkExactBudget(flow);
  };
  run(false);
  if (test::headless().ok) {
    run(true);
    EXPECT_EQ(test::gValidationErrors, 0);
  }
}

TEST_F(CmsLayeredFlow, TallFloodedCaveStaysStableWithinMaxSubsteps) {
  // 40 m tall roofed cavern (y in [0, 40]) fed by a 55 m shaft: naive Preissmann wave speed
  // would exceed the 16-substep CFL cap unless effectiveAlpha clamps per layer.
  auto tallCave = carveOpen({
      {vec3(0, 0, 0), vec3(8, 70, 8)},
      {vec3(0, 0, 0), vec3(24, 40, 8)},
      {vec3(16, 0, 0), vec3(24, 70, 8)},
  });
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -2.0;
  s.scanMaxY = 65.0;
  s.drag = 0.5;
  s.sleepTicks = 0;

  auto run = [&](bool useGpu) {
    LayeredFlow flow(tallCave, s);
    if (useGpu) flow.useGpu(&gpu(), true);
    flow.fillBox({0, 0, 0}, {8, 55, 8});
    flow.fillBox({8, 0, 0}, {16, 40, 8});
    flow.fillBox({16, 0, 0}, {24, 42, 8});
    flow.advance(120);
    checkExactBudget(flow);
    EXPECT_TRUE(std::isfinite(flow.stats().maxSpeed));
    EXPECT_LT(flow.stats().maxSpeed, s.speedLimit + 1e-3);
    EXPECT_GT(flow.surfaceAt(20.0, 4.0, 48.0), 44.0);
  };
  run(false);
  if (test::headless().ok) {
    run(true);
    EXPECT_EQ(test::gValidationErrors, 0);
  }
}

// A hillside above a walled pool: water let go up the slope runs down into
// the pool and leaves a thin tail behind, which crept for minutes and kept
// every tile under it awake. CPU and GPU disperse alike; after two minutes
// the slope is dry and only the settling pool is awake.
TEST_F(CmsLayeredFlow, MovingFilmSoaksInAndItsTilesSleepCpuAndGpu) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto hill = [](const vec3& p) {
    const float x = float(p.x), z = float(p.z);
    float bed = x > 0.0f ? 0.25f * x : (x > -40.0f ? -5.0f : 50.0f);
    if (std::abs(z - 32.0f) > 40.0f) bed = 50.0f;
    return float(p.y) - bed;
  };
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -16.0;
  s.scanMaxY = 60.0;
  struct Run {
    const char* name;
    bool gpu;
    double lifetime;
    u32 ticks;
    double added = 0, dispersed = 0, pool = 0, slope = 0;
    size_t active = 0;
  };
  Run runs[] = {{"CPU, 30 s", false, 3.0, 600},
                {"GPU, 30 s", true, 3.0, 600},
                {"GPU, 2 min, films kept", true, 0.0, 2400},
                {"GPU, 2 min", true, 3.0, 2400}};
  for (Run& run : runs) {
    LayeredFlow::Settings rs = s;
    rs.filmLifetime = run.lifetime;
    LayeredFlow flow(hill, rs);
    if (run.gpu) flow.useGpu(&gpu(), true);
    flow.activateBox(-48, -16, 176, 80);
    run.added = flow.fillBox({112, 0, 16}, {144, 40, 48});
    for (u32 t = 0; t < run.ticks; ++t) flow.advance(1);
    checkExactBudget(flow);
    run.dispersed = flow.dispersed();
    run.pool = flow.volumeInBox(-40, -8, 0, 72);
    run.slope = flow.volumeInBox(0, -8, 160, 72);
    run.active = flow.stats().activeTiles;
    std::printf("[film] %s: %.0f m^3 let go, %.1f dispersed, %.0f in the pool, %.1f on the slope, %zu of %zu tiles "
                "awake\n",
                run.name, run.added, run.dispersed, run.pool, run.slope, run.active, flow.stats().tiles);
  }
  const Run &cpu = runs[0], &gpu = runs[1], &kept = runs[2], &soaked = runs[3];
  EXPECT_GT(cpu.dispersed, 0.0);
  EXPECT_NEAR(gpu.dispersed, cpu.dispersed, 0.1 * cpu.dispersed);
  EXPECT_EQ(kept.dispersed, 0.0);
  EXPECT_GT(kept.slope, 0.02 * kept.added); // still creeping down
  EXPECT_LT(soaked.slope, 1e-3 * soaked.added);
  EXPECT_LT(soaked.dispersed, 0.15 * soaked.added); // the tail, not the flood
  EXPECT_GT(soaked.pool, 0.85 * soaked.added);
  EXPECT_LE(soaked.active * 2, kept.active);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// The same hillside: a sheet running down a 25% slope stays a sheet. Without
// momentum advection it gathered into chevrons of 3 m ridges, one or two
// columns wide, with dry columns between them (Settings::advectMomentum).
TEST_F(CmsLayeredFlow, SheetDownASteepSlopeStaysSmoothCpuAndGpu) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto hill = [](const vec3& p) {
    const float x = float(p.x), z = float(p.z);
    float bed = x > 0.0f ? 0.25f * x : (x > -40.0f ? -5.0f : 50.0f);
    if (std::abs(z - 32.0f) > 40.0f) bed = 50.0f;
    return float(p.y) - bed;
  };
  // Mean |depth - depth one column on| over the slope's wet columns, as a
  // share of their mean depth.
  const auto roughness = [](const LayeredFlow& flow) {
    double diff = 0.0, sum = 0.0;
    for (int x = 4; x < 100; ++x)
      for (int z = 0; z < 64; ++z) {
        const double d = flow.depthAt(x + 0.5, z + 0.5, 0);
        if (d <= 0.01) continue;
        diff += std::abs(d - flow.depthAt(x + 1.5, z + 0.5, 0)) + std::abs(d - flow.depthAt(x + 0.5, z + 1.5, 0));
        sum += d;
      }
    return sum > 0.0 ? 0.5 * diff / sum : 0.0;
  };
  double rough[3];
  const char* names[3] = {"CPU", "GPU", "GPU, momentum on the faces"};
  for (int run = 0; run < 3; ++run) {
    LayeredFlow::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -16.0;
    s.scanMaxY = 60.0;
    s.advectMomentum = run < 2;
    LayeredFlow flow(hill, s);
    if (run > 0) flow.useGpu(&gpu(), true);
    flow.activateBox(-48, -16, 176, 80);
    flow.fillBox({112, 0, 16}, {144, 40, 48});
    flow.advance(500);
    flow.syncToCpu();
    checkExactBudget(flow);
    rough[run] = roughness(flow);
    std::printf("[slope] %s: roughness %.3f of the mean depth\n", names[run], rough[run]);
  }
  EXPECT_LT(rough[0], 0.1);
  EXPECT_LT(rough[1], 0.1);
  EXPECT_GT(rough[2], 0.5);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Water released up a slope runs into a lake held at its level. The lake's
// columns near the inlet are simulated while it flows (Settings::
// liveLakeRadius), so the inflow raises a bulge there instead of vanishing
// into a fixed level; once calm they go back to the lake and sleep.
// A pit dug into a lake's bed deeper than the bed's margin is the solver's
// to fill: it draws the water from the lake, and the part standing above
// the lake's bed lies in depth the lake counts as its own too. The solver
// reports that part (heldByReservoirs) so the lake does not pay twice.
TEST_F(CmsLayeredFlow, PitUnderALakeReportsTheWaterInTheLakesDepthCpuAndGpu) {
  // Ground at y = 0, a 4 m x 4 m pit 10 m deep.
  auto bed = terrainWithBlocks({}, {{vec3(6, -10, 6), vec3(10, 0.5f, 10)}});
  for (bool useGpu : {false, true}) {
    if (useGpu && !test::headless().ok) continue;
    LayeredFlow::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -16.0;
    s.scanMaxY = 20.0;
    s.liveLakeRadius = 0.0;
    LayeredFlow flow(bed, s);
    if (useGpu) flow.useGpu(&gpu(), true);
    flow.activateBox(0, 0, 16, 16);
    // A lake standing at 6 m over its bed at 0: the open ground is its
    // boundary; the pit's floor, more than 4 m below the bed, is not.
    flow.setReservoir([](double, double) -> std::optional<LayeredFlow::Standing> {
      return LayeredFlow::Standing{7, 6.0, -4.0, 0.0};
    });
    flow.advance(400);
    checkExactBudget(flow);
    // Measured straight after the step: on the GPU it reads its own tiles
    // back, as the engine's worker does, with nothing synchronised before.
    const auto held = flow.heldByReservoirs();
    ASSERT_EQ(held.size(), 1u) << "useGpu=" << useGpu;
    EXPECT_EQ(held[0].first, 7u);
    // 6 m above the bed over the pit's 16 m², of 256 m³ it drew.
    EXPECT_NEAR(held[0].second, 6.0 * 16.0, 1.5) << "useGpu=" << useGpu;
    EXPECT_NEAR(flow.stored(), 16.0 * 16.0, 3.0) << "useGpu=" << useGpu;

    // The lake falls to 1 m: the pit drains back to it. Its tiles were read
    // back when the lake changed, at 6 m; only the GPU knows the new level.
    flow.setReservoir([](double, double) -> std::optional<LayeredFlow::Standing> {
      return LayeredFlow::Standing{7, 1.0, -4.0, 0.0};
    });
    flow.advance(400);
    checkExactBudget(flow);
    const auto drained = flow.heldByReservoirs();
    ASSERT_EQ(drained.size(), 1u) << "useGpu=" << useGpu;
    EXPECT_NEAR(drained[0].second, 1.0 * 16.0, 1.0) << "useGpu=" << useGpu;
    flow.syncToCpu();
    EXPECT_NEAR(flow.surfaceAt(8.0, 8.0, -10.0), 1.0, 0.05) << "useGpu=" << useGpu;
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST_F(CmsLayeredFlow, InflowIntoALakeLivesNearTheInletCpuAndGpu) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto shore = [](const vec3& p) {
    const float x = float(p.x), z = float(p.z);
    // Shallows shelving to 8 m deep: only the first 2 m go live.
    float bed = x < 0.0f ? std::max(-8.0f, 0.25f * x) : 0.1f * x;
    if (x < -64.0f || std::abs(z - 32.0f) > 40.0f) bed = 20.0f;
    return float(p.y) - bed;
  };
  for (int run = 0; run < 3; ++run) {
    const bool gpuRun = run > 0, live = run < 2;
    LayeredFlow::Settings s;
    s.spacing = 1.0;
    s.scanMinY = -8.0;
    s.scanMaxY = 30.0;
    s.liveLakeRadius = live ? 12.0 : 0.0;
    s.filmLifetime = 3.0; // as the engine runs: the slope's tail soaks in and stops feeding the lake
    LayeredFlow flow(shore, s);
    if (gpuRun) flow.useGpu(&gpu(), true);
    flow.activateBox(-80, -16, 80, 80);
    flow.setReservoir([](double, double) -> std::optional<LayeredFlow::Standing> {
      return LayeredFlow::Standing{1, 0.0, -10.0};
    });
    flow.fillBox({40, 0, 24}, {56, 8, 40});
    double bulge = 0.0, farthest = 0.0;
    size_t peakLive = 0;
    for (int t = 0; t < 400; ++t) {
      flow.advance(1);
      if (t % 20 == 19) {
        flow.syncToCpu();
        peakLive = std::max(peakLive, flow.stats().liveLakeColumns);
        for (int x = -12; x < 0; ++x)
          bulge = std::max(bulge, flow.surfaceAt(x + 0.5, 32.5, 0.0));
        for (int x = -64; x < 0; ++x)
          for (int z = -8; z < 72; ++z)
            if (flow.layerCountAt(x + 0.5, z + 0.5) && flow.depthAt(x + 0.5, z + 0.5, 0) > 0.0 &&
                std::abs(flow.surfaceAt(x + 0.5, z + 0.5, 0.0)) > 1e-4)
              farthest = std::max(farthest, double(-x));
      }
    }
    checkExactBudget(flow);
    const size_t liveLeft = flow.stats().liveLakeColumns;
    for (int t = 0; t < 2400 && flow.stats().activeTiles; ++t) flow.advance(1);
    checkExactBudget(flow);
    std::printf("[lake inlet] %s%s: peak %zu live columns, bulge %.3f m over the lake, moved water up to %.0f m out, "
                "%zu live at 20 s, %zu after calm, %zu tiles awake, %.1f m^3 traded\n",
                gpuRun ? "GPU" : "CPU", live ? "" : ", fixed lake", peakLive, bulge, farthest, liveLeft,
                flow.stats().liveLakeColumns, flow.stats().activeTiles, -flow.exchanged());
    if (live) {
      EXPECT_GT(peakLive, 50u);
      EXPECT_GT(bulge, 0.02);
      EXPECT_LE(farthest, 12.0 + 16.0); // the zone, plus the tile it rounds up to
      EXPECT_EQ(flow.stats().liveLakeColumns, 0u);
    } else {
      EXPECT_EQ(peakLive, 0u);
    }
    EXPECT_EQ(flow.stats().activeTiles, 0u);
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Two pools far apart are two islands, largest first, each holding what
// was poured; awake while they settle, asleep after.
TEST_F(CmsLayeredFlow, IslandsAreSeparateBodiesOfWater) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto pits = terrainWithBlocks({}, {{vec3(0, -4, 0), vec3(24, 0.5f, 24)}, {vec3(80, -4, 0), vec3(96, 0.5f, 16)}});
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -6.0;
  s.scanMaxY = 8.0;
  LayeredFlow flow(pits, s);
  flow.useGpu(&gpu(), true);
  flow.activateBox(-8, -8, 104, 32);
  const double big = flow.fillBox({0, -4, 0}, {24, -1, 24});
  const double small = flow.fillBox({80, -4, 0}, {96, -1, 16});
  flow.advance(2);
  std::vector<LayeredFlow::TileDebug> tiles;
  auto islands = flow.islands(&tiles);
  ASSERT_EQ(islands.size(), 2u);
  EXPECT_NEAR(islands[0].volume, big, 1e-3);
  EXPECT_NEAR(islands[1].volume, small, 1e-3);
  EXPECT_EQ(islands[0].tiles + islands[1].tiles, tiles.size());
  EXPECT_GT(islands[0].awake, 0u);
  EXPECT_GT(islands[1].centre.x, 80.0f);
  EXPECT_LT(islands[1].centre.x, 96.0f);
  flow.advance(200);
  islands = flow.islands();
  ASSERT_EQ(islands.size(), 2u);
  EXPECT_EQ(islands[0].awake + islands[1].awake, 0u);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Still water keeps its film: a bowl filled level loses nothing from its
// shallow rim, and goes to sleep.
TEST_F(CmsLayeredFlow, StillPondKeepsItsShallowRim) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  auto bowl = [](const vec3& p) {
    const float dx = float(p.x) - 32.0f, dz = float(p.z) - 32.0f;
    return float(p.y) - 0.002f * (dx * dx + dz * dz);
  };
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -4.0;
  s.scanMaxY = 16.0;
  s.filmLifetime = 3.0;
  LayeredFlow flow(bowl, s);
  flow.useGpu(&gpu(), true);
  flow.activateBox(0, 0, 64, 64);
  const double added = flow.fillBox({0, -4, 0}, {64, 1, 64});
  flow.advance(400);
  checkExactBudget(flow);
  std::printf("[film] still bowl: %.1f m^3, %.4f dispersed, %zu tiles awake\n", added, flow.dispersed(),
              flow.stats().activeTiles);
  EXPECT_LT(flow.dispersed(), 1e-3 * added);
  EXPECT_EQ(flow.stats().activeTiles, 0u);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Local steps: a 40 m deep tank empties through a gate onto a wide, shallow,
// calm sheet. The tank's waves set the flood's substeps; with local steps
// the sheet takes fewer. Every quantum must still be there, and the water
// must stand where it does without them.
TEST_F(CmsLayeredFlow, LocalStepsKeepVolumeAndSurface) {
  REQUIRE_GPU();
  auto cols = [](const LayeredFlow::TileKey& tk, i32 lx, i32 lz,
                 LayeredFlow::Interval out[LayeredFlow::kMaxLayers]) -> u32 {
    const i32 x = tk.tx * LayeredFlow::kTileSide + lx, z = tk.tz * LayeredFlow::kTileSide + lz;
    const bool tank = x >= 8 && x < 40 && z >= 8 && z < 40;
    const bool gate = x >= 40 && x < 42 && z >= 20 && z < 28;
    const bool wall = !tank && x >= 6 && x < 42 && z >= 6 && z < 42;
    const bool rim = x < 0 || z < 0 || x >= 512 || z >= 512;
    if (gate) {
      out[0] = {0.0f, 3.0f};
      out[1] = {60.0f, LayeredFlow::kSkyCeil};
      return 2;
    }
    out[0] = {wall || rim ? 60.0f : 0.3f * std::sin(0.03f * float(x)) * std::sin(0.03f * float(z)), LayeredFlow::kSkyCeil};
    return 1;
  };
  struct Run {
    double ms = 0.0, share = 0.0, worst = 0.0, mean = 0.0, max = 0.0;
    std::vector<double> surface;
  };
  Run runs[3]; // off, on, off for one tick more: how much a tick matters
  for (int r = 0; r < 3; ++r) {
    LayeredFlow::Settings s;
    s.sleepTicks = 0;
    s.localSteps = r == 1;
    GpuLayeredFlow g(test::headless().ctx);
    LayeredFlow flow(cols, s);
    flow.useGpu(&g, true);
    flow.activateBox(0, 0, 511, 511);
    flow.fillBox({0, 0, 0}, {512, 1.0, 512});
    flow.fillBox({8, 1, 8}, {40, 40, 40});
    const u64 poured = flow.storedQuanta();
    flow.advance(2);
    const auto t0 = std::chrono::steady_clock::now();
    const int ticks = 160 + (r == 2);
    for (int i = 0; i < ticks; ++i) {
      flow.advance(1);
      runs[r].share += flow.stats().tileSteps / ticks;
      ASSERT_EQ(flow.storedQuanta(), poured) << "tick " << i;
    }
    runs[r].ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / ticks;
    flow.syncToCpu();
    for (i32 z = 1; z < 512; z += 3)
      for (i32 x = 1; x < 512; x += 3) runs[r].surface.push_back(flow.surfaceAt(x + 0.5, z + 0.5, 1.0));
    if (r == 1)
      std::printf("[local steps] %u substeps at the end, %zu tiles\n", flow.stats().substeps, flow.stats().activeTiles);
  }
  for (int r = 1; r < 3; ++r) {
    for (size_t i = 0; i < runs[0].surface.size(); ++i) {
      const double d = std::abs(runs[r].surface[i] - runs[0].surface[i]);
      runs[r].mean += d / double(runs[0].surface.size());
      runs[r].max = std::max(runs[r].max, d);
    }
  }
  std::printf("[local steps] %.2f -> %.2f ms/tick running %.0f%% of the tile steps; surface off by %.4f m on average, "
              "%.3f m at most (one tick of time: %.4f, %.3f)\n",
              runs[0].ms, runs[1].ms, 100.0 * runs[1].share, runs[1].mean, runs[1].max, runs[2].mean, runs[2].max);
  EXPECT_LT(runs[1].share, 0.7);
  EXPECT_LT(runs[1].mean, 0.01);
  EXPECT_EQ(test::gValidationErrors, 0);
}

TEST_F(CmsLayeredFlow, BenchmarkScreenshot2AndPlanetaryScaleGpu) {
  REQUIRE_GPU();
  // 1) Exact Screenshot 2 scale: 241,867 m^3 tank (110 m x 110 m x 20 m) with wall hole.
  {
    auto tankCols = [](const LayeredFlow::TileKey& tk, i32 lx, i32 lz,
                       LayeredFlow::Interval out[LayeredFlow::kMaxLayers]) -> u32 {
      const i32 gx = tk.tx * LayeredFlow::kTileSide + lx;
      const i32 gz = tk.tz * LayeredFlow::kTileSide + lz;
      const bool inBlock = gx >= 0 && gx < 126 && gz >= 0 && gz < 126;
      const bool inTank = gx >= 8 && gx < 118 && gz >= 8 && gz < 118;
      const bool inHole = gx >= 118 && gx < 126 && gz >= 60 && gz < 66;
      if (inTank || !inBlock) {
        out[0] = {0.0f, LayeredFlow::kSkyCeil};
        return 1;
      }
      if (inHole) {
        out[0] = {4.0f, 7.0f};
        out[1] = {24.0f, LayeredFlow::kSkyCeil};
        return 2;
      }
      out[0] = {24.0f, LayeredFlow::kSkyCeil};
      return 1;
    };
    LayeredFlow::Settings s;
    s.spacing = 1.0;
    s.sleepTicks = 0;
    LayeredFlow flow(tankCols, s);
    flow.useGpu(&gpu(), true);
    flow.activateBox(-16, -16, 160, 144);
    const double vol = flow.fillBox({8, 0, 8}, {118, 20, 118});
    ASSERT_NEAR(vol, 242000.0, 100.0);
    flow.advance(2); // warmup
    const auto t0 = std::chrono::steady_clock::now();
    flow.advance(40);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 40.0;
    checkExactBudget(flow);
    std::printf("[Bench] 242k m^3 tank + wall hole (%zu tiles, %zu wet cols): %.3f ms/tick (substeps=%u, VRAM=%.1f MiB)\n",
                flow.stats().activeTiles, flow.stats().wetColumns, ms, flow.stats().substeps / 40u,
                double(gpu().deviceBytes()) / (1024.0 * 1024.0));
    EXPECT_LT(ms, 20.0);
  }

  // 2) Planetary scale: 4,096 active tiles = 1,048,576 columns (1 km x 1 km at 1 m)!
  {
    auto valleyCols = [](const LayeredFlow::TileKey& tk, i32 lx, i32 lz,
                         LayeredFlow::Interval out[LayeredFlow::kMaxLayers]) -> u32 {
      const float x = float(tk.tx * LayeredFlow::kTileSide + lx);
      const float z = float(tk.tz * LayeredFlow::kTileSide + lz);
      const float bed = 0.01f * std::abs(z - 512.0f) + 0.005f * x;
      out[0] = {bed, LayeredFlow::kSkyCeil};
      return 1;
    };
    LayeredFlow::Settings s;
    s.spacing = 1.0;
    s.sleepTicks = 0;
    GpuLayeredFlow bigGpu(test::headless().ctx);
    LayeredFlow flow(valleyCols, s);
    flow.useGpu(&bigGpu, true);
    flow.activateBox(0, 0, 1023, 1023); // 64 x 64 = 4,096 tiles = 1,048,576 columns!
    flow.fillBox({0, 0, 0}, {512, 8, 1024});
    flow.advance(2); // warmup
    const auto t0 = std::chrono::steady_clock::now();
    flow.advance(20);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 20.0;
    checkExactBudget(flow);
    std::printf("[Bench] 1M columns (%zu active tiles, %zu wet cols): %.3f ms/tick (substeps=%u, VRAM=%.1f MiB)\n",
                flow.stats().activeTiles, flow.stats().wetColumns, ms, flow.stats().substeps / 20u,
                double(bigGpu.deviceBytes()) / (1024.0 * 1024.0));
    EXPECT_LT(ms, 50.0);
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}
