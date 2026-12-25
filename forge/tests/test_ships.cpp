// Ships: boarded on foot, flown with what is in them, and to the moon.
#include <gtest/gtest.h>

#include <fstream>

#include "../simulation/flying.hpp"
#include "forge/ship.hpp"
#include "forge/simulation.hpp"
#include "planets.hpp"

namespace forge {
namespace {

struct Ships : testing::Test {
  std::unique_ptr<Simulation> sim = std::make_unique<Simulation>();
  std::string error;
  uint32_t asked = 0, sequence = 0;

  Outcome ask(EntityId who, Action action) {
    const Request r{who, ++asked, action};
    return sim->step({&r, 1}).results.at(0).outcome;
  }
  void hold(EntityId who, uint16_t keys, float yaw = 0, float nod = 0) {
    const PlayerState p = *sim->player(who);
    sim->input(who, {++sequence, keys, p.heading, p.pitch, yaw, nod});
  }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) sim->step();
  }
  Pose pose(EntityId ship) const { return sim->loose(ship)->pose; }
  Vec3 inside(EntityId ship, DVec3 at) const { return Vec3(ship::within(pose(ship), {at, {}}).at); }
  /// Into its cabin, before the helm.
  EntityId board(EntityId ship, Vec3 where = {0, -0.95f, -0.6f}) {
    const EntityId who = sim->join(ship::outside(pose(ship), {DVec3(where), {}}).at, pose(ship).turn.turn({0, 0, -1}), sim->on(ship));
    run(2);
    return who;
  }
  void save(const std::filesystem::path& folder) {
    sim->save(folder);
    std::vector<std::string> done;
    for (int i = 0; i < 9 && done.empty(); ++i) done = sim->step().saves;
    ASSERT_EQ(done, std::vector<std::string>{""});
  }
};

struct OnAField : Ships {
  EntityId ship;
  void SetUp() override {
    ASSERT_TRUE(sim->addSolidBox({3000, 0.5, 3000}, {{0, -0.5, 0}, {}}));
    ship = sim->addShip({.pose = {{0, 1.65, 0}, {}}});
    ASSERT_TRUE(ship);
    run(240);
    ASSERT_TRUE(sim->loose(ship)->asleep);
  }
};

TEST_F(OnAField, IsBoardedOnFootAndCostsNothing) {
  EXPECT_NEAR(pose(ship).at.y, 1.6, 0.03);
  sim->step();
  EXPECT_EQ(sim->work().flown + sim->work().pulled + sim->work().moved, 0u);
  const EntityId me = sim->join({0, 0, 9}, {0, 0, -1});
  run(5);
  EXPECT_EQ(ask(me, Helm{ship}), Outcome::TooFar);
  hold(me, kForward);
  run(400);
  EXPECT_LT(inside(ship, sim->player(me)->at).z, -1.2f) << "up the ramp, to the desk";
  hold(me, 0);
  EXPECT_EQ(ask(me, LeaveHelm{}), Outcome::NotAtHelm);
  EXPECT_EQ(ask(me, Helm{me}), Outcome::NoSuchThing);
  EXPECT_EQ(ask(me, Lift{ship}), Outcome::TooHeavy);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  PlayerState p = *sim->player(me);
  EXPECT_TRUE(p.helm);
  EXPECT_EQ(p.aboard, ship);
  EXPECT_LT(length(inside(ship, p.at) - ship::kHelm), 1e-4f);
  EXPECT_EQ(sim->ship(ship)->pilot, me);
  const EntityId other = board(ship, {0, -0.95f, 1});
  EXPECT_EQ(ask(other, Helm{ship}), Outcome::Taken);
  hold(me, kForward);
  run(60);
  EXPECT_FALSE(sim->ship(ship)->engines) << "it takes off by going up";
  ASSERT_EQ(ask(me, LeaveHelm{}), Outcome::Done);
  hold(me, 0);
  run(30);
  p = *sim->player(me);
  EXPECT_FALSE(p.aboard);
  EXPECT_TRUE(ship::inHold(inside(ship, p.at + DVec3{0, 0.9, 0})));
  EXPECT_FALSE(sim->ship(ship)->pilot);
}

