#include <gtest/gtest.h>

#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <numbers>

#include "forge/lay.hpp"
#include "forge/radio.hpp"
#include "forge/screen.hpp"
#include "forge/simulation.hpp"

namespace forge {
namespace {

constexpr double kRadius = 10000, kRad = std::numbers::pi / 180;

/// So far north and east on a planet of 10 km, in degrees, and so high.
DVec3 spot(double north, double east, double high) {
  const double a = north * kRad, b = east * kRad;
  return DVec3{std::cos(a) * std::cos(b), std::sin(a), -std::cos(a) * std::sin(b)} * (kRadius + high);
}
/// A ball, with a hill where one is wanted.
struct Ball {
  DVec3 hill{0, 1, 0};
  double high = 0, wide = 300;
  std::optional<DVec3> operator()(DVec3 from, Vec3) const {
    const DVec3 up = normalized(from);
    const double far = length(up - normalized(hill)) * kRadius;
    return up * (kRadius + high * std::exp(-far * far / (wide * wide)));
  }
};
/// Where lines from two beacons cross, on the side where `near` is: each goes
/// along a great circle, and those meet where both their planes do.
DVec3 crossing(DVec3 a, double fromA, DVec3 b, double fromB, DVec3 near) {
  const auto plane = [](DVec3 at, double degrees) {
    const Compass c = Compass::at(at, kRadius);
    return cross(normalized(at), c.north * std::cos(degrees * kRad) + c.east * std::sin(degrees * kRad));
  };
  const DVec3 on = normalized(cross(plane(a, fromA), plane(b, fromB)));
  return (dot(on, near) < 0 ? on * -1.0 : on) * kRadius;
}

TEST(Radio, BearingsAreAsOnAMap) {
  const DVec3 here = spot(30, 40, 0);
  EXPECT_GT(std::cos(bearing(here, spot(31, 40, 0), kRadius) * kRad), 1 - 1e-12) << "0 and 360 are one";
  EXPECT_NEAR(bearing(here, spot(29, 40, 0), kRadius), 180, 1e-6);
  EXPECT_NEAR(bearing(here, spot(30, 40.01, 0), kRadius), 90, 0.01);
  EXPECT_NEAR(bearing(here, spot(30, 39.99, 0), kRadius), 270, 0.01);
  EXPECT_NEAR(bearing({0, 0, 0}, {10, 3, -10}, 0), 45, 1e-9) << "flat ground has its north at -Z";
  // At a pole there is some answer.
  EXPECT_TRUE(std::isfinite(bearing(spot(90, 0, 0), here, kRadius)));
}

/// What docs/forge-navigation.md asks of phase 1.
TEST(Radio, TwoBeaconsSayWhereOneIs) {
  double worst = 0, rounded = 0;
  for (const auto& [n, e] : {std::pair{44.0, 11.0}, {52.0, 3.0}, {47.5, 14.0}, {40.0, 6.5}}) {
    const DVec3 a = spot(45, 5, 60), b = spot(49, 8, 110), me = spot(n, e, 2);
    const double fromA = bearing(a, me, kRadius), fromB = bearing(b, me, kRadius);
    const DVec3 ground = normalized(me) * kRadius;
    worst = std::max(worst, length(crossing(a, fromA, b, fromB, me) - ground));
    rounded = std::max(rounded, length(crossing(a, std::round(fromA), b, std::round(fromB), me) - ground));
  }
  std::printf("[radio] off by %.3f m at most, and %.0f m when read to a degree\n", worst, rounded);
  EXPECT_LT(worst, 10);
  EXPECT_LT(rounded, 80);
}

TEST(Radio, ThePlanetAndRidgesAreInTheWay) {
  const auto at = [](double metres, double mast, double ear, const Ball& ball) {
    const double degrees = metres / kRadius / kRad;
    return radioSignal(spot(0, 0, mast), spot(0, degrees, ear), kRadius, ball);
  };
  const Ball bare;
  std::printf("[radio] a mast on flat land:");
  for (const double far : {500.0, 1000.0, 2000.0, 3000.0, 4000.0, 5000.0, 6000.0}) std::printf(" %.0f m %.0f %%,", far, at(far, 12, 2, bare) * 100);
  std::printf("\n[radio] and one 150 m up:   ");
  for (const double far : {500.0, 1000.0, 2000.0, 3000.0, 4000.0, 5000.0, 6000.0}) std::printf(" %.0f m %.0f %%,", far, at(far, 162, 2, bare) * 100);
  std::printf("\n");
  EXPECT_GT(at(500, 12, 2, bare), 0.9) << "nothing is in between";
  double last = 1;
  for (double far = 100; far < 9000; far += 100) {
    const double now = at(far, 12, 2, bare);
    EXPECT_LE(now, last + 1e-9);
    last = now;
  }
  EXPECT_EQ(last, 0);
  EXPECT_LT(at(5000, 12, 2, bare), kRadioLeast);
  EXPECT_GT(at(5000, 162, 2, bare), kRadioLeast) << "higher up it goes farther";
  EXPECT_GT(at(5000, 162, 60, bare), at(5000, 162, 2, bare)) << "and so it does for who climbs a hill";
  const Ball ridge{spot(0, 1000 / kRadius / kRad, 0), 80};
  EXPECT_LT(at(2000, 12, 2, ridge), at(2000, 12, 2, bare) * 0.7);
  EXPECT_NEAR(at(900, 12, 2, bare), radioSignal(spot(0, 900 / kRadius / kRad, 2), spot(0, 0, 12), kRadius, bare), 1e-9) << "the same both ways";
}

/// A small dam for power, and masts on its grid.
struct Masts : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-radio-" + std::to_string(getpid()));
  std::string error;
  PartRef turbine, a, b;
  void SetUp() override {
    std::filesystem::create_directories(folder);
    ASSERT_TRUE(sim->setParts(FORGE_PARTS, error)) << error;
    ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
    ASSERT_TRUE(sim->startWater(nullptr, {}, error)) << error;
    const auto wall = [&](DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim->addSolidBox((hi - lo) * 0.5, {(lo + hi) * 0.5, {}})); };
    wall({-7, -1, -7}, {-6, 5, 7}), wall({6, -1, -7}, {7, 5, 7}), wall({-6, -1, -7}, {6, 5, -6});
    wall({-6, -1, 6}, {-1.5, 5, 7}), wall({1.5, -1, 6}, {6, 5, 7}), wall({-1.5, 2, 6}, {1.5, 5, 7});
    turbine = sim->build({.construct = 0, .pose = {{-1.5, 0, 6}, {}}, .kind = "power.turbine", .cell = {0, -4, 0}}).part;
    a = mast({20, 0, 20}), b = mast({40, 0, 0});
    tie(turbine, a), tie(a, b);
    for (int i = 0; i < 60; ++i) sim->pour({0, 1.2, 0}, 1.4f), run(0.1);
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  PartRef put(const char* kind, DVec3 at) {
    const PartDef* def = sim->parts()->find(kind);
    const auto made = sim->build({.construct = 0, .pose = {at - DVec3((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f), {}}, .kind = kind, .cell = {0, 0, 0}});
    EXPECT_EQ(made.outcome, Outcome::Done) << kind;
    return made.part;
  }
  PartRef mast(DVec3 at) { return put("nav.vor", at); }
  void tie(PartRef x, PartRef y) { EXPECT_EQ(sim->tie({sim->part(x), sim->part(y)}), Outcome::Done); }
  void run(double seconds) {
    for (int i = 0; i < int(seconds * kTickRate); ++i) sim->step();
  }
  Beacon of(PartRef part) {
    for (const Beacon& b : sim->beacons())
      if (b.part == part) return b;
    ADD_FAILURE() << "it is not there";
    return {};
  }
};

TEST_F(Masts, OneSendsWhileItHasPower) {
  EXPECT_TRUE(of(a).sends);
  EXPECT_NEAR(of(a).top.y, 11.5, 0.5);
  const auto heard = sim->hear(a, {120, 2, 20});
  ASSERT_TRUE(heard);
  EXPECT_NEAR(heard->bearing, 90, 0.5);
  EXPECT_GT(heard->signal, 0.9);
  ASSERT_EQ(sim->flip({sim->part(a), false}), Outcome::Done);
  EXPECT_FALSE(of(a).sends);
  EXPECT_FALSE(sim->hear(a, {120, 2, 20}));
}

TEST_F(Masts, EachHasItsOwnCallAndItIsChangedOnAScreen) {
  EXPECT_EQ(of(a).call.size(), 3u);
  EXPECT_NE(of(a).call, of(b).call);
  const PartRef screen = put("logic.hmi", {24, 0.6, 24});
  tie(a, screen), run(1);
  const auto shows = [&] { return *sim->screen(sim->part(screen)); };
  const auto widget = [&](std::string_view id) -> std::pair<ScreenLayout::Widget, Reading> {
    const ScreenState s = shows();
    for (size_t i = 0; i < s.layout.widgets.size() && i < s.readings.size(); ++i)
      if (s.layout.widgets[i].id == id) return {s.layout.widgets[i], s.readings[i]};
    ADD_FAILURE() << "there is no " << id;
    return {};
  };
  EXPECT_EQ(shows().layout.title, "RADIO BEACON " + of(a).call);
  EXPECT_TRUE(shows().layout.sound());
  EXPECT_EQ(ScreenLayout::read(shows().layout.written()), shows().layout);
  // It hears the other one: that is east and north of here, so this is south
  // and west of it.
  EXPECT_EQ(widget("from-1").first.title, "FROM " + of(b).call);
  EXPECT_NEAR(widget("from-1").second.value, 225, 1);
  EXPECT_GT(widget("signal-1").second.value, 95);

  const std::string was = of(a).call;
  const auto press = [&](std::string_view id) {
    const auto w = widget(id).first;
    EXPECT_EQ(sim->press({sim->part(screen), w.x + 5, w.y + 5}), Outcome::Done);
    run(0.2);
  };
  press("btn-up-2");
  EXPECT_EQ(of(a).call[1], char('A' + (was[1] - 'A' + 1) % 26));
  EXPECT_EQ(of(a).call[0], was[0]);
  EXPECT_EQ(shows().layout.title, "RADIO BEACON " + of(a).call);
  press("btn-down-2");
  EXPECT_EQ(of(a).call, was);
  for (int i = 0; i < 26; ++i) press("btn-down-3");
  EXPECT_EQ(of(a).call, was) << "all the way round";
  // One that is off is not heard any more.
  ASSERT_EQ(sim->flip({sim->part(b), false}), Outcome::Done);
  run(1);
  EXPECT_TRUE(std::ranges::none_of(shows().layout.widgets, [](const auto& w) { return w.id == "from-1"; }));
}

TEST_F(Masts, ACallIsKeptInASave) {
  const PartRef screen = put("logic.hmi", {24, 0.6, 24});
  tie(a, screen), run(1);
  for (const auto& w : sim->screen(sim->part(screen))->layout.widgets)
    if (w.id == "btn-up-1") {
      ASSERT_EQ(sim->press({sim->part(screen), w.x + 5, w.y + 5}), Outcome::Done);
    }
  const std::string call = of(a).call, other = of(b).call;
  sim->save(folder / "world");
  std::string answer = "none";
  for (int i = 0; i < 200 && answer == "none"; ++i)
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  ASSERT_EQ(answer, "");
  sim = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(sim) << error;
  EXPECT_EQ(of(a).call, call);
  EXPECT_EQ(of(b).call, other);
}

/// What one has in the hand while walking.
TEST_F(Masts, AReceiverHasWhatIsHeardWhereOneIs) {
  const EntityId me = sim->join({20, 0.1, 80}, {0, 0, -1});
  auto ask = [&, n = 0u](Action what) mutable {
    const Request r{me, ++n, std::move(what)};
    EXPECT_EQ(sim->step({&r, 1}).results.at(0).outcome, Outcome::Done);
    run(0.5);
  };
  run(1);
  EXPECT_TRUE(sim->stations(me).empty()) << "it is in the pocket";
  ask(TakeOut{InHand::Receiver});
  auto has = sim->stations(me);
  ASSERT_EQ(has.size(), 2u);
  EXPECT_EQ(has[0].part, a);
  EXPECT_EQ(has[0].call, of(a).call);
  // South of the first one, and south and west of the other.
  EXPECT_NEAR(has[0].bearing, 180, 1);
  EXPECT_NEAR(has[1].bearing, 194, 1);
  EXPECT_GT(has[0].signal, 0.95f);
  // Only news is told, and that goes on while there is any.
  int told = 0;
  for (int i = 0; i < 120; ++i) told += int(sim->step().heard.size());
  EXPECT_EQ(told, 0);
  sim->input(me, {.sequence = 1, .keys = kRight | kBoost, .heading = {0, 0, -1}});
  for (int i = 0; i < 180; ++i) told += int(sim->step().heard.size());
  EXPECT_GT(told, 4);
  EXPECT_LE(told, 13);
  EXPECT_LT(sim->stations(me)[0].bearing, 178);
  ASSERT_EQ(sim->flip({sim->part(a), false}), Outcome::Done);
  run(0.5);
  ASSERT_EQ(sim->stations(me).size(), 1u);
  EXPECT_EQ(sim->stations(me)[0].part, b);
  ASSERT_EQ(sim->unbuild(b), Outcome::Done);
  run(0.5);
  EXPECT_TRUE(sim->stations(me).empty());
  ASSERT_EQ(sim->flip({sim->part(a), true}), Outcome::Done);
  run(0.5);
  EXPECT_EQ(sim->stations(me).size(), 1u);
  ask(TakeOut{});
  EXPECT_TRUE(sim->stations(me).empty());
}

}  // namespace
}  // namespace forge
