// W6: VolumeFlow's substeps on the GPU against the CPU reference. Lengths
// in metres, volumes in m³.
#include "headless_gpu.hpp"

#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/sdf.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>

using namespace cms;
using d3 = VolumeFlow::d3;
namespace {

struct Box {
  vec3 lo, hi;
  float sdf(const vec3& p) const { return sdf::box(p, 0.5f * (lo + hi), 0.5f * (hi - lo)); }
};

DensityFn carve(std::vector<Box> open) {
  return [open](const vec3& p) {
    float d = 1e9f;
    for (const auto& b : open) d = std::min(d, b.sdf(p));
    return -d;
  };
}

VolumeFlow::Settings fixedPoint(double h) {
  VolumeFlow::Settings s;
  s.spacing = h;
  s.drag = 0.5;
  s.quantum = GpuVolumeFlow::kQuantum;
  return s;
}

GpuVolumeFlow& gpu() {
  static GpuVolumeFlow device(test::headless().ctx);
  return device;
}

// On the GPU every amount is a whole number of quanta: the books balance
// exactly. The CPU reference moves any amount, and balances to rounding.
void checkBudget(const VolumeFlow& flow, bool exact) {
  if (exact) EXPECT_EQ(flow.stored() + flow.pending(), flow.added() + flow.exchanged());
  else EXPECT_NEAR(flow.stored() + flow.pending(), flow.added() + flow.exchanged(), 1e-9);
}

} // namespace

TEST(CmsVolumeGpu, APoolStaysAtRest) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  const auto density = carve({{vec3(0.0f), vec3(2.0f, 3.0f, 2.0f)}});
  VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
  flow.useGpu(&gpu());
  const double water = flow.fill({0, 0, 0}, {2, 1.5, 2});
  ASSERT_GT(water, 5.9);
  flow.advance(40); // 2 s
  checkBudget(flow, true);
  EXPECT_LT(flow.maxSpeed(), 1e-3);
  EXPECT_NEAR(flow.volume({0, 0, 0}, {2, 1.5, 2}), water, 1e-6) << "nothing left the pool";
  EXPECT_EQ(flow.stats().limited, 0u);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// The U-pipe of test_volume_flow.cpp: the far arm rises to the near one's
// level on the GPU as on the CPU.
TEST(CmsVolumeGpu, UPipeLevelsMatchTheReference) {
  REQUIRE_GPU();
  const auto density = carve({{vec3(-2, 0, -0.5f), vec3(-1, 4.5f, 0.5f)},
                              {vec3(1, 0, -0.5f), vec3(2, 4.5f, 0.5f)},
                              {vec3(-2, 0, -0.5f), vec3(2, 0.75f, 0.5f)}});
  const auto run = [&](bool onGpu) {
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
    if (onGpu) flow.useGpu(&gpu());
    flow.fill({-2, 0, -0.5}, {-1, 3.5, 0.5});
    flow.fill({-1, 0, -0.5}, {2, 0.75, 0.5});
    flow.advance(400); // 20 s
    checkBudget(flow, onGpu);
    EXPECT_EQ(flow.stats().limited, 0u);
    return std::pair{flow.volume({-2, 1, -0.5}, {-1, 4.5, 0.5}), flow.volume({1, 1, -0.5}, {2, 4.5, 0.5})};
  };
  const auto [cpuLeft, cpuRight] = run(false);
  const auto [gpuLeft, gpuRight] = run(true);
  EXPECT_NEAR(gpuLeft, gpuRight, 0.15) << "the arms level out";
  EXPECT_NEAR(gpuLeft, cpuLeft, 0.15);
  EXPECT_NEAR(gpuRight, cpuRight, 0.15);
}

