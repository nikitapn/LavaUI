// LavaForge's engine. The app starts it with --viewport and gets the frames;
// started by hand with a scene it draws for the agent alone, with no window
// and no compositor.
#include <execinfo.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <drm_fourcc.h>
#include <filesystem>

#include "agent.hpp"
#include "editor.hpp"
#include "player.hpp"
#include "forge/net/key.hpp"
#include "forge/net/quic.hpp"
#include <nprpc/nprpc.hpp>

namespace {

volatile std::sig_atomic_t over = 0;

int usage() {
  std::fprintf(stderr,
               "LavaForgeEngine --viewport <reference>        for LavaForge\n"
               "LavaForgeEngine --play --viewport <reference> for a program with a scene in it\n"
               "LavaForgeEngine --headless [--scene <scene.json>] [--world <saved folder>]\n"
               "                [--gpu /dev/dri/renderD128] [--size 1280x720] [--paused]\n"
               "Asked by text on 127.0.0.1:$LAVA_FORGE_AGENT_PORT (9877; 0 for nobody).\n");
  return 2;
}

/// Says where it went wrong, which the app passes on, and dies of it as it
/// would have. `addr2line -Cfpe LavaForgeEngine +0x...` makes lines of it.
void crashed(int signal) {
  constexpr char said[] = "LavaForgeEngine: crashed at\n";
  if (write(2, said, sizeof said - 1) < 0) _exit(1);
  std::array<void*, 64> way;
  backtrace_symbols_fd(way.data(), backtrace(way.data(), int(way.size())), 2);
  raise(signal);
}

void tellOfCrashes() {
  // The first call loads what it needs, which is no time for it later.
  std::array<void*, 1> none;
  backtrace(none.data(), 1);
  // Of its own, for when the stack is what ran out.
  static std::array<std::byte, 65536> room;
  stack_t stack{};
  stack.ss_sp = room.data(), stack.ss_size = room.size();
  sigaltstack(&stack, nullptr);
  struct sigaction how{};
  how.sa_handler = crashed, how.sa_flags = int(SA_RESETHAND) | SA_ONSTACK;
  for (const int signal : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) sigaction(signal, &how, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
  using namespace forge;
  std::string viewport, scene, saved, gpu;
  unsigned width = 1280, height = 720;
  bool headless = false, paused = false, play = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (arg == "--viewport") viewport = value();
    else if (arg == "--headless") headless = true;
    else if (arg == "--play") play = true;
    else if (arg == "--scene") scene = value();
    else if (arg == "--world") saved = value();
    else if (arg == "--gpu") gpu = value();
    else if (arg == "--paused") paused = true;
    else if (arg == "--size") {
      if (std::sscanf(value().c_str(), "%ux%u", &width, &height) != 2 || !width || !height || width > 8192 || height > 8192) return usage();
    } else return usage();
  }
  if (viewport.empty() != headless || (play && headless)) return usage();
  const pid_t parent = getppid();
  // The app goes, and nobody would say so.
  if (!headless && lf_die_with_parent(parent, SIGTERM) != 1) return 0;
  tellOfCrashes();
  for (const int signal : {SIGINT, SIGTERM}) std::signal(signal, [](int) { over = 1; });

  const char* parts = std::getenv("LAVA_FORGE_PARTS");
  Loop loop;
  if (play) {
    const auto going = [&] { return !over && getppid() == parent; };
    std::string error;
    const auto player = ScenePlayer::connect(loop, parts ? parts : FORGE_PARTS, viewport, error);
    if (!player) return std::fprintf(stderr, "LavaForgeEngine: %s\n", error.c_str()), 1;
    player->run(going);
    return 0;
  }
  Engine engine(parts ? parts : FORGE_PARTS);

  std::string error;
  const char* asked = std::getenv("LAVA_FORGE_AGENT_PORT");
  const int port = asked ? std::atoi(asked) : 9877;
  const std::unique_ptr<Agent> agent = port > 0 && port < 65536 ? Agent::listen(engine, uint16_t(port), error) : nullptr;
  if (agent) std::fprintf(stderr, "LavaForgeEngine: listening on 127.0.0.1:%d\n", port);
  else if (port > 0) {
    std::fprintf(stderr, "LavaForgeEngine: nobody can ask on port %d: %s\n", port, error.c_str());
    if (headless) return 1;
  }

  std::unique_ptr<Editor> editor;
  try {
    if (headless) {
      std::vector<std::string> nodes{gpu};
      if (gpu.empty()) {
        nodes.clear();
        for (const auto& entry : std::filesystem::directory_iterator("/dev/dri"))
          if (entry.path().filename().string().starts_with("renderD")) nodes.push_back(entry.path());
        // Rather one that no desktop runs on.
        const auto shown = [](const std::string& node) {
          char is = '0';
          if (std::FILE* f = std::fopen(("/sys/class/drm/" + std::filesystem::path(node).filename().string() + "/device/boot_vga").c_str(), "r"))
            is = char(std::fgetc(f)), std::fclose(f);
          return is == '1';
        };
        std::ranges::sort(nodes, {}, [&](const std::string& node) { return std::pair(shown(node), node); });
      }
      std::string why = "there is no GPU";
      for (const std::string& node : nodes) {
        try {
          const std::string device = engine.start(node, {DRM_FORMAT_MOD_LINEAR}, std::getenv("LAVA_FORGE_NO_RT") == nullptr);
          std::fprintf(stderr, "LavaForgeEngine: on %s (%s)\n", device.c_str(), node.c_str());
          break;
        } catch (const std::exception& wrong) {
          why = wrong.what();
        }
      }
      if (!engine.view()) throw std::runtime_error(why);
      engine.resize(width, height);
      const auto opened = [](const std::string& wrong) {
        if (!wrong.empty()) std::fprintf(stderr, "LavaForgeEngine: %s\n", wrong.c_str());
      };
      if (!scene.empty()) engine.openScene(scene, opened);
      else if (!saved.empty()) engine.openSave(saved, opened);
    } else if (!(editor = Editor::connect(loop, engine, viewport, error))) {
      throw std::runtime_error(error);
    }
  } catch (const std::exception& wrong) {
    std::fprintf(stderr, "LavaForgeEngine: %s\n", wrong.what());
    return 1;
  }
  // To compare pictures: nothing has moved yet.
  if (paused || std::getenv("LAVA_FORGE_START_PAUSED")) engine.setPaused(true);
  // The app's runtime, or one of its own as soon as it is asked for: there
  // can be only one.
  nprpc::Rpc* rpc = editor ? &editor->rpc() : nullptr;
  engine.setRoad([&rpc](const std::filesystem::path& invitation) -> Engine::Way {
    if (!rpc) rpc = nprpc::RpcBuilder().set_log_level(nprpc::LogLevel::error).build(), rpc->start_thread_pool(2);
    std::string error;
    net::Bytes key = net::playerKey(net::stateFolder() / "players", invitation, error);
    if (key.empty()) throw std::runtime_error(error);
    return {net::join(*rpc, invitation), std::move(key)};
  });
  if (agent) {
    std::vector<std::filesystem::path> content;
    std::error_code none;
    for (const auto& entry : std::filesystem::directory_iterator(FORGE_EXAMPLES, none))
      if (entry.is_directory()) content.push_back(entry.path());
    agent->setContent(std::move(content));
  }

  using Clock = std::chrono::steady_clock;
  constexpr auto kFrame = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / 60));
  auto last = Clock::now(), next = last + kFrame;
  while (!over && (headless || getppid() == parent)) {
    std::vector<pollfd> others;
    if (agent) agent->watch(others);
    // What was asked for runs in here, before the frame: a buffer that came
    // back with it can be drawn into.
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(next - Clock::now() + std::chrono::microseconds(999)).count();
    loop.wait(others, int(std::max<long>(0, left)));
    if (agent) agent->serve();
    const auto now = Clock::now();
    if (now < next) continue;
    engine.frame(std::chrono::duration<double>(now - last).count());
    last = now;
    next += kFrame;
    // After a stall it starts anew, rather than make up for all of it.
    if (next < now) next = now + kFrame;
  }
  // Said to a server while there is a way to say it.
  engine.close();
  if (!editor && rpc) rpc->destroy();
  editor.reset();
  return 0;
}