TEST_F(OnAField, FliesWithAllThatIsInIt) {
  const EntityId in = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {1, 1.2, 1.6}));
  const EntityId out = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {5, 0.4, 0}));
  const EntityId me = board(ship), other = board(ship, {-0.8f, -0.95f, 1});
  run(120);
  ASSERT_EQ(ask(other, Lift{in}), Outcome::Done);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  const size_t things = sim->everything().size();
  hold(me, kUp);
  run(2);
  EXPECT_TRUE(sim->ship(ship)->engines);
  EXPECT_FALSE(sim->player(other)->holding);
  EXPECT_EQ(sim->player(other)->aboard, ship);
  EXPECT_EQ(sim->loose(in)->aboard, ship);
  EXPECT_FALSE(sim->loose(out)->aboard);
  EXPECT_EQ(ask(other, Lift{in}), Outcome::Aloft);
  EXPECT_EQ(ask(me, LeaveHelm{}), Outcome::Aloft);
  const Pose crate = ship::within(pose(ship), sim->loose(in)->pose);
  const Vec3 seat = inside(ship, sim->player(other)->at);
  run(180);
  EXPECT_GT(pose(ship).at.y, 20);
  // Ahead, to the left and up.
  for (int i = 0; i < 120; ++i) hold(me, kForward, 0.01f, 0.002f), sim->step();
  hold(me, kForward);
  run(120);
  const LooseState s = *sim->loose(ship);
  EXPECT_LT(s.pose.at.x, -50);
  EXPECT_GT(length(s.velocity), 50);
  EXPECT_NEAR(length(sim->player(other)->velocity - s.velocity), 0, 1e-4);
  EXPECT_LT(length(Vec3(ship::within(s.pose, sim->loose(in)->pose).at - crate.at)), 1e-3f);
  EXPECT_LT(length(inside(ship, sim->player(other)->at) - seat), 1e-3f);
  // Still held it does not stop it from landing, and pressed again it does.
  ASSERT_EQ(ask(me, SetDown{}), Outcome::Done);
  run(20);
  EXPECT_TRUE(sim->ship(ship)->landing);
  hold(me, 0);
  run(2);
  hold(me, kForward);
  run(2);
  EXPECT_FALSE(sim->ship(ship)->landing);
  // Left alone it stands in the air.
  hold(me, 0);
  run(600);
  EXPECT_LT(length(sim->loose(ship)->velocity), 0.01);
  const double high = pose(ship).at.y;
  run(120);
  EXPECT_NEAR(pose(ship).at.y, high, 0.01);
  ASSERT_EQ(ask(me, SetDown{}), Outcome::Done);
  EXPECT_TRUE(sim->ship(ship)->landing);
  for (int i = 0; i < 60 && sim->ship(ship)->engines; ++i) run(60);
  ASSERT_FALSE(sim->ship(ship)->engines);
  EXPECT_NEAR(pose(ship).at.y, 1.6, 0.05);
  EXPECT_FALSE(sim->loose(in)->aboard);
  EXPECT_FALSE(sim->player(other)->aboard);
  EXPECT_TRUE(sim->player(me)->helm);
  EXPECT_EQ(ask(me, LeaveHelm{}), Outcome::Done);
  hold(other, 0);
  run(300);
  EXPECT_TRUE(sim->loose(in)->asleep);
  EXPECT_TRUE(ship::inHold(inside(ship, sim->loose(in)->pose.at)));
  EXPECT_EQ(sim->everything().size(), things);
  EXPECT_EQ(ask(other, Lift{in}), Outcome::Done) << "it is as loose as before";
}

/// Falling ones, ones left by their pilot, and ones that lie on their side.
TEST_F(OnAField, LooksAfterItself) {
  const EntityId falls = sim->addShip({.pose = {{40, 400, 0}, {}}});
  const float half = std::sqrt(0.5f);
  const EntityId lies = sim->addShip({.pose = {{80, 3, 0}, {0, 0, half, half}}});
  const EntityId me = board(ship);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  hold(me, kUp);
  run(120);
  hold(me, kUp | kForward | kBoost);
  run(240);
  EXPECT_GT(length(sim->loose(ship)->velocity), 50);
  ASSERT_TRUE(sim->remove(me));
  // Not much more than somebody who jumps down half a metre.
  float hardest = 0;
  for (int i = 0; i < 6000; ++i) {
    const double before = pose(falls).at.y;
    const float v = sim->loose(falls)->velocity.y;
    sim->step();
    if (before < 2) hardest = std::max(hardest, -v);
  }
  EXPECT_LT(hardest, 3.5f);
  for (const EntityId id : {ship, falls, lies}) {
    EXPECT_FALSE(sim->ship(id)->engines) << id.index;
    EXPECT_TRUE(sim->loose(id)->asleep) << id.index;
    EXPECT_NEAR(pose(id).at.y, 1.6, 0.05) << id.index;
    EXPECT_GT(pose(id).turn.turn({0, 1, 0}).y, 0.99f) << id.index;
  }
}

