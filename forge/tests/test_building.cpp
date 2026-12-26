// What is built and taken down while the world goes on, and what it does.
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

#include "forge/lay.hpp"

namespace forge {
namespace {

const std::filesystem::path kExamples = FORGE_EXAMPLES, kParts = FORGE_PARTS;

std::string textOf(const std::filesystem::path& file) {
  std::ostringstream text;
  text << std::ifstream(file, std::ios::binary).rdbuf();
  return std::move(text).str();
}

struct Site : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::filesystem::path folder = std::filesystem::temp_directory_path() / ("forge-built-" + std::to_string(getpid()));
  std::string error;
  uint32_t asked = 0;

  /// The parts there are, with pumps that draw so many watts, or run by
  /// themselves with none.
  std::filesystem::path partsWithPumps(int watts) {
    std::string all = textOf(kParts);
    const std::string draws = "\"watts\": 8000";
    if (watts) all.replace(all.find(draws, all.find("\"motor\"")), draws.size(), "\"watts\": " + std::to_string(watts));
    else all = std::regex_replace(all, std::regex(R"re("power": [^\n]*"motor"[^\n]*\n)re"), "");
    std::filesystem::create_directories(folder);
    std::ofstream(folder / "parts.json") << all;
    return folder / "parts.json";
  }
  virtual std::filesystem::path parts() { return kParts; }
  void SetUp() override {
    ASSERT_TRUE(sim->setParts(parts(), error)) << error;
    ASSERT_TRUE(sim->setGround({.recipe = kExamples / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  }
  void TearDown() override { std::filesystem::remove_all(folder); }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
  Simulation::Made put(const std::string& kind, Cell cell, uint32_t construct = 0, uint8_t rot = 0) {
    return sim->build({.construct = construct, .kind = kind, .cell = cell, .rot = rot});
  }
  EntityId machine(PartRef part) { return sim->part(part); }
  Result ask(EntityId who, const Action& action) {
    const Request r{who, ++asked, action};
    return sim->step({&r, 1}).results.at(0);
  }
  /// Everything that stands there, in the order of its numbers.
  std::vector<Piece> built() const {
    std::vector<Piece> all;
    for (const EntityId id : sim->everything())
      if (const auto thing = sim->thing(id))
        if (const auto* p = std::get_if<PiecesSpec>(&*thing)) all.insert(all.end(), p->pieces.begin(), p->pieces.end());
    std::ranges::sort(all, {}, &Piece::part);
    return all;
  }
  void again() {
    sim->save(folder / "world");
    std::string answer = "none";
    for (int i = 0; i < 100 && answer == "none"; ++i)
      if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
    ASSERT_EQ(answer, "");
    sim = Simulation::load(folder / "world", nullptr, error);
    ASSERT_TRUE(sim) << error;
  }
};

TEST_F(Site, TwoPartsAreNeverInOnePlace) {
  const auto wall = put("struct.cement.1", {0, 0, 0});
  ASSERT_EQ(wall.outcome, Outcome::Done);
  const uint32_t c = wall.part.construct;
  EXPECT_EQ(put("struct.cement.1", {3, 0, 0}, c).outcome, Outcome::NoRoom);
  EXPECT_EQ(put("struct.cement.1", {4, 0, 0}, c).outcome, Outcome::Done);
  EXPECT_EQ(put("struct.cement.1", {-4, 0, 0}, c).outcome, Outcome::Done);
  // Across the seam between two pieces of the grid, and from the other side of it.
  EXPECT_EQ(put("struct.cement.4", {30, 0, 0}, c).outcome, Outcome::Done);
  EXPECT_EQ(put("struct.cement.1", {44, 4, 0}, c).outcome, Outcome::NoRoom);
  EXPECT_EQ(put("struct.cement.1", {46, 4, 0}, c).outcome, Outcome::Done);
  // A pylon narrows, and one can build in between its legs.
  EXPECT_EQ(put("power.pylon", {100, 0, 0}, c).outcome, Outcome::Done);
  EXPECT_EQ(put("struct.cement.1", {103, 0, 3}, c).outcome, Outcome::Done);
  EXPECT_EQ(put("struct.cement.1", {98, 0, 3}, c).outcome, Outcome::NoRoom);
  EXPECT_EQ(put("no.such", {200, 0, 0}, c).outcome, Outcome::NoSuchThing);
  EXPECT_EQ(put("struct.cement.1", {200, 0, 0}, 99).outcome, Outcome::NoSuchThing);
  EXPECT_EQ(put("struct.cement.1", {2000000000, 0, 0}, c).outcome, Outcome::TooFar);
  run(1);
  EXPECT_EQ(built().size(), 7u);

  // Taken away there is room again, and it is another part.
  EXPECT_EQ(sim->unbuild(wall.part), Outcome::Done);
  EXPECT_EQ(sim->unbuild(wall.part), Outcome::NoSuchThing);
  const auto next = put("struct.cement.1", {0, 0, 0}, c);
  EXPECT_EQ(next.outcome, Outcome::Done);
  EXPECT_NE(next.part, wall.part);
}

TEST_F(Site, OneWallMakesNoTownAgain) {
  uint32_t c = 0;
  for (int x = 0; x < 30; ++x)
    for (int z = 0; z < 30; ++z) c = put("struct.cement.1", {8 * x, 0, 8 * z}, c).part.construct;
  sim->step();
  EXPECT_EQ(built().size(), 900u);
  EXPECT_GT(sim->work().piecesMade, 50u);
  const size_t things = sim->everything().size();
  const auto one = put("struct.cement.1", {8, 4, 8}, c);
  const Changes& changes = sim->step();
  EXPECT_EQ(sim->work().piecesMade, 1u);
  EXPECT_EQ(changes.added.size(), 1u);
  EXPECT_EQ(changes.removed.size(), 1u);
  EXPECT_EQ(sim->everything().size(), things);
  sim->step();
  EXPECT_EQ(sim->work().piecesMade, 0u);
  sim->unbuild(one.part), sim->step();
  EXPECT_EQ(sim->work().piecesMade, 1u);
}

TEST_F(Site, WhatLiesOnAWallFallsWithIt) {
  const auto wall = put("struct.cement.1", {0, 0, 0});
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {0.5, 1.31, 0.5}));
  run(200);
  ASSERT_TRUE(sim->loose(crate)->asleep);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 1.3, 0.02);
  sim->unbuild(wall.part);
  run(120);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 0.3, 0.02);
}

TEST_F(Site, SomebodyBuildsWithTheirOwnHands) {
  const EntityId me = sim->join({0, 0.1, 0}, {0, 0, 1});
  run(30);
  const Build first{.construct = 0, .pose = {{0, 0, 2}, {}}, .kind = "struct.cement.1"};
  const Result made = ask(me, first);
  ASSERT_EQ(made.outcome, Outcome::Done);
  ASSERT_TRUE(made.part.construct);
  // Asked again it is answered again, and not built twice.
  const Request same{me, asked, first};
  EXPECT_EQ(sim->step({&same, 1}).results.at(0), made);
  EXPECT_EQ(built().size(), 1u);
  const auto at = [&](Cell cell) { return Build{.construct = made.part.construct, .kind = "struct.cement.1", .cell = cell}; };
  EXPECT_EQ(ask(me, at({0, 0, 80})).outcome, Outcome::TooFar);
  EXPECT_EQ(ask(me, at({0, 0, -8})).outcome, Outcome::InTheWay) << "nobody is walled in";
  EXPECT_EQ(ask(me, at({0, 8, -8})).outcome, Outcome::Done) << "over the head there is room";
  EXPECT_EQ(ask(me, at({0, 0, 0})).outcome, Outcome::NoRoom);
  // Now it is in the way.
  sim->input(me, {.sequence = 1, .keys = kForward, .heading = {0, 0, 1}});
  run(180);
  EXPECT_NEAR(sim->player(me)->at.z, 1.7, 0.05);
  EXPECT_EQ(ask(me, Unbuild{made.part}).outcome, Outcome::Done);
  run(120);
  EXPECT_GT(sim->player(me)->at.z, 3);
  EXPECT_EQ(ask(me, Unbuild{made.part}).outcome, Outcome::NoSuchThing);
}

