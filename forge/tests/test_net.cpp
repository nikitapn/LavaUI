// Several in one world over ways that are slow and lose things
// (docs/forge-cpp-rewrite.md, stage 4).
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <random>
#include <thread>

#include "forge/net/host.hpp"
#include "forge/net/nearby.hpp"
#include "forge/net/remote.hpp"
#include "forge/ship.hpp"
#include "forge/lay.hpp"
#include "forge/snap.hpp"
#include "forge/water_look.hpp"
#include "../simulation/levels.hpp"
#include "lava_forge_physics.h"
#include "planets.hpp"

namespace forge::net {
namespace {

const std::filesystem::path kExamples = FORGE_EXAMPLES;
constexpr double kStep = 1.0 / kTickRate;
/// 100 ms there and back, uneven, and one in fifty is lost.
constexpr Wire::Weather kRough{.delay = 0.05, .jitter = 0.03, .lost = 0.02, .sureRate = 0};

/// Somebody at the other end.
struct Client {
  Wire wire;
  std::unique_ptr<Remote> world;
  Input input;
  double owed = 0;
  std::vector<Result> answers;
  std::vector<Cut> cuts;

  explicit Client(Host& host, Wire::Weather weather = {}, uint32_t seed = 1, Bytes key = {}, std::filesystem::path own = {}) : wire(weather, seed) {
    host.welcome(wire.end(0));
    world = std::make_unique<Remote>(wire.end(1), "somebody", std::vector{kExamples / "ForgeWater", files().path, std::filesystem::path(FORGE_PARTS).parent_path(), own}, nullptr, std::move(key));
    world->lateWater = LateWater::Wait;
  }
  void step() {
    for (owed += world->pace(); owed >= 1; owed -= 1) {
      const Changes& c = world->step(input);
      answers.insert(answers.end(), c.results.begin(), c.results.end());
      cuts.insert(cuts.end(), c.cuts.begin(), c.cuts.end());
    }
  }
  EntityId me() const { return world->you(); }
};

struct Net : testing::Test {
  Simulation sim;
  std::unique_ptr<Host> host;
  std::vector<std::unique_ptr<Client>> clients;
  std::vector<Result> results;

  void open(Host::Options options = {}) { host = std::make_unique<Host>(sim, options); }
  void floor() { ASSERT_TRUE(sim.addSolidBox({200, 0.5, 200}, {{0, -0.5, 0}, {}})); }
  Client& come(Wire::Weather weather = {}, uint32_t seed = 1, Bytes key = {}) {
    return *clients.emplace_back(std::make_unique<Client>(*host, weather, seed, std::move(key)));
  }
  void tick() {
    for (auto& c : clients) c->wire.advance(kStep);
    std::vector<Request> requests;
    host->before(requests);
    const Changes& changes = sim.step(requests);
    results.insert(results.end(), changes.results.begin(), changes.results.end());
    host->after(changes);
    for (auto& c : clients) c->step();
  }
  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) tick();
  }
  bool until(auto&& done, int ticks = 1200) {
    for (int i = 0; i < ticks; ++i) {
      if (done()) return true;
      tick();
      // Loading the ground takes real time.
      for (const auto& c : clients)
        if (c->world->stage() == Remote::Stage::Loading) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return done();
  }
  /// For what they show of the water to come to what there is.
  void look() { run(180); }
  /// There, and heard of oneself.
  bool all() {
    return until([&] { return std::ranges::all_of(clients, [](const auto& c) { return c->me() && c->world->player(c->me()); }); });
  }
  EntityId crate(DVec3 at, float density = 250) { return sim.addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, density, at)); }
  /// They know the same of everything as the world does.
  void agree(const Remote& r) {
    const auto there = sim.everything();
    EXPECT_EQ(r.everything(), there);
    for (const EntityId id : there) {
      if (const auto s = sim.loose(id)) {
        const auto h = r.heard(id);
        ASSERT_TRUE(h);
        EXPECT_LT(length(h->pose.at - s->pose.at), 0.002) << id.index;
        EXPECT_EQ(h->asleep, s->asleep);
      }
      if (const auto s = sim.player(id)) {
        EXPECT_LT(length(r.player(id)->at - s->at), 0.01) << id.index;
        EXPECT_EQ(r.player(id)->holding, s->holding);
      }
      if (const auto s = sim.machine(id)) {
        EXPECT_EQ(r.machine(id), s);
      }
    }
  }
};

TEST_F(Net, TwoWhoWantOneCrate) {
  floor();
  const EntityId thing = crate({0, 0.31, 1});
  open();
  Client &a = come(), &b = come();
  ASSERT_TRUE(all());
  run(120);
  EXPECT_NE(a.me(), b.me());
  agree(*a.world);

  results.clear();
  const uint32_t one = a.world->ask(Lift{thing}), other = b.world->ask(Lift{thing});
  run(30);
  ASSERT_EQ(results.size(), 2u);
  EXPECT_EQ(results[0].tick, results[1].tick) << "asked at the same time";
  ASSERT_EQ(a.answers.size(), 1u);
  ASSERT_EQ(b.answers.size(), 1u);
  EXPECT_EQ(a.answers[0].request, one);
  EXPECT_EQ(b.answers[0].request, other);
  EXPECT_EQ(int(a.answers[0].outcome == Outcome::Done) + int(b.answers[0].outcome == Outcome::Done), 1);
  EXPECT_EQ(int(a.answers[0].outcome == Outcome::Taken) + int(b.answers[0].outcome == Outcome::Taken), 1);
  for (Client* c : {&a, &b}) agree(*c->world);

  // Who has it goes, and the other can have it.
  const bool first = a.answers[0].outcome == Outcome::Done;
  Client& left = first ? b : a;
  const EntityId gone = first ? a.me() : b.me();
  clients.erase(clients.begin() + (first ? 0 : 1));
  run(20);
  EXPECT_FALSE(sim.player(gone));
  EXPECT_EQ(left.world->everything(), sim.everything());
  left.world->ask(Lift{thing});
  run(20);
  EXPECT_EQ(left.answers.back().outcome, Outcome::Done);
  EXPECT_EQ(sim.player(left.me())->holding, thing);
}

/// One's own steps are seen at once, and the guess is right.
TEST_F(Net, OneselfIsNotLate) {
  floor();
  open();
  Client& c = come(kRough, 7);
  ASSERT_TRUE(all());
  run(90);
  const DVec3 from = c.world->player(c.me())->at;
  c.input.keys = kForward;
  run(3);
  EXPECT_GT(length(c.world->player(c.me())->at - from), 0.02) << "though nobody over there has heard of it";
  EXPECT_LT(length(sim.player(c.me())->at - from), 0.001);

  const uint32_t corrections = c.world->report().corrections;
  // Round and about, with jumps.
  for (int i = 0; i < 600; ++i) {
    c.input.heading = {float(std::sin(i * 0.02)), 0, float(std::cos(i * 0.02))};
    c.input.keys = uint16_t(kForward | (i % 100 < 50 ? kBoost : 0) | (i % 90 < 5 ? kUp : 0));
    tick();
  }
  const auto r = c.world->report();
  EXPECT_LT(r.corrections - corrections, 6u) << "worst " << r.worst;
  EXPECT_LT(r.worst, 0.3);
  EXPECT_LT(r.ahead, 20u);
  EXPECT_EQ(r.ownSnapshots, 1u) << "only inputs are replayed for the local player";
  EXPECT_GT(length(sim.player(c.me())->at - from), 1);
  c.input.keys = 0;
  run(90);
  agree(*c.world);
}

/// What is guessed pushes nothing: only the world's own step does.
TEST_F(Net, AGuessPushesNothing) {
  LFPhysics* p = lf_physics_create();
  const float hull[] = {-.3f, -.3f, -.3f, .3f, -.3f, -.3f, -.3f, .3f, -.3f, .3f, .3f, -.3f, -.3f, -.3f, .3f, .3f, -.3f, .3f, -.3f, .3f, .3f, .3f, .3f, .3f};
  const uint32_t n = 8;
  for (const uint32_t ghost : {1u, 0u}) {
    const double at[3] = {0, 0.5, 0.65};
    const float turn[4] = {0, 0, 0, 1};
    const uint64_t body = lf_loose_add(p, hull, &n, 1, 100, 0.6f, at, turn, 1);
    LFWalker w{};
    LFWalkerInput in{};
    in.up[1] = 1, in.wish[2] = 5, in.ghost = ghost;
    for (int i = 0; i < 20; ++i) lf_walker_step(p, &w, &in, 1 / 60.0f);
    LFLoose s;
    ASSERT_TRUE(lf_loose_get(p, body, &s));
    EXPECT_EQ(length(Vec3(s.velocity[0], s.velocity[1], s.velocity[2])) > 0.1f, ghost == 0);
    lf_physics_remove(p, body);
  }
  lf_physics_destroy(p);
}

/// Pushing a crate along in bad weather, nobody ends up in it, and they agree
/// on where it came to lie.
TEST_F(Net, ACrateIsPushedOnce) {
  floor();
  const EntityId thing = crate({0, 0.31, 2}, 60);
  open();
  Client& c = come(kRough, 3);
  Client& watcher = come(kRough, 4);
  ASSERT_TRUE(all());
  run(60);
  c.input.keys = kForward;
  double furthest = 0;
  for (int i = 0; i < 240; ++i) {
    const double before = sim.loose(thing)->pose.at.z;
    tick();
    furthest = std::max(furthest, sim.loose(thing)->pose.at.z - before);
  }
  EXPECT_GT(sim.loose(thing)->pose.at.z, 4);
  EXPECT_LT(furthest, 2.5 * kStep) << "no faster than somebody walks";
  c.input.keys = 0;
  run(400);
  EXPECT_TRUE(sim.loose(thing)->asleep);
  agree(*c.world);
  agree(*watcher.world);
}

/// Everything about how it came to rest is lost, and then nothing changes any
/// more: it still has to be heard of.
TEST_F(Net, TheLastWordArrives) {
  floor();
  const EntityId thing = crate({0, 3, 3});
  open();
  Client& c = come(kRough, 5);
  ASSERT_TRUE(all());
  c.wire.loses() = [&](int from, const Bytes&) { return from == 0; };
  ASSERT_TRUE(until([&] { return sim.loose(thing)->asleep; }));
  run(60);
  EXPECT_FALSE(c.world->heard(thing)->asleep);
  c.wire.loses() = nullptr;
  run(60);
  agree(*c.world);
  // And then there is nothing more to say of it.
  EXPECT_EQ(host->guests()[0].owed, 0u);
  run(20);
  const uint64_t sent = host->guests()[0].sent;
  run(120);
  EXPECT_LT(host->guests()[0].sent - sent, 40u * 160);
}

/// Somebody comes while much is there, over a thin line, and whoever plays
/// already does not feel it.
TEST_F(Net, SomebodyComesLater) {
  floor();
  for (int i = 0; i < 2000; ++i) {
    LooseSpec s = LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {double(i % 50) * 2 - 50, 0.3, double(i / 50) * 2 + 20});
    s.awake = false;
    ASSERT_TRUE(sim.addLoose(s));
  }
  const EntityId turbine = sim.addLamp({{5, 0, 5}, 400, 500});
  ASSERT_TRUE(turbine);
  open();
  Wire::Weather thin = kRough;
  thin.sureRate = 100 << 10;
  Client& a = come(thin, 11);
  ASSERT_TRUE(all());
  run(60);
  EXPECT_EQ(a.world->report().looseVisited, 0u) << "the 2000 crates are asleep";
  a.input.keys = kForward;
  const uint32_t before = a.world->report().corrections;
  Client& b = come(thin, 12);
  int took = 0;
  while (!(b.me() && b.world->player(b.me())) && took < 1200) a.input.heading = {float(std::sin(took * 0.05)), 0, float(std::cos(took * 0.05))}, tick(), ++took;
  EXPECT_GT(took, 60) << "there was something to wait for";
  EXPECT_LT(took, 1200);
  EXPECT_LT(a.world->report().corrections - before, 6u);
  EXPECT_LT(a.world->report().ahead, 20u);
  EXPECT_EQ(a.world->report().looseVisited, 0u);
  a.input.keys = 0;
  run(120);
  agree(*a.world);
  agree(*b.world);
}

