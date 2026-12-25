// A scene in somebody else's window: the program with the window is this test.
// It starts the engine as LavaBakedScene does, gets the frames, and looks at
// them. Needs a GPU whose frames can be read here.
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <nprpc/nprpc.hpp>
#include <thread>

#include "forge/engine/gen/forge.hpp"

extern char** environ;

namespace {

namespace idl = lava::forge;
using namespace std::chrono_literals;

struct Window final : idl::IScenePlayerViewport_Servant {
  struct Buffer {
    idl::ForgeBufferLayout layout;
    const uint8_t* at = nullptr;
    size_t bytes = 0;
    int fd = -1;
  };
  std::mutex mutex;
  std::condition_variable came;
  std::string player, failed;
  std::map<uint32_t, std::map<uint32_t, Buffer>> sets;
  int frames = 0;
  uint32_t generation = 0;
  /// Of the last frame: red, green, blue and what is there at all, over all
  /// of it, 0 to 1.
  std::array<double, 4> mean{};
  bool readable = true;
  /// The next one is kept there, to be looked at: four bytes a point.
  std::string keep;

  ~Window() override {
    for (auto& [g, all] : sets)
      for (auto& [s, b] : all) {
        if (b.at) ::munmap(const_cast<uint8_t*>(b.at), b.bytes);
        ::close(b.fd);
      }
  }
  void Hello(nprpc::flat::Span<char> reference) override {
    const std::lock_guard lock(mutex);
    player.assign(reference.begin(), reference.end()), came.notify_all();
  }
  void AttachBuffer(uint32_t of, uint32_t slot, uint32_t, nprpc::UniqueFd fd, idl::flat::ForgeBufferLayout_Direct is) override {
    const std::lock_guard lock(mutex);
    Buffer b{{is.width(), is.height(), is.fourcc(), is.modifier(), is.planeOffset(), is.stride()}, nullptr, 0, ::fcntl(fd.get(), F_DUPFD_CLOEXEC, 0)};
    b.bytes = b.layout.planeOffset + size_t(b.layout.stride) * b.layout.height;
    void* at = ::mmap(nullptr, b.bytes, PROT_READ, MAP_SHARED, b.fd, 0);
    if (at == MAP_FAILED) readable = false;
    else b.at = static_cast<const uint8_t*>(at);
    sets[of][slot] = b;
  }
  void shown(uint32_t of, uint32_t slot) {
    const std::lock_guard lock(mutex);
    const Buffer& b = sets[of][slot];
    if (b.at) {
      dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
      ::ioctl(b.fd, DMA_BUF_IOCTL_SYNC, &sync);
      const bool bgr = b.layout.fourcc == DRM_FORMAT_ARGB8888 || b.layout.fourcc == DRM_FORMAT_XRGB8888;
      std::array<double, 4> sum{};
      int n = 0;
      std::vector<uint8_t> row(size_t(b.layout.width) * 4);
      for (uint32_t y = 0; y < b.layout.height; y += 4) {
        std::memcpy(row.data(), b.at + b.layout.planeOffset + size_t(y) * b.layout.stride, row.size());
        for (uint32_t x = 0; x < b.layout.width; x += 4, ++n) {
          const uint8_t* p = &row[x * 4];
          sum[0] += p[bgr ? 2 : 0], sum[1] += p[1], sum[2] += p[bgr ? 0 : 2], sum[3] += p[3];
        }
      }
      for (size_t i = 0; i < 4; ++i) mean[i] = sum[i] / n / 255;
      if (!keep.empty()) {
        std::ofstream out(std::exchange(keep, {}), std::ios::binary);
        for (uint32_t y = 0; y < b.layout.height; ++y) out.write(reinterpret_cast<const char*>(b.at + b.layout.planeOffset + size_t(y) * b.layout.stride), b.layout.width * 4);
      }
      sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
      ::ioctl(b.fd, DMA_BUF_IOCTL_SYNC, &sync);
    }
    generation = of, ++frames, came.notify_all();
  }
  void Present(uint32_t of, uint32_t slot, nprpc::UniqueFd done) override {
    pollfd p{done.get(), POLLIN, 0};
    ::poll(&p, 1, 2000);
    shown(of, slot);
  }
  void PresentFinished(uint32_t of, uint32_t slot) override { shown(of, slot); }
  void Failed(nprpc::flat::Span<char> why) override {
    const std::lock_guard lock(mutex);
    failed.assign(why.begin(), why.end());
  }
};

std::string gpu() {
  if (const char* asked = std::getenv("FORGE_GPU")) return asked;
  std::vector<std::pair<char, std::string>> all;
  std::error_code none;
  for (const auto& entry : std::filesystem::directory_iterator("/dev/dri", none)) {
    const std::string name = entry.path().filename().string();
    if (!name.starts_with("renderD")) continue;
    // Rather one that no desktop runs on.
    char shown = '0';
    std::ifstream("/sys/class/drm/" + name + "/device/boot_vga") >> shown;
    all.emplace_back(shown, entry.path());
  }
  std::ranges::sort(all);
  return all.empty() ? "" : all[0].second;
}

struct InAWindow : testing::Test {
  static inline nprpc::Rpc* rpc = nullptr;
  static inline nprpc::Poa* poa = nullptr;
  Window window;
  pid_t engine = 0;
  std::unique_ptr<nprpc::ObjectPtr<idl::ScenePlayer>> player;