TEST_F(OnAField, StopsBeforeAWall) {
  sim->addSolidBox({200, 100, 5}, {{0, 100, -1200}, {}});
  const EntityId me = board(ship);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  hold(me, kUp);
  run(150);
  hold(me, kForward | kBoost);
  float fastest = 0;
  for (int i = 0; i < 3600; ++i) sim->step(), fastest = std::max(fastest, length(sim->loose(ship)->velocity));
  EXPECT_GT(fastest, 40);
  EXPECT_LT(pose(ship).at.z, -1160);
  EXPECT_GT(pose(ship).at.z, -1192) << "not through it";
  EXPECT_LT(length(sim->loose(ship)->velocity), 3);
}

/// What a client guesses by is what the solver does.
TEST_F(OnAField, GlidesAsItFlies) {
  const EntityId me = board(ship);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  hold(me, kUp);
  run(200);
  hold(me, kForward | kUp | kRollLeft, 0.03f, 0.01f);
  run(20);
  Flight guess = *sim->flight(ship);
  const DVec3 from = guess.body.pose.at;
  for (int i = 0; i < 30; ++i) {
    hold(me, kForward | kRight, -0.02f, 0.01f);
    sim->step();
    // The same way as it went there.
    const Flight is = *sim->flight(ship);
    guess.wish = is.wish, guess.turn = is.turn;
    glide(guess);
  }
  const LooseState is = *sim->loose(ship);
  EXPECT_GT(length(is.pose.at - from), 5);
  EXPECT_LT(length(is.pose.at - guess.body.pose.at), 0.01);
  EXPECT_LT(length(is.pose.turn.turn({0, 0, -1}) - guess.body.pose.turn.turn({0, 0, -1})), 0.002f);
  EXPECT_LT(length(is.velocity - guess.body.velocity), 0.01f);
}

TEST_F(OnAField, IsSavedInTheAir) {
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {1, 1.2, 1.6}));
  const EntityId me = board(ship), other = board(ship, {-0.8f, -0.95f, 1});
  run(60);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  hold(me, kUp);
  run(120);
  hold(me, kForward);
  run(60);
  const auto folder = files().path / "aloft";
  save(folder);
  auto again = Simulation::load(folder, nullptr, error);
  ASSERT_TRUE(again) << error;
  while (again->tick() < sim->tick()) again->step();
  // Keys are held down anew by whoever comes.
  again->input(me, {sequence + 1, kForward, {0, 0, -1}, 0});
  for (Simulation* s : {sim.get(), again.get()})
    for (int i = 0; i < 60; ++i) s->step();
  for (const EntityId id : {crate, ship}) {
    EXPECT_LT(length(again->loose(id)->pose.at - sim->loose(id)->pose.at), 3) << id.index;
    EXPECT_EQ(again->loose(id)->aboard, sim->loose(id)->aboard);
  }
  EXPECT_EQ(again->ship(ship)->pilot, me);
  EXPECT_EQ(again->player(other)->aboard, ship);
  EXPECT_LT(length(inside(ship, sim->player(other)->at) - Vec3(ship::within(again->loose(ship)->pose, {again->player(other)->at, {}}).at)), 1e-3f);
  again->remove(me);
  for (int i = 0; i < 3600 && again->ship(ship)->engines; ++i) again->step();
  EXPECT_FALSE(again->loose(crate)->aboard);
}

/// Taken away in the air, it leaves those in it behind.
TEST_F(OnAField, IsGoneInTheAir) {
  const EntityId crate = sim->addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {1, 1.2, 1.6}));
  const EntityId me = board(ship);
  run(60);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  hold(me, kUp);
  run(300);
  const EntityId late = board(ship, {0.5f, -0.95f, 2});
  EXPECT_EQ(sim->player(late)->aboard, ship) << "who comes back into it is held as well";
  ASSERT_TRUE(sim->remove(late));
  ASSERT_TRUE(sim->remove(ship));
  EXPECT_FALSE(sim->player(me)->aboard);
  hold(me, 0);
  run(1200);
  EXPECT_NEAR(sim->player(me)->at.y, 0, 0.1);
  EXPECT_NEAR(sim->loose(crate)->pose.at.y, 0.3, 0.05);
}