TEST_F(Site, AGateTakesItsTimeAndHoldsWhoIsInFront) {
  // Its panel is two metres high and goes up so far.
  const auto gate = put("struct.gate.sluice", {0, -4, 0});
  ASSERT_EQ(gate.outcome, Outcome::Done);
  const EntityId id = machine(gate.part), me = sim->join({1.5, 0.1, -1.5}, {0, 0, 1});
  ASSERT_TRUE(id);
  EXPECT_EQ(sim->machine(id)->open, 0);
  sim->input(me, {.sequence = 1, .keys = kForward, .heading = {0, 0, 1}});
  run(120);
  EXPECT_LT(sim->player(me)->at.z, 0.3);
  EXPECT_EQ(sim->work().gates, 0u) << "a gate that stands costs nothing";
  EXPECT_EQ(ask(me, Set{id, 1}).outcome, Outcome::Done);
  run(59);
  const auto spec = std::get<GateSpec>(*sim->thing(id));
  EXPECT_NEAR(sim->machine(id)->open * length(spec.rise), 0.5, 0.02) << "half a metre a second";

  // Saved on its way it goes on.
  again();
  EXPECT_NEAR(sim->machine(id)->open * length(spec.rise), 0.52, 0.04);
  EXPECT_EQ(sim->machine(id)->set, 1);
  sim->input(me, {.sequence = 1000, .keys = kForward, .heading = {0, 0, 1}});
  run(500);
  EXPECT_EQ(sim->machine(id)->open, 1);
  EXPECT_EQ(sim->work().gates, 0u);
  EXPECT_GT(sim->player(me)->at.z, 2) << "and lets them by";
  EXPECT_EQ(ask(me, Set{id, 0}).outcome, Outcome::TooFar);
  EXPECT_EQ(sim->set({me, 1}), Outcome::NoSuchThing);
}

TEST_F(Site, CablesAreForWhatFitsThem) {
  const auto lamp = put("power.lamp", {0, 0, 0});
  const uint32_t c = lamp.part.construct;
  const auto trafo = put("power.transformer", {20, 0, 0}, c), pole = put("power.pole", {40, 0, 0}, c), far = put("power.lamp", {180, 0, 0}, c);
  const auto pylon = put("power.pylon", {60, 0, 0}, c), wall = put("struct.cement.1", {90, 0, 0}, c);
  EXPECT_FALSE(machine(wall.part));
  const auto tie = [&](PartRef a, int side, PartRef b, bool on = true) { return sim->tie({machine(a), machine(b), side, 0, on}); };
  EXPECT_EQ(tie(trafo.part, 1, pole.part), Outcome::Done);
  EXPECT_EQ(tie(pole.part, 0, lamp.part), Outcome::WrongVolts) << "10 kV by now";
  EXPECT_EQ(tie(trafo.part, 0, lamp.part), Outcome::Done);
  EXPECT_EQ(tie(lamp.part, 0, far.part), Outcome::CableTooLong);
  EXPECT_EQ(tie(pylon.part, 0, pole.part), Outcome::Done);
  EXPECT_EQ(tie(pylon.part, 1, pole.part), Outcome::NoSuchThing);
  EXPECT_EQ(tie(lamp.part, 0, lamp.part), Outcome::NoSuchThing);
  const auto cables = [&] { return std::ranges::count_if(sim->everything(), [&](EntityId id) { return std::holds_alternative<CableSpec>(*sim->thing(id)); }); };
  EXPECT_EQ(cables(), 3);
  EXPECT_EQ(tie(trafo.part, 0, lamp.part), Outcome::Done) << "it is there";
  EXPECT_EQ(cables(), 3);
  EXPECT_EQ(tie(trafo.part, 1, pole.part, false), Outcome::Done);
  EXPECT_EQ(tie(pole.part, 0, lamp.part), Outcome::Done) << "a pole takes any";
  // With a part go its cables.
  EXPECT_EQ(sim->unbuild(lamp.part), Outcome::Done);
  EXPECT_EQ(cables(), 1);
  run(12);
}

/// A pump that fills a tank from the water in the middle.
struct Plumbed : Site {
  PartRef pump, valve, tank;
  /// So many cells over the ground.
  void lay(int top = 4) {
    uint32_t c = 0;
    // Up from the middle of it, over the edge, and into a tank beside it.
    const auto rotOf = [](Way from, Way to) {
      for (int r = 0; r < Turned::kWays; ++r)
        if (Turned::at(r)(from) == to) return uint8_t(r);
      return uint8_t(0);
    };
    const uint8_t up = rotOf(4, 2);
    const auto mouth = put("pipe.intake", {0, -6, 0}, c, up);
    ASSERT_EQ(mouth.outcome, Outcome::Done);
    c = mouth.part.construct;
    int y = -4;
    for (; y < top; y += 4) ASSERT_EQ(put("pipe.straight.4", {0, y, 0}, c, up).outcome, Outcome::Done);
    // Its first port looks down and its second towards -Z.
    uint8_t bend = 0;
    for (int r = 0; r < Turned::kWays; ++r)
      if (Turned::at(r)(Way(5)) == 3 && Turned::at(r)(Way(0)) == 5) bend = uint8_t(r);
    ASSERT_EQ(put("pipe.elbow90", {0, y, 0}, c, bend).outcome, Outcome::Done);
    const uint8_t back = rotOf(4, 5);
    const auto p = put("pipe.pump", {0, y, -1}, c, back);
    ASSERT_EQ(p.outcome, Outcome::Done);
    pump = p.part;
    const auto v = put("pipe.valve", {0, y, -4}, c, back);
    ASSERT_EQ(v.outcome, Outcome::Done);
    valve = v.part;
    ASSERT_EQ(put("pipe.straight.4", {0, y, -5}, c, back).outcome, Outcome::Done);
    ASSERT_EQ(put("pipe.straight.4", {0, y, -9}, c, back).outcome, Outcome::Done);
    const auto t = put("pipe.tank.small", {-1, y, -16}, c);
    ASSERT_EQ(t.outcome, Outcome::Done);
    tank = t.part;
  }
  float full() { return sim->machine(machine(tank))->level; }
};

/// It has a pool there.
struct Pumped : Plumbed {
  std::filesystem::path parts() override { return partsWithPumps(0); }
  void build() {
    ASSERT_TRUE(sim->startWater(nullptr, {}, error)) << error;
    sim->dig({0, 0, 0}, 3);
    run(6);
    for (int i = 0; i < 20; ++i) sim->pour({0, -1, 0}, 1), run(6);
    lay();
  }
};

TEST_F(Pumped, APumpFillsATank) {
  build();
  const double had = sim->water().stored;
  ASSERT_GT(had, 20);
  sim->set({machine(valve), 0});
  run(120);
  EXPECT_EQ(full(), 0) << "the valve is shut";
  sim->set({machine(valve), 1});
  run(90);
  const float some = full(), flow = sim->machine(machine(pump))->flow;
  std::printf("[pipes] %.2f of the tank after 1.5 s, %.3f m3/s\n", some, flow);
  EXPECT_GT(some, 0.02);
  EXPECT_LT(some, 0.95);
  EXPECT_GT(flow, 0.01);
  EXPECT_NEAR(sim->machine(machine(valve))->flow, flow, 0.02);
  EXPECT_NEAR(sim->water().error, 0, 1e-6);

  // The pump is switched off, and nothing runs back through it.
  const EntityId me = sim->join({3.5, 0.2, -1});
  run(30);
  EXPECT_EQ(ask(me, Switch{machine(pump), false}).outcome, Outcome::Done);
  run(12);
  const float now = full();
  run(60);
  EXPECT_NEAR(full(), now, 1e-3);
  EXPECT_NEAR(sim->machine(machine(pump))->flow, 0, 1e-3);

  // It is all there after a restart.
  const double all = sim->water().stored;
  again();
  EXPECT_NEAR(full(), now, 1e-3);
  EXPECT_FALSE(sim->machine(machine(pump))->on);
  run(60);
  EXPECT_NEAR(sim->water().stored, all, 0.05);
  EXPECT_NEAR(full(), now, 1e-3);

  // A tank that goes leaves its water where it stood.
  EXPECT_EQ(sim->unbuild(tank), Outcome::Done);
  run(60);
  std::printf("[pipes] %.2f m3 before, %.2f after the tank went; off by %.4f\n", all, sim->water().stored, sim->water().error);
  EXPECT_NEAR(sim->water().stored, all, 0.6);
}

TEST_F(Pumped, WaterFallsOutOfAnOpenPipe) {
  build();
  EXPECT_EQ(sim->unbuild(tank), Outcome::Done);
  uint8_t back = 0;
  for (int r = 0; r < Turned::kWays; ++r)
    if (Turned::at(r)(Way(4)) == 5) back = uint8_t(r);
  uint32_t c = valve.construct;
  ASSERT_EQ(put("pipe.outlet", {0, 4, -13}, c, back).outcome, Outcome::Done);
  run(30);
  sim->set({machine(valve), 0});
  run(30);
  EXPECT_TRUE(sim->jets(0).empty()) << "the valve is shut";
  sim->set({machine(valve), 1});
  run(60);
  ASSERT_EQ(sim->jets(0).size(), 1u);
  const Jet jet = sim->jets(0)[0];
  ASSERT_GT(jet.points.size(), 3u);
  EXPECT_EQ(jet.points.size(), jet.radii.size());
  const Vec3 out = jet.points.front(), down = jet.points.back();
  std::printf("[pipes] it falls %.2f m and goes %.2f m\n", out.y - down.y, length(Vec3{down.x - out.x, 0, down.z - out.z}));
  EXPECT_LT(down.z, out.z) << "the way the pipe points";
  EXPECT_NEAR(down.y, 0, 0.3) << "to the ground";
  EXPECT_GT(out.y, 0.5);
}

