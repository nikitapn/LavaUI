#include "voxel/cms/water_pages.hpp"
#include <filesystem>
#include <fstream>
#include <unistd.h>
// Runtime surface flow. Beds are in metres, water budgets in m³.
#include <gtest/gtest.h>

#include "voxel/cms/surface_flow.hpp"

#include <cmath>

using namespace cms;
namespace {
constexpr u32 n = 32;
constexpr water::Lattice grid{n, n + 1};

u32 slot(u32 face, u32 i, u32 j) {
  return u32(grid.slot(face, i, j));
}

void checkBudget(const SurfaceFlow& flow) {
  EXPECT_NEAR(flow.stored() + flow.oceanOut(), flow.initial() + flow.oceanIn(),
              1e-10 * std::max(1.0, flow.initial() + flow.oceanIn()));
}

// A 4 m deep reservoir between high banks. The dry bed at its right runs
// across the +X/+Y seam. On +Y, +X points along V instead of U.
WaterGround channel() {
  return WaterGround(n, 64, [](u32 face, u32 i, u32 j) {
    if (face == 2 && i == 16 && j == 19) return -1;
    if (face == 0 && j == 16 && i >= 8 && i < 14) return 4;
    if (face == 0 && j == 16 && i == 14) return 8;
    if (face == 0 && j == 16 && i > 14) return 2;
    if (face == 2 && i == 16 && j >= 20) return 2;
    return 20;
  });
}
} // namespace

TEST(CmsWaterFlow, StillLakePreservesAtlasAndVolume) {
  const auto ground = channel();
  SurfaceFlow flow(ground, 0);
  const auto original = flood(ground, 0);
  flow.advance(ground, 300);
  EXPECT_FALSE(flow.moving());
  EXPECT_EQ(flow.map(ground).level, original.level);
  EXPECT_NEAR(flow.depth(slot(0, 13, 16)), 4, 1e-12);
  EXPECT_DOUBLE_EQ(flow.depth(slot(0, 15, 16)), 0);
  EXPECT_EQ(flow.discharge(slot(0, 13, 16), slot(0, 14, 16)), 0);
  EXPECT_LT(flow.columns(), 50u);
  checkBudget(flow);
}

TEST(CmsWaterFlow, BreachAdvancesAcrossTilesAndChangesAxesAtSeam) {
  auto ground = channel();
  SurfaceFlow flow(ground, 0);
  flow.advance(ground, 1);
  const auto tiles = flow.tiles();
  const auto gate = slot(0, 14, 16), up = slot(0, 13, 16);
  ground.setDelta(gate, -6);
  flow.advance(ground, 1);
  EXPECT_TRUE(flow.moving());
  EXPECT_GT(flow.depth(gate), 0);
  EXPECT_DOUBLE_EQ(flow.depth(slot(0, 15, 16)), 0) << "no same-step forwarding";
  EXPECT_GT(flow.discharge(up, gate), 0);
  EXPECT_DOUBLE_EQ(flow.discharge(up, gate), -flow.discharge(gate, up));
  const auto seam = slot(0, n, 16), twin = slot(2, 16, n);
  bool crossed = false;
  for (int i = 0; i < 120; ++i) {
    flow.advance(ground, 10);
    checkBudget(flow);
    EXPECT_DOUBLE_EQ(flow.depth(seam), flow.depth(twin));
    EXPECT_DOUBLE_EQ(flow.discharge(seam, slot(2, 16, n - 1)), flow.discharge(twin, slot(2, 16, n - 1)));
    if (flow.depth(slot(2, 16, n - 3)) > 0.01) {
      crossed = true;
      break;
    }
  }
  EXPECT_TRUE(crossed);
  EXPECT_GT(flow.tiles(), tiles);
  EXPECT_LT(flow.depth(up), 4);
  EXPECT_GT(flow.map(ground).at(2, 16, n - 3), 2);
  EXPECT_EQ(flow.oceanOut(), 0);
  EXPECT_EQ(flow.oceanIn(), 0);
}

