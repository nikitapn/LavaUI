// The real way between machines, and the server that others come to. Asked
// for with the server's program as the argument.
#include <gtest/gtest.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <nprpc/nprpc.hpp>
#include <thread>

#include "forge/net/quic.hpp"
#include "forge/net/remote.hpp"

extern char** environ;

namespace forge::net {
namespace {

std::string serverProgram;
using namespace std::chrono_literals;

/// The runtime of this process: it lets others in and goes to others itself.
struct Quic : testing::Test {
  static inline std::filesystem::path folder;
  static inline std::unique_ptr<QuicServer> server;
  static uint16_t port() { return uint16_t(20000 + getpid() % 20000); }

  static void SetUpTestSuite() {
    folder = std::filesystem::temp_directory_path() / ("forge-quic-" + std::to_string(getpid()));
    std::string error;
    server = QuicServer::open({.port = port(), .keys = folder / "keys", .invitation = folder / "here.invite"}, error);
    ASSERT_TRUE(server) << error;
  }
  static void TearDownTestSuite() {
    server.reset();
    std::filesystem::remove_all(folder);
  }
  static std::unique_ptr<Link> next() {
    for (int i = 0; i < 2000; ++i) {
      if (auto link = server->next()) return link;
      std::this_thread::sleep_for(1ms);
    }
    return nullptr;
  }
  static bool until(auto&& done, std::chrono::milliseconds patience = 5s) {
    for (const auto end = std::chrono::steady_clock::now() + patience; std::chrono::steady_clock::now() < end;) {
      if (done()) return true;
      std::this_thread::sleep_for(1ms);
    }
    return done();
  }
};

TEST_F(Quic, BothWaysBothKinds) {
  const auto here = join(server->rpc(), folder / "here.invite");
  const auto there = next();
  ASSERT_TRUE(there);
  // Large and small, and all in order.
  for (int side = 0; side < 2; ++side) {
    Link &from = side ? *there : *here, &to = side ? *here : *there;
    for (uint32_t i = 0; i < 300; ++i) ASSERT_TRUE(from.sure(Bytes(i % 10 ? 40 : 16 << 10, uint8_t(i))));
    uint32_t came = 0;
    EXPECT_TRUE(until([&] {
      while (const auto m = to.nextSure()) {
        EXPECT_EQ(m->size(), size_t(came % 10 ? 40 : 16 << 10));
        EXPECT_EQ(m->front(), uint8_t(came));
        ++came;
      }
      return came == 300;
    })) << came;
    size_t packets = 0;
    for (int i = 0; i < 100; ++i) {
      from.fresh(Bytes(1100, uint8_t(i)));
      std::this_thread::sleep_for(1ms);
      while (const auto m = to.nextFresh()) packets += m->size() == 1100;
    }
    until([&] { while (to.nextFresh()) ++packets; return packets >= 100; }, 200ms);
    EXPECT_GT(packets, 80u) << "on one machine";
  }
}

TEST_F(Quic, TheOtherOneGoes) {
  auto here = join(server->rpc(), folder / "here.invite");
  auto there = next();
  ASSERT_TRUE(there);
  here->sure({1, 2, 3});
  here.reset();
  EXPECT_TRUE(until([&] { return there->closed(); }));
  EXPECT_EQ(there->nextSure(), (Bytes{1, 2, 3})) << "said before it went";
  EXPECT_FALSE(there->sure({1}));

  here = join(server->rpc(), folder / "here.invite");
  there = next();
  ASSERT_TRUE(there);
  there.reset();
  EXPECT_TRUE(until([&] { return here->closed(); }));
}

TEST_F(Quic, WhatIsNoInvitation) {
  std::filesystem::path file = folder / "other.invite";
  std::ofstream(file) << "hello\n";
  EXPECT_THROW(join(server->rpc(), file), std::runtime_error);
  EXPECT_THROW(join(server->rpc(), folder / "none"), std::runtime_error);
}

/// The server's program and two who play in its world.
TEST_F(Quic, AWorldOnAServer) {
  if (serverProgram.empty()) GTEST_SKIP() << "no server was given";
  const auto invitation = folder / "server.invite", saved = folder / "saved";
  std::vector<std::string> args = {serverProgram, "--world", (folder / "start").string(), "--no-gpu", "--port", std::to_string(port() + 1), "--keys",
                                   (folder / "other").string(), "--invitation", invitation.string(), "--save", saved.string()};
  // A world to begin with: made here, as only a save says all of it.
  EntityId thing;
  {
    Simulation world;
    std::string error;
    ASSERT_TRUE(world.setGround({std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater/Flat.procedural", {}, 16384, 13}, error)) << error;
    const auto ground = world.groundAlong({0, 20, 1.2}, {0, -1, 0});
    ASSERT_TRUE(ground);
    thing = world.addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, *ground + DVec3{0, 0.31, 0}));
    world.save(folder / "start");
    std::vector<std::string> saves;
    for (int i = 0; i < 600 && saves.empty(); ++i) saves = world.step().saves;
    ASSERT_EQ(saves, std::vector<std::string>{""});
  }
  std::vector<char*> argv;
  for (std::string& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);
  pid_t child = 0;
  ASSERT_EQ(posix_spawn(&child, argv[0], nullptr, nullptr, argv.data(), environ), 0);
  struct Stop {
    pid_t& child;
    int end() {
      int status = -1;
      if (child) kill(child, SIGTERM), waitpid(std::exchange(child, 0), &status, 0);
      return status;
    }
    ~Stop() { end(); }
  } stop{child};
  ASSERT_TRUE(until([&] { return std::filesystem::exists(invitation); }, 30s));

  const std::vector<std::filesystem::path> content = {std::filesystem::path(FORGE_EXAMPLES) / "ForgeWater"};
  Remote a(join(server->rpc(), invitation), "a", content), b(join(server->rpc(), invitation), "b", content);
  Input still, ahead;
  ahead.keys = kForward;
  std::vector<Result> answers;
  bool walks = false;
  auto next = std::chrono::steady_clock::now();
  const auto run = [&](auto&& done, int ticks = 900) {
    for (int i = 0; i < ticks; ++i) {
      if (done()) return true;
      const Changes& c = a.step(walks ? ahead : still);
      answers.insert(answers.end(), c.results.begin(), c.results.end());
      const Changes& d = b.step(still);
      answers.insert(answers.end(), d.results.begin(), d.results.end());
      std::this_thread::sleep_until(next += 16667us);
    }
    return done();
  };
  const auto never = [] { return false; };
  ASSERT_TRUE(run([&] { return a.you() && b.you() && a.player(a.you()) && b.player(b.you()) && b.player(a.you()); })) << a.failure() << b.failure();
  run(never, 60);
  // They are let in above the ground, and fall with nothing pressed yet.
  const uint32_t before = b.report().corrections;
  a.ask(Lift{thing}), b.ask(Lift{thing});
  ASSERT_TRUE(run([&] { return answers.size() == 2; }));
  EXPECT_NE(answers[0].outcome == Outcome::Done, answers[1].outcome == Outcome::Done) << "one of them has it";

  const DVec3 from = a.player(a.you())->at;
  walks = true;
  run(never, 120);
  walks = false;
  run(never, 60);
  EXPECT_GT(length(a.player(a.you())->at - from), 1);
  EXPECT_LT(length(a.player(a.you())->at - b.player(a.you())->at), 0.01) << "both see the same";
  EXPECT_LT(a.report().worst, 0.3);
  EXPECT_EQ(b.report().corrections, before) << "stood still";

  // It ends: they are told, and it was saved with nobody in it.
  EXPECT_EQ(stop.end(), 0);
  EXPECT_TRUE(run([&] { return a.stage() == Remote::Stage::Over && b.stage() == Remote::Stage::Over; }));
  std::string error;
  const auto again = Simulation::load(saved, nullptr, error);
  ASSERT_TRUE(again) << error;
  EXPECT_TRUE(again->loose(thing));
  for (const EntityId id : again->everything()) EXPECT_FALSE(again->player(id)) << "saved a guest in slot " << id.index;
}

}  // namespace
}  // namespace forge::net

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  if (argc > 1) forge::net::serverProgram = argv[1];
  return RUN_ALL_TESTS();
}