TEST_F(Ships, ToTheMoonAndBack) {
  sim = std::make_unique<Simulation>(WorldSettings{.name = "Home", .node = 1});
  ASSERT_TRUE(sim->setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
  const WorldId moon = sim->addWorld({.gravity = 1.62f, .name = "Moon", .node = 2, .airless = true}).value();
  ASSERT_TRUE(sim->setGround({{}, {}, 640, 8, 10}, error, moon)) << error;
  ASSERT_TRUE(sim->setSky(Sky::round(1000, 9.81), error)) << error;
  // From where the moon is overhead.
  const DVec3 up = normalized(sim->sky()->carried({}, *sim->settings(moon).body, *sim->settings().body, sim->skyTime())), top = up * (1000 + 100 + 4);
  const Vec3 side = normalized(cross(Vec3(up), Vec3{0, 1, 0}));
  const EntityId ship = sim->addShip({.pose = {top, fromAxes(side, Vec3(up), cross(side, Vec3(up)))}});
  run(400);
  ASSERT_TRUE(sim->loose(ship)->asleep);
  const EntityId crate = sim->addLoose(LooseSpec::box({0.5f, 0.5f, 0.5f}, 250, ship::outside(pose(ship), {{1, -0.7, 1.6}, {}}).at));
  const EntityId me = board(ship), other = board(ship, {-0.8f, -0.95f, 1});
  run(60);
  ASSERT_EQ(ask(me, Helm{ship}), Outcome::Done);
  const auto everything = sim->everything();
  hold(me, kUp);
  run(120);

  // Nose to it, all the way.
  const auto towards = [&](WorldId to) {
    const Sky& sky = *sim->sky();
    const WorldId on = sim->on(ship);
    const DVec3 at = pose(ship).at;
    const DVec3 there = on == to ? DVec3{} : sky.carried({}, *sim->settings(to).body, *sim->settings(on).body, sim->skyTime());
    const Vec3 way = Vec3(normalized(pose(ship).turn.inverse().turn(Vec3(normalized(there - at)))));
    const double far = length(there - at) - sim->settings(to).planetRadius;
    hold(me, uint16_t(kForward | (far > 6000 ? kBoost : 0)), std::clamp(-way.x + (way.z > 0 ? 0.3f : 0), -0.03f, 0.03f), std::clamp(way.y, -0.03f, 0.03f));
    return far;
  };
  for (const WorldId to : {moon, WorldId(0)}) {
    int crossed = 0;
    for (int i = 0; i < 60 * 240 && (sim->on(ship) != to || towards(to) > 900); ++i) {
      if (sim->on(ship) != to) towards(to);
      const LooseState was = *sim->loose(ship);
      const Vec3 seat = inside(ship, sim->player(other)->at), box = inside(ship, sim->loose(crate)->pose.at);
      const Changes& changes = sim->step();
      const LooseState is = *sim->loose(ship);
      EXPECT_TRUE(changes.added.empty() && changes.removed.empty());
      if (is.on != was.on) {
        ++crossed;
        // Where it was, had it gone on like that, is where it is.
        const Sky& sky = *sim->sky();
        const int a = *sim->settings(was.on).body, b = *sim->settings(is.on).body;
        const DVec3 would = sky.carried(was.pose.at + DVec3(was.velocity) * double(kTickSeconds), a, b, sim->skyTime());
        EXPECT_LT(length(would - is.pose.at), 1);
        EXPECT_LT(length(Vec3(sky.turned(DVec3(was.pose.turn.turn({0, 0, -1})), a, b, sim->skyTime())) - is.pose.turn.turn({0, 0, -1})), 0.05f);
        EXPECT_LT(length(Vec3(sky.carriedVelocity(DVec3(was.velocity), was.pose.at, a, b, sim->skyTime())) - is.velocity), 60);
        EXPECT_LT(length(is.pose.at) - sim->settings(is.on).planetRadius, 0.85 * (length(was.pose.at) - sim->settings(was.on).planetRadius));
        // One entry for it, and all of it in one tick.
        EXPECT_EQ(std::ranges::count(changes.loose, ship, &Changes::Of<LooseState>::id), 1);
      }
      ASSERT_EQ(sim->on(crate), is.on);
      ASSERT_EQ(sim->player(me)->on, is.on);
      ASSERT_EQ(sim->player(other)->on, is.on);
      ASSERT_LT(length(inside(ship, sim->player(other)->at) - seat), 0.01f);
      ASSERT_LT(length(inside(ship, sim->loose(crate)->pose.at) - box), 0.01f);
    }
    ASSERT_EQ(sim->on(ship), to);
    EXPECT_EQ(crossed, 1) << "over once, and not to and fro";
    hold(me, 0);
    ASSERT_EQ(ask(me, SetDown{}), Outcome::Done);
    for (int i = 0; i < 240 && sim->ship(ship)->engines; ++i) run(60);
    ASSERT_FALSE(sim->ship(ship)->engines);
    run(400);
    EXPECT_EQ(sim->player(other)->on, to);
    EXPECT_FALSE(sim->player(other)->aboard);
    EXPECT_TRUE(sim->player(other)->onGround);
    EXPECT_TRUE(ship::inHold(inside(ship, sim->loose(crate)->pose.at)));
    EXPECT_EQ(sim->everything(), everything) << "all by the ids they had";
    hold(me, kUp);
    run(120);
  }
}

/// It stood on one world in the scene, and flew to the other since.
TEST_F(Ships, IsSavedWhereItFlewTo) {
  const auto scene = files().path / "flown.json";
  std::vector<std::string> skipped;
  const auto open = [&](const std::string& ship) {
    std::ofstream(scene) << R"({"version":1,"nodes":[
      {"id":1,"parent":-1,"name":"Home","voxel":{"seed":9,"extent":1024,"brickDepth":8}},
      {"id":2,"parent":-1,"name":"Moon","position":[9000,0,0],"voxel":{"seed":10,"extent":640,"brickDepth":8}})" + ship + "]}";
    sim = Simulation::open({.scene = scene, .parts = {}}, nullptr, skipped, error);
    return sim && sim->setSky(Sky::round(625, 9.81), error);
  };
  ASSERT_TRUE(open("")) << error;
  const DVec3 at = sim->sky()->carried({0, 700, 0}, *sim->settings(1).body, *sim->settings(0).body, sim->skyTime());
  char ship[300];
  std::snprintf(ship, sizeof ship, R"(,{"id":3,"parent":1,"name":"Ship","position":[%.9g,%.9g,%.9g],"mesh":{"primitive":{"_0":"ship"}},"loose":{"density":250}})", at.x, at.y, at.z);
  ASSERT_TRUE(open(ship)) << error;
  const EntityId flown = sim->ships().at(0);
  EXPECT_EQ(sim->on(flown), 0) << "it hangs on that one";
  const EntityId me = board(flown);
  ASSERT_EQ(ask(me, Helm{flown}), Outcome::Done);
  hold(me, kUp);
  run(5);
  ASSERT_EQ(sim->on(flown), 1);
  sim->save(SceneFile{scene});
  std::string answer = "never";
  DVec3 was;
  for (int i = 0; i < 60 && answer == "never"; ++i) {
    was = pose(flown).at;
    if (const Changes& c = sim->step(); !c.saves.empty()) answer = c.saves[0];
  }
  ASSERT_EQ(answer, "");
  sim = Simulation::open({.scene = scene, .parts = {}}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  const EntityId back = sim->ships().at(0);
  EXPECT_EQ(sim->on(back), 1);
  EXPECT_LT(length(pose(back).at - was), 0.01);
}

TEST(ShipScene, IsInTheWorld) {
  const auto scene = files().path / "ship.json";
  std::ofstream(scene) << R"({"version":1,"nodes":[
    {"id":1,"parent":-1,"name":"Ship","position":[3,5,7],"mesh":{"primitive":{"_0":"ship"}},"loose":{"density":250}}]})";
  std::vector<std::string> skipped;
  std::string error;
  const auto sim = Simulation::open({.scene = scene, .parts = FORGE_PARTS}, nullptr, skipped, error);
  ASSERT_TRUE(sim) << error;
  EXPECT_TRUE(skipped.empty());
  const auto all = sim->everything();
  ASSERT_EQ(all.size(), 1u);
  EXPECT_TRUE(std::holds_alternative<ShipSpec>(*sim->thing(all[0])));
  EXPECT_EQ(sim->loose(all[0])->pose.at, (DVec3{3, 5, 7}));
  EXPECT_TRUE(sim->ship(all[0]));
}

}  // namespace
}  // namespace forge