TEST(CmsWaterFlow, ResealingASeaChannelRetainsWaterAndStopsExchange) {
  WaterGround ground(n, 64, [](u32 face, u32 i, u32 j) {
    if (face == 0 && i == 8 && j == 8) return -2;
    return face == 0 && i >= 9 && i < 19 && j == 8 ? 10 : 20;
  });
  SurfaceFlow flow(ground, 0);
  for (u32 i = 9; i < 19; ++i) ground.setDelta(slot(0, i, 8), -12);
  flow.advance(ground, 1);
  EXPECT_GT(flow.oceanIn(), 0);
  EXPECT_EQ(flow.depth(slot(0, 18, 8)), 0);
  flow.advance(ground, 400);
  EXPECT_GT(flow.depth(slot(0, 18, 8)), 0.1);
  checkBudget(flow);
  ground.setDelta(slot(0, 9, 8), 0);
  flow.advance(ground, 200);
  const double retained = flow.stored();
  EXPECT_GT(retained, 0);
  // A film left on the raised gate can still drain in either direction.
  // Water below the crest on the landward side must stay there.
  const double film = flow.depth(slot(0, 9, 8)) * water::footprint(grid, slot(0, 9, 8), 64);
  const double inflow = flow.oceanIn();
  flow.advance(ground, 100);
  EXPECT_EQ(flow.oceanIn(), inflow);
  EXPECT_GE(flow.stored(), retained - film - 1e-8);
  checkBudget(flow);
}

TEST(CmsWaterFlow, CopiesPreserveMomentumAndBatchingDoesNotChangeTime) {
  auto ground = channel();
  ground.setDelta(slot(0, 14, 16), -5);
  SurfaceFlow a(ground, 0);
  a.advance(ground, 10);
  auto b = a;
  a.advance(ground, 50);
  for (int i = 0; i < 50; ++i) b.advance(ground, 1);
  EXPECT_EQ(a.map(ground).level, b.map(ground).level);
  EXPECT_DOUBLE_EQ(a.discharge(slot(0, 13, 16), slot(0, 14, 16)),
                   b.discharge(slot(0, 13, 16), slot(0, 14, 16)));
  checkBudget(a);
  checkBudget(b);
}

TEST(CmsWaterFlow, AxialBreachOnlySamplesTheReachableFace) {
  const WaterGround ground(512, 1000, [](u32, u32, u32) { return 0; });
  size_t visits = 0, unreachable = 0;
  ground.columnsThrough(vec3(-54, -54, 1006), vec3(54, 54, 1114), [&](size_t slot, const vec3&) {
    ++visits;
    if (slot / (513 * 513) != 4) ++unreachable;
  });
  EXPECT_EQ(unreachable, 0u);
  EXPECT_GT(visits, 0u);
  EXPECT_LT(visits, 1000u);
}

TEST(CmsWaterFlow, DrainedSlopeClearsWithoutLosingWaterInThePit) {
  // A perched lake spills down a long slope into a newly excavated pit.
  // The open valley originally ran all the way to the sea.
  WaterGround ground(n, 320, [](u32 face, u32 i, u32 j) {
    if (face != 0 || j != 16 || i < 5 || i > 25) return 110;
    if (i < 9) return 92;
    if (i == 9) return 100;
    return 94 - 6 * int(i - 9);
  });
  SurfaceFlow flow(ground, 0);
  ground.setDelta(slot(0, 9, 16), -10);
  ground.setDelta(slot(0, 22, 16), -80);
  bool seen = false;
  for (int i = 0; i < 600; ++i) {
    flow.advance(ground, 10);
    seen |= flow.depth(slot(0, 16, 16)) > 0.01;
  }
  EXPECT_TRUE(seen);
  const auto map = flow.map(ground);
  for (u32 i = 11; i < 21; ++i) {
    EXPECT_EQ(map.at(0, i, 16), WaterMap::kDry) << i;
    EXPECT_LT(flow.depth(slot(0, i, 16)), 0.001) << i;
  }
  EXPECT_GT(flow.depth(slot(0, 22, 16)), 1);
  EXPECT_EQ(flow.oceanOut(), 0);
  checkBudget(flow);
}

TEST(CmsWaterFlow, ShallowWaterDoesNotProjectOverACliff) {
  auto ground = channel();
  SurfaceFlow flow(ground, 0);
  // The last two lake columns rise with their beds. A 4 m deep pool
  // remains visible on top, but cannot project 104 m down the drop.
  ground.setDelta(slot(0, 12, 16), 104);
  ground.setDelta(slot(0, 13, 16), 104);
  ground.setDelta(slot(0, 12, 17), 104);
  ground.setDelta(slot(0, 13, 17), 104);
  flow.advance(ground, 0);
  const auto map = flow.map(ground);
  EXPECT_FLOAT_EQ(map.at(0, 12, 16), 112);
  EXPECT_EQ(map.at(0, 13, 16), WaterMap::kDry);
  checkBudget(flow);
}