TEST_F(Site, WhatIsBuiltIsTheSameAfterASave) {
  const auto wall = put("struct.cement.2", {0, 0, 0});
  const uint32_t c = wall.part.construct;
  const auto lamp = put("power.lamp", {20, 0, 0}, c), pole = put("power.pole", {-40, 0, 0}, c), gone = put("struct.cement.1", {60, 0, 0}, c);
  const auto valve = put("pipe.valve", {30, 0, 0}, c, 7);
  sim->tie({machine(lamp.part), machine(pole.part)});
  sim->unbuild(gone.part);
  sim->set({machine(valve.part), 0.25f});
  // Later ones, on this side of the first.
  run(2);
  put("struct.cement.1", {-200, 0, 0}, c), run(2), put("struct.cement.1", {-100, 0, 0}, c), run(2);
  // One that is empty is no more, and its number is not given out again.
  const auto other = sim->build({.construct = 0, .pose = {{50, 0, 0}, {}}, .kind = "struct.cement.1"});
  sim->unbuild(other.part);
  run(3);
  const auto before = built();
  const auto things = sim->everything();
  const EntityId was = machine(lamp.part);
  again();
  EXPECT_EQ(built(), before);
  EXPECT_EQ(sim->everything(), things);
  EXPECT_EQ(machine(lamp.part), was);
  EXPECT_EQ(sim->partOf(was), lamp.part);
  EXPECT_FLOAT_EQ(sim->machine(machine(valve.part))->open, 0.25f);
  EXPECT_EQ(put("struct.cement.1", {60, 0, 0}, c).part.part, 8u) << "not the number of the one that is gone";
  EXPECT_EQ(sim->build({.construct = 0, .pose = {{90, 0, 0}, {}}, .kind = "struct.cement.1"}).part.construct, other.part.construct + 1);
  for (const EntityId id : sim->everything())
    if (std::holds_alternative<PiecesSpec>(*sim->thing(id))) {
      EXPECT_FALSE(sim->remove(id)) << "a piece of the grid is not a thing to take";
    }
}

/// Pointed at from `from` to `to`.
struct Pointed : Site {
  std::optional<Placing> at(const std::string& kind, DVec3 from, DVec3 to, uint8_t rot = 0, int step = 1) {
    return snap(*sim, {from, Vec3(to - from)}, {kind, rot, 0, step, 0});
  }
  /// It can be built just as it was said, or cannot.
  Simulation::Made put(const std::optional<Placing>& p) {
    const auto made = sim->build(p->build);
    EXPECT_EQ(made.outcome == Outcome::Done, p->fits);
    return made;
  }
};

TEST_F(Pointed, PartsGoOnTheGroundAndJoinWhatIsNear) {
  const auto first = at("struct.cement.2", {3.1, 10, 3.1}, {3.1, 0, 3.1}, 0, 4);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->by, Placing::By::Ground);
  EXPECT_EQ(first->build.construct, 0u);
  EXPECT_EQ(first->build.cell, (Cell{12, -4, 12})) << "every four cells, and its foot in the ground";
  EXPECT_EQ(at("struct.cement.2", {-3.1, 10, -3.1}, {-3.1, 0, -3.1}, 0, 4)->build.cell, (Cell{-16, -4, -16}));
  const auto made = put(first);
  const auto near = at("struct.cement.2", {12, 10, 3}, {12, 0, 3}), far = at("struct.cement.2", {40, 10, 3}, {40, 0, 3});
  EXPECT_EQ(near->build.construct, made.part.construct);
  EXPECT_EQ(near->build.cell, (Cell{48, -4, 12}));
  EXPECT_EQ(far->build.construct, 0u) << "that is another place";
  EXPECT_FALSE(at("struct.cement.2", {0, 10, 0}, {0, 20, 0})) << "the sky";
  EXPECT_FALSE(at("no.such", {0, 10, 0}, {0, 0, 0}));
  // Pointed at the ground just before a wall one hits its foot, down below.
  EXPECT_EQ(at("struct.cement.2", {4, 4, 9}, {4, -0.01, 4.4})->by, Placing::By::Ground);
}

TEST_F(Pointed, WallsLineUp) {
  const auto wall = put(at("struct.cement.4", {0.1, 10, 0.1}, {0.1, 0, 0.1}));
  const PartDef& def = *sim->parts()->find("struct.cement.4");
  const double wide = (def.bounds.hi[0] + 1) * 0.25, thick = (def.bounds.hi[2] + 1) * 0.25;
  // At its end, high or low: level with it, and flush.
  for (const double y : {0.4, 1.5, 2.8}) {
    const auto beside = at("struct.cement.4", {wide + 6, y, thick / 2}, {0, y, thick / 2});
    ASSERT_TRUE(beside);
    EXPECT_EQ(beside->by, Placing::By::Part);
    EXPECT_EQ(beside->to, wall.part);
    EXPECT_EQ(beside->build.cell, (Cell{def.bounds.hi[0] + 1, -4, 0})) << y;
    EXPECT_TRUE(beside->fits);
  }
  const auto other = at("struct.cement.4", {-6, 1, thick / 2}, {0, 1, thick / 2});
  EXPECT_EQ(other->build.cell, (Cell{-def.bounds.hi[0] - 1, -4, 0}));
  put(other);
  // On top of it.
  EXPECT_EQ(at("struct.cement.4", {0.3, 12, 0.1}, {0.3, 0, 0.1})->build.cell, (Cell{0, -4 + def.bounds.hi[1] + 1, 0}));
  // A lamp on its face, where one points.
  const auto lamp = at("logic.plc", {1.1, 1.1, 8}, {1.1, 1.1, 0});
  ASSERT_TRUE(lamp);
  EXPECT_EQ(lamp->by, Placing::By::Part);
  EXPECT_EQ(lamp->build.cell, (Cell{4, 4, def.bounds.hi[2] + 1}));
  EXPECT_TRUE(put(lamp).part.part);
  // Something is there now.
  ASSERT_TRUE(other);
  const auto again = at("struct.cement.4", {-wide - 6, 1, 0.1}, {0, 1, 0.1});
  EXPECT_EQ(again->build.cell, (Cell{-2 * (def.bounds.hi[0] + 1), -4, 0}));
}

TEST_F(Pointed, PipesFindTheirEnds) {
  const auto pipe = put(at("pipe.straight.4", {0.1, 10, 0.1}, {0.1, 0, 0.1}));
  const uint32_t c = pipe.part.construct;
  // Not quite at its end, which is at z = 1.
  for (uint8_t rot = 0; rot < 4; ++rot) {
    const auto elbow = at("pipe.elbow90", {0.3, 1.2, 4}, {0.2, 0.2, 1}, rot);
    ASSERT_TRUE(elbow);
    EXPECT_EQ(elbow->by, Placing::By::Port);
    EXPECT_EQ(elbow->to, pipe.part);
    EXPECT_EQ(elbow->build.cell, (Cell{0, 0, 4}));
    EXPECT_EQ(Turned::at(elbow->build.rot)(Way(5)), Way(5)) << "face to face";
  }
  std::set<uint8_t> ways;
  for (uint8_t rot = 0; rot < 4; ++rot) ways.insert(at("pipe.elbow90", {0.3, 1.2, 4}, {0.2, 0.2, 1}, rot)->build.rot);
  EXPECT_EQ(ways.size(), 4u) << "round and round";
  // Where one way round is blocked it takes the next.
  const auto tank = at("pipe.tank.small", {0.3, 1.2, 4}, {0.2, 0.2, 1});
  ASSERT_TRUE(tank && tank->fits);
  const CellBox room = Piece{0, "", tank->build.cell, tank->build.rot}.on(sim->parts()->find("pipe.tank.small")->bounds);
  // At the corner of it that is farthest from the pipe.
  Cell corner = room.hi;
  for (size_t i = 0; i < 2; ++i)
    if (std::abs(room.lo[i]) > std::abs(room.hi[i])) corner[i] = room.lo[i];
  const auto block = Site::put("pipe.elbow90", corner, c);
  ASSERT_EQ(block.outcome, Outcome::Done);
  const auto round = at("pipe.tank.small", {0.3, 1.2, 4}, {0.2, 0.2, 1});
  EXPECT_TRUE(round->fits);
  EXPECT_NE(round->build.rot, tank->build.rot);
  EXPECT_EQ(sim->unbuild(block.part), Outcome::Done);
  const DVec3 over{0.15, 3, 1.05}, end{0.15, 0, 1};
  EXPECT_EQ(at("pipe.elbow90", over, end)->to, pipe.part);
  put(at("pipe.pump", {0.3, 1.2, 4}, {0.2, 0.2, 1}));
  EXPECT_NE(at("pipe.elbow90", over, end)->by, Placing::By::Port) << "that end is taken";
  run(1);
  EXPECT_EQ(built().size(), 2u);
  EXPECT_EQ(built()[1].cell, (Cell{0, 0, 4}));
  EXPECT_EQ(c, 1u);
}