/// What one builds the others see, and walk into.
TEST_F(Net, TheyBuildTogether) {
  std::string error;
  ASSERT_TRUE(sim.setParts(FORGE_PARTS, error)) << error;
  floor();
  // Something of a town is there already, some of it far off.
  uint32_t town = 0;
  for (int i = 0; i < 40; ++i) town = sim.build({.construct = town, .pose = {{0, 0, 30}, {}}, .kind = "struct.cement.1", .cell = {i * 6, 0, 0}}).part.construct;
  open();
  Client &a = come(kRough, 3), &b = come({}, 4);
  ASSERT_TRUE(all());
  run(90);
  agree(*a.world);
  const auto ask = [&](Client& c, const Action& action) {
    const size_t had = c.answers.size();
    c.world->ask(action);
    EXPECT_TRUE(until([&] { return c.answers.size() > had; }, 120));
    return c.answers.back();
  };
  const DVec3 here = sim.player(a.me())->at;
  const Result gate = ask(a, Build{.construct = 0, .pose = {here + DVec3{-1.5, 0, 1.5}, {}}, .kind = "struct.gate.sluice", .cell = {0, -4, 0}});
  ASSERT_EQ(gate.outcome, Outcome::Done);
  ASSERT_TRUE(gate.part.construct);
  const Result beside = ask(b, Build{.construct = gate.part.construct, .kind = "struct.cement.4", .cell = {12, -4, 0}, .material = 1});
  ASSERT_EQ(beside.outcome, Outcome::Done);
  EXPECT_EQ(ask(b, Build{.construct = gate.part.construct, .kind = "struct.cement.4", .cell = {20, -4, 0}}).outcome, Outcome::NoRoom);
  run(60);
  const auto pieces = [](const Shown& w) {
    std::vector<Piece> all;
    for (const EntityId id : w.everything())
      if (const auto thing = w.thing(id))
        if (const auto* p = std::get_if<PiecesSpec>(&*thing)) all.insert(all.end(), p->pieces.begin(), p->pieces.end());
    return all;
  };
  EXPECT_EQ(pieces(sim).size(), 42u);
  for (Client* c : {&a, &b}) {
    EXPECT_EQ(pieces(*c->world), pieces(sim));
    const EntityId id = c->world->part(gate.part);
    EXPECT_EQ(id, sim.part(gate.part));
    EXPECT_EQ(c->world->partOf(id), gate.part);
    agree(*c->world);
  }

  // Pointed at the same, a part goes to the same place for all of them.
  int parts = 0;
  for (int i = 0; i < 60; ++i) {
    const Pointing p{here + DVec3{0, 1.6, 0}, {float(i % 10) * 0.15f - 0.7f, float(i / 10) * 0.1f - 0.4f, 1}};
    const auto there = snap(sim, p, {"struct.cement.2"}), seen = snap(*a.world, p, {"struct.cement.2"});
    ASSERT_EQ(there.has_value(), seen.has_value());
    if (!there) continue;
    parts += there->by == Placing::By::Part;
    EXPECT_EQ(there->to, seen->to);
    EXPECT_EQ(there->build.cell, seen->build.cell);
    EXPECT_EQ(there->build.construct, seen->build.construct);
    EXPECT_EQ(there->fits, seen->fits);
  }
  EXPECT_GT(parts, 20);

  // It is shut, and guessed so: nobody is put back from behind it.
  const uint32_t corrections = a.world->report().corrections;
  a.input.keys = kForward;
  run(120);
  EXPECT_LT(a.world->player(a.me())->at.z, here.z + 1.8);
  EXPECT_LT(a.world->report().corrections - corrections, 4u) << a.world->report().worst;
  EXPECT_EQ(ask(b, Set{sim.part(gate.part), 1}).outcome, Outcome::Done);
  run(60);
  EXPECT_GT(b.world->machine(sim.part(gate.part))->open, 0.2f);
  EXPECT_TRUE(until([&] { return sim.machine(sim.part(gate.part))->open == 1; }));
  run(120);
  EXPECT_GT(a.world->player(a.me())->at.z, here.z + 3) << "by under it";
  EXPECT_LT(a.world->report().worst, 0.3) << "and not stopped by where it was";
  a.input.keys = 0;
  run(60);
  agree(*a.world), agree(*b.world);

  // A touchscreen shows both the same, and either may change it. Without power
  // nobody presses anything on it.
  const Result screen = ask(a, Build{.construct = gate.part.construct, .kind = "logic.hmi", .cell = {4, 0, -4}});
  ASSERT_EQ(screen.outcome, Outcome::Done);
  run(60);
  const auto shows = [&](const Shown& w) { return w.screen(w.part(screen.part)).value_or(ScreenState{}).layout; };
  EXPECT_EQ(shows(sim), ScreenLayout::ready(gate.part, {}));
  for (Client* c : {&a, &b}) EXPECT_EQ(shows(*c->world), shows(sim));
  ScreenLayout own{"Ours", {{.id = "w", .title = "Hello"}}};
  EXPECT_EQ(ask(b, Design{b.world->part(screen.part), own}).outcome, Outcome::Done);
  run(60);
  EXPECT_EQ(shows(sim).title, "Ours");
  EXPECT_EQ(shows(*a.world), shows(sim));
  EXPECT_EQ(ask(b, Press{b.world->part(screen.part), 100, 280}).outcome, Outcome::NoPower);
  EXPECT_EQ(ask(b, Unbuild{screen.part}).outcome, Outcome::Done);
  // A pipe that a guest lays by what they see of it.
  const Result pump = ask(b, Build{.construct = gate.part.construct, .kind = "pipe.pump", .cell = {20, 0, -8}});
  ASSERT_EQ(pump.outcome, Outcome::Done);
  run(60);
  const Grid grid = std::get<PiecesSpec>(*sim.thing([&] {
    for (const EntityId id : sim.everything())
      if (const auto thing = sim.thing(id))
        if (const auto* p = std::get_if<PiecesSpec>(&*thing); p && p->construct == gate.part.construct) return id;
    return EntityId{};
  }())).grid;
  const auto from = pipeEnd(*b.world, grid.out({5.125f, 0.125f, -1.25f})), to = pipeEnd(*b.world, grid.out({3.125f, 0.125f, -0.625f}));
  ASSERT_TRUE(from && from->way && to);
  const auto pipe = layPipe(*b.world, *from, *to);
  ASSERT_TRUE(pipe);
  const Result laid = ask(b, *pipe);
  EXPECT_EQ(laid.outcome, Outcome::Done);
  run(60);
  EXPECT_EQ(pieces(sim).size(), 43 + pipe->put.size());
  for (Client* c : {&a, &b}) EXPECT_EQ(pieces(*c->world), pieces(sim));
  EXPECT_EQ(ask(b, Assemble{gate.part.construct, {}, [&] {
    std::vector<uint32_t> all{pump.part.part};
    for (uint32_t i = 0; i < pipe->put.size(); ++i) all.push_back(laid.part.part + i);
    return all;
  }(), {{0, "prop.gauge", {20, 0, -8}, 0, 0}}}).outcome, Outcome::Done);

  // Taken away it is gone for all of them, and for who comes now.
  EXPECT_EQ(ask(b, Unbuild{beside.part}).outcome, Outcome::Done);
  Client& late = come(kRough, 9);
  ASSERT_TRUE(all());
  run(60);
  for (Client* c : {&a, &b, &late}) EXPECT_EQ(pieces(*c->world), pieces(sim)), agree(*c->world);
  EXPECT_EQ(pieces(sim).size(), 42u);
}