// A block of water dropped into a basin: transport and settling move it
// all down, exactly, on both.
TEST(CmsVolumeGpu, AFallingBlockLandsAsOnTheReference) {
  REQUIRE_GPU();
  const auto density = carve({{vec3(-2, 0, -2), vec3(2, 6, 2)}});
  const auto run = [&](bool onGpu) {
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
    if (onGpu) flow.useGpu(&gpu());
    flow.fill({-0.5, 4, -0.5}, {0.5, 5, 0.5});
    flow.advance(60); // 3 s
    checkBudget(flow, onGpu);
    EXPECT_EQ(flow.stats().limited, 0u);
    return flow.volume({-2, 0, -2}, {2, 0.5, 2});
  };
  const double cpu = run(false), gpuLow = run(true);
  EXPECT_GT(gpuLow, 0.9) << "most of the cubic metre lies on the floor";
  EXPECT_NEAR(gpuLow, cpu, 0.1);
}

// test_volume_exchange.cpp's shaft: a lake at a fixed level fills the cave
// through the reservoir's boundary cells, spill and exchange.
TEST(CmsVolumeGpu, AShaftDrainsALakeAsOnTheReference) {
  REQUIRE_GPU();
  const Box lakeBox{vec3(-3, 2, -1), vec3(3, 6, 1)}, cave{vec3(-3, -1.5f, -1), vec3(3, 0.5f, 1)},
            shaft{vec3(-0.5f, 0, -0.5f), vec3(0.5f, 2.5f, 0.5f)};
  const DensityFn density = [&](const vec3& p) {
    return -std::min({lakeBox.sdf(p), cave.sdf(p), shaft.sdf(p)});
  };
  const VolumeFlow::Reservoir lake = [](const d3& p) -> std::optional<VolumeFlow::Standing> {
    if (std::abs(p[0]) > 3 || std::abs(p[2]) > 1) return std::nullopt;
    return VolumeFlow::Standing{7, 4 - p[1], p[1] - 2};
  };
  const auto run = [&](bool onGpu) {
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
    if (onGpu) flow.useGpu(&gpu());
    flow.setReservoir(lake);
    flow.activate({-3, -1.5, -1}, {3, 3, 1});
    double given = 0;
    for (int i = 0; i < 10; ++i) {
      flow.advance(20);
      for (const auto& [key, v] : flow.takeExchange()) {
        EXPECT_EQ(key, 7u);
        given += v;
      }
      checkBudget(flow, onGpu);
    }
    if (onGpu) EXPECT_EQ(given, flow.exchanged());
    else EXPECT_NEAR(given, flow.exchanged(), 1e-9);
    EXPECT_EQ(flow.stats().limited, 0u);
    return flow.stored();
  };
  const double cpu = run(false), onGpu = run(true);
  EXPECT_GT(onGpu, 0.9 * (6 * 2 * 2 + 1.5));
  EXPECT_NEAR(onGpu, cpu, 0.05 * cpu);
}

// Not a check: wall time per tick against active cells, CPU and GPU.
TEST(CmsVolumeGpu, BenchmarkByActiveCells) {
  REQUIRE_GPU();
  for (float half : {2.0f, 4.0f, 8.0f, 16.0f}) {
    const auto density = carve({{vec3(-half, 0, -half), vec3(half, 4, half)}});
    double ms[2] = {0, 0};
    size_t cellsWet = 0, bricks = 0;
    for (int onGpu = 0; onGpu < 2; ++onGpu) {
      VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
      if (onGpu) flow.useGpu(&gpu());
      // A dam break: half the tank full, 2 m deep.
      flow.fill({-half, 0, -half}, {0, 2, half});
      flow.advance(2); // warm up and allocate
      const auto start = std::chrono::steady_clock::now();
      flow.advance(20);
      ms[onGpu] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 20;
      cellsWet = size_t(flow.stored() / (0.25 * 0.25 * 0.25));
      bricks = flow.stats().bricks;
      checkBudget(flow, onGpu);
    }
    std::printf("volume flow: %zu wet cells, %zu bricks: CPU %.1f ms/tick, GPU %.1f ms/tick (%.1f MiB on device)\n",
                cellsWet, bricks, ms[0], ms[1], gpu().deviceBytes() / 1048576.0);
  }
}