/// Pipes that are laid, and that they hang together from end to end.
struct Laid : Site {
  uint32_t c = 0;
  void SetUp() override {
    Site::SetUp();
    c = put("pipe.pump", {0, 0, 0}).part.construct;
    run(1);
  }
  DVec3 middle(Cell at) const { return DVec3(Grid{}.middle(at)); }
  /// From the way out of the pump, at (0, 0, 3).
  PipeEnd pump() const { return *pipeEnd(*sim, DVec3{0.125, 0.125, 0.75}); }
  /// How many ports of pipes have nothing at them.
  int loose() const {
    const auto all = built();
    int n = 0;
    for (const Piece& p : all) {
      const PartDef& def = *sim->parts()->find(p.kind);
      for (const auto& port : def.ports) {
        const Turned& is = Turned::at(p.rot);
        const Cell next = p.cell + is(port.cell) + step(is(port.dir));
        n += std::ranges::none_of(all, [&](const Piece& o) {
          return std::ranges::any_of(sim->parts()->find(o.kind)->ports, [&](const auto& q) {
            return o.cell + Turned::at(o.rot)(q.cell) == next && Turned::at(o.rot)(q.dir) == opposite(is(port.dir));
          });
        });
      }
    }
    return n;
  }
  std::map<std::string, int> kinds() const {
    std::map<std::string, int> n;
    for (const Piece& p : built()) ++n[p.kind];
    return n;
  }
  Simulation::Made lay(const PipeEnd& a, const PipeEnd& b) {
    const auto way = layPipe(*sim, a, b);
    if (!way) return {Outcome::NoSuchThing};
    const auto made = sim->build(*way);
    run(1);
    return made;
  }
};

TEST_F(Laid, StraightAheadAndRoundACorner) {
  const PipeEnd from = pump();
  EXPECT_EQ(from.cell, (Cell{0, 0, 3}));
  EXPECT_EQ(from.way, Way(4));
  ASSERT_EQ(lay(from, *pipeEnd(*sim, middle({0, 0, 9}))).outcome, Outcome::Done);
  EXPECT_EQ(kinds(), (std::map<std::string, int>{{"pipe.pump", 1}, {"pipe.straight.4", 1}, {"pipe.straight.2", 1}, {"pipe.straight.1", 1}}));
  EXPECT_EQ(loose(), 2) << "the pump's way in, and the far end";
  const auto open = openPorts(*sim, {0, 0, 0}, 8);
  ASSERT_EQ(open.size(), 2u);
  EXPECT_NEAR(open[0].at.z + open[1].at.z, 2.5 + 0.0, 1e-5);
  EXPECT_EQ(openPorts(*sim, {0, 0, 0}, 1).size(), 1u);
  // On from there, up and aside.
  const PipeEnd on = *pipeEnd(*sim, DVec3{0.125, 0.125, 2.5});
  EXPECT_EQ(on.cell, (Cell{0, 0, 10}));
  ASSERT_EQ(lay(on, *pipeEnd(*sim, middle({6, 5, 12}))).outcome, Outcome::Done);
  EXPECT_EQ(kinds()["pipe.elbow90"], 2) << "no more bends than it takes";
  EXPECT_EQ(loose(), 2);
}

TEST_F(Laid, RoundAWallAndNotThroughIt) {
  put("struct.cement.4", {-8, -4, 8}, c);
  run(1);
  const PipeEnd to = *pipeEnd(*sim, middle({0, 0, 16}));
  ASSERT_EQ(lay(pump(), to).outcome, Outcome::Done);
  EXPECT_EQ(loose(), 2);
  EXPECT_EQ(kinds()["pipe.elbow90"], 3) << "out, on, and back behind it";
  for (const Piece& p : built())
    if (p.kind.starts_with("pipe.")) {
      EXPECT_GE(p.on(sim->parts()->find(p.kind)->bounds).lo[1], 0) << "nor under it, through the ground";
    }
  EXPECT_FALSE(layPipe(*sim, pump(), {c, Grid{}, 0, {-4, 2, 9}, {}, {}, {}})) << "into the wall itself";
}

TEST_F(Laid, PipesAreJoinedByTheirSide) {
  ASSERT_EQ(lay(pump(), *pipeEnd(*sim, middle({0, 0, 12}))).outcome, Outcome::Done);
  const int before = int(built().size());
  // At the third cell of the first long one, from its right.
  const auto tapped = pipeEnd(*sim, Pointing{{2, 0.125, 1.375}, {-1, 0, 0}});
  ASSERT_TRUE(tapped);
  EXPECT_EQ(tapped->cell, (Cell{1, 0, 5}));
  EXPECT_EQ(tapped->away.size(), 1u);
  const PipeEnd tank = [&] {
    put("pipe.tank.small", {8, 0, 4}, c), run(1);
    return *pipeEnd(*sim, DVec3{2, 0.125, 1.375});
  }();
  EXPECT_EQ(tank.way, Way(1));
  ASSERT_EQ(lay(*tapped, tank).outcome, Outcome::Done);
  EXPECT_EQ(kinds()["pipe.tee"], 1);
  EXPECT_EQ(kinds()["pipe.elbow90"], 0);
  EXPECT_EQ(loose(), 2 + 4) << "the tank has four more";
  EXPECT_GT(int(built().size()), before + 2);
  // And from the other side it becomes a cross.
  const auto across = pipeEnd(*sim, Pointing{{-2, 0.125, 1.375}, {1, 0, 0}});
  ASSERT_TRUE(across);
  ASSERT_EQ(lay(*across, *pipeEnd(*sim, middle({-6, 0, 5}))).outcome, Outcome::Done);
  EXPECT_EQ(kinds()["pipe.tee"], 0);
  EXPECT_EQ(kinds()["pipe.cross"], 1);
  EXPECT_EQ(loose(), 2 + 4 + 1);
}

TEST_F(Laid, AllOfItOrNothing) {
  const auto way = *layPipe(*sim, pump(), *pipeEnd(*sim, middle({0, 0, 20})));
  const auto had = built();
  Assemble bad = way;
  bad.put.back().cell = {0, 0, 1};
  EXPECT_EQ(sim->build(bad).outcome, Outcome::NoRoom);
  bad = way, bad.put.push_back(way.put.front());
  EXPECT_EQ(sim->build(bad).outcome, Outcome::NoRoom) << "twice in one place";
  bad = way, bad.away = {had[0].part, had[0].part};
  EXPECT_EQ(sim->build(bad).outcome, Outcome::NoSuchThing);
  bad = way, bad.away = {99};
  EXPECT_EQ(sim->build(bad).outcome, Outcome::NoSuchThing);
  bad = way, bad.put[1].kind = "no.such";
  EXPECT_EQ(sim->build(bad).outcome, Outcome::NoSuchThing);
  run(1);
  EXPECT_EQ(built(), had);
  // By somebody who stands there, but not so far.
  const EntityId who = sim->join({1.5, 0.1, 1});
  run(30);
  EXPECT_EQ(ask(who, way).outcome, Outcome::Done);
  Assemble far{c, {}, {}, {{0, "struct.cement.1", {8, 0, 0}, 0, 0}, {0, "struct.cement.1", {400, 0, 0}, 0, 0}}};
  EXPECT_EQ(ask(who, far).outcome, Outcome::TooFar);
}

TEST_F(Laid, ARowOfWallsLeavesOutWhatIsThere) {
  put("struct.cement.1", {24, 0, 20}, c), run(1);
  const Placing first{{c, {}, "struct.cement.1", {20, 0, 20}, 0, 1}, Placing::By::Ground, {}, Grid{}, true, 2, {5.4, 0, 5.5}};
  EXPECT_EQ(alongRow(first, {{5.4, 0.2, 9}, {0, -0.2f, -3.5f}}, 2), first.build.cell) << "one click is one of them, from any side";
  // Pointed at the ground ten metres on.
  const Cell to = alongRow(first, {{15.4, 8, 5.5}, {0, -1, 0}}, 2);
  EXPECT_EQ(to, (Cell{60, 0, 20}));
  const Assemble walls = row(*sim, first, to);
  EXPECT_EQ(walls.put.size(), 10u) << "eleven, but for one";
  ASSERT_EQ(sim->build(walls).outcome, Outcome::Done);
  run(1);
  EXPECT_EQ(kinds()["struct.cement.1"], 11);
  EXPECT_EQ(row(*sim, first, to).put.size(), 0u);
  EXPECT_LE(row(*sim, first, {20000, 4000, 20}).put.size(), kMostAtOnce);
  // Up a wall and to the left of it.
  EXPECT_EQ(row(*sim, {{c, {}, "struct.cement.1", {-20, 0, 60}, 0, 1}, Placing::By::Ground, {}, Grid{}, true}, {-32, 8, 60}).put.size(), 12u);
}