/// More than a packet holds, and everything else goes on beside it.
/// Ore is told of when it is found, and not before; who comes later knows it too.
TEST_F(Net, GuestsAreToldOfOreThatWasFound) {
  std::string error;
  ASSERT_TRUE(sim.setGround({.recipe = kExamples / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  Vein hidden;
  for (uint32_t seed = 1; seed < 60 && hidden.halfLength == 0; ++seed) {
    sim.setGeology(seed);
    for (const OreSpot& s : sim.lodes({0, 0, 0}))
      if (s.vein.middle.y + s.vein.halfHeight < 0 && length(DVec3{s.vein.middle.x, 0, s.vein.middle.z}) < 400) hidden = s.vein;
  }
  ASSERT_GT(hidden.halfLength, 0);
  open();
  Client& a = come();
  ASSERT_TRUE(all()) << a.world->failure();
  run(120);
  const auto knows = [&](const Shown& w) { return std::ranges::count(w.veins(), hidden); };
  EXPECT_EQ(knows(*a.world), 0);
  sim.dig(hidden.middle, 3);
  run(120);
  EXPECT_EQ(knows(sim), 1);
  EXPECT_EQ(knows(*a.world), 1);
  Client& b = come({}, 2);
  ASSERT_TRUE(all()) << b.world->failure();
  run(30);
  EXPECT_EQ(b.world->veins(), sim.veins());
}

/// Guests see what burns, and so does who comes while it does. And the line of
/// a thumper, which is more than a packet holds.
TEST_F(Net, GuestsSeeAFireAndASeismicLine) {
  std::ifstream in(FORGE_PARTS);
  std::string parts(std::istreambuf_iterator<char>(in), {}), error;
  for (const char* id : {"drill.oil", "seismic.thumper"}) {
    const size_t power = parts.find("\"power\"", parts.find("\"id\": \"" + std::string(id) + "\""));
    parts.erase(power, parts.find('\n', power) - power);
  }
  const auto folder = std::filesystem::temp_directory_path() / ("forge-fires-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);
  std::ofstream(folder / "parts.json") << parts;
  ASSERT_TRUE(sim.setParts(folder / "parts.json", error)) << error;
  const auto guest = [&](uint32_t seed) -> Client& { return *clients.emplace_back(std::make_unique<Client>(*host, kRough, seed, Bytes{}, folder)); };
  ASSERT_TRUE(sim.setGround({.recipe = kExamples / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  OilSpot oil;
  for (uint32_t seed = 1; seed < 60 && oil.deep == 0; ++seed) {
    sim.setGeology(seed);
    for (const OilSpot& s : sim.prospect({0, 0, 0}))
      if (s.deep > 0 && length(s.at) < 1000) oil = s;
  }
  ASSERT_GT(oil.deep, 0);
  const auto over = [&](const char* kind, DVec3 at) { return sim.build({.construct = 0, .pose = {at - DVec3((sim.parts()->find(kind)->origin() + Vec3{0.5f, 0.5f, 0.5f}) * 0.25f), {}}, .kind = kind, .cell = {0, 0, 0}}).part; };
  const PartRef rig = over("drill.oil", oil.at), line = over("seismic.thumper", oil.at + DVec3{40, 0, 0});
  over("drill.mud", oil.at + DVec3{0, 0, -10});
  ASSERT_EQ(sim.set({sim.part(rig), 0.0f}), Outcome::Done);
  for (int i = 0; i < int((oil.deep / 0.5) * kTickRate); ++i) sim.step();
  ASSERT_TRUE(sim.heard(sim.part(line)));
  EXPECT_TRUE(sim.fires().empty());
  open();
  Client& a = guest(3);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  for (int i = 0; i < 60 && sim.fires().empty(); ++i) run(120);
  ASSERT_FALSE(sim.fires().empty());
  run(120);
  const auto seen = [&](const Shown& w) { return w.fires().size(); };
  EXPECT_GE(seen(*a.world), 1u);
  Client& late = guest(5);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  run(30);
  EXPECT_EQ(late.world->fires().size(), sim.fires().size());

  // As it is sent.
  Reading r{.value = 16, .section = sim.heard(sim.part(line))};
  net::LongReadings is{{1, 1}, 5, {r}}, back;
  const Bytes sent = net::written(is);
  EXPECT_GT(sent.size(), net::kFreshBytes);
  net::Reader reader(sent);
  net::io(reader, back);
  EXPECT_TRUE(reader.good);
  ASSERT_EQ(back.readings.size(), 1u);
  EXPECT_EQ(back.readings[0], r);
  std::filesystem::remove_all(folder);
}

/// The hills between are only known to the server, and so it says what a guest's
/// receiver has. Nobody else hears of that.
TEST_F(Net, AGuestsReceiverHasItsOwnStations) {
  std::string error;
  ASSERT_TRUE(sim.setParts(FORGE_PARTS, error)) << error;
  ASSERT_TRUE(sim.setGround({.recipe = kExamples / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  ASSERT_TRUE(sim.startWater(nullptr, {}, error)) << error;
  // A small dam, for there is nothing to hear without power.
  const auto wall = [&](DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim.addSolidBox((hi - lo) * 0.5, {(lo + hi) * 0.5, {}})); };
  wall({-7, -1, -7}, {-6, 5, 7}), wall({6, -1, -7}, {7, 5, 7}), wall({-6, -1, -7}, {6, 5, -6});
  wall({-6, -1, 6}, {-1.5, 5, 7}), wall({1.5, -1, 6}, {6, 5, 7}), wall({-1.5, 2, 6}, {1.5, 5, 7});
  const auto turbine = sim.build({.construct = 0, .pose = {{-1.5, 0, 6}, {}}, .kind = "power.turbine", .cell = {0, -4, 0}});
  const auto mast = sim.build({.construct = 0, .pose = {{20, 0, 20}, {}}, .kind = "nav.vor", .cell = {0, 0, 0}});
  ASSERT_EQ(mast.outcome, Outcome::Done);
  ASSERT_EQ(sim.tie({sim.part(turbine.part), sim.part(mast.part)}), Outcome::Done);
  for (int i = 0; i < 60; ++i) {
    sim.pour({0, 1.2, 0}, 1.4);
    for (int k = 0; k < 6; ++k) sim.step();
  }
  open();
  const auto guest = [&](uint32_t seed) -> Client& { return *clients.emplace_back(std::make_unique<Client>(*host, kRough, seed, Bytes{}, std::filesystem::path(FORGE_PARTS).parent_path())); };
  Client &a = guest(3), &b = guest(5);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  run(60);
  EXPECT_TRUE(a.world->stations(a.me()).empty());
  a.world->ask(TakeOut{InHand::Receiver});
  run(120);
  const auto has = a.world->stations(a.me());
  ASSERT_EQ(has.size(), 1u);
  const auto there = sim.stations(a.me());
  ASSERT_EQ(there.size(), 1u);
  EXPECT_EQ(has[0].part, there[0].part);
  EXPECT_NEAR(has[0].bearing, there[0].bearing, 1);
  EXPECT_NEAR(has[0].signal, there[0].signal, 0.02);
  EXPECT_EQ(has[0].call.size(), 3u);
  EXPECT_TRUE(b.world->stations(b.me()).empty());
  EXPECT_TRUE(b.world->stations(a.me()).empty());
  // That it is out can be seen by all, though not what it says.
  EXPECT_EQ(b.world->player(a.me())->carries, InHand::Receiver);
  EXPECT_EQ(b.world->player(b.me())->carries, InHand::None);
  a.world->ask(TakeOut{});
  run(120);
  EXPECT_TRUE(a.world->stations(a.me()).empty());
  EXPECT_EQ(b.world->player(a.me())->carries, InHand::None);
}

/// All see one map, whoever draws on it, and who comes later sees it whole.
TEST_F(Net, EverybodyAtABoardSeesOneMap) {
  std::string error;
  ASSERT_TRUE(sim.setParts(FORGE_PARTS, error)) << error;
  ASSERT_TRUE(sim.setGround({.recipe = kExamples / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  const auto made = sim.build({.construct = 0, .pose = {{0, 2, 0}, {}}, .kind = "prop.map_board", .cell = {0, 0, 0}});
  ASSERT_EQ(made.outcome, Outcome::Done);
  open();
  const auto guest = [&](uint32_t seed) -> Client& { return *clients.emplace_back(std::make_unique<Client>(*host, kRough, seed, Bytes{}, std::filesystem::path(FORGE_PARTS).parent_path())); };
  Client &a = guest(3), &b = guest(5);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  run(60);
  const EntityId board = sim.part(made.part);
  const auto seen = [&](Client& c) { const MapSheet* s = sheetOf(*c.world, board); return s ? *s : MapSheet{}; };
  ASSERT_EQ(seen(a).pins.size(), 1u);
  const auto draw = [&](Client& c, MapEdit edit) {
    const size_t had = c.answers.size();
    c.world->ask(Draw{board, std::move(edit)});
    EXPECT_TRUE(until([&] { return c.answers.size() > had; }, 120));
    run(30);
    return c.answers.empty() ? Outcome::NoSuchPlayer : c.answers.back().outcome;
  };
  EXPECT_EQ(draw(a, MapPin{.at = {-900, 400}, .is = MapPin::Is::Vor, .label = "VAR"}), Outcome::Done);
  EXPECT_EQ(draw(b, MapRay{.at = {-900, 400}, .bearing = 71}), Outcome::Done);
  EXPECT_EQ(draw(b, MapStroke{.color = 2, .points = {{0, 0}, {50, -70}}}), Outcome::Done);
  EXPECT_EQ(draw(a, MapErase{1}), Outcome::Done);
  EXPECT_NE(draw(a, MapPin{.at = {90000, 0}}), Outcome::Done);
  const MapSheet& is = *sim.sheet(0, 1);
  EXPECT_EQ(is.pins.size() + is.rays.size() + is.strokes.size(), 3u);
  EXPECT_EQ(seen(a), is);
  EXPECT_EQ(seen(b), is);
  Client& late = guest(7);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  run(60);
  EXPECT_EQ(seen(late), is);
}

TEST_F(Net, AGuestSeesDeepCores) {
  // A drill that runs by itself.
  std::ifstream in(FORGE_PARTS);
  std::string parts(std::istreambuf_iterator<char>(in), {}), error;
  const size_t drills = parts.find("\"power\"", parts.find("\"id\": \"drill.core\""));
  parts.erase(drills, parts.find('\n', drills) - drills);
  const auto folder = std::filesystem::temp_directory_path() / ("forge-drills-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);
  std::ofstream(folder / "parts.json") << parts;
  ASSERT_TRUE(sim.setParts(folder / "parts.json", error)) << error;
  // Guests have the same.
  const auto guest = [&](uint32_t seed) -> Client& { return *clients.emplace_back(std::make_unique<Client>(*host, kRough, seed, Bytes{}, folder)); };
  // A small dam, for a screen without power shows nothing.
  ASSERT_TRUE(sim.setGround({.recipe = kExamples / "ForgeWater/Flat.procedural", .planet = {}}, error)) << error;
  ASSERT_TRUE(sim.startWater(nullptr, {}, error)) << error;
  const auto wall = [&](DVec3 lo, DVec3 hi) { EXPECT_TRUE(sim.addSolidBox((hi - lo) * 0.5, {(lo + hi) * 0.5, {}})); };
  wall({-7, -1, -7}, {-6, 5, 7}), wall({6, -1, -7}, {7, 5, 7}), wall({-6, -1, -7}, {6, 5, -6});
  wall({-6, -1, 6}, {-1.5, 5, 7}), wall({1.5, -1, 6}, {6, 5, 7}), wall({-1.5, 2, 6}, {1.5, 5, 7});
  const auto turbine = sim.build({.construct = 0, .pose = {{-1.5, 0, 6}, {}}, .kind = "power.turbine", .cell = {0, -4, 0}});
  ASSERT_EQ(turbine.outcome, Outcome::Done);
  const auto drill = sim.build({.construct = turbine.part.construct, .kind = "drill.core", .cell = {10, 0, 14}}), screen = sim.build({.construct = turbine.part.construct, .kind = "logic.hmi", .cell = {40, 0, 14}});
  ASSERT_EQ(sim.tie({sim.part(turbine.part), sim.part(screen.part)}), Outcome::Done);
  for (int i = 0; i < 60; ++i) {
    sim.pour({0, 1.2, 0}, 1.4);
    for (int k = 0; k < 6; ++k) sim.step();
  }
  const auto gate = sim.build({.construct = drill.part.construct, .kind = "struct.gate.sluice", .cell = {50, 0, 30}});
  ASSERT_EQ(screen.outcome, Outcome::Done);
  ASSERT_EQ(gate.outcome, Outcome::Done);
  ScreenLayout many{"Cores", {}};
  for (size_t i = 0; i < ScreenLayout::kMost; ++i)
    many.widgets.push_back({.id = "c" + std::to_string(i), .is = ScreenLayout::Widget::Is::Core, .w = 10, .h = 10, .reads = ScreenLayout::Widget::Reads::Core, .shows = drill.part});
  ASSERT_EQ(drill.outcome, Outcome::Done);
  ASSERT_EQ(sim.design({sim.part(screen.part), many}), Outcome::Done);
  open();
  Client& a = guest(3);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  run(1800);
  const auto reads = [&](const Shown& w) { return w.screen(w.part(screen.part)).value_or(ScreenState{}).readings; };
  EXPECT_GT(net::written(reads(sim)).size(), net::kFreshBytes);
  ASSERT_EQ(reads(*a.world).size(), many.widgets.size());
  EXPECT_GE(reads(*a.world)[0].beds.size(), 2u);
  EXPECT_NEAR(reads(*a.world)[0].value, reads(sim)[0].value, 1);
  // The gate is told of at once.
  ASSERT_EQ(sim.set({sim.part(gate.part), 0.0f}), Outcome::Done);
  run(30);
  EXPECT_EQ(a.world->machine(a.world->part(gate.part))->set, 0);
  // Who comes later sees it all.
  Client& late = guest(5);
  ASSERT_TRUE(all()) << clients.back()->world->failure();
  run(120);
  EXPECT_GE(reads(*late.world).at(0).beds.size(), 2u);
  std::filesystem::remove_all(folder);
}

/// A guest writes a program for a controller, and reads how it does.
TEST_F(Net, AGuestWritesAProgram) {
  std::string error;
  ASSERT_TRUE(sim.setParts(FORGE_PARTS, error)) << error;
  floor();
  const auto plc = sim.build({.construct = 0, .pose = {{0, 0, 1}, {}}, .kind = "logic.plc"}), far = sim.build({.construct = 0, .pose = {{0, 0, 40}, {}}, .kind = "logic.plc"});
  open();
  Client& a = come(kRough, 3);
  ASSERT_TRUE(all());
  run(60);
  const EntityId id = a.world->part(plc.part);
  ASSERT_TRUE(id);
  EXPECT_FALSE(a.world->program(id));
  // Long, so that it comes in many packets.
  const std::string text = "PROGRAM Main\n x := 1;\nEND_PROGRAM\n" + std::string(20000, ' ');
  a.world->ask(Program{id, true, text, "Mine"}), a.world->ask(Program{a.world->part(far.part), true, text, {}});
  ASSERT_TRUE(until([&] { return a.answers.size() == 2; }));
  EXPECT_EQ(a.answers[0].outcome, Outcome::Done);
  EXPECT_EQ(a.answers[1].outcome, Outcome::TooFar);
  for (int i = 0; i < 1000 && !(a.world->program(id) && a.world->program(id)->is == ProgramState::Is::Broken); ++i) {
    if (i % 20 == 0) a.world->look(id);
    tick(), std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_TRUE(a.world->program(id));
  EXPECT_EQ(a.world->program(id), sim.program(id));
  EXPECT_EQ(a.world->program(id)->source, text);
  EXPECT_NE(a.world->program(id)->why, "");
  EXPECT_EQ(a.world->program(id)->name, "Mine");
}

/// With another list of parts they would see other walls.
TEST_F(Net, AnotherListOfPartsIsNoGood) {
  std::string error;
  const auto folder = std::filesystem::temp_directory_path() / ("forge-parts-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);
  std::filesystem::copy_file(FORGE_PARTS, folder / "parts.json", std::filesystem::copy_options::overwrite_existing);
  std::ofstream(folder / "parts.json", std::ios::app) << " ";
  ASSERT_TRUE(sim.setParts(folder / "parts.json", error)) << error;
  open();
  Client& c = come();
  EXPECT_TRUE(until([&] { return c.world->stage() == Remote::Stage::Over; }, 300));
  EXPECT_NE(c.world->failure().find("parts.json"), std::string::npos) << c.world->failure();
  std::filesystem::remove_all(folder);
}

TEST_F(Net, OnlyMovingCratesNeedInterpolation) {
  floor();
  const EntityId thing = crate({0, 0.31, 1});
  open();
  Client& c = come();
  ASSERT_TRUE(all());
  run(180);
  ASSERT_TRUE(c.world->loose(thing)->asleep);
  EXPECT_EQ(c.world->report().looseVisited, 0u);

  c.world->ask(Lift{thing});
  run(45);
  ASSERT_EQ(c.world->player(c.me())->holding, thing);
  EXPECT_EQ(c.world->report().looseVisited, 1u);
  c.world->ask(LetGo{true});
  run(30);
  EXPECT_EQ(c.world->report().looseVisited, 1u);
  ASSERT_TRUE(until([&] { return sim.loose(thing)->asleep; }));
  run(60);
  EXPECT_EQ(c.world->loose(thing), c.world->heard(thing));
  EXPECT_TRUE(c.world->loose(thing)->asleep);
  EXPECT_EQ(c.world->report().looseVisited, 0u);

  const EntityId falling = crate({0, 5, 2});
  run(12);
  ASSERT_EQ(c.world->report().looseVisited, 1u);
  ASSERT_TRUE(sim.remove(falling));
  run(6);
  EXPECT_FALSE(c.world->loose(falling));
  EXPECT_EQ(c.world->report().looseVisited, 0u);
}

/// How a thing is comes ahead of that it is there, and it never changes again.
TEST_F(Net, WhatIsNotKnownYetIsNotLost) {
  floor();
  open();
  Client& c = come({.delay = 0.03, .jitter = 0.01, .lost = 0, .sureRate = 20 << 10}, 2);
  ASSERT_TRUE(all());
  // Something large holds up the sure way for two seconds.
  std::vector<PackedVec3> corners;
  std::vector<uint32_t> indices;
  for (uint32_t i = 0; i < 2000; ++i) {
    const float x = float(i % 50), z = 60 + float(i / 50);
    for (const PackedVec3 v : {PackedVec3{x, 0, z}, PackedVec3{x, 0, z + 1}, PackedVec3{x + 1, 0, z}}) {
      indices.push_back(uint32_t(corners.size()));
      corners.push_back(v);
    }
  }
  ASSERT_TRUE(sim.addSolid(corners, indices));
  const EntityId thing = crate({0, 0.6, 5});
  ASSERT_TRUE(until([&] { return sim.loose(thing)->asleep; }, 100));
  EXPECT_FALSE(c.world->thing(thing)) << "or this shows nothing";
  ASSERT_TRUE(until([&] { return c.world->thing(thing).has_value(); }));
  run(60);
  agree(*c.world);
}

/// What it is made of, and what shines.
TEST_F(Net, ThingsLookTheSame) {
  floor();
  const auto put = [&](Item::Is is, DVec3 at, float density) {
    return sim.arrange({.is = is, .pose = {at, {}}, .sides = {1, 2, 1}, .density = density, .name = "x",
                        .surface = {.color = {0.1f, 0.2f, 0.3f}, .opacity = 0.5f, .emissive = 0.25f, .metallic = 1, .roughness = 0.125f, .checker = 3, .bends = 1.5f, .thickness = 2},
                        .light = {Light::Kind::Sun, {0.5f, 0.25f, 1}, 3, 0, 0.5f, 10, 30}});
  };
  const EntityId ball = put(Item::Is::Ball, {3, 1, 3}, 300), sheet = put(Item::Is::Sheet, {-3, 1, 3}, 0), far = put(Item::Is::Light, {50000, 1, 0}, 0);
  ASSERT_TRUE(ball && sheet && far);
  Item lamp{.is = Item::Is::Model, .pose = {{0, 1, -9}, {}}, .sides = {1, 1, 1}, .density = 0, .name = "lamp", .surface = {.color = {0, 1, 0}},
            .model = (kExamples / "ForgeDemo/Assets/lamp.glb").string()};
  const EntityId model = sim.arrange(lamp);
  const Lens lens{30, 0.5f, 90, 320, 200, true};
  const EntityId camera = sim.arrange({.is = Item::Is::Camera, .pose = {{1, 3, -9}, {}}, .density = 0, .name = "eye", .lens = lens});
  ASSERT_TRUE(model);
  Item lava{.is = Item::Is::Wax, .pose = {{3, 1, -9}, {}}, .sides = {2, 1, 2}, .density = 0, .name = "lava", .surface = {.color = {0, 0, 1}, .emissive = 0.5f}};
  lava.wax.drive.heater = 1.25f, lava.wax.cells = {32, 64, 32}, lava.wax.clips = R"([{"name": "a", "keys": []}])";
  const EntityId wax = sim.arrange(lava);
  ASSERT_TRUE(wax);
  open();
  Client& c = come();
  ASSERT_TRUE(all());
  ASSERT_TRUE(c.world->thing(wax));
  EXPECT_EQ(std::get<WaxSpec>(*c.world->thing(wax)).wax, lava.wax);
  EXPECT_EQ(std::get<WaxSpec>(*c.world->thing(wax)).surface, lava.surface);
  EXPECT_EQ(std::get<WaxSpec>(*c.world->thing(wax)).sides, lava.sides);
  ASSERT_TRUE(c.world->guise(model));
  EXPECT_EQ(c.world->guise(model)->surface, lamp.surface);
  ASSERT_TRUE(c.world->thing(camera));
  EXPECT_EQ(std::get<CameraSpec>(*c.world->thing(camera)).lens, lens);
  EXPECT_EQ(c.world->guise(model)->model, "") << "where the server has it is nobody's business";
  // Who has the same file by that name draws it as it is; one by the same name
  // that is another file is no use.
  const auto folder = files().path / "project";
  std::filesystem::create_directories(folder / "Assets");
  std::filesystem::copy_file(lamp.model, folder / "Assets/lamp.glb");
  Client same(*host, {}, 7, {}, folder);
  const auto other = files().path / "other";
  std::filesystem::create_directories(other);
  std::string bytes(std::filesystem::file_size(lamp.model), 'x');
  std::ofstream(other / "lamp.glb", std::ios::binary) << bytes;
  Client wrong(*host, {}, 8, {}, other);
  for (int i = 0; i < 300 && !(same.world->guise(model) && wrong.world->guise(model)); ++i) run(1), same.step(), wrong.step();
  ASSERT_TRUE(same.world->guise(model) && wrong.world->guise(model));
  EXPECT_EQ(same.world->guise(model)->model, (folder / "Assets/lamp.glb").string());
  EXPECT_EQ(same.world->guise(model)->mesh, sim.guise(model)->mesh);
  EXPECT_EQ(wrong.world->guise(model)->model, "");
  EXPECT_EQ(std::get<MeshSpec>(*c.world->thing(model)).indices, std::get<MeshSpec>(*sim.thing(model)).indices);
  const EntityId late = put(Item::Is::Crate, {0, 1, 4}, 0);
  run(60);
  for (const EntityId id : {ball, sheet, late}) {
    ASSERT_TRUE(c.world->guise(id));
    EXPECT_EQ(c.world->guise(id), sim.guise(id));
  }
  const auto light = c.world->thing(far);
  ASSERT_TRUE(light && std::holds_alternative<LightSpec>(*light)) << "the sun shines from however far";
  EXPECT_EQ(std::get<LightSpec>(*light).light, sim.item(far)->light);
  EXPECT_EQ(std::get<LightSpec>(*light).pose, sim.item(far)->pose);
}

/// The ground is dug before and after somebody came, and while they did.
TEST_F(Net, TheGroundIsTheSame) {
  std::string error;
  ASSERT_TRUE(sim.setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  sim.step();
  sim.dig({5, 0, 0}, 2);
  sim.step();
  open();
  Client& c = come(kRough, 9);
  run(8);
  sim.dig({-5, 0, 0}, 2);  // while it is on its way
  ASSERT_TRUE(all()) << c.world->failure();
  sim.fill({5, -1, 0}, 1);
  sim.dig({0, 0, 4}, 2.5f);
  sim.sculpt({.at = {10, 0, 0}, .radius = 1, .add = true, .shape = Cut::Shape::Box, .material = 3, .turn = normalized(Quat{0, 0.4f, 0, 1})});
  run(60);
  EXPECT_GE(c.cuts.size(), 3u);
  EXPECT_NEAR(c.world->groundAlong({11.15, 20, 0}, {0, -1, 0})->y, 1, 0.1) << "a corner of it";
  for (const double x : {-5.0, 0.0, 5.0, 10.0, 11.15})
    for (const double z : {0.0, 1.0, 4.0}) {
      const auto here = sim.groundAlong({x, 20, z}, {0, -1, 0}), there = c.world->groundAlong({x, 20, z}, {0, -1, 0});
      ASSERT_TRUE(here && there);
      EXPECT_LT(length(*here - *there), 1e-4) << x << " " << z;
    }
  // Down into it, and the guess knows the way.
  const uint32_t before = c.world->report().corrections;
  c.input.keys = kForward;
  run(130);
  c.input.keys = 0;
  run(90);
  EXPECT_LT(sim.player(c.me())->at.y, -1);
  EXPECT_LT(c.world->report().corrections - before, 6u);
  agree(*c.world);
}

/// A pond, a splash that runs out and dries up, and what is said of the last
/// of it is lost: nobody may go on seeing water that is gone.
TEST_F(Net, TheWaterIsTheSame) {
  std::string error;
  ASSERT_TRUE(sim.setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  WaterSettings water;
  water.filmSeconds = 1;
  ASSERT_TRUE(sim.startWater(nullptr, water, error)) << error;
  sim.dig({12, 0, 4}, 3);
  sim.step();
  open();
  Client& c = come(kRough, 21);
  ASSERT_TRUE(all()) << c.world->failure();
  sim.pour({12, 0, 4}, 2.5f);
  sim.pour({-6, 1, 0}, 1);
  run(45);
  EXPECT_GT(c.world->water().stored, 5) << "it is seen as it runs";
  run(450);
  look();
  const double there = sim.water().stored;
  EXPECT_GT(there, 10);
  EXPECT_NEAR(c.world->water().stored, there, 0.03 * there);
  EXPECT_LT(c.world->water().stored, there + 0.15) << "nor what dried up";
  const WaterLook seen = c.world->waterLook();
  ASSERT_TRUE(seen.flood && *seen.flood);
  EXPECT_GT((*seen.flood)->indices.size(), 100u);

  // Whoever comes now sees the pond at once.
  Client& late = come(kRough, 22);
  ASSERT_TRUE(all());
  look();
  EXPECT_NEAR(late.world->water().stored, there, 0.03 * there);

  // A little on the dry ground is gone soon; nothing of that gets through.
  sim.pour({-6, 0.3, 0}, 0.8f);
  run(24);
  ASSERT_GT(sim.water().stored, there + 0.3);
  EXPECT_GT(c.world->water().stored, there + 0.2);
  c.wire.loses() = [](int from, const Bytes&) { return from == 0; };
  ASSERT_TRUE(until([&] { return sim.water().stored < there + 0.05; }, 500));
  run(30);
  const double after = sim.water().stored;
  EXPECT_LT(after, there + 0.1);
  EXPECT_GT(c.world->water().stored, after + 0.1) << "it does not know";
  c.wire.loses() = nullptr;
  look();
  EXPECT_NEAR(c.world->water().stored, after, 0.03 * after);
  EXPECT_LT(c.world->water().stored, after + 0.15);
}

/// Out of reach it is forgotten, and there again when one comes back.
TEST_F(Net, WaterThatIsFarOff) {
  std::string error;
  ASSERT_TRUE(sim.setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  // A film too thin to be seen is not sent: here it dries up.
  WaterSettings water;
  water.filmSeconds = 1;
  ASSERT_TRUE(sim.startWater(nullptr, water, error)) << error;
  sim.dig({20, 0, 0}, 3);
  sim.step();
  Host::Options near;
  near.waterReach = 55;  // and they stop a little off where they were
  open(near);
  Client& c = come({}, 23);
  ASSERT_TRUE(all());
  sim.pour({20, 0, 0}, 2.5f);
  run(300);
  look();
  const double there = sim.water().stored;
  EXPECT_NEAR(c.world->water().stored, there, 0.03 * there);
  c.input.keys = kForward | kBoost, c.input.heading = {-1, 0, 0};
  run(60 * 14);
  look();
  EXPECT_LT(c.world->water().stored, 0.01);
  // Back by a metre at a time: at rest the water is not copied for each, and
  // what comes near has to be told of all the same.
  c.input.heading = {1, 0, 0};
  EXPECT_LT(sim.player(c.me())->at.x, -40);
  for (double x = -29; x < -22; x += 1) {
    c.input.keys = kForward;
    ASSERT_TRUE(until([&] { return sim.player(c.me())->at.x > x; }, 3000));
    c.input.keys = 0;
    run(36);
    EXPECT_GT(c.world->water().stored, 5) << x << ": the pond's middle is less than 55 m off";
  }
  c.input.keys = kForward;
  run(60 * 12);
  c.input.keys = 0;
  look();
  EXPECT_NEAR(c.world->water().stored, sim.water().stored, 0.03 * there);
}

/// A tile dries between the update and removal radii. On return its last
/// change still matters even though the water has stopped moving.
TEST_F(Net, WaterDriesJustOutOfReach) {
  std::string error;
  ASSERT_TRUE(sim.setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  WaterSettings water;
  water.filmSeconds = 1;
  ASSERT_TRUE(sim.startWater(nullptr, water, error)) << error;
  sim.step();
  Host::Options near;
  near.waterReach = 35;
  near.spawn = {-9, 1, 8};
  open(near);
  Client& c = come();
  ASSERT_TRUE(all());
  sim.pour({24, 0.3, 8}, 0.8f);
  run(21);
  ASSERT_GT(c.world->water().stored, 1);

  c.input.keys = kForward, c.input.heading = {-1, 0, 0};
  ASSERT_TRUE(until([&] { return sim.player(c.me())->at.x < -13; }));
  c.input.keys = 0;
  run(660);
  ASSERT_GT(sim.player(c.me())->at.x, -18) << "the tile is still within 42 m";
  ASSERT_LT(sim.water().stored, 0.05);
  ASSERT_GT(c.world->water().stored, 0.1);

  // Lose the first dry update on the way back. The host must retry even
  // though nothing else will change in that tile.
  c.wire.loses() = [](int from, const Bytes&) { return from == 0; };
  c.input.keys = kForward, c.input.heading = {1, 0, 0};
  ASSERT_TRUE(until([&] { return sim.player(c.me())->at.x >= 0; }));
  c.input.keys = 0;
  run(30);
  ASSERT_GT(c.world->water().stored, 0.1);
  c.wire.loses() = nullptr;
  look();
  EXPECT_LT(c.world->water().stored, 0.05);
}

/// A lake that runs out into a cave stands as high for everybody, also for who
/// comes later, and to the last bit.
TEST_F(Net, TheLakesSinkForAll) {
  std::string error;
  ASSERT_TRUE(sim.setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
  WaterSettings water;
  water.sea = 0;
  ASSERT_TRUE(sim.startWater(nullptr, water, error)) << error;
  sim.dig(LakePlanet::at(74), 8);
  for (int i = 0; i < 30; ++i) sim.step();
  Host::Options near;
  near.spawn = LakePlanet::at(100.5, 60);
  open(near);
  Client& c = come(kRough, 31);
  ASSERT_TRUE(all()) << c.world->failure();
  const auto same = [&](Remote& r) {
    uint32_t count = 0;
    const float* here = lf_cms_water_levels(r.waterLook().lakes, &count);
    std::vector<float> there(count);
    return count && unpackLevels(sim.sharedLevels(), there, true) && std::memcmp(here, there.data(), count * sizeof(float)) == 0;
  };
  const auto level = [&](Remote& r) {
    const DVec3 p = LakePlanet::at(91, 10);
    const float at[3] = {float(p.x), float(p.y), float(p.z)};
    LFCmsWaterAt found{};
    return lf_cms_water_at(r.waterLook().lakes, at, &found) ? found.surface : -1000;
  };
  EXPECT_TRUE(same(*c.world));
  const float before = level(*c.world);
  EXPECT_NEAR(before, 100, 0.2);
  const uint64_t sent = host->guests()[0].sent;
  EXPECT_LT(sent, 100000u) << "to say how they all stand";

  // Dug while they are there: the beds change with it.
  for (double h = 81; h <= 91; h += 1.5) sim.dig(LakePlanet::at(h), 1.6f);
  run(1200);
  Client& late = come(kRough, 32);
  ASSERT_TRUE(all()) << late.world->failure();
  run(60);
  EXPECT_LT(level(*c.world), before - 0.1) << "it sank";
  EXPECT_TRUE(same(*c.world));
  EXPECT_TRUE(same(*late.world));
  EXPECT_EQ(level(*c.world), level(*late.world));
}

/// One of them is on the moon: each walks on their own world, sees what is
/// there, and is told of what happens on the other.
TEST_F(Net, OnTwoWorlds) {
  std::string error;
  ASSERT_TRUE(sim.setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
  const WorldId moon = sim.addWorld({.gravity = 1.62f, .name = "Moon", .node = 5, .airless = true}).value();
  ASSERT_TRUE(sim.setGround({{}, {}, 640, 8, 10}, error, moon)) << error;
  ASSERT_TRUE(sim.setSky(Sky::round(1000, 9.81), error)) << error;
  const auto on = [&](WorldId w, double up) {
    const DVec3 at{sim.settings(w).planetRadius + 40, 0.4, 0.3};
    return at + normalized(at) * (*sim.ground(at, w) + up);
  };
  const EntityId here = sim.addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, on(0, 3) + DVec3{0, 0, 2}));
  const EntityId there = sim.addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, on(moon, 3) + DVec3{0, 0, 2}), moon);
  const EntityId wall = sim.addSolidBox({1, 1, 1}, {on(moon, 0) + DVec3{0, 8, 0}, {}}, moon);
  sim.step();
  sim.dig(on(moon, 0) + DVec3{0, 0, 30}, 4, moon);
  for (int i = 0; i < 6; ++i) sim.step();

  Host::Options options;
  options.spawn = on(0, 0.3);
  open(options);
  const Bytes mine(32, 7);
  Client& home = come(kRough, 91);
  ASSERT_TRUE(all()) << home.world->failure();
  // The other one was on the moon when they left.
  host = std::make_unique<Host>(sim, options, std::vector<Host::Person>{{mine, "x", on(moon, 0.1), {0, 0, 1}, 0, moon}});
  clients.clear();
  Client& a = come(kRough, 92);
  Client& b = come(kRough, 93, mine);
  ASSERT_TRUE(all()) << a.world->failure() << b.world->failure();
  ASSERT_EQ(sim.player(b.me())->on, moon);
  ASSERT_EQ(b.world->worlds(), 2u);
  EXPECT_EQ(b.world->settings(moon).name, "Moon");
  EXPECT_EQ(b.world->settings(moon).body, 2);
  EXPECT_TRUE(b.world->settings(moon).airless);
  a.input.keys = b.input.keys = kForward;
  run(240);
  a.input.keys = b.input.keys = 0;
  for (int i = 0; i < 30 && !sim.loose(there)->asleep; ++i) run(60);
  ASSERT_TRUE(sim.loose(there)->asleep);
  run(60);
  for (Client* c : {&a, &b}) {
    const PlayerState is = *sim.player(c->me()), seen = *c->world->player(c->me());
    EXPECT_EQ(seen.on, is.on);
    EXPECT_LT(length(seen.at - is.at), 0.02);
    EXPECT_GT(length(is.at - on(is.on, 0)), 4) << "they walked";
    EXPECT_LT(c->world->report().worst, 0.5);
    // They know of what is in their own world.
    EXPECT_EQ(c->world->thing(here).has_value(), c == &a);
    EXPECT_EQ(c->world->thing(there).has_value(), c == &b);
    EXPECT_EQ(c->world->thing(wall).has_value(), c == &b);
    // They have both grounds, with the pit in the one it is in.
    const DVec3 pit = on(moon, 0) + DVec3{0, 0, 30}, up = normalized(pit);
    for (const WorldId w : {WorldId(0), moon}) {
      const auto theirs = c->world->groundAlong(pit + up * 20, Vec3(up * -1.0), w), ours = sim.groundAlong(pit + up * 20, Vec3(up * -1.0), w);
      ASSERT_EQ(theirs.has_value(), ours.has_value());
      if (ours) {
        EXPECT_LT(length(*theirs - *ours), 0.02);
      }
    }
  }
  EXPECT_EQ(b.world->on(there), moon);
  EXPECT_EQ(b.world->on(wall), moon);
  EXPECT_LT(length(b.world->loose(there)->pose.at - sim.loose(there)->pose.at), 0.01);
  EXPECT_FALSE(a.world->player(b.me()));
  // What is dug is told to all.
  sim.dig(on(moon, 0) + DVec3{0, 0, -30}, 4, moon);
  run(90);
  EXPECT_EQ(a.cuts.size(), 1u);
  EXPECT_EQ(a.cuts.at(0).on, moon);
  const DVec3 dug = on(moon, 0) + DVec3{0, 0, -30}, over = normalized(dug);
  const auto theirs = a.world->groundAlong(dug + over * 20, Vec3(over * -1.0), moon), ours = sim.groundAlong(dug + over * 20, Vec3(over * -1.0), moon);
  ASSERT_TRUE(theirs && ours);
  EXPECT_LT(length(*theirs - *ours), 0.02) << "dug in the world it was dug in";
  // And they come back to where they were.
  const auto people = host->people();
  ASSERT_EQ(people.size(), 1u);
  EXPECT_EQ(people[0].on, moon);
}

/// Everybody has the same sun over them, also after it was set.
TEST_F(Net, TheSkyIsTheSame) {
  std::string error;
  ASSERT_TRUE(sim.setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
  Sky sky = Sky::round(LakePlanet::kRadius, 9.81);
  sky.speed = 30, sky.time = 1234;
  ASSERT_TRUE(sim.setSky(sky, error)) << error;
  sim.step();
  Host::Options near;
  near.spawn = LakePlanet::at(100.5, 60);
  open(near);
  Client& c = come(kRough, 81);
  ASSERT_TRUE(all()) << c.world->failure();
  run(300);
  ASSERT_TRUE(c.world->sky());
  EXPECT_EQ(c.world->sky()->bodies, sky.bodies);
  // As late as all they see, and no later: some twenty ticks.
  const auto late = [&](Remote& r) { return (sim.skyTime() - r.skyTime()) / (sim.sky()->speed / 60); };
  EXPECT_GT(late(*c.world), 0);
  EXPECT_LT(late(*c.world), 25);
  sky.time = 9999, sky.speed = 0;
  ASSERT_TRUE(sim.setSky(sky, error));
  run(60);
  EXPECT_EQ(c.world->skyTime(), 9999);
  ASSERT_TRUE(sim.setSky({}, error));
  run(60);
  EXPECT_FALSE(c.world->sky());
}

/// So does a river that a pit swallows, and its bed below is dry for all.
TEST_F(Net, TheRiverIsGoneForAll) {
  std::string error;
  const auto gpu = Compute::open("", error);
  if (!gpu) GTEST_SKIP() << "no GPU";
  static const RiverPlanet w;
  ASSERT_GT(length(w.at), 0);
  ASSERT_TRUE(sim.setGround({{}, w.path, 4096, 11}, error)) << error;
  WaterSettings water;
  water.sea = 0;
  ASSERT_TRUE(sim.startWater(gpu, water, error)) << error;
  sim.step();
  Host::Options near;
  near.spawn = w.at + normalized(w.at) * 1.0;
  open(near);
  Client& c = come(kRough, 41);
  ASSERT_TRUE(all()) << c.world->failure();
  const auto changes = [](Remote& r) {
    LFCmsRivers* rivers = r.waterLook().rivers;
    Bytes out(lf_cms_rivers_changes(rivers, nullptr, 0));
    lf_cms_rivers_changes(rivers, out.data(), uint32_t(out.size()));
    return out;
  };
  const auto over = [](Remote& r, DVec3 p, double down = 0.1) {
    const double radius = length(p);
    p = p - normalized(p) * down;
    const float at[3] = {float(p.x), float(p.y), float(p.z)};
    LFCmsWaterAt found{};
    if (!lf_cms_rivers_water_at(r.waterLook().rivers, at, &found)) return 0.0;
    return found.surface - (radius - down - RiverPlanet::kRadius);
  };
  EXPECT_TRUE(changes(*c.world).empty());
  EXPECT_GT(over(*c.world, w.at), 0.05);
  const double before = *sim.waterOver(w.far - normalized(w.far) * 0.3);
  EXPECT_NEAR(over(*c.world, w.far, 0.3), before, 1e-3);
  const uint64_t redrawn = c.world->waterLook().riversAt;

  sim.dig(w.at - normalized(w.at) * 6.0, 15);
  run(90 * kTickRate);
  Client& late = come(kRough, 42);
  ASSERT_TRUE(all()) << late.world->failure();
  sim.fill(w.at + normalized(w.at) * 200.0, 1);  // nothing that matters: it goes on
  run(120);
  uint64_t any = 0;
  const Bytes there = *sim.sharedRivers(any);
  ASSERT_FALSE(there.empty());
  std::printf("[net] a river that is gone takes %zu bytes\n", there.size());
  EXPECT_LT(there.size(), 4000u);
  EXPECT_GT(c.world->waterLook().riversAt, redrawn);
  const double now = sim.waterOver(w.far - normalized(w.far) * 0.3).value_or(0);
  EXPECT_LT(now, before - 0.02) << "less of it comes";
  for (Client* each : {&c, &late}) {
    EXPECT_EQ(over(*each->world, w.at), 0) << "that is the flood's now";
    EXPECT_NEAR(over(*each->world, w.far, 0.3), now, 0.01);
  }
  const Bytes a = changes(*c.world), b = changes(*late.world);
  EXPECT_FALSE(a.empty());
  EXPECT_FALSE(b.empty());

  // Whatever is said of them, nothing falls over.
  std::mt19937 dice(5);
  LFCmsRivers* rivers = late.world->waterLook().rivers;
  int refused = 0;
  for (int i = 0; i < 3000; ++i) {
    Bytes bad = there;
    for (int k = 0; k < 3; ++k) bad[dice() % std::min<size_t>(bad.size(), 40)] = uint8_t(dice());
    if (dice() % 4 == 0) bad.resize(dice() % bad.size());
    refused += lf_cms_rivers_show(rivers, bad.data(), uint32_t(bad.size())) < 0;
    over(*late.world, w.far);
  }
  EXPECT_GT(refused, 1000);
}

TEST(Levels, AreAsTheyWere) {
  std::mt19937 dice(3);
  const float dry = -std::numeric_limits<float>::infinity();
  constexpr int n = 32;
  std::vector<float> before(6 * n * n, dry);
  const auto lake = [&](std::vector<float>& to, float level) {
    const int face = int(dice() % 6), x = int(dice() % n), y = int(dice() % n), r = 1 + int(dice() % 9);
    for (int j = 0; j < n; ++j)
      for (int i = 0; i < n; ++i)
        if ((i - x) * (i - x) + (j - y) * (j - y) < r * r) to[size_t((face * n + j) * n + i)] = level;
  };
  for (int i = 0; i < 12; ++i) lake(before, float(i) * 1.7f);
  auto now = before;
  for (int i = 0; i < 5; ++i) lake(now, i ? float(i) : dry);
  EXPECT_TRUE(packLevels(now, now).empty());
  auto here = before;
  const auto change = packLevels(now, before);
  EXPECT_TRUE(unpackLevels(change, here, false));
  EXPECT_EQ(here, now);
  std::vector<float> all(now.size());
  const auto whole = packLevels(now, {});
  EXPECT_TRUE(unpackLevels(whole, all, true));
  EXPECT_EQ(all, now);
  EXPECT_TRUE(unpackLevels(packLevels(std::vector<float>(now.size(), dry), {}), all, true));
  EXPECT_EQ(all, std::vector<float>(now.size(), dry));
  for (int i = 0; i < 20000; ++i) {
    Bytes bad = dice() % 2 ? whole : change;
    for (int k = 0; k < 2; ++k) bad[dice() % bad.size()] = uint8_t(dice());
    if (dice() % 4 == 0) bad.resize(dice() % bad.size());
    if (unpackLevels(bad, all, dice() % 2))
      for (const float v : all) ASSERT_FALSE(std::isnan(v));
    else std::ranges::fill(all, dry);
  }
}

/// Whoever comes back is where they went from, and somebody else is not.
TEST_F(Net, OneComesBackAsOneself) {
  floor();
  const EntityId thing = crate({0, 0.31, 1});
  open();
  const Bytes mine(32, 7), other(32, 8);
  Client* c = &come({}, 51, mine);
  ASSERT_TRUE(all());
  c->input.keys = kForward, c->input.heading = {1, 0, 0}, c->input.pitch = 0.25f;
  run(150);
  c->input.keys = 0;
  run(60);
  const PlayerState was = *sim.player(c->me());
  const EntityId id = c->me();
  ASSERT_GT(was.at.x, 4);
  clients.clear();
  run(5);
  EXPECT_FALSE(sim.player(id)) << "gone meanwhile";
  EXPECT_EQ(host->guests().size(), 0u);

  c = &come({}, 52, mine);
  Client& stranger = come({}, 53, other);
  Client& nameless = come({}, 54);
  ASSERT_TRUE(all());
  c->input.heading = {1, 0, 0};
  EXPECT_LT(length(sim.player(c->me())->at - was.at), 0.05);
  EXPECT_GT(dot(sim.player(c->me())->heading, was.heading), 0.99f);
  EXPECT_LT(length(sim.player(stranger.me())->at), 0.5);
  EXPECT_LT(length(sim.player(nameless.me())->at), 0.5);

  // The server ends, and another one goes on with who was there.
  const auto file = files().path / "people";
  ASSERT_TRUE(writePeople(file, host->people()));
  EXPECT_EQ(std::filesystem::status(file).permissions() & std::filesystem::perms(077), std::filesystem::perms::none) << "keys are in there";
  clients.clear();
  host.reset();
  std::string error;
  auto people = readPeople(file, error);
  EXPECT_EQ(error, "");
  EXPECT_EQ(people.size(), 2u) << "not the one without a key";
  host = std::make_unique<Host>(sim, Host::Options{}, people);
  c = &come({}, 55, mine);
  ASSERT_TRUE(all());
  EXPECT_LT(length(sim.player(c->me())->at - was.at), 0.05);

  // A wall where they stood: they come in at the door.
  clients.clear();
  run(5);
  ASSERT_TRUE(sim.addSolidBox({1, 2, 1}, {was.at, {}}));
  c = &come({}, 56, mine);
  ASSERT_TRUE(all());
  EXPECT_LT(length(sim.player(c->me())->at), 0.5);
  std::ofstream(file, std::ios::trunc) << "hello";
  EXPECT_TRUE(readPeople(file, error).empty());
  EXPECT_NE(error, "");
  EXPECT_TRUE(sim.loose(thing));
}

/// Neither under ground that was heaped up meanwhile, but in a cave.
TEST_F(Net, WhereOneWasMayBeFull) {
  std::string error;
  ASSERT_TRUE(sim.setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  sim.dig({30, -12, 0}, 4);
  sim.step();
  const Bytes mine(32, 7), deep(32, 9);
  const DVec3 hall{30, -14, 0}, field{12, 0.05, 0};
  Host::Options door;
  door.spawn = {0, 0.2, 0};
  host = std::make_unique<Host>(sim, door, std::vector<Host::Person>{{mine, "a", field, {1, 0, 0}, 0}, {deep, "b", hall, {1, 0, 0}, 0}});
  Client* c = &come({}, 71, mine);
  Client& below = come({}, 72, deep);
  ASSERT_TRUE(all());
  EXPECT_LT(length(sim.player(c->me())->at - field), 0.5);
  EXPECT_LT(length(sim.player(below.me())->at - hall), 2.5) << "a roof is no reason";
  clients.clear();
  run(5);
  sim.fill(field, 5);
  run(5);
  c = &come({}, 73, mine);
  ASSERT_TRUE(all());
  EXPECT_LT(length(sim.player(c->me())->at - door.spawn), 0.5);
}

/// The line went dead and nobody over there knows yet: whoever comes again
/// takes over, with what they hold, and there are not two of them.
TEST_F(Net, OneTakesOverFromOneself) {
  floor();
  const EntityId thing = crate({0, 0.31, 1});
  Host::Options one;
  one.most = 1;
  open(one);
  const Bytes mine(32, 7);
  Client& c = come({}, 61, mine);
  ASSERT_TRUE(all());
  run(30);
  c.world->ask(Lift{thing});
  run(20);
  c.world->ask(Lift{thing});
  run(20);
  const EntityId me = c.me();
  ASSERT_EQ(sim.player(me)->holding, thing);
  c.input.keys = kForward;
  run(5);
  c.wire.loses() = [](int, const Bytes&) { return true; };

  Client& again = come({}, 62, mine);
  ASSERT_TRUE(until([&] { return bool(again.me()); }));
  EXPECT_EQ(again.me(), me);
  run(60);
  EXPECT_EQ(host->guests().size(), 1u);
  EXPECT_EQ(sim.everything().size(), 3u);
  EXPECT_EQ(again.world->player(me)->holding, thing);
  EXPECT_LT(length(sim.player(me)->velocity), 0.01) << "it does not walk on by itself";
  // What they asked for before is not the answer now.
  const uint32_t id = again.world->ask(LetGo{false});
  run(30);
  ASSERT_EQ(again.answers.size(), 1u);
  EXPECT_EQ(again.answers[0].request, id);
  EXPECT_EQ(again.answers[0].outcome, Outcome::Done);
  EXPECT_FALSE(sim.player(me)->holding);
}

TEST_F(Net, TwoArriveForTheLastPlace) {
  floor();
  Host::Options one;
  one.most = 1;
  open(one);
  Client& a = come();
  Client& b = come();
  run(30);
  ASSERT_TRUE(a.me());
  EXPECT_FALSE(b.me());
  EXPECT_EQ(b.world->failure(), "The server is full.");
  EXPECT_EQ(host->guests().size(), 1u);
}

TEST_F(Net, WhoIsNotLetIn) {
  floor();
  Host::Options one;
  one.most = 1;
  open(one);
  Client& a = come();
  ASSERT_TRUE(all());
  Client& b = come();
  run(10);
  EXPECT_EQ(b.world->stage(), Remote::Stage::Over);
  EXPECT_EQ(b.world->failure(), "The server is full.");
  EXPECT_EQ(host->guests().size(), 1u);
  Wire old;
  host->welcome(old.end(0));
  const auto end = old.end(1);
  end->sure(written(ToServer(Hello{kVersion + 1, "x", {}})));
  run(2);
  const auto said = end->nextSure();
  ASSERT_TRUE(said);
  EXPECT_TRUE(std::holds_alternative<Refused>(net::read<ToClient>(*said).value()));
  EXPECT_EQ(a.world->stage(), Remote::Stage::Playing);
  // The host goes: they are told.
  host.reset();
  a.world->step({});
  EXPECT_EQ(a.world->failure(), "The server is gone.");
}

/// A file with the right name and something else in it is another world.
TEST_F(Net, AnotherWorldIsNotTakenForIt) {
  std::string error;
  ASSERT_TRUE(sim.setGround({kExamples / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
  open();
  Wire wire;
  host->welcome(wire.end(0));
  Remote r(wire.end(1), "x", {std::filesystem::temp_directory_path()});
  for (int i = 0; i < 300 && r.stage() != Remote::Stage::Over; ++i) tick(), r.step({}), std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_EQ(r.failure(), "The world is made of Flat.procedural, which is not here.");
}

TEST(WireFormat, VectorsHaveThreeCoordinates) {
  const Vec3 v{1, -2, 3, 42};
  const auto bytes = written(v);
  EXPECT_EQ(bytes.size(), 3 * sizeof(float));
  EXPECT_EQ(bytes, written(packed(v)));
  EXPECT_EQ(net::read<PackedVec3>(bytes), packed(v));
  EXPECT_EQ(written(DVec3{1, -2, 3, 42}).size(), 3 * sizeof(double));
  EXPECT_FALSE(net::read<PackedVec3>(written(Vec3{1e8f, 0, 0})));
}

/// Whatever is sent, nobody falls over, and the others play on.
/// Somebody at the helm of a ship that a server makes up things about.
TEST(Nonsense, HurtsNoPilot) {
  std::mt19937 dice(6);
  constexpr EntityId kMe{1, 1}, kShip{2, 1}, kCrate{3, 1};
  Welcome welcome;
  welcome.worlds.resize(2);
  LooseState flies{.pose = {{0, 50, 0}, {}}, .velocity = {0, 0, -900}, .spin = {}};
  LooseState stowed{.pose = {{1, 0, 1}, {}}, .velocity = {}, .spin = {}, .asleep = true};
  stowed.aboard = kShip;
  PlayerState me;
  me.aboard = kShip, me.helm = true;
  Added all{1, {}};
  all.things.push_back({kShip, 0, ShipSpec{}, flies, {}, {}, ShipState{.pilot = kMe, .engines = true}});
  all.things.push_back({kMe, 0, PersonSpec{}, {}, me, {}});
  all.things.push_back({kCrate, 0, LooseSpec::box({1, 1, 1}, 250, {}), stowed, {}, {}});
  int flew = 0;
  for (int round = 0; round < 300; ++round) {
    Wire wire;
    Remote victim(wire.end(1), "x", {});
    const auto server = wire.end(0);
    for (const auto& m : {written(ToClient(welcome)), written(ToClient(all)), written(ToClient(Whole{})), written(ToClient(You{kMe}))}) server->sure(m);
    for (uint32_t i = 1; i < 25; ++i) {
      Fresh head{i, Tick(10 + 3 * i), i, 0, {}, {}};
      Gait& gait = head.gait.emplace();
      gait.aboard = kShip, gait.helm = true, gait.seat = ship::kHelm;
      Flight& flight = head.flight.emplace();
      flight.body = flies, flight.engines = true, flight.height = 40;
      Writer w;
      io(w, head);
      const auto record = [&](Kind kind, EntityId id, auto state) { io(w, kind), io(w, id), io(w, state); };
      record(Kind::Loose, kShip, flies);
      record(Kind::Ship, kShip, ShipState{.pilot = kMe, .engines = true});
      LooseState odd = stowed;
      // In itself, or in one that is none.
      if (dice() % 3 == 0) odd.aboard = dice() % 2 ? kCrate : EntityId{9, 9};
      record(Kind::Loose, dice() % 6 ? kCrate : kShip, odd);
      record(Kind::Player, kMe, me);
      if (i > 4)
        for (int k = int(dice() % 5); k > 0; --k) w.bytes[dice() % w.bytes.size()] = uint8_t(dice());
      server->fresh(w.bytes);
      victim.step({.keys = kForward, .yaw = 0.1f});
      if (i == 4) {
        ASSERT_EQ(victim.stage(), Remote::Stage::Playing) << victim.failure();
        flew += victim.loose(kShip)->pose.at.z < -5;
        ASSERT_TRUE(victim.player(kMe)->helm);
      }
      for (const EntityId id : {kShip, kCrate}) {
        const LooseState is = *victim.loose(id);
        ASSERT_TRUE(std::isfinite(length(is.pose.at)) && std::isfinite(length(is.velocity)));
      }
    }
  }
  EXPECT_EQ(flew, 300);
  // What a server is told.
  EXPECT_FALSE(net::read<ShipSpec>(written(ShipSpec{{}, -1, true})));
  Input input{.keys = uint16_t(kForward | kRollRight), .yaw = 0.5f, .nod = -0.25f};
  const auto again = net::read<Input>(written(input));
  ASSERT_TRUE(again);
  EXPECT_EQ(again->keys, input.keys);
  EXPECT_NEAR(again->yaw, 0.5, 1e-4);
  EXPECT_NEAR(again->nod, -0.25, 1e-4);
}

TEST_F(Net, NonsenseHurtsNobody) {
  floor();
  crate({0, 0.31, 3});
  open();
  Client& good = come();
  ASSERT_TRUE(all());
  std::mt19937 dice(4);
  Input look;
  Steps steps{.sequence = 9, .seen = {4, 3}, .got = 100, .newest = 40, .inputs = {look, look, look}};
  Steps far = steps;
  far.newest = 0x7ffffff0, far.got = ~uint64_t(0);
  const std::vector<Bytes> ups = {written(ToServer(Hello{kVersion, "me", {}})), written(ToServer(Ready{})), written(ToServer(Ask{1, Lift{{1, 1}}})),
                                  written(steps), written(far),
                                  written(ToServer(Ask{2, Build{0, {}, "struct.cement.1", {1, 2, 3}, 4, 1}})), written(ToServer(Ask{3, Unbuild{{1, 1}}})), written(ToServer(Ask{8, Press{{1, 1}, 3, 4}})), written(ToServer(Ask{9, Design{{1, 1}, ScreenLayout::ready({1, 2}, {1, 3})}})), written(ToServer(Ask{7, Assemble{1, {}, {1, 2}, {{0, "pipe.tee", {1, 2, 3}, 4, 0}}}})),
                                  written(ToServer(Ask{4, Tie{{1, 1}, {2, 1}, 0, 1, true}})), written(ToServer(Ask{5, Set{{1, 1}, 0.5f}})),
                                  written(ToServer(Look{{1, 1}})), written(ToServer(Ask{6, Program{{1, 1}, true, "PROGRAM Main END_PROGRAM", "x"}}))};
  Welcome w;
  w.worlds.push_back({{}, true, Content{"../../etc/passwd", 10, 1}, {}, 0, 0, {}, {}, {}, 100, 0});
  Welcome two;
  two.worlds.resize(2), two.worlds[1].settings.planetRadius = 100;
  Added many{1, {{{5, 1}, 0, MeshSpec{{{0, 0, 0}, {1, 0, 0}, {0, 0, 1}}, {0, 1, 2}, {}}, {}, {}, {}}, {{6, 1}, 1, LooseSpec::box({1, 1, 1}, 1, {}), LooseState{{}, {}, {}, false, 1}, {}, {}}}};
  Gait elsewhere;
  elsewhere.on = 1;
  const std::vector<Bytes> downs = {written(ToClient(two)), written(ToClient(Welcome{})), written(ToClient(w)), written(ToClient(many)), written(ToClient(Whole{})), written(ToClient(You{{5, 1}})),
                                    written(ToClient(Part{Bytes(50)})), written(ToClient(Cuts{{Cut{{}, 1, false, 1}}})), written(ToClient(Removed{1, {{5, 1}}})),
                                    written(Fresh{1, 5, 0, 0, Gait{}}), written(Fresh{2, 6, 0, 0, elsewhere}), written(ToClient(Levels{1, Bytes(9)})), written(ToClient(Rivers{1, Bytes(9)})), written(ToClient(Heavens{Sky::round(1000, 9)})),
                                    written(ToClient(Screens{{9, 1}, ScreenLayout::ready({1, 2}, {1, 3})})), written(ToClient(LongReadings{{9, 1}, 5, {{1, Reading::Is::Good, 2, {{Rock::Clay, 1}, {Rock::Shale, 3}}}}})), written(ToClient(Shows{{9, 1}, {ProgramState::Is::Running, "a", "b", {"c"}, 5, "d"}})),
                                    written(ToClient(Added{1, {{{7, 1}, 0, PiecesSpec{1, {}, {{1, "struct.cement.1", {0, 0, 0}, 0, 0}, {2, "no.such", {9, 0, 0}, 23, 9}}}, {}, {}, {}},
                                                               {{8, 1}, 0, GateSpec{{}, {1, 1, 1}, {0, 2, 0}}, {}, {}, MachineState{}},
                                                               {{9, 1}, 0, PlumbingSpec{}, {}, {}, MachineState{}, {}, {1, 2}}}}))};
  // Numbers that no world has are none, before anything is made of them.
  for (LooseSpec bad : {LooseSpec::box({1e38f, 1, 1}, 1, {}), LooseSpec::box({1, 1, 1}, -1, {}), LooseSpec::box({1, 1, 1}, 1, {1e300, 0, 0})})
    EXPECT_FALSE(net::read<LooseSpec>(written(bad)));
  LooseSpec turned = LooseSpec::box({1, 1, 1}, 1, {});
  EXPECT_TRUE(net::read<LooseSpec>(written(turned)));
  turned.pose.turn = {0, 0, 0, 0};
  EXPECT_FALSE(net::read<LooseSpec>(written(turned)));
  EXPECT_FALSE(net::read<Cut>(written(Cut{{}, 1e20f})));
  const auto spoil = [&](Bytes b) {
    for (int k = int(dice() % 4); k > 0 && !b.empty(); --k) b[dice() % b.size()] = uint8_t(dice());
    if (dice() % 5 == 0) b.resize(dice() % (b.size() + 1));
    if (dice() % 9 == 0) b.push_back(uint8_t(dice()));
    return b;
  };
  for (int round = 0; round < 400; ++round) {
    Wire up, down;
    host->welcome(up.end(0));
    const auto end = up.end(1);
    end->sure(ups[0]);
    Remote victim(down.end(1), "x", {});
    const auto server = down.end(0);
    if (dice() % 2) server->sure(downs[0]);
    for (int i = 0; i < 12; ++i) {
      const Bytes a = spoil(ups[dice() % ups.size()]), b = spoil(downs[dice() % downs.size()]);
      dice() % 2 ? void(end->sure(a)) : end->fresh(a);
      dice() % 2 ? void(server->sure(b)) : server->fresh(b);
      if (i % 3 == 0) tick(), victim.step({});
    }
  }
  run(5);
  EXPECT_EQ(host->guests().size(), 1u);
  EXPECT_EQ(good.world->stage(), Remote::Stage::Playing);
  good.input.keys = kForward;
  run(60);
  EXPECT_GT(sim.player(good.me())->at.z, 1);
}

/// One goes far away while another moves things about, and comes back.
TEST_F(Net, OnlyWhatIsNearIsKnown) {
  ASSERT_TRUE(sim.addSolidBox({700, 0.5, 700}, {{0, -0.5, 0}, {}}));
  const EntityId box = crate({1.5, 0.3, 1}), lamp = sim.addLamp({{-2, 0, 1}, 400, 500}), gone = crate({3, 0.3, -2});
  const EntityId tower = sim.addSolidBox({5, 20, 5}, {{0, 20, -30}, {}});
  const EntityId far = crate({0, 0.3, 650});
  // It falls all the while, and past them.
  const EntityId falls = crate({4, 1500, 4});
  open();
  Client& a = come(kRough, 101);
  Client& b = come(kRough, 102);
  ASSERT_TRUE(all());
  run(30);
  for (Client* c : {&a, &b}) {
    for (const EntityId id : {box, lamp, gone, tower}) EXPECT_TRUE(c->world->thing(id));
    EXPECT_FALSE(c->world->thing(far)) << "too far off to see";
    EXPECT_FALSE(c->world->thing(falls));
  }
  a.input.heading = {0, 0, 1}, a.input.keys = kForward | kBoost;
  ASSERT_TRUE(until([&] { return a.world->thing(falls) || b.world->thing(falls); }, 1500));
  EXPECT_LT(length(sim.loose(falls)->pose.at), 400);
  while (sim.player(a.me())->at.z < 600) run(60);
  a.input.keys = 0;
  run(30);
  EXPECT_TRUE(a.world->thing(far));
  EXPECT_TRUE(a.world->thing(tower)) << "it is large";
  for (const EntityId id : {box, lamp, gone}) EXPECT_EQ(a.world->thing(id).has_value(), id == lamp) << id.index;
  EXPECT_TRUE(a.world->player(b.me()));
  // Meanwhile, and nobody is told of it who is not there.
  const uint64_t before = a.world->report().received;
  sim.remove(gone);
  const EntityId fresh = crate({-1, 0.3, 3});
  b.world->ask(Lift{box});
  run(60);
  ASSERT_EQ(sim.player(b.me())->holding, box);
  b.input.keys = kForward, b.input.heading = {-1, 0, 0};
  run(180);
  b.world->ask(LetGo{});
  b.input.keys = 0;
  run(240);
  ASSERT_TRUE(sim.loose(box)->asleep);
  b.world->ask(Switch{lamp, false});
  run(60);
  EXPECT_LT(a.world->report().received - before, 540 / 3 * 120) << "next to nothing";
  EXPECT_FALSE(sim.machine(lamp)->on);

  a.input.heading = {0, 0, -1}, a.input.keys = kForward | kBoost;
  while (sim.player(a.me())->at.z > 5) run(60);
  a.input.keys = 0;
  run(120);
  EXPECT_FALSE(a.world->thing(far));
  EXPECT_FALSE(a.world->thing(gone));
  EXPECT_TRUE(a.world->thing(fresh));
  for (Client* c : {&a, &b}) {
    ASSERT_TRUE(c->world->loose(box));
    EXPECT_LT(length(c->world->loose(box)->pose.at - sim.loose(box)->pose.at), 0.002);
    EXPECT_TRUE(c->world->loose(box)->asleep);
    EXPECT_FALSE(c->world->machine(lamp)->on);
    EXPECT_LT(length(c->world->player(a.me())->at - sim.player(a.me())->at), 0.02);
  }
  EXPECT_LT(a.world->report().worst, 0.5);
}

/// Several in a ship, as each of them sees it.
struct Aloft : Net {
  EntityId ship;
  EntityId stand(DVec3 at) {
    const EntityId id = sim.addShip({.pose = {at, {}}});
    for (int i = 0; i < 300; ++i) sim.step();
    return id;
  }
  static Vec3 inside(const Shown& of, EntityId ship, DVec3 at) { return Vec3(ship::within(of.loose(ship)->pose, {at, {}}).at); }
};

TEST_F(Aloft, SeveralFlyInOne) {
  ASSERT_TRUE(sim.addSolidBox({3000, 0.5, 3000}, {{0, -0.5, 0}, {}}));
  ship = stand({0, 1.65, 0});
  const EntityId cargo = sim.addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {1, 1.0, 1.6}));
  for (int i = 0; i < 200; ++i) sim.step();
  const auto keyOf = [](uint8_t n) { return Bytes(32, n); };
  const auto at = [&](Vec3 p) { return ship::outside(sim.loose(ship)->pose, {DVec3(p), {}}).at; };
  Host::Options options;
  options.spawn = {30, 0.1, 0};
  host = std::make_unique<Host>(sim, options, std::vector<Host::Person>{{keyOf(1), "pilot", at({0, -0.95f, -0.6f}), {0, 0, -1}, 0, 0},
                                                                        {keyOf(2), "rider", at({-0.8f, -0.95f, 1}), {0, 0, -1}, 0, 0}});
  Client& pilot = come(kRough, 121, keyOf(1));
  Client& rider = come(kRough, 122, keyOf(2));
  Client& looks = come(kRough, 123);
  ASSERT_TRUE(all());
  run(60);
  pilot.input.heading = rider.input.heading = {0, 0, -1};
  run(30);
  pilot.world->ask(Helm{ship});
  run(30);
  ASSERT_EQ(sim.ship(ship)->pilot, pilot.me());
  EXPECT_TRUE(pilot.world->player(pilot.me())->helm);
  EXPECT_EQ(looks.world->ship(ship)->pilot, pilot.me());

  pilot.input.keys = kUp;
  run(150);
  for (Client* c : {&pilot, &rider, &looks}) {
    EXPECT_TRUE(c->world->ship(ship)->engines);
    EXPECT_EQ(c->world->loose(cargo)->aboard, ship);
    EXPECT_EQ(c->world->player(rider.me())->aboard, ship);
  }
  const Vec3 seat = inside(sim, ship, sim.player(rider.me())->at), place = inside(sim, ship, sim.loose(cargo)->pose.at);
  const auto fly = [&](int ticks, uint16_t keys, float yaw) {
    for (int i = 0; i < ticks; ++i) {
      pilot.input.keys = keys, pilot.input.yaw = yaw;
      tick();
      for (Client* c : {&pilot, &rider, &looks}) {
        if (!c->world->thing(ship)) continue;
        // Nobody and nothing rattles about in it, whoever looks.
        ASSERT_LT(length(inside(*c->world, ship, c->world->player(rider.me())->at) - seat), 0.02f);
        ASSERT_LT(length(inside(*c->world, ship, c->world->player(pilot.me())->at) - ship::kHelm), 0.02f);
        if (c->world->thing(cargo)) {
          ASSERT_LT(length(inside(*c->world, ship, c->world->loose(cargo)->pose.at) - place), 0.02f);
        }
      }
    }
  };
  const uint64_t before = looks.world->report().received;
  fly(120, kForward, 0);
  // It turns at once where it is flown, and later where that is only told of.
  const auto nose = [&](const Client& c) { return c.world->loose(ship)->pose.turn.turn({0, 0, -1}); };
  const Vec3 was = nose(pilot), told = nose(rider);
  fly(9, kForward, 0.05f);
  EXPECT_GT(length(nose(pilot) - was), 0.06f);
  EXPECT_LT(length(nose(rider) - told), 0.02f);
  fly(60, kForward, 0.01f);
  fly(240, kForward | kBoost, 0);
  EXPECT_GT(length(sim.loose(ship)->velocity), 45);
  EXPECT_LT(pilot.world->report().worst, 0.6);
  // A ship and two in it, and what is in it for nothing.
  EXPECT_LT(double(looks.world->report().received - before) / 429 * 60, 2600);

  pilot.input.keys = 0, pilot.input.yaw = 0;
  run(300);
  EXPECT_LT(length(pilot.world->loose(ship)->pose.at - sim.loose(ship)->pose.at), 0.01) << "it hangs still";
  pilot.world->ask(SetDown{});
  for (int i = 0; i < 60 && sim.ship(ship)->engines; ++i) run(60);
  ASSERT_FALSE(sim.ship(ship)->engines);
  run(60);
  pilot.world->ask(LeaveHelm{});
  run(240);
  for (Client* c : {&pilot, &rider}) {
    EXPECT_FALSE(c->world->ship(ship)->engines);
    EXPECT_FALSE(c->world->player(c->me())->aboard);
    EXPECT_FALSE(c->world->loose(cargo)->aboard);
    for (const EntityId id : {ship, cargo}) EXPECT_LT(length(c->world->loose(id)->pose.at - sim.loose(id)->pose.at), 0.005);
    for (const Client* who : {&pilot, &rider}) EXPECT_LT(length(c->world->player(who->me())->at - sim.player(who->me())->at), 0.03);
  }
  EXPECT_LT(pilot.world->report().worst, 1);
  // They walk about in it again, and out.
  rider.input.keys = kForward, rider.input.heading = Vec3(sim.loose(ship)->pose.turn.turn({0, 0, 1}));
  run(300);
  rider.input.keys = 0;
  run(60);
  EXPECT_FALSE(ship::inHold(inside(sim, ship, sim.player(rider.me())->at)));
  EXPECT_LT(length(rider.world->player(rider.me())->at - sim.player(rider.me())->at), 0.1);
}

/// It puts itself down without them, and they come back into it, wherever that
/// is by now.
TEST_F(Aloft, ThePilotIsGoneAndComesBack) {
  ASSERT_TRUE(sim.addSolidBox({3000, 0.5, 3000}, {{0, -0.5, 0}, {}}));
  ship = stand({0, 1.65, 0});
  const Bytes key(32, 5);
  const DVec3 desk = ship::outside(sim.loose(ship)->pose, {{0, -0.95, -0.6}, {}}).at;
  Host::Options options;
  options.spawn = {30, 0.1, 0};
  host = std::make_unique<Host>(sim, options, std::vector<Host::Person>{{key, "pilot", desk, {0, 0, -1}, 0, 0}});
  Client* pilot = &come(kRough, 131, key);
  ASSERT_TRUE(all());
  pilot->input.heading = {0, 0, -1};
  run(30);
  pilot->world->ask(Helm{ship});
  run(30);
  const auto off = [&] {
    pilot->input.keys = kUp;
    run(120);
    pilot->input.keys = kForward;
    run(200);
    ASSERT_TRUE(sim.ship(ship)->engines);
  };
  off();
  ASSERT_GT(length(sim.loose(ship)->pose.at), 30);
  clients.clear();
  run(3);
  EXPECT_TRUE(sim.ship(ship)->landing);
  EXPECT_FALSE(sim.ship(ship)->pilot);
  const auto people = host->people();
  ASSERT_EQ(people.size(), 1u);
  EXPECT_EQ(people[0].aboard, ship);
  // While it is still on its way down.
  pilot = &come(kRough, 132, key);
  ASSERT_TRUE(all());
  run(10);
  ASSERT_TRUE(sim.ship(ship)->engines);
  EXPECT_EQ(sim.player(pilot->me())->aboard, ship);
  pilot->world->ask(Helm{ship});
  run(30);
  EXPECT_EQ(sim.ship(ship)->pilot, pilot->me());
  off();
  clients.clear();
  for (int i = 0; i < 60 && sim.ship(ship)->engines; ++i) run(60);
  ASSERT_FALSE(sim.ship(ship)->engines);
  run(60);
  pilot = &come(kRough, 133, key);
  ASSERT_TRUE(all());
  run(30);
  EXPECT_TRUE(ship::inHold(inside(sim, ship, sim.player(pilot->me())->at + DVec3{0, 0.9, 0})));
  clients.clear();
  run(3);
  // Gone with the ship, they are not left in the air where it was.
  auto lost = host->people();
  lost[0].aboard = ship, lost[0].at = {0, 500, 0};
  sim.remove(ship);
  host = std::make_unique<Host>(sim, options, lost);
  pilot = &come(kRough, 134, key);
  ASSERT_TRUE(all());
  run(30);
  EXPECT_LT(length(sim.player(pilot->me())->at - options.spawn), 1);
}

TEST_F(Aloft, ToAnotherWorld) {
  std::string error;
  ASSERT_TRUE(sim.setGround({{}, LakePlanet::file(), 2048, 10}, error)) << error;
  const WorldId moon = sim.addWorld({.gravity = 1.62f, .name = "Moon", .node = 5, .airless = true}).value();
  ASSERT_TRUE(sim.setGround({{}, {}, 640, 8, 10}, error, moon)) << error;
  ASSERT_TRUE(sim.setSky(Sky::round(1000, 9.81), error)) << error;
  const DVec3 up = normalized(sim.sky()->carried({}, *sim.settings(moon).body, *sim.settings().body, 0));
  const Vec3 side = normalized(cross(Vec3(up), Vec3{0, 1, 0}));
  ship = sim.addShip({.pose = {up * 1104, fromAxes(side, Vec3(up), cross(side, Vec3(up)))}});
  for (int i = 0; i < 400; ++i) sim.step();
  const auto person = [&](uint8_t n, Vec3 p) {
    const Pose is = sim.loose(ship)->pose;
    return Host::Person{Bytes(32, n), "x", ship::outside(is, {DVec3(p), {}}).at, is.turn.turn({0, 0, -1}), 0, 0};
  };
  Host::Options options;
  options.spawn = sim.loose(ship)->pose.at + DVec3(side) * 20.0 + up * 3.0;
  host = std::make_unique<Host>(sim, options, std::vector{person(1, {0, -0.95f, -0.6f}), person(2, {-0.8f, -0.95f, 1})});
  Client& pilot = come(kRough, 141, Bytes(32, 1));
  Client& rider = come(kRough, 142, Bytes(32, 2));
  Client& stays = come(kRough, 143);
  ASSERT_TRUE(all()) << pilot.world->failure();
  pilot.input.heading = rider.input.heading = sim.loose(ship)->pose.turn.turn({0, 0, -1});
  run(30);
  pilot.world->ask(Helm{ship});
  run(30);
  ASSERT_EQ(sim.ship(ship)->pilot, pilot.me());
  pilot.input.keys = kUp | kBoost;
  const EntityId me = pilot.me(), other = rider.me();
  for (int i = 0; i < 3600 && sim.on(ship) != moon; ++i) {
    // Seen from where it is flown it goes on without a jump.
    const LooseState was = *pilot.world->loose(ship);
    tick();
    const LooseState is = *pilot.world->loose(ship);
    if (is.on == was.on) {
      ASSERT_LT(length(is.pose.at - was.pose.at), 1.3 * std::max(length(is.velocity), length(was.velocity)) / 60 + 1) << i;
    }
  }
  ASSERT_EQ(sim.on(ship), moon);
  const Sky& sky = *sim.sky();
  int crossed = 0;
  for (int i = 0; i < 60; ++i) {
    const LooseState was = *pilot.world->loose(ship);
    tick();
    const LooseState is = *pilot.world->loose(ship);
    if (is.on == was.on) continue;
    ++crossed;
    const DVec3 there = sky.carried(was.pose.at, *sim.settings(was.on).body, *sim.settings(is.on).body, sim.skyTime());
    EXPECT_LT(length(there - is.pose.at), length(was.velocity) / 60 * 3 + 5) << "where it was in the sky";
  }
  EXPECT_EQ(crossed, 1);
  pilot.input.keys = 0;
  run(60);
  for (Client* c : {&pilot, &rider}) {
    EXPECT_EQ(c->me(), c == &pilot ? me : other);
    EXPECT_EQ(c->world->on(ship), moon);
    EXPECT_EQ(c->world->player(me)->on, moon);
    EXPECT_EQ(c->world->player(other)->on, moon);
    EXPECT_EQ(c->world->player(other)->aboard, ship);
  }
  EXPECT_FALSE(stays.world->thing(ship)) << "gone from there";
  EXPECT_FALSE(stays.world->player(me));
  EXPECT_EQ(stays.world->stage(), Remote::Stage::Playing);
}

/// It goes out of sight while it moves, with news of it still owed.
TEST_F(Net, FallsOutOfSight) {
  ASSERT_TRUE(sim.addSolidBox({20, 0.5, 20}, {{0, -0.5, 0}, {}}));
  const EntityId falls = crate({30, 5, 0});
  open();
  Client& c = come(kRough, 111);
  ASSERT_TRUE(all());
  run(30);
  EXPECT_TRUE(c.world->thing(falls));
  run(600);
  EXPECT_LT(sim.loose(falls)->pose.at.y, -400);
  EXPECT_FALSE(c.world->thing(falls));
  EXPECT_EQ(host->guests().at(0).known, 2u) << "the floor and oneself";
  EXPECT_EQ(host->guests().at(0).owed, 0u);
}

/// By many moves at random, and by going through all of them.
TEST(Nearby, IsWhatIsNear) {
  std::mt19937 dice(11);
  std::uniform_real_distribution<double> unit(-1, 1);
  const auto anywhere = [&](double wide) { return DVec3{wide * unit(dice), 0.02 * wide * unit(dice), wide * unit(dice)}; };
  constexpr double kReaches[] = {100, 700, 3000, 16000, std::numeric_limits<double>::infinity()}, kLevels[] = {256, 1024, 4096, 16384, kReaches[4]};
  struct One {
    Spot at;
    int level;
  };
  std::map<EntityId, One> things;
  Nearby near;
  std::array<Nearby::Watcher, 6> who;
  std::array<Spot, 6> from;
  std::array<std::set<EntityId>, 6> known;
  uint32_t next = 0;
  const auto spot = [&](double wide) { return Spot{anywhere(wide), WorldId(dice() % 2)}; };
  for (int i = 0; i < 6; ++i) near.look(who[size_t(i)], from[size_t(i)] = spot(3000));
  size_t seen = 0;
  for (int round = 0; round < 3000; ++round) {
    const uint32_t what = dice() % 10;
    if (what < 4 || things.size() < 50) {
      const EntityId id{++next, 1};
      const One one{spot(6000), int(dice() % 5)};
      things[id] = one, near.put(id, one.at, kReaches[one.level]);
    } else if (what < 8) {
      auto it = std::next(things.begin(), long(dice() % things.size()));
      it->second.at = what == 7 ? spot(6000) : Spot{it->second.at.at + anywhere(200), it->second.at.on};
      near.put(it->first, it->second.at, 0);
    } else if (what == 8) {
      auto it = std::next(things.begin(), long(dice() % things.size()));
      near.take(it->first), things.erase(it);
    }
    const size_t i = dice() % 6;
    if (dice() % 40 == 0) near.leave(who[i]), who[i].touched.clear(), known[i].clear();
    from[i] = dice() % 20 == 0 ? spot(3000) : Spot{from[i].at + anywhere(150), from[i].on};
    near.look(who[i], from[i]);
    for (size_t k = 0; k < 6; ++k) {
      for (const EntityId id : std::exchange(who[k].touched, {})) near.watches(who[k], id) ? void(known[k].insert(id)) : void(known[k].erase(id));
      if (k != i) continue;
      for (const auto& [id, one] : things) {
        const bool is = known[k].contains(id);
        ASSERT_EQ(is, near.watches(who[k], id)) << "told of what came and went";
        const double far = one.at.on == from[k].on ? length(one.at.at - from[k].at) : kReaches[4], reach = kLevels[one.level];
        if (far < reach * 15 / 16) {
          ASSERT_TRUE(is) << far << " of " << reach;
          ++seen;
        }
        if (one.at.on != from[k].on || far > reach * (1.25 + 1.0 / 16 + 0.44)) {
          ASSERT_FALSE(is) << far << " of " << reach;
        }
      }
      for (const EntityId id : known[k]) ASSERT_TRUE(things.contains(id));
    }
  }
  EXPECT_GT(seen, 10000u);
  for (const auto& [id, one] : things) near.take(id);
  EXPECT_EQ(near.cells(), 0u) << "none stays empty";
}

TEST(Seen, KnowsWhichCame) {
  Seen s;
  EXPECT_TRUE(s.take(1));
  EXPECT_TRUE(s.take(4));
  EXPECT_TRUE(s.take(2));
  EXPECT_FALSE(s.take(2));
  EXPECT_FALSE(s.take(4));
  EXPECT_TRUE(s.has(1) && s.has(2) && !s.has(3) && s.has(4) && !s.has(5));
  EXPECT_TRUE(s.take(36));
  EXPECT_TRUE(s.has(4) && !s.has(2) && !s.has(35));
  EXPECT_FALSE(s.take(3)) << "too old to say";
  EXPECT_TRUE(s.take(200));
  EXPECT_TRUE(!s.has(36) && s.has(200));
}

}  // namespace
}  // namespace forge::net