  void SetUp() override {
    if (gpu().empty()) GTEST_SKIP() << "no GPU";
    if (!rpc) {
      rpc = nprpc::RpcBuilder().set_log_level(nprpc::LogLevel::warn).build();
      rpc->start_thread_pool(2);
      poa = rpc->create_poa().with_max_objects(8).with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent).build();
    }
    const std::string self = poa->activate_object(&window, nprpc::ObjectActivationFlags::shm).to_string();
    const char* args[] = {FORGE_ENGINE, "--play", "--viewport", self.c_str(), nullptr};
    ASSERT_EQ(::posix_spawn(&engine, FORGE_ENGINE, nullptr, nullptr, const_cast<char**>(args), environ), 0);
    ASSERT_TRUE(until([&] { return !window.player.empty(); })) << "it never said hello";
    nprpc::Object* there = nprpc::Object::from_string(window.player);
    ASSERT_TRUE(there && there->select_endpoint());
    there->set_timeout(20000);
    player = std::make_unique<nprpc::ObjectPtr<idl::ScenePlayer>>(nprpc::narrow<idl::ScenePlayer>(there));
    ASSERT_TRUE(*player);
  }
  void TearDown() override {
    if (engine > 0) {
      ::kill(engine, SIGTERM);
      int status = -1;
      ::waitpid(engine, &status, 0);
      EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "it did not go quietly: " << status;
    }
  }
  bool until(const std::function<bool()>& is, std::chrono::milliseconds patience = 20s) {
    std::unique_lock lock(window.mutex);
    return window.came.wait_for(lock, patience, is);
  }
  /// So many frames later.
  std::array<double, 4> after(int frames) {
    std::unique_lock lock(window.mutex);
    const int then = window.frames + frames;
    EXPECT_TRUE(window.came.wait_for(lock, 10s, [&] { return window.frames >= then - 1; }));
    if (const char* folder = std::getenv("FORGE_FRAMES")) window.keep = std::string(folder) + "/frame" + std::to_string(then) + ".raw";
    EXPECT_TRUE(window.came.wait_for(lock, 10s, [&] { return window.frames >= then; })) << "no frames come";
    return window.mean;
  }
  int frames() {
    const std::lock_guard lock(window.mutex);
    return window.frames;
  }
  void start(const std::string& scene, const std::string& camera = "", uint32_t w = 0, uint32_t h = 0) {
    const std::vector<uint64_t> linear{DRM_FORMAT_MOD_LINEAR};
    (*player)->Start(gpu(), {linear.data(), linear.data() + linear.size()}, scene, camera, w, h);
  }
};