TEST(PointedAtAPlanet, ItStandsUpright) {
  Simulation sim;
  std::string error;
  ASSERT_TRUE(sim.setParts(kParts, error)) << error;
  ASSERT_TRUE(sim.setGround({.recipe = {}, .planet = {}, .extent = 640, .depth = 8, .seed = 10}, error)) << error;
  const DVec3 up = normalized(DVec3{1, 2, -0.5});
  const double high = sim.settings().planetRadius + 60;
  const auto p = snap(sim, {up * high, Vec3(up * -1)}, {"struct.cement.2"});
  ASSERT_TRUE(p);
  EXPECT_NEAR(dot(DVec3(p->grid.pose.turn.turn({0, 1, 0})), up), 1, 1e-6);
  const auto made = sim.build(p->build);
  ASSERT_EQ(made.outcome, Outcome::Done);
  const auto beside = snap(sim, {up * high + normalized(cross(up, DVec3{0, 1, 0})) * 10, Vec3(up * -1)}, {"struct.cement.2"});
  ASSERT_TRUE(beside);
  EXPECT_EQ(beside->build.construct, made.part.construct);
}

/// A pool with a turbine in its wall, and two controllers on its line.
struct Programmed : Plumbed {
  uint32_t c = 0;
  PartRef turbine, plc, other, gate;
  void SetUp() override {
    Site::SetUp();
    ASSERT_TRUE(sim->startWater(nullptr, {}, error)) << error;
    const auto wall = [&](DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim->addSolidBox((hi - lo) * 0.5, {(lo + hi) * 0.5, {}})); };
    wall({-7, -1, -7}, {-6, 5, 7}), wall({6, -1, -7}, {7, 5, 7}), wall({-6, -1, -7}, {6, 5, -6});
    wall({-6, -1, 6}, {-1.5, 5, 7}), wall({1.5, -1, 6}, {6, 5, 7}), wall({-1.5, 2, 6}, {1.5, 5, 7});
    const auto t = sim->build({.construct = 0, .pose = {{-1.5, 0, 6}, {}}, .kind = "power.turbine", .cell = {0, -4, 0}});
    ASSERT_EQ(t.outcome, Outcome::Done);
    turbine = t.part, c = t.part.construct;
    plc = put("logic.plc", {10, 0, 12}, c).part, other = put("logic.plc", {14, 0, 12}, c).part, gate = put("struct.gate.sluice", {24, -4, 30}, c).part;
    ASSERT_EQ(sim->tie({machine(turbine), machine(plc)}), Outcome::Done);
    ASSERT_EQ(sim->tie({machine(plc), machine(other)}), Outcome::Done);
    for (int i = 0; i < 60; ++i) sim->pour({0, 1.2, 0}, 1.4), run(6);
    ASSERT_GT(sim->machine(machine(plc))->level, 0.9f);
  }
  ProgramState::Is is(PartRef part) { return sim->program(machine(part))->is; }
  void start(PartRef part, const std::string& source, std::optional<std::string> name = {}) {
    ASSERT_EQ(sim->program({machine(part), true, source, name}), Outcome::Done);
    ASSERT_EQ(is(part), ProgramState::Is::Compiling);
    for (int i = 0; i < 2000 && is(part) == ProgramState::Is::Compiling; ++i) run(6), std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
};

TEST_F(Programmed, AProgramReadsAndWorksTheMachines) {
  const std::string number = std::to_string(gate.construct * 100000 + gate.part);
  start(plc, "VAR_GLOBAL\n n : INT := 0;\nEND_VAR\nPROGRAM Main\n n := n + 1;\n PRINT_INT(n);\n PUBLISH_REAL(1, POWER_MADE());\n PUBLISH_BOOL(2, n > 3);\n"
             " IF n > 5 THEN SET_GATE(" + number + ", 0.5); END_IF;\nEND_PROGRAM\n", "Dam");
  ASSERT_EQ(is(plc), ProgramState::Is::Running) << sim->program(machine(plc))->why;
  const uint64_t had = sim->program(machine(plc))->scans;
  run(60);
  EXPECT_EQ(sim->program(machine(plc))->scans, had + 10) << "ten times a second";
  EXPECT_EQ(sim->program(machine(plc))->console.back(), std::to_string(had + 10));
  EXPECT_EQ(sim->machine(machine(gate))->set, 0.5f);

  // Another one hears it, by its name and by its number, and trusts it.
  start(other, "VAR_EXTERNAL\n made : REAL QUALIFIED := REMOTE('Dam.ch1');\n late : BOOL QUALIFIED := REMOTE('" + std::to_string(c) + ":" + std::to_string(plc.part) +
               ".ch2');\nEND_VAR\nPROGRAM Main\n PRINT_REAL(VALUE_OR(made, -1.0));\n PRINT_BOOL(IS_GOOD(late));\nEND_PROGRAM\n");
  ASSERT_EQ(is(other), ProgramState::Is::Running) << sim->program(machine(other))->why;
  run(30);
  const auto said = [&] { return sim->program(machine(other))->console; };
  EXPECT_EQ(said().back(), "TRUE");
  EXPECT_GT(std::stof(said()[said().size() - 2]), 50);

  // Saved, they go on from where they were, and nothing is compiled again.
  const uint64_t before = sim->program(machine(plc))->scans;
  again();
  EXPECT_EQ(sim->program(machine(plc))->name, "Dam");
  EXPECT_EQ(is(plc), ProgramState::Is::Running);
  run(60);
  const auto now = *sim->program(machine(plc));
  EXPECT_NEAR(double(now.scans), double(before) + 10, 1);
  EXPECT_EQ(now.console.back(), std::to_string(now.scans)) << "what it counts in was kept";

  // Stopped, what it said last is not to be trusted any more.
  EXPECT_EQ(sim->program({machine(plc), false, {}, {}}), Outcome::Done);
  run(12);
  EXPECT_EQ(said().back(), "FALSE");
  EXPECT_EQ(said()[said().size() - 2], "-1.000");
  EXPECT_EQ(sim->program({machine(plc), true, {}, {}}), Outcome::Done);
  run(18);
  EXPECT_EQ(said().back(), "TRUE");

  // Without its cable it is dead, and so is the other behind it.
  sim->tie({machine(turbine), machine(plc), 0, 0, false});
  run(12);
  const uint64_t last = sim->program(machine(plc))->scans;
  run(60);
  EXPECT_EQ(sim->program(machine(plc))->scans, last);
  EXPECT_EQ(sim->work().scans, 0u);
}

TEST_F(Programmed, ABadProgramHurtsNobody) {
  start(plc, "PROGRAM Main\n x := 1;\nEND_PROGRAM\n");
  EXPECT_EQ(is(plc), ProgramState::Is::Broken);
  EXPECT_NE(sim->program(machine(plc))->why, "");
  EXPECT_EQ(sim->program(machine(plc))->why.find("/tmp"), std::string::npos) << sim->program(machine(plc))->why;
  // One that never ends.
  start(plc, "PROGRAM Main\nVAR\n x : INT;\nEND_VAR\n x := 0;\n WHILE TICKS_MS() >= 0 DO\n x := x + 1;\n PRINT_INT(x);\n END_WHILE;\nEND_PROGRAM\n");
  run(12);
  EXPECT_EQ(is(plc), ProgramState::Is::Broken) << "it was stopped";
  EXPECT_LE(sim->program(machine(plc))->console.size(), 64u);
  ASSERT_FALSE(sim->program(machine(plc))->console.empty());
  EXPECT_LT(std::stoi(sim->program(machine(plc))->console.back()), 20000) << "and soon";
  EXPECT_FALSE(sim->machine(machine(plc))->on);
  EXPECT_EQ(sim->program({machine(turbine), true, "PROGRAM", {}}), Outcome::NoSuchThing);
  EXPECT_EQ(sim->program({machine(plc), true, std::string(kLongestProgram + 1, ' '), {}}), Outcome::NoSuchThing);
  EXPECT_EQ(sim->program({machine(other), true, {}, {}}), Outcome::NoSuchThing) << "it has none";
  // Another one instead, before the first is compiled: only that one runs.
  sim->program({machine(plc), true, "PROGRAM Main\n PRINT_INT(1);\nEND_PROGRAM\n", {}}), run(6);
  start(plc, "PROGRAM Main\n PRINT_INT(2);\nEND_PROGRAM\n");
  run(60);
  EXPECT_EQ(sim->program(machine(plc))->console, std::vector<std::string>(sim->program(machine(plc))->console.size(), "2"));
  EXPECT_FALSE(sim->program(machine(plc))->console.empty());
}


/// A pump on the grid of that small dam, which gives a few kilowatts.
struct Gridded : Programmed {
  std::filesystem::path parts() override { return partsWithPumps(400); }
  void SetUp() override {
    Programmed::SetUp();
    pump = put("pipe.pump", {30, 0, 12}, c).part;
    run(120);
  }
  MachineState of(PartRef part) { return *sim->machine(machine(part)); }
  /// The most it draws and the lowest the grid goes in so many ticks.
  std::pair<float, float> watch(int ticks) {
    float most = 0, least = 100;
    for (int i = 0; i < ticks; ++i) sim->step(), most = std::max(most, of(pump).watts), least = std::min(least, of(turbine).hertz);
    return {most, least};
  }
};