// W5: trading with the volumetric solver. A draw comes out of the corners
// of a map cell in proportion, a deposit lands on its lowest corner (made
// on dry ground if needed), and the budget counts both.
TEST(CmsWaterFlow, ExchangeWithTheVolumetricSolverKeepsTheBudget) {
  const auto ground = channel();
  SurfaceFlow flow(ground, 0);
  const auto budget = [&] {
    return flow.stored() + flow.volumetric() + flow.oceanOut() - flow.oceanIn() - flow.initial();
  };
  // Map cell (12, 15) on +X has corners at j = 15 (dry banks, 20 m) and
  // j = 16 (the reservoir, 4 m water over a 4 m bed).
  const double before = flow.depth(slot(0, 12, 16)) + flow.depth(slot(0, 13, 16));
  ASSERT_GT(before, 0);
  ASSERT_TRUE(flow.exchange(&ground, 0, 12, 15, 5.0));
  EXPECT_LT(flow.depth(slot(0, 12, 16)) + flow.depth(slot(0, 13, 16)), before);
  EXPECT_NEAR(budget(), 0, 1e-9);

  // Water arriving on dry ground far from any cell the solver has made.
  EXPECT_FALSE(flow.exchange(nullptr, 1, 20, 20, -3.0)) << "nothing to put it on";
  ASSERT_TRUE(flow.exchange(&ground, 1, 20, 20, -3.0));
  EXPECT_TRUE(flow.moving());
  EXPECT_NEAR(budget(), 0, 1e-9);
  flow.advance(ground, 50);
  EXPECT_NEAR(budget(), 0, 1e-9) << "it runs off, but none is lost";

  // A sea corner trades with the ocean.
  WaterGround coast(n, 64, [](u32 face, u32, u32) { return face == 3 ? -10.0 : 20.0; });
  SurfaceFlow sea(coast, 0);
  sea.advance(coast, 1);
  ASSERT_TRUE(sea.exchange(&coast, 3, 10, 10, 2.0));
  EXPECT_EQ(sea.oceanIn(), 2.0);
  EXPECT_NEAR(sea.stored() + sea.volumetric() + sea.oceanOut() - sea.oceanIn() - sea.initial(), 0, 1e-9);
}

TEST(CmsWaterPages, MidBreachResumeAndInterruptedCommit) {
  auto ground = channel();
  std::optional<SurfaceFlow> live(std::in_place,ground,0);
  ground.setDelta(slot(0,14,16),-6);
  live->advance(ground,7);
  WaterPages archive;
  archive.capture({},live);
  char folder[] = "/tmp/forge-water-XXXXXX";
  ASSERT_TRUE(mkdtemp(folder));
  const std::string path = std::string(folder)+"/state.water", edits = std::string(folder)+"/terrain.cms";
  std::ofstream(edits) << "first terrain";
  const auto first = archive.commit(path,0,edits);
  const auto second = archive.commit(path,first,edits);
  EXPECT_LT(second-first,first);
  std::filesystem::resize_file(path,second-5);
  EXPECT_THROW(WaterPages::open(path,second,edits),std::runtime_error);
  auto saved = WaterPages::open(path,first,edits);
  WaterState state;
  std::optional<SurfaceFlow> resumed;
  saved.restore(state,resumed);
  ASSERT_TRUE(resumed);
  live->advance(ground,21);
  resumed->advance(ground,21);
  EXPECT_EQ(live->stored(),resumed->stored());
  EXPECT_EQ(live->discharge(slot(0,13,16),slot(0,14,16)),resumed->discharge(slot(0,13,16),slot(0,14,16)));
  EXPECT_EQ(live->map(ground).level,resumed->map(ground).level);
  std::ofstream(edits) << "second terrain";
  EXPECT_THROW(WaterPages::open(path,first,edits),std::runtime_error);
  std::ofstream(edits) << "first terrain";
  std::fstream file(path,std::ios::binary|std::ios::out|std::ios::in);
  char byte;
  file.read(&byte,1);
  file.seekp(0).put(byte^1).flush();
  EXPECT_THROW(WaterPages::open(path,first,edits),std::runtime_error);
  std::filesystem::remove_all(folder);
}

TEST(CmsWaterPages, BasinConnectivityAndTotals) {
  auto ground = channel();
  const auto old = settleWater(ground,0).state;
  WaterPages archive;
  archive.capture(old,{});
  WaterState saved;
  std::optional<SurfaceFlow> surface;
  archive.restore(saved,surface);
  EXPECT_EQ(saved.stored(),old.stored());
  ASSERT_EQ(saved.basins.size(),old.basins.size());
  ground.setDelta(slot(0,14,16),-6);
  EXPECT_EQ(settleWater(ground,0,&saved).map.level,settleWater(ground,0,&old).map.level);
}
