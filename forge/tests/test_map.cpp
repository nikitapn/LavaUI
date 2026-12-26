#include <gtest/gtest.h>

#include <unistd.h>

#include <cmath>
#include <filesystem>

#include "forge/map.hpp"
#include "forge/radio.hpp"
#include "forge/screen.hpp"
#include "forge/simulation.hpp"
#include "forge/snap.hpp"

namespace forge {
namespace {

constexpr double kRadius = 10000;

MapSheet sheetAt(DVec3 up) { return {.id = 1, .origin = normalized(up) * (kRadius + 40)}; }

/// Where two lines cross on paper, as somebody with a ruler sees it.
MapPoint crossing(MapPoint a, MapPoint toA, MapPoint b, MapPoint toB) {
  const double px = double(toA.x) - a.x, py = double(toA.y) - a.y, qx = double(toB.x) - b.x, qy = double(toB.y) - b.y;
  const double t = ((double(b.x) - a.x) * qy - (double(b.y) - a.y) * qx) / (px * qy - py * qx);
  return {float(a.x + px * t), float(a.y + py * t)};
}

TEST(Map, APlaceIsWhereItWas) {
  for (const DVec3 up : {DVec3{0.3, 0.5, -0.7}, {1, 0, 0}, {-0.4, -0.9, 0.2}}) {
    const MapSheet s = sheetAt(up);
    for (const MapPoint p : {MapPoint{0, 0}, {2500, -1200}, {-3000, 3000}}) {
      const auto back = onSheet(s, offSheet(s, p, kRadius), kRadius);
      ASSERT_TRUE(back);
      EXPECT_NEAR(back->x, p.x, 0.01); EXPECT_NEAR(back->y, p.y, 0.01);
    }
    EXPECT_FALSE(onSheet(s, s.origin * -1.0, kRadius)) << "the other side of the planet";
    // 1 km north by the ground is up on paper.
    const Compass c = Compass::at(s.origin, kRadius);
    const auto north = onSheet(s, s.origin + c.north * 1000.0, kRadius);
    EXPECT_NEAR(north->x, 0, 1); EXPECT_NEAR(north->y, 1000, 5);
  }
  // And on flat ground, north is -Z.
  MapSheet flat{.id = 1, .origin = {10, 0, 10}};
  EXPECT_NEAR(onSheet(flat, {110, 5, -190}, 0)->x, 100, 1e-3);
  EXPECT_NEAR(onSheet(flat, {110, 5, -190}, 0)->y, 200, 1e-3);
}

/// What the plan asks: two pins, and what a compass read at each, cross where
/// one stands. Also far from the middle, where north is not up any more.
TEST(Map, TwoBearingsCrossWhereOneIs) {
  double worst = 0;
  for (const DVec3 up : {DVec3{0.3, 0.5, -0.7}, {0.7, 0.7, 0}, {-0.4, -0.8, 0.4}}) {
    MapSheet s = sheetAt(up);
    const MapPoint a{-2600, -2100}, b{2400, -1700}, me{700, 1900};
    const DVec3 here = offSheet(s, me, kRadius);
    std::vector<MapRay> rays;
    for (const MapPoint p : {a, b}) {
      MapEdit pin = MapPin{.at = p, .is = MapPin::Is::Vor};
      ASSERT_TRUE(s.apply(pin));
      MapEdit ray = MapRay{.at = p, .bearing = float(bearing(offSheet(s, p, kRadius), here, kRadius))};
      ASSERT_TRUE(s.apply(ray));
    }
    const MapPoint x = crossing(s.rays[0].at, endOf(s, s.rays[0], kRadius), s.rays[1].at, endOf(s, s.rays[1], kRadius));
    worst = std::max(worst, std::hypot(double(x.x) - me.x, double(x.y) - me.y));
  }
  EXPECT_LT(worst, 1);
  const MapSheet s = sheetAt({0.3, 0.5, -0.7});
  EXPECT_NEAR(metresBetween(s, {0, 0}, {2000, 0}, kRadius), std::atan(0.2) * kRadius, 0.1);
  EXPECT_NEAR(metresBetween(s, {0, 0}, {30, 40}, 0), 50, 1e-3);
}

TEST(Map, TakesNoNonsense) {
  MapSheet s = sheetAt({0, 1, 0});
  const auto put = [&](MapEdit e) { return s.apply(e); };
  EXPECT_FALSE(put(MapPin{.at = {4000, 0}})) << "beside the paper";
  EXPECT_FALSE(put(MapPin{.at = {NAN, 0}}));
  EXPECT_FALSE(put(MapPin{.is = MapPin::Is(9)}));
  EXPECT_FALSE(put(MapPin{.label = std::string(25, 'A')}));
  EXPECT_FALSE(put(MapPin{.label = "A\nB"}));
  EXPECT_FALSE(put(MapRay{.bearing = NAN}));
  EXPECT_FALSE(put(MapRay{.bearing = -4}));
  EXPECT_FALSE(put(MapStroke{.points = {{0, 0}}}));
  EXPECT_FALSE(put(MapStroke{.color = 7, .points = {{0, 0}, {1, 1}}}));
  EXPECT_FALSE(put(MapStroke{.points = std::vector<std::array<int16_t, 2>>(65)}));
  EXPECT_FALSE(put(MapErase{5}));
  EXPECT_TRUE(s.pins.empty() && s.rays.empty() && s.strokes.empty());
  for (size_t i = 0; i < MapSheet::kRays; ++i) ASSERT_TRUE(put(MapRay{}));
  EXPECT_FALSE(put(MapRay{})) << "it is full";
  EXPECT_TRUE(s.sound());
  // A number is not given again.
  const uint32_t next = s.next;
  EXPECT_TRUE(put(MapErase{next - 1}) && put(MapRay{}));
  EXPECT_EQ(s.rays.back().id, next);
  s.next = 3;
  EXPECT_FALSE(s.sound());
}

/// Somebody with a pointer.
struct Hand : testing::Test {
  MapSheet sheet = sheetAt({0.3, 0.5, -0.7});
  MapHand hand;
  bool click(float x, float y) {
    auto edit = hand.press(sheet, kRadius, x, y);
    return edit && sheet.apply(*edit);
  }
  bool push(std::string_view title) {
    for (const auto& b : hand.buttons())
      if (b.title == title) return click(b.x + 3, b.y + 3);
    ADD_FAILURE() << "there is no " << title;
    return false;
  }
  MapPoint at(MapPoint p) { return hand.seen(sheet, p); }
};

TEST_F(Hand, PutsPinsAndDrawsBearings) {
  for (const char* key : {"VOR", "V", "A", "R", "DEL", "S"}) EXPECT_FALSE(push(key));
  const MapPoint a = at({-1000, 500});
  ASSERT_TRUE(click(a.x, a.y));
  ASSERT_EQ(sheet.pins.size(), 1u);
  EXPECT_EQ(sheet.pins[0].label, "VAS");
  EXPECT_EQ(sheet.pins[0].is, MapPin::Is::Vor);
  EXPECT_NEAR(sheet.pins[0].at.x, -1000, 1); EXPECT_NEAR(sheet.pins[0].at.y, 500, 1);
  EXPECT_TRUE(hand.label.empty());

  push("BEARING");
  EXPECT_FALSE(push("DRAW THE LINE")) << "from nowhere";
  click(a.x + 5, a.y - 5), push("0"), push("9"), push("0"), push("1");
  EXPECT_EQ(hand.degrees, "090") << "three digits and no more";
  ASSERT_TRUE(push("DRAW THE LINE"));
  ASSERT_EQ(sheet.rays.size(), 1u);
  EXPECT_EQ(sheet.rays[0].bearing, 90);
  EXPECT_EQ(sheet.rays[0].at, sheet.pins[0].at);
  push("9"), push("9"), push("9");
  EXPECT_FALSE(push("DRAW THE LINE")) << "there is no such bearing";

  // The line goes away by itself, away from its pin.
  push("ERASE");
  const MapPoint b = at(endOf(sheet, sheet.rays[0], kRadius)), half{(a.x + b.x) / 2, (a.y + b.y) / 2};
  EXPECT_FALSE(click(half.x, half.y + 40));
  ASSERT_TRUE(click(half.x, half.y + 4));
  EXPECT_TRUE(sheet.rays.empty());
  ASSERT_TRUE(click(a.x, a.y));
  EXPECT_TRUE(sheet.pins.empty());
}

TEST_F(Hand, DrawsWithAPencilAndLooksCloser) {
  push("PENCIL"), push("RED");
  EXPECT_FALSE(click(100, 100));
  // A long line keeps both its ends, and is not too much to send.
  for (int i = 1; i <= 500; ++i) hand.drag(sheet, 100 + float(i), 100 + 60 * std::sin(float(i) / 40));
  auto line = hand.release();
  ASSERT_TRUE(line && sheet.apply(*line));
  const auto& points = sheet.strokes[0].points;
  EXPECT_GT(points.size(), 20u); EXPECT_LE(points.size(), MapStroke::kMost);
  const MapPoint first = hand.under(sheet, 100, 100), last = hand.under(sheet, 600, 100 + 60 * std::sin(12.5f));
  EXPECT_NEAR(points.front()[0], first.x, 1); EXPECT_NEAR(points.back()[0], last.x, 30);
  EXPECT_EQ(sheet.strokes[0].color, 2);
  EXPECT_FALSE(hand.release()) << "it is up already";

  push("ZOOM");
  const MapPoint corner = hand.under(sheet, 10, 10);
  click(10, 10);
  EXPECT_EQ(hand.zoom, 2);
  EXPECT_NEAR(hand.under(sheet, 0, 0).x, -3000, 0.5) << "not past the edge";
  for (int i = 0; i < 8; ++i) push("+");
  EXPECT_EQ(hand.zoom, 16);
  const MapPoint p = at(corner), back = hand.under(sheet, p.x, p.y);
  EXPECT_NEAR(back.x, corner.x, 0.1); EXPECT_NEAR(back.y, corner.y, 0.1);
  push("WHOLE SHEET");
  EXPECT_EQ(hand.middle, MapPoint{});
}

struct Boards : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-map-" + std::to_string(getpid()));
  std::string error;
  void SetUp() override {
    std::filesystem::create_directories(folder);
    ASSERT_TRUE(sim->setParts(FORGE_PARTS, error)) << error;
    ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  PartRef put(DVec3 at) {
    const auto made = sim->build({.construct = 0, .pose = {at, {}}, .kind = "prop.map_board", .cell = {0, 0, 0}});
    EXPECT_EQ(made.outcome, Outcome::Done);
    return made.part;
  }
  const MapSheet& sheet(PartRef board) {
    const MapSheet* s = sheetOf(*sim, sim->part(board));
    EXPECT_TRUE(s);
    static const MapSheet none;
    return s ? *s : none;
  }
};

TEST_F(Boards, ThatStandNearShareASheet) {
  const PartRef a = put({0, 2, 0}), b = put({12, 2, 4}), far = put({2900, 2, 0});
  EXPECT_EQ(sheet(a).id, sheet(b).id);
  EXPECT_NE(sheet(a).id, sheet(far).id);
  ASSERT_EQ(sheet(a).pins.size(), 1u) << "where it stands";
  EXPECT_EQ(sheet(a).pins[0].is, MapPin::Is::Base);

  EXPECT_EQ(sim->draw({sim->part(a), MapPin{.id = 77, .at = {500, 200}, .label = "C4 +28m"}}), Outcome::Done);
  EXPECT_EQ(sheet(b).pins.back().label, "C4 +28m");
  EXPECT_EQ(sheet(b).pins.back().id, 2u) << "nobody picks a number";
  EXPECT_EQ(sheet(far).pins.size(), 1u);
  EXPECT_NE(sim->draw({sim->part(a), MapPin{.at = {5000, 0}}}), Outcome::Done);
  EXPECT_EQ(sim->draw({EntityId{}, MapErase{1}}), Outcome::NoSuchThing);
  const Changes& c = sim->step();
  EXPECT_EQ(std::ranges::count_if(c.sheets, [](const auto& s) { return !s.edit; }), 2);
  EXPECT_EQ(std::ranges::count_if(c.sheets, [](const auto& s) { return bool(s.edit); }), 1);

  // A map is not lost with its board.
  ASSERT_EQ(sim->unbuild(a), Outcome::Done);
  ASSERT_EQ(sim->unbuild(b), Outcome::Done);
  EXPECT_EQ(sheet(put({4, 2, 2})).pins.size(), 2u);
}

/// Out in the field one has the sheet of the boards near there, or a new one.
TEST_F(Boards, AMapInTheHandIsTheSameSheet) {
  const EntityId me = sim->join({0, 0.1, 20}, {0, 0, -1});
  uint32_t n = 0;
  const auto ask = [&](Action what) {
    const Request r{me, ++n, std::move(what)};
    return sim->step({&r, 1}).results.at(0).outcome;
  };
  EXPECT_EQ(ask(TakeOut{InHand::Map}), Outcome::Done);
  ASSERT_EQ(sim->sheets().size(), 1u);
  EXPECT_EQ(sim->sheets()[0].pins.at(0).label, "START");
  EXPECT_EQ(ask(TakeOut{InHand::Map}), Outcome::Done);
  EXPECT_EQ(sim->sheets().size(), 1u) << "there is one already";
  const PartRef board = put({30, 2, 0});
  EXPECT_EQ(sheet(board).id, 1u);
  EXPECT_EQ(ask(Draw{{}, MapPin{.at = {100, 50}, .label = "HERE"}, 1}), Outcome::Done);
  EXPECT_EQ(sheet(board).pins.back().label, "HERE");
  EXPECT_EQ(ask(Draw{{}, MapErase{2}, 7}), Outcome::NoSuchThing) << "nobody has that sheet";
  EXPECT_EQ(sheetOver(sim->sheets(), {2000, 0, 0}, 0)->id, 1u);
  EXPECT_FALSE(sheetOver(sim->sheets(), {2900, 0, 0}, 0)) << "too near the edge to go on with";
}

TEST(MapKeys, TypeWhatTheButtonsSay) {
  MapSheet sheet{.id = 1};
  sheet.pins.push_back({.id = 5, .at = {100, 0}});
  MapHand hand;
  const auto type = [&](std::string_view all) {
    std::optional<MapEdit> did;
    for (const char c : all)
      if (auto edit = hand.type(sheet, c)) did = std::move(edit);
    return did;
  };
  EXPECT_FALSE(type("Oil 7x\b!\n\t"));
  EXPECT_EQ(hand.label, "OIL 7");
  hand.tool = MapHand::Tool::Bearing, hand.from = 5;
  EXPECT_FALSE(type("w07x1"));
  EXPECT_EQ(hand.degrees, "071");
  const auto drew = type("\n");
  ASSERT_TRUE(drew);
  EXPECT_FLOAT_EQ(std::get<MapRay>(*drew).bearing, 71);
  EXPECT_EQ(hand.label, "OIL 7");
  hand.tool = MapHand::Tool::Pencil;
  EXPECT_FALSE(type("AB\b\n"));
  EXPECT_EQ(hand.label, "OIL 7") << "there is nothing to write with";
}

TEST_F(Boards, IsTouchedWhereItLooksSo) {
  const PartRef a = put({0, 2, 0});
  // From before it, at the middle of the glass.
  const DVec3 middle = DVec3{0, 2, 0} + DVec3{0.125, 0.125, 0.125} + DVec3{(kBoardGlass.left + kBoardGlass.right) / 2, (kBoardGlass.low + kBoardGlass.high) / 2, kBoardGlass.z} * 0.25;
  const auto spot = screenAt(*sim, middle + DVec3{0, 0, 2}, {0, 0, -3}, 0);
  ASSERT_TRUE(spot);
  EXPECT_EQ(spot->machine, sim->part(a));
  EXPECT_NEAR(spot->x, MapFace::kWidth / 2, 1); EXPECT_NEAR(spot->y, MapFace::kHeight / 2, 1);
  const auto paper = paperOf(*sim, sim->part(a));
  ASSERT_TRUE(paper);
  EXPECT_LT(length(paper->first - middle), 1e-5);
  EXPECT_NEAR(paper->second.z, 1, 1e-6);
  EXPECT_FALSE(screenAt(*sim, middle - DVec3{0, 0, 2}, {0, 0, 3}, 0)) << "from behind";
}

TEST_F(Boards, AMapIsKeptInASave) {
  const PartRef a = put({0, 2, 0});
  const EntityId id = sim->part(a);
  EXPECT_EQ(sim->draw({id, MapPin{.at = {-800, 300}, .is = MapPin::Is::Vor, .label = "VAR"}}), Outcome::Done);
  EXPECT_EQ(sim->draw({id, MapRay{.at = {-800, 300}, .bearing = 71}}), Outcome::Done);
  EXPECT_EQ(sim->draw({id, MapStroke{.color = 1, .points = {{0, 0}, {10, 20}, {-30, 400}}}}), Outcome::Done);
  const MapSheet was = sheet(a);
  sim->save(folder / "world");
  std::string answer = "none";
  for (int i = 0; i < 200 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  sim = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(sim) << error;
  EXPECT_EQ(sheet(a), was);
  EXPECT_EQ(sim->sheets().size(), 1u);
}

}  // namespace
}  // namespace forge