TEST_F(Gridded, APumpRunsOnElectricityAndDrawsMostAsItStarts) {
  EXPECT_NEAR(of(turbine).hertz, 50, 0.1);
  EXPECT_EQ(of(pump).watts, 0) << "it is tied to nothing";
  ASSERT_EQ(sim->tie({machine(other), machine(pump)}), Outcome::Done);
  const auto [most, least] = watch(300);
  EXPECT_NEAR(most, 2000, 100);
  EXPECT_GT(least, 49.5f) << "that is little for it";
  EXPECT_NEAR(of(pump).watts, 400, 10);
  EXPECT_NEAR(of(turbine).hertz, 50, 0.1);
  EXPECT_TRUE(of(turbine).on);

  // What is built meanwhile does not start it anew, nor does a save.
  ASSERT_EQ(put("power.lamp", {40, 0, 12}, c).outcome, Outcome::Done);
  EXPECT_LT(watch(60).first, 420);
  again();
  EXPECT_LT(watch(60).first, 420);
  EXPECT_NEAR(of(pump).watts, 400, 10);
}

/// Its motor could lift 1 kg by 30 m and more in a second, not a ton.
TEST_F(Gridded, APumpGivesTheWaterNoMoreThanItsMotorHas) {
  sim->dig({0, 0, 0}, 3);
  for (int i = 0; i < 30; ++i) sim->pour({0, 1.2, 0}, 1.4), run(6);
  lay(16);
  ASSERT_FALSE(HasFatalFailure());
  run(60);
  EXPECT_EQ(full(), 0) << "without electricity nothing comes";
  ASSERT_EQ(sim->tie({machine(other), machine(pump)}), Outcome::Done);
  run(120);
  const float before = full();
  run(600);
  const double each = (full() - before) / 10.0;  // m3/s, into a tank of 1 m3
  std::printf("[pipes] a pump of 400 W: %.4f m3/s by its own word, %.4f in the tank\n", of(pump).flow, each);
  EXPECT_NEAR(of(pump).watts, 400, 10);
  // So thin a stream loses up to half to rounding: water moves in drops of 15 ml.
  EXPECT_GT(each, 0.001);
  EXPECT_LT(each, 400 * 0.75 / (0.385 * 9810 * 30) * 1.05);
}

/// The tank is lower than the water: a pump that runs is not in its way.
TEST_F(Gridded, DownhillWaterComesByItself) {
  sim->dig({0, 0, 0}, 3);
  for (int i = 0; i < 30; ++i) sim->pour({0, 1.2, 0}, 1.4), run(6);
  lay();
  ASSERT_FALSE(HasFatalFailure());
  run(60);
  const float still = of(pump).flow;
  EXPECT_GT(still, 0.02);
  ASSERT_EQ(sim->tie({machine(other), machine(pump)}), Outcome::Done);
  run(120);
  EXPECT_GT(of(pump).flow, still * 0.8f);
}

/// Pumps that need no cable, so that a small dam is enough for the program.
struct Automated : Programmed {
  std::filesystem::path parts() override { return partsWithPumps(0); }
  std::string number(PartRef part) { return std::to_string(part.construct * 100000 + part.part); }
};

TEST_F(Automated, AProgramFillsATankAsFarAsItIsToldAndNoFurther) {
  sim->dig({0, 0, 0}, 3);
  for (int i = 0; i < 30; ++i) sim->pour({0, 1.2, 0}, 1.4), run(6);
  lay(16);
  ASSERT_FALSE(HasFatalFailure());
  const PartRef wet = put("logic.float", {16, -1, 8}).part, dry = put("logic.float", {60, -1, 60}).part;
  ASSERT_EQ(sim->flip({machine(pump), false}), Outcome::Done);
  run(60);
  const float stood = full();
  const auto deep = [&](PartRef part) { return sim->machine(machine(part))->level; };
  std::printf("[float] %.2f m in the pool, %.2f outside\n", deep(wet), deep(dry));
  EXPECT_GT(deep(wet), 1);
  EXPECT_LT(deep(wet), 5);
  EXPECT_EQ(deep(dry), 0);

  const auto fill = [&](PartRef by, float to) {
    start(plc, "PROGRAM Main\n PRINT_REAL(WATER_DEPTH(" + number(by) + "));\n SET_PUMP(" + number(pump) + ", (WATER_DEPTH(" + number(by) + ") > 0.5) AND (TANK_LEVEL(" + number(tank) +
                   ") < " + std::to_string(to) + "));\n SET_PUMP(" + number(turbine) + ", FALSE);\nEND_PROGRAM\n");
    ASSERT_EQ(is(plc), ProgramState::Is::Running) << sim->program(machine(plc))->why;
  };
  // Where there is no water it does not run dry.
  fill(dry, 0.5f);
  run(120);
  EXPECT_FALSE(sim->machine(machine(pump))->on);
  EXPECT_NEAR(full(), stood, 1e-3);
  fill(wet, 0.5f);
  run(60);
  EXPECT_TRUE(sim->machine(machine(pump))->on);
  EXPECT_NEAR(std::stof(sim->program(machine(plc))->console.back()), deep(wet), 0.3);
  run(1500);
  EXPECT_FALSE(sim->machine(machine(pump))->on);
  EXPECT_GT(full(), 0.49f);
  EXPECT_LT(full(), 0.56f);
  EXPECT_TRUE(sim->machine(machine(turbine))->on) << "that is no pump";
}

struct Overloaded : Gridded {
  std::filesystem::path parts() override { return partsWithPumps(20000); }
};

TEST_F(Overloaded, TooMuchTripsTheTurbineAndSomebodyHasToStartItAgain) {
  ASSERT_EQ(sim->tie({machine(other), machine(pump)}), Outcome::Done);
  float most = 0, least = 50;
  for (int i = 0; i < 180 && of(turbine).on; ++i) {
    sim->step(), most = std::max(most, of(pump).watts);
    if (of(turbine).on) least = std::min(least, of(turbine).hertz);
  }
  std::printf("[grid] a pump of 20 kW draws %.0f W at first, and the grid goes to %.2f Hz\n", most, least);
  EXPECT_GT(most, 60000);
  EXPECT_LT(least, 47.5f);
  run(6);
  EXPECT_FALSE(of(turbine).on);
  EXPECT_EQ(of(turbine).hertz, 0);
  EXPECT_EQ(of(plc).level, 0) << "all of it is dark";
  // With the pump still on it is the same again.
  ASSERT_EQ(sim->flip({machine(turbine), true}), Outcome::Done);
  run(300);
  EXPECT_FALSE(of(turbine).on);
  // Without it there is light.
  ASSERT_EQ(sim->flip({machine(pump), false}), Outcome::Done);
  ASSERT_EQ(sim->flip({machine(turbine), true}), Outcome::Done);
  run(300);
  EXPECT_TRUE(of(turbine).on);
  EXPECT_NEAR(of(turbine).hertz, 50, 0.2);
  EXPECT_GT(of(plc).level, 0.9f);
}

TEST_F(Gridded, ACableThatIsTooHotIsGone) {
  const auto cables = [&] { return std::ranges::count_if(sim->everything(), [&](EntityId id) { return std::holds_alternative<CableSpec>(*sim->thing(id)); }); };
  ASSERT_EQ(cables(), 2);
  again();
  const auto file = folder / "world/world.json";
  const std::string text = textOf(file), hot = std::regex_replace(text, std::regex(R"re("heat":[0-9.eE+-]+)re"), "\"heat\":9");
  ASSERT_NE(text, hot);
  std::ofstream(file) << hot;
  sim = Simulation::load(folder / "world", nullptr, error);
  ASSERT_TRUE(sim) << error;
  run(12);
  EXPECT_EQ(cables(), 0);
  EXPECT_EQ(of(plc).level, 0);
  EXPECT_TRUE(of(turbine).on) << "it runs with nothing to do";
  EXPECT_EQ(sim->tie({machine(turbine), machine(plc)}), Outcome::Done);
  run(30);
  EXPECT_GT(of(plc).level, 0.9f);
}

/// A touchscreen by the dam of the programs.
struct Touched : Programmed {
  PartRef screen;
  void SetUp() override {
    Programmed::SetUp();
    screen = put("logic.hmi", {18, 0, 12}, c).part;
    ASSERT_EQ(sim->tie({machine(other), machine(screen)}), Outcome::Done);
    run(30);
    ASSERT_GT(sim->machine(machine(screen))->level, 0.9f);
  }
  ScreenState shows() { return *sim->screen(machine(screen)); }
  Reading reads(const std::string& id) {
    const ScreenState s = shows();
    for (size_t i = 0; i < s.layout.widgets.size(); ++i)
      if (s.layout.widgets[i].id == id) return s.readings.at(i);
    ADD_FAILURE() << "there is no " << id;
    return {};
  }
  Outcome press(const std::string& id) {
    for (const auto& w : shows().layout.widgets)
      if (w.id == id) return sim->press({machine(screen), w.x + w.w / 2, w.y + w.h / 2});
    return Outcome::NoSuchThing;
  }
  static ScreenLayout::Widget sends(const std::string& id, float y, int channel, float value) {
    return {.id = id, .is = ScreenLayout::Widget::Is::Button, .x = 10, .y = y, .w = 100, .h = 40, .does = ScreenLayout::Widget::Does::SendReal, .channel = channel, .value = value};
  }
};