TEST_F(InAWindow, TheLampOfTheLockScreen) {
  start(FORGE_EXAMPLES "/ForgeDemo/lock_lamp.json", "LockScreen");
  const auto calm = after(20);
  {
    const std::lock_guard lock(window.mutex);
    ASSERT_EQ(window.sets[1].size(), 3u);
    EXPECT_EQ(window.sets[1][0].layout.width, 420u);
    EXPECT_EQ(window.sets[1][0].layout.height, 760u);
  }
  if (window.readable) {
    std::printf("[player] the lamp: %.3f %.3f %.3f, %.3f of it is there\n", calm[0], calm[1], calm[2], calm[3]);
    EXPECT_GT(calm[3], 0.05);
    EXPECT_LT(calm[3], 0.8) << "nothing is behind the lamp";
    (*player)->Trigger("flare");
    const auto flared = after(8);
    const auto redder = [](const std::array<double, 4>& m) { return m[0] / m[1]; };
    std::printf("[player] red by green: %.3f, and %.3f while it flares\n", redder(calm), redder(flared));
    EXPECT_GT(redder(flared), redder(calm) * 1.03);
    after(110);
    EXPECT_LT(redder(after(1)), redder(calm) * 1.03) << "it is over";
    (*player)->SetVec4("waxColor", 0.05f, 1, 0.1f, 1);
    const auto green = after(8);
    EXPECT_GT(green[1] / green[0], 1.2 * calm[1] / calm[0]);
  } else {
    std::printf("[player] frames of this GPU cannot be read here: only counted\n");
  }
  (*player)->SetFloat("nobody", 1), (*player)->SetFloat("Nobody.scale", 1), (*player)->SetFloat("heater", NAN);

  (*player)->SetPaused(true);
  std::this_thread::sleep_for(200ms);
  const int then = frames();
  // It looks about once a second even so.
  std::this_thread::sleep_for(2500ms);
  EXPECT_EQ(frames(), then);
  (*player)->SetPaused(false);
  after(5);

  (*player)->SetMaxFps(10);
  after(2);
  const int slow = frames();
  std::this_thread::sleep_for(1s);
  EXPECT_NEAR(frames() - slow, 10, 3);
  (*player)->SetMaxFps(0);

  (*player)->Resize(200, 300);
  ASSERT_TRUE(until([&] { return window.generation == 2; }));
  EXPECT_EQ(window.sets[2][0].layout.width, 200u);
}

/// By their names, with what hangs on them, in the space of what they hang on.
TEST_F(InAWindow, ThingsAreMovedByName) {
  const auto file = std::filesystem::temp_directory_path() / ("forge-player-" + std::to_string(getpid()) + ".json");
  std::ofstream(file) << R"({"version": 1, "parameters": [{"name": "size", "target": "Table.scale", "min": 1, "max": 2}], "nodes": [
    {"id": 1, "parent": -1, "name": "Table", "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [2, 2, 2], "color": [1, 1, 1, 1]},
    {"id": 2, "parent": 1, "name": "Red", "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1], "color": [1, 0, 0, 1], "emissive": 1, "mesh": {"primitive": {"_0": "cube"}}},
    {"id": 3, "parent": -1, "name": "Eye", "position": [0, 0, 10], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1], "color": [1, 1, 1, 1],
     "camera": {"fovDegrees": 45, "near": 0.1, "far": 100, "width": 128, "height": 128, "transparent": true}}]})";
  start(file.string());
  std::filesystem::remove(file);
  after(1);
  if (!window.readable) GTEST_SKIP() << "frames of this GPU cannot be read here";
  // It is still until something is set, so each is a frame of its own.
  const auto now = [&](const std::function<void()>& set) {
    std::unique_lock lock(window.mutex);
    const int then = window.frames;
    lock.unlock();
    set();
    EXPECT_TRUE(until([&] { return window.frames > then; }, 5s));
    std::this_thread::sleep_for(100ms);
    const std::lock_guard again(window.mutex);
    return window.mean[3];
  };
  const double usual = window.mean[3];
  EXPECT_GT(usual, 0.02);
  const int still = frames();
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(frames(), still) << "nothing moves, and nothing is drawn";
  const double small = now([&] { (*player)->SetFloat("Table.scale", 1); });
  EXPECT_NEAR(small / usual, 0.25, 0.08) << "what is on it is smaller too";
  EXPECT_NEAR(now([&] { (*player)->SetFloat("size", 900); }), usual, 0.01) << "no more than the scene lets it";
  EXPECT_LT(now([&] { (*player)->SetVec4("Table.position", 100, 0, 0, 0); }), 0.001) << "and goes with it";
  EXPECT_NEAR(now([&] { (*player)->SetVec4("Table.position", 0, 0, 0, 0); }), usual, 0.01);
  EXPECT_LT(now([&] { (*player)->SetVec4("Red.position", 50, 0, 0, 0); }), 0.001);
  EXPECT_NEAR(now([&] { (*player)->SetVec4("Red.position", 0, 0, 0, 0); }), usual, 0.01);
  EXPECT_LT(now([&] { (*player)->SetFloat("Eye.fov", 90); }), usual * 0.5);
  EXPECT_GT(now([&] { (*player)->SetBool("Eye.transparent", false); }), 0.99);
}

TEST_F(InAWindow, WhatIsNoSceneIsSaid) {
  try {
    start("/none/scene.json");
    FAIL();
  } catch (const idl::EngineFailure& wrong) {
    EXPECT_NE(std::string(wrong.message).find("scene.json"), std::string::npos) << wrong.message;
  }
  start(FORGE_EXAMPLES "/ForgeDemo/lock_lamp.json");
  after(2);
}

}  // namespace
