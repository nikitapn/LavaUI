// How a server does with a large world and many in it: what each of them is
// sent, how long it takes to come in, and what a tick costs. Not a test, as
// its numbers are of the machine it runs on.
//
//   build/forge/forge_net_bench [players] [things]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>

#include "forge/net/host.hpp"

namespace {
using namespace forge;
using namespace forge::net;
using Clock = std::chrono::steady_clock;
double since(Clock::time_point then) { return std::chrono::duration<double, std::milli>(Clock::now() - then).count(); }

/// Acknowledges everything and walks about, and makes nothing of what it hears.
struct Somebody {
  Wire wire{Wire::Weather{.delay = 0.03, .jitter = 0.01, .lost = 0.01, .sureRate = 0}};
  std::unique_ptr<Link> end;
  Seen seen;
  uint64_t got = 0, freshBytes = 0;
  uint32_t sequence = 0, number = 0, things = 0, removed = 0;
  Tick in = 0;
  Input input{.sequence = 0, .keys = uint16_t(kForward | kBoost), .heading = {0, 0, 1}, .pitch = 0};

  explicit Somebody(Host& host) {
    host.welcome(wire.end(0));
    end = wire.end(1);
    end->sure(written(ToServer(Hello{kVersion, "x", {}})));
  }
  void step(Tick now) {
    wire.advance(1.0 / kTickRate);
    while (const auto m = end->nextSure()) {
      got += m->size();
      const auto said = net::read<ToClient>(*m);
      if (!said) std::abort();
      if (const auto* added = std::get_if<Added>(&*said)) things += uint32_t(added->things.size());
      if (const auto* gone = std::get_if<Removed>(&*said)) removed += uint32_t(gone->ids.size());
      if (std::get_if<Whole>(&*said)) end->sure(written(ToServer(Ready{})));
      if (std::get_if<You>(&*said)) in = now;
    }
    while (const auto p = end->nextFresh()) {
      Reader r(*p);
      Fresh head;
      io(r, head);
      seen.take(head.sequence), freshBytes += p->size();
    }
    Steps steps{.sequence = ++sequence, .seen = seen, .got = got, .newest = 0, .inputs = {}};
    if (in) steps.newest = ++number, steps.inputs = {input};
    end->fresh(written(steps));
  }
};
}  // namespace

int main(int argc, char** argv) {
  const int players = argc > 1 ? std::atoi(argv[1]) : 64, things = argc > 2 ? std::atoi(argv[2]) : 20000;
  constexpr double kHalf = 4000;
  Simulation sim;
  std::mt19937 dice(7);
  std::uniform_real_distribution<double> anywhere(-kHalf + 50, kHalf - 50), unit(0, 1);
  for (double x = -kHalf; x < kHalf; x += 500)
    for (double z = -kHalf; z < kHalf; z += 500) sim.addSolidBox({250, 0.5, 250}, {{x + 250, -0.5, z + 250}, {}});
  EntityId last;
  for (int i = 0; i < things; ++i) {
    const DVec3 at{anywhere(dice), 0, anywhere(dice)};
    const double kind = unit(dice);
    if (kind < 0.7) {
      LooseSpec crate = LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, at + DVec3{0, 0.3, 0});
      crate.awake = false;
      sim.addLoose(crate);
    } else if (kind < 0.85) {
      sim.addSolidBox({1 + 6 * unit(dice), 2, 0.2}, {at + DVec3{0, 2, 0}, {}});
    } else if (kind < 0.95 || !last) {
      last = sim.addLamp({at, 400, 500});
    } else {
      sim.addPole({at});
    }
  }
  // Some that fall for as long as this takes.
  for (int i = 0; i < 300; ++i) sim.addLoose(LooseSpec::box({0.6f, 0.6f, 0.6f}, 250, {anywhere(dice), 6000 + 3000 * unit(dice), anywhere(dice)}));
  sim.step();

  Host::Options options;
  options.most = size_t(players), options.spawn = {0, 0.1, 0};
  std::vector<Host::Person> known;
  Host host(sim, options, std::move(known));
  std::vector<std::unique_ptr<Somebody>> all;
  for (int i = 0; i < players; ++i) {
    all.push_back(std::make_unique<Somebody>(host));
    const float turn = float(i) * 2.39996f;
    all.back()->input.heading = {std::cos(turn), 0, std::sin(turn)};
  }
  double hostWorst = 0, hostSum = 0, worldSum = 0;
  int ticks = 0;
  std::vector<Request> requests;
  const auto tick = [&] {
    for (auto& s : all) s->step(sim.tick());
    requests.clear();
    auto began = Clock::now();
    host.before(requests);
    double spent = since(began);
    began = Clock::now();
    const Changes& changes = sim.step(requests);
    worldSum += since(began);
    began = Clock::now();
    host.after(changes);
    spent += since(began);
    hostSum += spent, hostWorst = std::max(hostWorst, spent), ++ticks;
  };
  const auto report = [&](const char* what) {
    std::printf("%-10s server %.2f ms a tick, worst %.1f; world %.2f\n", what, hostSum / ticks, hostWorst, worldSum / ticks);
    hostSum = hostWorst = worldSum = 0, ticks = 0;
  };
  std::printf("%d players, %zu things over %.0f km\n", players, sim.everything().size(), 2 * kHalf / 1000);
  const Tick began = sim.tick();
  while (std::ranges::any_of(all, [](const auto& s) { return !s->in; }) && ticks < 6000) tick();
  uint64_t slowest = 0, bytes = 0;
  for (const auto& s : all) slowest = std::max(slowest, s->in - began), bytes += s->got;
  std::printf("coming in  %.1f s for the last, %.0f KB each, %u things known\n", double(slowest) / kTickRate, double(bytes) / players / 1024, all[0]->things);
  report("coming in");
  const auto total = [&](auto of) {
    uint64_t sum = 0;
    for (const auto& s : all) sum += of(*s);
    return double(sum);
  };
  const auto fresh = [](const Somebody& s) { return s.freshBytes; };
  const auto sure = [](const Somebody& s) { return s.got; };
  const double f = total(fresh), g = total(sure);
  constexpr int kSeconds = 10;
  for (int i = 0; i < kSeconds * kTickRate; ++i) tick();
  std::printf("walking    %.1f KB/s fresh, %.2f KB/s sure, each\n", (total(fresh) - f) / players / kSeconds / 1024, (total(sure) - g) / players / kSeconds / 1024);
  report("walking");
}