/// The dam is small, so the drills are too.
struct Drilled : Touched {
  std::filesystem::path parts() override {
    const auto file = partsWithPumps(400);
    std::string all = textOf(file);
    const std::string draws = "\"watts\": 1500";
    all.replace(all.find(draws), draws.size(), "\"watts\": 100");
    std::ofstream(file) << all;
    return file;
  }
  MachineState of(PartRef part) { return *sim->machine(machine(part)); }
};

TEST_F(Drilled, ACoreIsShownOnTheScreenThatIsTiedToTheDrill) {
  const PartRef drill = put("drill.core", {60, -4, 12}, c).part;
  ASSERT_TRUE(machine(drill));
  run(120);
  EXPECT_EQ(of(drill).head, 0) << "without electricity it stands";
  EXPECT_EQ(shows().layout, ScreenLayout::ready(gate, turbine));

  ASSERT_EQ(sim->tie({machine(screen), machine(drill)}), Outcome::Done);
  run(360);
  EXPECT_NEAR(of(drill).head, 5, 1);
  EXPECT_EQ(shows().layout.title, "CORE LOGS");
  const Reading some = reads("core-1");
  EXPECT_NEAR(some.value, of(drill).head, 0.6);
  ASSERT_GE(some.beds.size(), 2u);
  EXPECT_EQ(some.beds[0].is, Rock::Soil);
  EXPECT_EQ(some.beds.back().to, some.value);
  // An oil rig has nothing to say about the rock.
  const PartRef rig = put("drill.oil", {60, -4, 90}, c).part;
  ASSERT_TRUE(machine(rig));
  const ScreenLayout logs = shows().layout;
  ASSERT_EQ(sim->design({machine(screen), ScreenLayout::cores(std::array{rig})}), Outcome::Done);
  run(12);
  EXPECT_EQ(reads("core-1").is, Reading::Is::Nothing);
  EXPECT_TRUE(reads("core-1").beds.empty());
  ASSERT_EQ(sim->unbuild(rig), Outcome::Done);
  ASSERT_EQ(sim->design({machine(screen), std::nullopt}), Outcome::Done);
  run(12);
  EXPECT_EQ(shows().layout, logs);
  // The hole is there, a metre wide and as deep as that.
  const DVec3 mouth = std::get<PlumbingSpec>(*sim->thing(machine(drill))).at;
  const auto hollow = [&](double x, double under) { return *sim->ground(mouth + DVec3{x, 0.5, 0}) < -0.5 - under; };
  EXPECT_TRUE(hollow(0, 0));
  EXPECT_TRUE(hollow(0, 3));
  EXPECT_FALSE(hollow(0, 7));
  EXPECT_TRUE(hollow(0.3, 3));
  EXPECT_FALSE(hollow(0.9, 0.1));
  // Somebody's hand digs beside it and takes that back: the hole stays.
  sim->dig(mouth + DVec3{12, 0, 0}, 2);
  run(120);
  EXPECT_TRUE(hollow(12, 1));
  sim->sculpt({.at = {}, .undo = true});
  run(120);
  EXPECT_FALSE(hollow(12, 0.1));
  EXPECT_TRUE(hollow(0, 0));
  EXPECT_TRUE(hollow(0, 3));
  EXPECT_TRUE(hollow(0, 5));

  ASSERT_EQ(sim->flip({machine(drill), false}), Outcome::Done);
  run(6);
  const float stopped = of(drill).head;
  run(120);
  EXPECT_EQ(of(drill).head, stopped);

  // Another that is only near is beside it, and has nothing yet.
  const PartRef second = put("drill.core", {90, -4, 12}, c).part;
  run(12);
  ASSERT_EQ(shows().layout.widgets.size(), 3u);
  EXPECT_EQ(reads("core-2").value, 0);
  EXPECT_TRUE(reads("core-2").beds.empty());
  ASSERT_EQ(sim->unbuild(second), Outcome::Done);

  // What it found is the same after a save, and it goes on from there.
  const Reading before = reads("core-1");
  again();
  run(12);
  EXPECT_EQ(reads("core-1"), before);
  EXPECT_EQ(of(drill).head, stopped);
  // And when it is taken down and put up again.
  const auto had = built();
  const Piece one = *std::ranges::find(had, drill.part, &Piece::part);
  ASSERT_EQ(sim->unbuild(drill), Outcome::Done);
  ASSERT_EQ(sim->build(Assemble{c, {}, {}, {one}}).outcome, Outcome::Done);
  EXPECT_EQ(of(drill).head, stopped);

  ASSERT_EQ(sim->flip({machine(drill), true}), Outcome::Done);
  run(18000);
  EXPECT_EQ(of(drill).head, 150);
  EXPECT_FALSE(of(drill).on) << "it is as deep as it can";
  const Reading all = reads("core-1");
  EXPECT_GT(all.beds.size(), 5u);
  for (size_t i = 0; i + 1 < before.beds.size(); ++i) EXPECT_EQ(all.beds[i], before.beds[i]);
}

TEST_F(Touched, ItShowsAndWorksTheFirstGateAndTurbine) {
  const MachineState t = *sim->machine(machine(turbine));
  EXPECT_NEAR(reads("turb-head").value, t.head, 0.02f);
  EXPECT_NEAR(reads("pwr-made").value, t.watts / 1000, 0.02f);
  EXPECT_GT(reads("pwr-made").value, 0.05f);
  EXPECT_EQ(press("btn-gate-half"), Outcome::Done);
  run(600);
  EXPECT_EQ(sim->machine(machine(gate))->open, 0.5f);
  EXPECT_EQ(reads("gate-open").value, 50);
  EXPECT_EQ(press("btn-edit"), Outcome::Done) << "that is for the app";
  EXPECT_EQ(sim->press({machine(screen), 5, 5}), Outcome::NoSuchThing);
  EXPECT_EQ(sim->press({machine(plc), 5, 5}), Outcome::NoSuchThing);
  // It switches off what it lives from, and then nobody can switch it on there.
  EXPECT_EQ(press("btn-turb-toggle"), Outcome::Done);
  run(120);
  EXPECT_FALSE(sim->machine(machine(turbine))->on);
  run(240);
  EXPECT_EQ(press("btn-turb-toggle"), Outcome::NoPower);
  // Another gate that is before it, and none any more.
  EXPECT_EQ(sim->unbuild(gate), Outcome::Done);
  run(12);
  EXPECT_EQ(shows().layout, ScreenLayout::ready({}, turbine));
}

/// Taken down and put up under its old number, a machine is what it was.
TEST_F(Touched, WhatIsPutUpAgainIsWhatItWas) {
  start(plc, "VAR_GLOBAL\n n : INT := 0;\nEND_VAR\nPROGRAM Main\n n := n + 1;\n PRINT_INT(n);\nEND_PROGRAM\n", "Dam");
  ASSERT_EQ(sim->set({machine(gate), 0.5f}), Outcome::Done);
  ScreenLayout mine = ScreenLayout::ready(gate, turbine);
  mine.title = "Mine";
  ASSERT_EQ(sim->design({machine(screen), mine}), Outcome::Done);
  run(600);
  const auto cables = [&] { return std::ranges::count_if(sim->everything(), [&](EntityId id) { return std::holds_alternative<CableSpec>(*sim->thing(id)); }); };
  ASSERT_EQ(cables(), 3);
  const std::vector<Piece> had = built();
  ASSERT_EQ(had.size(), 5u);
  const uint64_t scans = sim->program(machine(plc))->scans;
  ASSERT_GT(scans, 50u);

  // All of it at once, so that nothing is left of it, and in between a while.
  Assemble away{c, {}, {}, {}}, back{c, {{-1.5, 0, 6}, {}}, {}, had};
  for (const Piece& p : had) away.away.push_back(p.part);
  ASSERT_EQ(sim->build(away).outcome, Outcome::Done);
  run(30);
  EXPECT_TRUE(built().empty());
  EXPECT_EQ(cables(), 0);
  const Simulation::Made made = sim->build(back);
  ASSERT_EQ(made.outcome, Outcome::Done);
  EXPECT_EQ(made.part.construct, c);
  run(6);
  EXPECT_EQ(built().size(), had.size());
  for (size_t i = 0; i < had.size(); ++i) EXPECT_EQ(built()[i].part, had[i].part);
  EXPECT_EQ(cables(), 3);
  EXPECT_EQ(sim->machine(machine(gate))->open, 0.5f);
  EXPECT_EQ(shows().layout.title, "Mine");
  EXPECT_EQ(sim->program(machine(plc))->name, "Dam");
  run(300);
  const ProgramState now = *sim->program(machine(plc));
  EXPECT_EQ(now.is, ProgramState::Is::Running) << now.why;
  EXPECT_GT(now.scans, scans + 20);
  EXPECT_EQ(now.console.back(), std::to_string(now.scans)) << "it counts on";

  // One after the other, the last first.
  ASSERT_EQ(sim->unbuild(plc), Outcome::Done);
  ASSERT_EQ(sim->unbuild(other), Outcome::Done);
  EXPECT_EQ(cables(), 0);
  const auto one = [&](PartRef ref) { return *std::ranges::find(had, ref.part, &Piece::part); };
  ASSERT_EQ(sim->build(Assemble{c, {}, {}, {one(other)}}).outcome, Outcome::Done);
  EXPECT_EQ(cables(), 1);
  ASSERT_EQ(sim->build(Assemble{c, {}, {}, {one(plc)}}).outcome, Outcome::Done);
  EXPECT_EQ(cables(), 3);

  // Numbers that cannot be.
  Piece wall{gate.part, "struct.cement.1", {80, 0, 0}};
  EXPECT_EQ(sim->build(Assemble{c, {}, {}, {wall}}).outcome, Outcome::NoSuchThing) << "that one stands";
  wall.part = 5000;
  EXPECT_EQ(sim->build(Assemble{c, {}, {}, {wall}}).outcome, Outcome::NoSuchThing) << "never given";
  wall.part = 1;
  EXPECT_EQ(sim->build(Assemble{0, {}, {}, {wall}}).outcome, Outcome::NoSuchThing);
  ASSERT_EQ(sim->unbuild(gate), Outcome::Done);
  wall.part = gate.part;
  EXPECT_EQ(sim->build(Assemble{c, {}, {}, {wall, wall}}).outcome, Outcome::NoSuchThing);
  // Something else under its number is not a gate that is half open.
  ASSERT_EQ(sim->build(Assemble{c, {}, {}, {wall}}).outcome, Outcome::Done);
  run(6);
  EXPECT_FALSE(machine(gate));
}

