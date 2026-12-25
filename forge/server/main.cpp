// A world that others play in. It draws nothing and nobody sits at it.
//
//   LavaForgeServer --scene Examples/ForgeRivers/scene.json --invitation rivers.invite
//
// Whoever has the invitation can come in (LavaForgeEngine's `connect`).
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <thread>

#include "forge/net/host.hpp"
#include "forge/net/key.hpp"
#include "forge/net/quic.hpp"

namespace {

volatile std::sig_atomic_t over = 0;

int usage() {
  std::fprintf(stderr,
               "LavaForgeServer (--scene <scene.json> | --world <saved folder>) --invitation <file to write>\n"
               "                [--host localhost] [--port 4950] [--keys <folder>] [--save <folder, as it ends>]\n"
               "                [--at x,y,z] [--on <number of the world>] [--players 16] [--gpu <part of its name> | --no-gpu]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  using namespace forge;
  std::filesystem::path scene, saved, save;
  net::QuicServer::Options door{.keys = net::stateFolder()};
  net::Host::Options options;
  std::string gpu;
  bool noGpu = false, placed = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (arg == "--scene") scene = value();
    else if (arg == "--world") saved = value();
    else if (arg == "--invitation") door.invitation = value();
    else if (arg == "--host") door.host = value();
    else if (arg == "--keys") door.keys = value();
    else if (arg == "--save") save = value();
    else if (arg == "--gpu") gpu = value();
    else if (arg == "--no-gpu") noGpu = true;
    else if (arg == "--port") {
      const int port = std::atoi(value().c_str());
      if (port < 1 || port > 65535) return usage();
      door.port = uint16_t(port);
    } else if (arg == "--players") {
      const int most = std::atoi(value().c_str());
      if (most < 1 || most > 1000) return usage();
      options.most = size_t(most);
    } else if (arg == "--on") {
      const int on = std::atoi(value().c_str());
      if (on < 0 || size_t(on) >= kMostWorlds) return usage();
      options.on = WorldId(on);
    } else if (arg == "--at") {
      if (std::sscanf(value().c_str(), "%lf,%lf,%lf", &options.spawn.x, &options.spawn.y, &options.spawn.z) != 3) return usage();
      placed = true;
    } else return usage();
  }
  if (scene.empty() == saved.empty() || door.invitation.empty() || door.host.empty()) return usage();
  for (const int signal : {SIGINT, SIGTERM}) std::signal(signal, [](int) { over = 1; });

  std::string error;
  std::shared_ptr<Compute> compute;
  if (!noGpu) {
    compute = Compute::open(gpu, error);
    std::fprintf(stderr, "LavaForgeServer: water on %s\n", compute ? compute->name().c_str() : ("the processor (" + error + ")").c_str());
  }
  std::unique_ptr<Simulation> world;
  if (!scene.empty()) {
    const char* parts = std::getenv("LAVA_FORGE_PARTS");
    SceneSpec spec{.scene = scene, .parts = parts ? parts : FORGE_PARTS};
    spec.water.late = LateWater::Wait;
    std::vector<std::string> skipped;
    world = Simulation::open(spec, compute, skipped, error);
    for (const std::string& what : skipped) std::fprintf(stderr, "LavaForgeServer: not in it: %s\n", what.c_str());
  } else {
    world = Simulation::load(saved, compute, error);
  }
  if (!world) {
    std::fprintf(stderr, "LavaForgeServer: %s\n", error.c_str());
    return 1;
  }
  if (options.on >= world->worlds()) {
    std::fprintf(stderr, "LavaForgeServer: there is no world %d, only %zu\n", int(options.on), world->worlds());
    return 1;
  }
  // Dropped from above, they land where there is ground.
  const double radius = world->settings(options.on).planetRadius;
  if (!placed && radius > 0) options.spawn = {0, radius + 1000, 0};
  else if (!placed) options.spawn = {0, 1000, 0};
  const Vec3 up = radius > 0 ? Vec3(normalized(options.spawn)) : Vec3{0, 1, 0};
  const DVec3 above = options.spawn + DVec3(up * (placed ? 2.0f : 0.0f));
  auto ground = world->groundAlong(above, up * -1.0f, options.on);
  // Or on what is built there.
  constexpr float kFall = 2000;
  if (const auto hit = world->cast(above, up * -kFall, options.on); hit.far < 1 && !hit.loose)
    if (const DVec3 top = above - DVec3(up * (hit.far * kFall)); !ground || length(top - above) < length(*ground - above)) ground = top;
  if (ground) options.spawn = *ground + DVec3(up * 0.3f);
  else if (!placed) options.spawn = {0, 1, 0};

  const auto server = net::QuicServer::open(door, error);
  if (!server) {
    std::fprintf(stderr, "LavaForgeServer: %s\n", error.c_str());
    return 1;
  }
  std::vector<net::Host::Person> people;
  if (!saved.empty()) people = net::readPeople(saved / "people", error);
  if (!error.empty()) {
    std::fprintf(stderr, "LavaForgeServer: %s\n", error.c_str());
    return 1;
  }
  {
    net::Host host(*world, options, std::move(people));
    std::fprintf(stderr, "LavaForgeServer: port %d, the invitation is %s\n", door.port, door.invitation.c_str());

    using Clock = std::chrono::steady_clock;
    constexpr auto kTick = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / kTickRate));
    auto next = Clock::now();
    std::map<EntityId, std::string> there;
    std::vector<Request> requests;
    while (!over) {
      requests.clear();
      while (auto link = server->next()) host.welcome(std::move(link));
      host.before(requests);
      const Changes& changes = world->step(requests);
      host.after(changes);
      if (!changes.waterFailure.empty()) std::fprintf(stderr, "LavaForgeServer: the water stopped: %s\n", changes.waterFailure.c_str());
      if (world->tick() % kTickRate == 0) {
        std::map<EntityId, std::string> now;
        for (const auto& guest : host.guests())
          if (guest.player) now[guest.player] = guest.name;
        for (const auto& [id, name] : now)
          if (!there.contains(id)) std::fprintf(stderr, "LavaForgeServer: %u is here (%zu)\n", id.index, now.size());
        for (const auto& [id, name] : there)
          if (!now.contains(id)) std::fprintf(stderr, "LavaForgeServer: %u is gone (%zu)\n", id.index, now.size());
        there = std::move(now);
      }
      next += kTick;
      // Too much for this machine, it goes slower and does not fall behind.
      if (const auto now = Clock::now(); next < now - 6 * kTick) next = now;
      std::this_thread::sleep_until(next);
    }
    people = host.people();
  }
  // The host has removed its players and released their crates. Only the
  // simulation advances to the save boundary, so nobody can join meanwhile.
  if (!save.empty()) {
    world->save(save);
    std::vector<std::string> saves;
    for (int i = 0; i < 600 && saves.empty(); ++i) {
      world->awaitWater();
      saves = world->step().saves;
    }
    if (saves.empty() || !saves[0].empty()) {
      std::fprintf(stderr, "LavaForgeServer: it could not be saved: %s\n", saves.empty() ? "it takes too long" : saves[0].c_str());
      return 1;
    }
    if (!net::writePeople(save / "people", std::move(people))) {
      std::fprintf(stderr, "LavaForgeServer: who was here could not be written to %s\n", save.c_str());
      return 1;
    }
    std::fprintf(stderr, "LavaForgeServer: saved to %s\n", save.c_str());
  }
  return 0;
}
