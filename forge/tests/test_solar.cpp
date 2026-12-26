// Batteries and solar panels.
#include <gtest/gtest.h>

#include <unistd.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>

#include "forge/radio.hpp"
#include "forge/screen.hpp"
#include "forge/simulation.hpp"
#include "planets.hpp"

namespace forge {
namespace {

/// Flat ground, where the sun always shines.
struct Sunny : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-solar-" + std::to_string(getpid()));
  std::string error;
  void SetUp() override {
    std::filesystem::create_directories(folder);
    ASSERT_TRUE(sim->setParts(FORGE_PARTS, error)) << error;
    ground();
  }
  virtual void ground() {
    ASSERT_TRUE(sim->setGround({.recipe = std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  PartRef put(const char* kind, DVec3 at) {
    const PartDef* def = sim->parts()->find(kind);
    const auto made = sim->build({.construct = 0, .pose = {at - DVec3((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f), {}}, .kind = kind, .cell = {0, 0, 0}});
    EXPECT_EQ(made.outcome, Outcome::Done) << kind;
    return made.part;
  }
  void tie(PartRef x, PartRef y, int xSide = 0, int ySide = 0) { EXPECT_EQ(sim->tie({sim->part(x), sim->part(y), xSide, ySide}), Outcome::Done); }
  void run(double seconds) {
    for (int i = 0; i < int(seconds * kTickRate); ++i) sim->step();
  }
  void flip(PartRef part, bool on) { EXPECT_EQ(sim->flip({sim->part(part), on}), Outcome::Done); }
  MachineState of(PartRef part) { return *sim->machine(sim->part(part)); }
  void again() {
    sim->save(folder / "world");
    std::string answer = "none";
    for (int i = 0; i < 300 && answer == "none"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    ASSERT_EQ(answer, "");
    sim = Simulation::load(folder / "world", nullptr, error);
    ASSERT_TRUE(sim) << error;
  }
};

TEST_F(Sunny, APanelGivesWhatIsWantedAndNothingToWhoWantsTooMuch) {
  const PartRef panel = put("power.solar", {0, 0, 0}), lamp = put("power.lamp", {8, 0, 0});
  tie(panel, lamp), run(3);
  const float one = of(lamp).watts;
  EXPECT_GT(of(lamp).level, 0.97f);
  EXPECT_NEAR(of(panel).watts, one, one * 0.05f);
  EXPECT_NEAR(of(panel).hertz, 50, 0.1);
  EXPECT_EQ(of(panel).level, 1) << "without a sky the sun is always there";
  EXPECT_EQ(sim->tie({sim->part(panel), sim->part(lamp), 1, 0}), Outcome::NoSuchThing) << "it has one side";
  // Lamps for more than 2 kW.
  std::vector<PartRef> more;
  PartRef last = lamp;
  for (int i = 0; float(i) * one < 2000; ++i) more.push_back(put("power.lamp", {8, 0, 3.0 + 3 * i})), tie(last, more.back()), last = more.back();
  run(2);
  float most = 0;
  for (int i = 0; i < 20 * int(kTickRate); ++i) sim->step(), most = std::max(most, of(lamp).level);
  EXPECT_EQ(most, 0) << "dark, and it does not flicker";
  EXPECT_TRUE(of(panel).on) << "and nobody has to go there";
  for (const PartRef p : more) flip(p, false);
  run(1);
  EXPECT_GT(of(lamp).level, 0.97f);
}

TEST_F(Sunny, ABatteryIsChargedByWhatIsLeftAndGivesItBack) {
  const PartRef panel = put("power.solar", {0, 0, 0}), battery = put("power.battery", {8, 0, 0}), lamp = put("power.lamp", {12, 0, 0}), first = put("power.lamp", {4, 0, 8});
  tie(panel, battery, 0, 0), tie(battery, lamp, 1, 0), tie(panel, first);
  EXPECT_EQ(of(battery).level, 0);
  run(1);
  EXPECT_EQ(of(lamp).level, 0) << "it was brought empty";
  run(60);
  EXPECT_GT(of(lamp).level, 0.97f);
  EXPECT_GT(of(first).level, 0.97f) << "those on the panel come first";
  EXPECT_NEAR(of(panel).hertz, 50, 0.2);
  EXPECT_GT(of(panel).watts, 1700) << "and the battery has the rest";
  EXPECT_LE(of(panel).watts, 2000);

  flip(lamp, false), run(250), flip(lamp, true), run(1);
  // At night: the first lamp is dark, and the one behind it is not.
  flip(panel, false), run(1);
  EXPECT_LT(of(first).level, 0.01f);
  EXPECT_GT(of(lamp).level, 0.97f);
  EXPECT_NEAR(of(battery).hertz, 50, 0.2);
  EXPECT_EQ(of(battery).flow, 0);

  // Every joule: nineteen twentieths of what it gave up came out.
  const double had = double(of(battery).head) * 3.6e6;
  double burnt = 0;
  for (int i = 0; i < 100 * int(kTickRate); ++i) sim->step(), burnt += double(of(battery).watts) / kTickRate;
  EXPECT_NEAR(had - double(of(battery).head) * 3.6e6, burnt / 0.95, 3700) << "it is shown to 3.6 kJ";
  EXPECT_GT(burnt, 100 * 0.9 * double(of(lamp).watts));

  // The same after a save, and when it is put up again.
  const MachineState was = of(battery);
  again();
  run(0.2);
  EXPECT_NEAR(of(battery).head, was.head, 0.002);
  EXPECT_GT(of(lamp).level, 0.97f) << "and nothing blinked";
  ASSERT_EQ(sim->unbuild(battery), Outcome::Done);
  run(0.2);
  EXPECT_LT(of(lamp).level, 0.01f);
}

TEST_F(Sunny, AnEmptyOneStopsAndComesBackByItself) {
  const PartRef panel = put("power.solar", {0, 0, 0}), battery = put("power.battery", {8, 0, 0}), lamp = put("power.lamp", {12, 0, 0});
  tie(panel, battery), tie(battery, lamp, 1, 0);
  run(30), flip(panel, false);
  int changes = 0;
  bool lit = of(lamp).level > 0.9f;
  ASSERT_TRUE(lit);
  const auto watch = [&](double seconds) {
    for (int i = 0; i < int(seconds * kTickRate); ++i) {
      sim->step();
      const bool now = of(lamp).level > 0.9f;
      changes += now != std::exchange(lit, now);
    }
  };
  for (int i = 0; i < 40 && lit; ++i) watch(30);
  EXPECT_FALSE(lit);
  EXPECT_EQ(changes, 1) << "it goes out once";
  EXPECT_TRUE(of(battery).on) << "and was not thrown off";
  flip(panel, true), watch(30);
  EXPECT_TRUE(lit);
  EXPECT_EQ(changes, 2);
}

TEST_F(Sunny, TooMuchBehindItThrowsItOff) {
  const PartRef panel = put("power.solar", {0, 0, 0}), battery = put("power.battery", {8, 0, 0});
  tie(panel, battery), run(120);
  // Sixteen kilowatts of drills and lamps.
  PartRef last = battery;
  for (int i = 0; i < 4; ++i) {
    const PartRef thumper = put("seismic.thumper", {20, 0, 10.0 * i});
    tie(last, thumper, last == battery ? 1 : 0, 0), last = thumper, flip(thumper, true);
  }
  run(3);
  EXPECT_FALSE(of(battery).on);
  EXPECT_EQ(of(battery).watts, 0);
}

TEST_F(Sunny, OneBatteryDoesNotFillAnother) {
  const PartRef panel = put("power.solar", {0, 0, 0}), a = put("power.battery", {8, 0, 0}), b = put("power.battery", {12, 0, 0});
  tie(panel, a), run(60);
  tie(a, b, 1, 0), tie(b, a, 1, 0);
  flip(panel, false), run(1);
  const float had = of(a).head;
  ASSERT_GT(had, 0.02f);
  run(120);
  EXPECT_EQ(of(b).head, 0);
  EXPECT_NEAR(of(a).head, had, 0.002) << "nobody wants any";
  // With both sides on one line it charges itself neither.
  tie(a, b, 0, 0);
  run(30);
  EXPECT_LE(of(a).head + of(b).head, had + 0.001f);
}

TEST_F(Sunny, EachIsShownOnAScreen) {
  const PartRef panel = put("power.solar", {0, 0, 0}), screen = put("logic.hmi", {6, 0.6, 6}), battery = put("power.battery", {8, 0, 0});
  tie(panel, screen), tie(panel, battery), run(2);
  const auto shows = [&](PartRef s) { return *sim->screen(sim->part(s)); };
  EXPECT_EQ(shows(screen).layout.title.substr(0, 11), "SOLAR PANEL");
  EXPECT_TRUE(shows(screen).layout.sound());
  EXPECT_EQ(ScreenLayout::read(shows(screen).layout.written()), shows(screen).layout);
  const PartRef other = put("logic.hmi", {12, 0.6, 6});
  tie(battery, other, 1, 0), run(30);
  EXPECT_EQ(shows(other).layout.title.substr(0, 7), "BATTERY");
  EXPECT_TRUE(shows(other).layout.sound());
  EXPECT_EQ(ScreenLayout::read(shows(other).layout.written()), shows(other).layout);
  const auto s = shows(other);
  for (size_t i = 0; i < s.layout.widgets.size(); ++i) {
    if (s.layout.widgets[i].id == "takes") {
      EXPECT_GT(s.readings[i].value, 1.5f);
    }
    if (s.layout.widgets[i].id == "gives") {
      EXPECT_NEAR(s.readings[i].value, 0.02f, 0.05f);
    }
    if (s.layout.widgets[i].id == "btn-run") {
      EXPECT_EQ(sim->press({sim->part(other), s.layout.widgets[i].x + 5, s.layout.widgets[i].y + 5}), Outcome::Done);
    }
  }
  run(1);
  EXPECT_FALSE(of(battery).on);
  EXPECT_EQ(of(other).level, 0) << "it turned itself off";
}

/// A small dam that somebody keeps full.
struct Dammed : Sunny {
  PartRef turbine, first, battery, behind;
  void SetUp() override {
    Sunny::SetUp();
    ASSERT_TRUE(sim->startWater(nullptr, {}, error)) << error;
    const auto wall = [&](DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim->addSolidBox((hi - lo) * 0.5, {(lo + hi) * 0.5, {}})); };
    wall({-7, -1, -7}, {-6, 5, 7}), wall({6, -1, -7}, {7, 5, 7}), wall({-6, -1, -7}, {6, 5, -6});
    wall({-6, -1, 6}, {-1.5, 5, 7}), wall({1.5, -1, 6}, {6, 5, 7}), wall({-1.5, 2, 6}, {1.5, 5, 7});
    turbine = sim->build({.construct = 0, .pose = {{-1.5, 0, 6}, {}}, .kind = "power.turbine", .cell = {0, -4, 0}}).part;
    first = put("power.lamp", {20, 0, 20}), battery = put("power.battery", {24, 0, 20}), behind = put("nav.vor", {30, 0, 20});
    tie(turbine, first);
    // They leave less of it than the battery could take.
    for (int i = 0; i < 7; ++i) tie(first, put("power.lamp", {20, 0, 23.0 + 2 * i}));
    flow(8);
  }
  void flow(double seconds) {
    for (int i = 0; i < int(seconds * 10); ++i) sim->pour({0, 1.2, 0}, 1.4f), run(0.1);
  }
};

TEST_F(Dammed, ABatteryTakesOnlyWhatTheDamCanSpareAndTheRestStillGoesDark) {
  ASSERT_GT(of(first).level, 0.97f);
  tie(first, battery, 0, 0), tie(battery, behind, 1, 0);
  double least = 100, most = 0, takes = 0;
  for (int i = 0; i < 300; ++i) {
    sim->pour({0, 1.2, 0}, 1.4f);
    for (int k = 0; k < 6; ++k) sim->step(), least = std::min(least, double(of(turbine).hertz)), most = std::max(most, double(of(turbine).hertz)), takes = std::max(takes, double(of(battery).flow));
  }
  std::printf("[solar] a dam of %.1f kW: the battery took up to %.2f kW, between %.2f and %.2f Hz\n", double(of(turbine).watts) / 1000, takes, least, most);
  EXPECT_TRUE(of(turbine).on);
  EXPECT_GT(least, 48.5);
  EXPECT_LT(most, 51.5);
  EXPECT_GT(takes, 0.3) << "and there was some";
  EXPECT_GT(of(first).level, 0.95f);
  // Somebody switches off the only turbine.
  flip(turbine, false), flow(6);
  EXPECT_LT(of(first).level, 0.01f) << "all dark, as ever";
  EXPECT_GT(of(behind).level, 0.97f) << "but for what is behind the battery";
  // Tied to the grid with its other side as well, it steps in.
  tie(battery, first, 1, 0), run(1);
  EXPECT_GT(of(first).level, 0.9f);
  EXPECT_GT(of(battery).watts, 7500);
}

/// A planet of 1000 m that turns once in two minutes.
struct Turning : Sunny {
  static constexpr double kDay = 120;
  DVec3 at;
  Quat upright;
  void ground() override {
    sim = std::make_unique<Simulation>(WorldSettings{.name = "Home", .node = 1});
    ASSERT_TRUE(sim->setParts(FORGE_PARTS, error)) << error;
    ASSERT_TRUE(sim->setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
    Sky sky = Sky::round(1000, 9.81);
    sky.dayLength = kDay;
    ASSERT_TRUE(sim->setSky(sky, error)) << error;
    // The highest place near the equator: what is there has the sun all day.
    double best = -1e9;
    for (int i = 0; i < 720; ++i) {
      const double a = i * std::numbers::pi / 360;
      const DVec3 way{std::cos(a), 0, std::sin(a)};
      if (const auto h = sim->ground(way * 1000); h && *h > best) best = *h, at = way * (1000 + *h);
    }
    const Vec3 up(normalized(at)), side{0, 1, 0};
    upright = fromAxes(cross(up, side), up, side * 1.0f);
  }
  Vec3 aside(float x, float z) const { return upright.turn({x, 0, z}); }
  PartRef there(const char* kind, float x, float z, float high = 0) {
    const PartDef* def = sim->parts()->find(kind);
    DVec3 foot = at + DVec3(aside(x, z));
    foot = foot + normalized(foot) * (high + *sim->ground(foot));
    const auto made = sim->build({.construct = 0, .pose = {foot - DVec3(upright.turn((def->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f)), upright}, .kind = kind, .cell = {0, 0, 0}});
    EXPECT_EQ(made.outcome, Outcome::Done) << kind;
    return made.part;
  }
  double hour() { return sim->sky()->hour(sim->skyTime(), at, 1); }
};

/// What docs/forge-rockets.md asks of its first step.
TEST_F(Turning, ABeaconWithoutACableIsHeardThroughANight) {
  const PartRef panel = there("power.solar", 0, 0), battery = there("power.battery", 5, 0), mast = there("nav.vor", 10, 0), other = there("nav.vor", 0, 10);
  tie(panel, battery), tie(battery, mast, 1, 0), tie(panel, other);
  const DVec3 ear = at + DVec3(aside(60, 0)) + normalized(at) * 2.0;
  // On to the first noon, by when it has begun.
  for (int i = 0; i < 8000 && std::abs(hour() - 12) > 0.1; ++i) sim->step();
  run(kDay * 0.1);
  ASSERT_TRUE(sim->hear(mast, ear));
  int dark = 0, heard = 0, unheard = 0, otherDark = 0, night = 0;
  double most = 0, made = 0;
  for (int i = 0; i < int(kDay * kTickRate); ++i) {
    sim->step();
    if (i % 60) continue;
    const double h = hour();
    const float sun = of(panel).level;
    most = std::max(most, double(sun)), made += double(of(panel).watts);
    (sim->hear(mast, ear) ? heard : unheard)++;
    if (h < 5 || h > 19) {
      ++night, dark += sun == 0, otherDark += !sim->hear(other, ear);
    }
  }
  std::printf("[solar] in a day of %.0f s it made %.0f kJ, and the battery has %.3f kWh\n", kDay, made / 1000, double(of(battery).head));
  EXPECT_EQ(unheard, 0);
  EXPECT_EQ(heard, int(kDay));
  EXPECT_GT(night, 40);
  EXPECT_EQ(dark, night) << "there is no sun at night";
  EXPECT_EQ(otherDark, night) << "one tied to the panel alone is silent";
  EXPECT_GT(most, 0.95);
}

TEST_F(Turning, AWallThrowsShade) {
  const PartRef panel = there("power.solar", 0, 0);
  for (int i = 0; i < 8000 && std::abs(hour() - 12) > 0.05; ++i) sim->step();
  run(1.5);
  EXPECT_GT(of(panel).level, 0.95f);
  // A roof, six metres up: at noon the sun is over it.
  const auto roof = sim->build({.construct = 0, .pose = {at + DVec3(upright.turn({-4, 7, -4})), upright}, .kind = "struct.foundation", .cell = {0, 0, 0}});
  ASSERT_EQ(roof.outcome, Outcome::Done);
  std::vector<PartRef> all{roof.part};
  for (int x = 0; x < 8; ++x)
    for (int z = 0; z < 8; ++z)
      if (const auto more = sim->build({.construct = roof.part.construct, .kind = "struct.foundation", .cell = {x * 4, 0, z * 4}}); more.outcome == Outcome::Done) all.push_back(more.part);
  run(1.5);
  EXPECT_EQ(of(panel).level, 0);
  for (const PartRef p : all) sim->unbuild(p);
  run(1.5);
  EXPECT_GT(of(panel).level, 0.9f);
}

TEST_F(Turning, ManyPanelsAreCheap) {
  for (int i = 0; i < 100; ++i) there("power.solar", float(i % 10) * 5 - 25, float(i / 10) * 5 - 25, 0);
  run(1);
  const auto before = std::chrono::steady_clock::now();
  run(4);
  const double all = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count() / (4 * kTickRate);
  std::printf("[solar] a tick with 100 panels takes %.3f ms\n", all);
}

}  // namespace
}  // namespace forge