TEST_F(Touched, WhatIsSentReachesProgramsAndScreens) {
  const PartRef second = put("logic.hmi", {24, 0, 12}, c).part;
  ASSERT_EQ(sim->tie({machine(screen), machine(second)}), Outcome::Done);
  ScreenLayout own{"Two", {sends("a", 60, 7, 3), {.id = "r", .is = ScreenLayout::Widget::Is::Readout, .reads = ScreenLayout::Widget::Reads::Signal, .path = "ch7"}}};
  ASSERT_EQ(sim->design({machine(screen), own}), Outcome::Done);
  EXPECT_EQ(shows().layout.widgets.back().does, ScreenLayout::Widget::Does::Edit) << "there is a way to change it again";
  own.widgets[0].value = 4;
  ASSERT_EQ(sim->design({machine(second), own}), Outcome::Done);
  run(12);
  EXPECT_EQ(reads("r").is, Reading::Is::Nothing);
  EXPECT_EQ(sim->press({machine(second), 20, 70}), Outcome::Done);
  run(12);
  EXPECT_EQ(reads("r"), (Reading{4, Reading::Is::Good}));
  EXPECT_EQ(press("a"), Outcome::Done);
  start(plc, "VAR_EXTERNAL\n heard : REAL QUALIFIED := REMOTE('" + std::to_string(screen.construct) + ":" + std::to_string(screen.part) +
                 ".ch7');\nEND_VAR\nPROGRAM Main\n IF VALUE_OR(heard, 0.0) > 2.5 THEN SET_GATE(" + std::to_string(gate.part) + ", 0.25); END_IF;\nEND_PROGRAM\n");
  run(12);
  EXPECT_EQ(reads("r").value, 3) << "the last press counts";
  EXPECT_EQ(sim->machine(machine(gate))->set, 0.25f) << sim->program(machine(plc))->why;

  // All of it is there again after a save, also who was pressed last.
  const ScreenLayout before = shows().layout;
  again();
  run(12);
  EXPECT_EQ(shows().layout, before);
  EXPECT_EQ(reads("r"), (Reading{3, Reading::Is::Good}));

  // Without power what it sent is still there, and marked.
  ASSERT_EQ(sim->unbuild(screen), Outcome::Done);
  run(12);
  EXPECT_EQ(sim->screen(machine(second))->readings[1].value, 3) << "that went dark with the cable";
}

TEST_F(Touched, TheEditorsFileIsReadAndWritten) {
  const std::string json = R"({"title":"T","widgets":[
    {"id":"1","kind":"gauge","x":1,"y":2,"w":3,"h":4,"title":"Head","binding":{"turbineHead":{"part":{"construct":5,"part":3}}},"minValue":0,"maxValue":8,"unit":"m","color":4294901760},
    {"id":"2","kind":"readout","x":1,"y":2,"w":3,"h":4,"title":"","binding":{"powerMadeKw":{}},"minValue":0,"maxValue":100,"unit":""},
    {"id":"3","kind":"button","x":1,"y":2,"w":3,"h":4,"title":"","action":{"publishBool":{"channel":2,"value":true}},"minValue":0,"maxValue":100,"unit":""},
    {"id":"4","kind":"button","x":1,"y":2,"w":3,"h":4,"title":"","action":{"stepGate":{"part":{"construct":1,"part":2},"delta":-0.1}},"minValue":0,"maxValue":100,"unit":""},
    {"id":"5","kind":"button","x":1,"y":2,"w":3,"h":4,"title":"","action":{"openBuilder":{}},"minValue":0,"maxValue":100,"unit":""}]})";
  const auto in = ScreenLayout::read(json);
  ASSERT_TRUE(in);
  using W = ScreenLayout::Widget;
  EXPECT_EQ(in->widgets[0].shows, (PartRef{5, 3}));
  EXPECT_EQ(in->widgets[0].reads, W::Reads::Head);
  EXPECT_EQ(in->widgets[0].color, 0xffff0000u);
  EXPECT_EQ(in->widgets[1].reads, W::Reads::Made);
  EXPECT_EQ(in->widgets[2].value, 1);
  EXPECT_EQ(in->widgets[3].value, -0.1f);
  EXPECT_EQ(in->widgets[4].does, W::Does::Edit);
  EXPECT_EQ(ScreenLayout::read(in->written()), in);
  const ScreenLayout ready = ScreenLayout::ready({1, 2}, {1, 3});
  EXPECT_EQ(ScreenLayout::read(ready.written()), ready);
  EXPECT_FALSE(ScreenLayout::read("{"));
  EXPECT_FALSE(ScreenLayout::read(R"({"title":"","widgets":[{"id":"1","kind":"door"}]})"));
  ScreenLayout over = ready;
  over.widgets.push_back({.id = "over", .is = W::Is::Button, .w = 512, .h = 384});
  EXPECT_EQ(over.button(460, 20)->id, "btn-edit") << "nothing can hide it";
  EXPECT_EQ(over.button(20, 270)->id, "over");
  ScreenLayout much;
  much.widgets.resize(ScreenLayout::kMost + 1);
  EXPECT_FALSE(much.sound());
  EXPECT_EQ(sim->design({machine(screen), much}), Outcome::NoSuchThing);
}

TEST_F(Touched, ByWhoIsNear) {
  // Its middle, a little to the right of it, from the front.
  const auto spot = screenAt(*sim, DVec3{-1.5, 0, 6} + DVec3{20.5 * 0.25 , 1.5 * 0.25 , 6}, {0, 0, -5}, 0);
  ASSERT_TRUE(spot);
  EXPECT_EQ(spot->machine, machine(screen));
  EXPECT_NEAR(spot->x, 256 + 512 / 3.56 * 0.5, 0.5);
  EXPECT_NEAR(spot->y, 192, 0.5);
  EXPECT_FALSE(screenAt(*sim, DVec3{-1.5, 0, 6} + DVec3{20.5 * 0.25, 1.5 * 0.25, 1}, {0, 0, 5}, 0)) << "from behind";
  EXPECT_FALSE(screenAt(*sim, DVec3{-1.5, 0, 6} + DVec3{22.5 * 0.25, 1.5 * 0.25, 6}, {0, 0, -5}, 0)) << "beside it";
  const EntityId near = sim->join({4, 0.1, 11}), far = sim->join({4, 0.1, 30});
  run(30);
  EXPECT_EQ(ask(far, Press{machine(screen), 90, 280}).outcome, Outcome::TooFar);
  EXPECT_EQ(ask(near, Press{machine(screen), 90, 280}).outcome, Outcome::Done);
  EXPECT_EQ(sim->machine(machine(gate))->set, 1);
  EXPECT_EQ(ask(far, Design{machine(screen), ScreenLayout{}}).outcome, Outcome::TooFar);
  EXPECT_EQ(ask(near, Design{machine(screen), ScreenLayout{}}).outcome, Outcome::Done);
  EXPECT_EQ(shows().layout.widgets.size(), 1u);
  EXPECT_EQ(ask(near, Design{machine(screen)}).outcome, Outcome::Done);
  run(6);
  EXPECT_EQ(shows().layout.widgets.size(), 9u);
  EXPECT_EQ(ask(near, Switch{machine(screen), false}).outcome, Outcome::NoSuchThing);
}

}  // namespace
}  // namespace forge
