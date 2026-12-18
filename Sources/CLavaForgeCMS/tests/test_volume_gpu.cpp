#include "voxel/cms/water_pages.hpp"
// W6: VolumeFlow's substeps on the GPU against the CPU reference. Lengths
// in metres, volumes in m³.
#include "headless_gpu.hpp"

#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/volume_surface.hpp"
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

class CmsVolumeGpu : public ::testing::Test {
protected:
  static inline std::unique_ptr<GpuVolumeFlow> solver;
  static GpuVolumeFlow& gpu() {
    if (!solver) solver = std::make_unique<GpuVolumeFlow>(test::headless().ctx);
    return *solver;
  }
  static void TearDownTestSuite() { solver.reset(); }
};

// On the GPU every amount is a whole number of quanta: the books balance
// exactly. The CPU reference moves any amount, and balances to rounding.
void checkBudget(const VolumeFlow& flow, bool exact) {
  if (exact) EXPECT_EQ(flow.stored() + flow.pending(), flow.added() + flow.exchanged());
  else EXPECT_NEAR(flow.stored() + flow.pending(), flow.added() + flow.exchanged(), 1e-9);
}

} // namespace

TEST_F(CmsVolumeGpu, ResidentGrowthAndSnapshotPreserveState) {
  REQUIRE_GPU();
  GpuVolumeFlow device(test::headless().ctx);
  VolumeFlow flow(carve({{vec3(-16, -12, -16), vec3(16, 24, 16)}}),
                  VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(1));
  flow.useGpu(&device, true);
  // A full 8³ brick holds 2^33 quanta, beyond a single uint.
  ASSERT_EQ(flow.fill({0,0,0}, {8,8,8}), 512);
  flow.advance(3);
  const auto before = device.deviceBytes();
  flow.activate({30,30,30}, {56,56,56});
  flow.advance(2);
  ASSERT_GT(device.deviceBytes(), before);
  const double mass = flow.stored(), peak = flow.maxSpeed(), rms = flow.rmsSpeed();
  EXPECT_EQ(mass, 512);
  EXPECT_GT(peak, 0);
  EXPECT_GT(rms, 0);
  EXPECT_LE(device.lastReadbackBytes(), 2 * (28 + 88 * flow.brickCount()));
  flow.syncCells();
  EXPECT_GT(device.lastReadbackBytes(), 2 * (28 + 88 * flow.brickCount()));
  EXPECT_EQ(flow.stored(), mass);
  EXPECT_NEAR(flow.maxSpeed(), peak, 1e-5);
  EXPECT_NEAR(flow.rmsSpeed(), rms, 1e-5);
  flow.advance(2);
  flow.setDensity(carve({{vec3(-16,-12,-16), vec3(16,24,16)}, {vec3(25), vec3(35)}}),
                  {25,25,25}, {35,35,35});
  flow.advance(1);
  checkBudget(flow, true);
  flow.useGpu(nullptr);
  EXPECT_EQ(flow.stored(), mass);
}

TEST_F(CmsVolumeGpu, ReclassifyingOneResidentBrickBooksItsWaterOnce) {
  REQUIRE_GPU();
  VolumeFlow flow(carve({{vec3(-8,0,0), vec3(8,40,8)}}),
                  VolumeFlow::uniform({0,-9.81,0}), fixedPoint(1));
  flow.useGpu(&gpu(), true);
  ASSERT_GT(flow.fill({-8,0,0}, {8,4,8}), 0);
  flow.advance(3);
  flow.setReservoir([](const d3& p) -> std::optional<VolumeFlow::Standing> {
    if (p[0] < 0) return std::nullopt;
    return VolumeFlow::Standing{12, 4 - p[1], p[1]};
  }, [](const d3& lo, const d3&) { return lo[0] >= 0 && lo[1] == 0 && lo[2] == 0; });
  flow.advance(1);
  EXPECT_LT(flow.takeExchange().at(12), -200);
  EXPECT_LT(gpu().lastReadbackBytes(), 2 * 512 * 24);
  checkBudget(flow, true);
  flow.advance(1);
  checkBudget(flow, true);
  const auto held = flow.stored();
  flow.syncCells();
  EXPECT_EQ(flow.stored(), held);
}

TEST_F(CmsVolumeGpu, DenseRunoffPreservesEveryTrade) {
  REQUIRE_GPU();
  VolumeFlow flow(carve({{vec3(-16,0,-16), vec3(16,48,16)}}),
                  VolumeFlow::uniform({0,-9.81,0}), fixedPoint(1));
  flow.useGpu(&gpu(), true);
  const double poured = flow.fill({-16,0,-16}, {16,1,16});
  flow.setRunoff([](const d3& p) -> std::optional<u32> { return p[0] < 0 ? 3 : 4; });
  flow.advance(1);
  const auto trades = flow.takeExchange();
  EXPECT_EQ(trades.at(3), -poured/2);
  EXPECT_EQ(trades.at(4), -poured/2);
  EXPECT_GT(gpu().lastReadbackBytes(), 28 + 88 * flow.brickCount());
  checkBudget(flow, true);
}

TEST_F(CmsVolumeGpu, RunoffVisitsWetCellsAcrossBrickBoundaries) {
  REQUIRE_GPU();
  // A single layer across four bricks. Turning on runoff after the
  // first tick must drain all four even when the halo is already dry.
  VolumeFlow flow(carve({{vec3(-1, 0, -1), vec3(1, 40, 1)}}),
                  VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(1));
  flow.useGpu(&gpu(), true);
  const double poured = flow.fill({-1, 0, -1}, {1, 1, 1});
  ASSERT_GT(poured, 0);
  flow.advance(1);
  EXPECT_EQ(flow.stats().liquid, 4u);
  EXPECT_EQ(flow.stored(), poured);
  flow.setRunoff([](const d3&) -> std::optional<u32> { return 7; });
  flow.advance(1);
  EXPECT_EQ(flow.takeExchange().at(7), -poured);
  EXPECT_EQ(flow.stored(), 0);
  flow.advance(1);
  EXPECT_EQ(flow.stats().liquid, 0u);
  checkBudget(flow, true);
}

TEST_F(CmsVolumeGpu, DryGrowthKeepsConvergedPressureAndPourRestartsIt) {
  REQUIRE_GPU();
  VolumeFlow flow(carve({{vec3(0.0f), vec3(2, 4, 2)}}),
                  VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
  flow.useGpu(&gpu(), true);
  flow.fill({0, 0, 0}, {2, 1.5, 2});
  flow.advance(1);
  ASSERT_EQ(flow.stats().substeps, 1u);
  const auto cold = flow.stats().iterations;
  flow.advance(1);
  const auto warm = flow.stats().iterations;
  EXPECT_LT(warm, cold);
  flow.advance(20);
  const auto before = flow.brickCount();
  flow.activate({20, 20, 20}, {22, 22, 22});
  ASSERT_GT(flow.brickCount(), before);
  flow.advance(1);
  EXPECT_LT(flow.stats().iterations, warm);
  EXPECT_LT(flow.stats().residual, 1e-4);
  EXPECT_LT(flow.maxSpeed(), 1e-3);

  ASSERT_GT(flow.fill({0, 1.5, 0}, {2, 2, 2}), 0);
  flow.advance(1);
  EXPECT_EQ(flow.stats().iterations, cold);
  checkBudget(flow, true);
}

TEST_F(CmsVolumeGpu, RestrictionPathsAgreeAcrossBrickBoundaries) {
  REQUIRE_GPU();
  // A dam at x=0 with water spanning negative and positive y and z.
  // Exercise all six stencil directions and both buffer swaps repeatedly.
  const auto density = carve({{vec3(-3, -1, -2), vec3(3, 3, 2)}});
  const auto discharge = [&](GpuVolumeFlow& device) {
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
    flow.useGpu(&device);
    flow.fill({-3, -1, -2}, {0, 1, 2});
    flow.advance(10);
    checkBudget(flow, true);
    EXPECT_GT(flow.stats().substeps, 10u);
    return flow.volume({0, -1, -2}, {3, 3, 2});
  };
  GpuVolumeFlow shared(test::headless().ctx, false);
  const double reference = discharge(shared);
  EXPECT_GT(reference, 0.0);
  // Subgroup arithmetic may sum the fine residuals in a different order.
  EXPECT_NEAR(discharge(gpu()), reference, 0.01 * reference);
}

TEST_F(CmsVolumeGpu, APoolStaysAtRest) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  const auto density = carve({{vec3(0.0f), vec3(2.0f, 3.0f, 2.0f)}});
  VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
  flow.useGpu(&gpu(), true);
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
TEST_F(CmsVolumeGpu, UPipeLevelsMatchTheReference) {
  REQUIRE_GPU();
  const auto density = carve({{vec3(-2, 0, -0.5f), vec3(-1, 4.5f, 0.5f)},
                              {vec3(1, 0, -0.5f), vec3(2, 4.5f, 0.5f)},
                              {vec3(-2, 0, -0.5f), vec3(2, 0.75f, 0.5f)}});
  const auto run = [&](bool onGpu) {
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
    if (onGpu) flow.useGpu(&gpu(), true);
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
TEST_F(CmsVolumeGpu, AFallingBlockLandsAsOnTheReference) {
  REQUIRE_GPU();
  const auto density = carve({{vec3(-2, 0, -2), vec3(2, 6, 2)}});
  const auto run = [&](bool onGpu) {
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
    if (onGpu) flow.useGpu(&gpu(), true);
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
TEST_F(CmsVolumeGpu, AShaftDrainsALakeAsOnTheReference) {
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
    if (onGpu) flow.useGpu(&gpu(), true);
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
TEST_F(CmsVolumeGpu, BenchmarkByActiveCells) {
  REQUIRE_GPU();
  for (float half : {2.0f, 4.0f, 8.0f, 16.0f}) {
    const auto density = carve({{vec3(-half, 0, -half), vec3(half, 4, half)}});
    double ms[2] = {0, 0};
    size_t cellsWet = 0, bricks = 0;
    u32 substeps = 0, sweeps = 0;
    for (int onGpu = 0; onGpu < 2; ++onGpu) {
      VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(0.25));
      if (onGpu) flow.useGpu(&gpu(), true);
      // A dam break: half the tank full, 2 m deep.
      flow.fill({-half, 0, -half}, {0, 2, half});
      flow.advance(2); // warm up and allocate
      const auto start = std::chrono::steady_clock::now();
      flow.advance(20);
      ms[onGpu] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 20;
      cellsWet = size_t(flow.stored() / (0.25 * 0.25 * 0.25));
      bricks = flow.stats().bricks;
      substeps = flow.stats().substeps;
      sweeps = flow.stats().iterations;
      checkBudget(flow, onGpu);
    }
    std::printf("volume flow: %zu wet cells, %zu bricks: CPU %.1f ms/tick, GPU %.1f ms/tick (%u substeps, %u fine sweeps over 20 ticks, %.1f MiB on device, %.1f KiB/tick readback)\n",
                cellsWet, bricks, ms[0], ms[1], substeps, sweeps, gpu().deviceBytes() / 1048576.0, gpu().lastReadbackBytes() / (20.0 * 1024));
  }
}

// A long sloped dead-end tunnel carved from a tilted lake fills without
// pressure/velocity blowup when the water hits the dead end, and settles.
static void checkTunnel(GpuVolumeFlow& device, bool deep) {
  const vec3 up = hlslpp::normalize(vec3(0.35f, 0.88f, 0.32f));
  const vec3 right = hlslpp::normalize(hlslpp::cross(up, vec3(0, 0, 1)));
  const vec3 fwd = hlslpp::cross(right, up);
  const auto toWorld = [&](float x, float y, float z) { return right * x + up * y + fwd * z; };
  const auto heightOf = [&](const vec3& p) { return float(hlslpp::dot(p, up)); };
  const auto bedOf = [&](const vec3& p) {
    const float x = float(hlslpp::dot(p, right));
    const float z = float(hlslpp::dot(p, fwd));
    return 0.025f * (x * x + z * z) - 4.0f;
  };
  const VolumeFlow::Reservoir lake = [=](const d3& pd) -> std::optional<VolumeFlow::Standing> {
    const vec3 p{float(pd[0]), float(pd[1]), float(pd[2])};
    const float bed = bedOf(p);
    if (bed >= 0.0f) return std::nullopt;
    const float y = heightOf(p);
    return VolumeFlow::Standing{1, double(0.0f - y), double(y - (bed - 4.0f))};
  };

  std::vector<vec3> pits;
  for (int i = 0; i < (deep ? 8 : 6); ++i)
    pits.push_back(toWorld(12.0f + i * 9.0f, -2.0f - i * (deep ? 9.5f : 4.5f), 0.0f));
  const float pitR = deep ? 12.0f : 9.0f;
  const DensityFn density = [=](const vec3& p) {
    float d = heightOf(p) - bedOf(p);
    for (const vec3& c : pits) d = std::max(d, pitR - float(hlslpp::length(p - c)));
    return d;
  };

  VolumeFlow::Settings set;
  set.spacing = 1.0;
  set.drag = 0.2;
  set.quantum = GpuVolumeFlow::kQuantum;
  VolumeFlow flow(density, VolumeFlow::uniform({-9.81 * up.x, -9.81 * up.y, -9.81 * up.z}), set);
  flow.useGpu(&device, true);
  flow.setReservoir(lake);
  const vec3 p0 = toWorld(12.0f, -2.0f, 0.0f);
  flow.activate({p0.x - 12, p0.y - 12, p0.z - 12}, {p0.x + 12, p0.y + 12, p0.z + 12});

  // A deeper column can hit the safety cap during the initial impact.
  // Once full it used to repeatedly accelerate back to 60 m/s.
  size_t limited = 0;
  double peakRms = 0;
  for (int step = 1; step <= (deep ? 1200 : 600); ++step) {
    flow.advance(1);
    if (!deep || step > 900) limited += flow.stats().limited;
    if (deep && step > 900) peakRms = std::max(peakRms, flow.rmsSpeed());
  }
  checkBudget(flow, true);
  EXPECT_EQ(limited, 0u);
  EXPECT_GT(flow.stats().liquid, 10000u);
  EXPECT_GT(flow.stored(), deep ? 39000.0 : 10000.0);
  EXPECT_LT(flow.rmsSpeed(), 0.25);
  if (deep) { EXPECT_LT(peakRms, 0.15); }
}

TEST_F(CmsVolumeGpu, SlopedTunnelFillsAndSettlesWithoutBlowup) {
  REQUIRE_GPU();
  checkTunnel(gpu(), false);
}

TEST_F(CmsVolumeGpu, DeepTunnelStaysCalmAfterFilling) {
  REQUIRE_GPU();
  checkTunnel(gpu(), true);
}

// The first `bytes` of a draw's buffer, as the renderer would see them
// after its semaphore: header, vertices, indices and grid texels.
static std::vector<u32> drawWords(const GpuFloodDraw& draw, VkDeviceSize bytes) {
  const auto& ctx = test::headless().ctx;
  std::vector<u32> words;
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = bytes;
  bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buffer;
  EXPECT_EQ(vkCreateBuffer(ctx.device, &bi, nullptr, &buffer), VK_SUCCESS);
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(ctx.device, buffer, &req);
  VkPhysicalDeviceMemoryProperties props;
  vkGetPhysicalDeviceMemoryProperties(ctx.physical, &props);
  constexpr auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  for (; ai.memoryTypeIndex < props.memoryTypeCount; ++ai.memoryTypeIndex)
    if ((req.memoryTypeBits & (1u << ai.memoryTypeIndex)) &&
        (props.memoryTypes[ai.memoryTypeIndex].propertyFlags & host) == host) break;
  VkDeviceMemory mem;
  EXPECT_EQ(vkAllocateMemory(ctx.device, &ai, nullptr, &mem), VK_SUCCESS);
  EXPECT_EQ(vkBindBufferMemory(ctx.device, buffer, mem, 0), VK_SUCCESS);
  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pi.queueFamilyIndex = ctx.queueFamily;
  VkCommandPool pool;
  EXPECT_EQ(vkCreateCommandPool(ctx.device, &pi, nullptr, &pool), VK_SUCCESS);
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool = pool;
  alloc.commandBufferCount = 1;
  VkCommandBuffer cmd;
  EXPECT_EQ(vkAllocateCommandBuffers(ctx.device, &alloc, &cmd), VK_SUCCESS);
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  EXPECT_EQ(vkBeginCommandBuffer(cmd, &begin), VK_SUCCESS);
  VkBufferCopy copy{0,0,bytes};
  vkCmdCopyBuffer(cmd, draw.buffer, buffer, 1, &copy);
  VkMemoryBarrier hostRead{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  hostRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  hostRead.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                       1, &hostRead, 0, nullptr, 0, nullptr);
  EXPECT_EQ(vkEndCommandBuffer(cmd), VK_SUCCESS);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
  si.waitSemaphoreCount = si.commandBufferCount = 1;
  si.pWaitSemaphores = &draw.ready;
  si.pWaitDstStageMask = &wait;
  si.pCommandBuffers = &cmd;
  EXPECT_EQ(vkQueueSubmit(ctx.queue, 1, &si, VK_NULL_HANDLE), VK_SUCCESS);
  EXPECT_EQ(vkQueueWaitIdle(ctx.queue), VK_SUCCESS);
  void* mapped;
  if (vkMapMemory(ctx.device, mem, 0, bytes, 0, &mapped) == VK_SUCCESS) {
    words.assign(static_cast<const u32*>(mapped), static_cast<const u32*>(mapped) + bytes / 4);
    vkUnmapMemory(ctx.device, mem);
  }
  vkDestroyCommandPool(ctx.device, pool, nullptr);
  vkDestroyBuffer(ctx.device, buffer, nullptr);
  vkFreeMemory(ctx.device, mem, nullptr);
  return words;
}

// Exercise the same semaphore handoff as the renderer, but inspect the
// generated indirect command, vertex/index ranges and texels on the host.
TEST_F(CmsVolumeGpu, SurfaceAndGridMatchAcrossBrickSeams) {
  REQUIRE_GPU();
  const auto& ctx = test::headless().ctx;
  const int errors = test::gValidationErrors;
  VolumeFlow flow(carve({{vec3(-3,-2,-3),vec3(3,4,3)}}), VolumeFlow::uniform({0,-9.81,0}), fixedPoint(0.5));
  flow.useGpu(&gpu(), true);
  flow.fill({-3,-2,-3}, {3,1,3});
  flow.advance(2);
  auto draw = gpu().draw(flow, vec3(0), ctx.queueFamily);
  ASSERT_TRUE(draw);
  const auto mesh = volumeSurface(flow);
  const auto grid = volumeGrid(flow);
  ASSERT_EQ(draw->grid.cells, grid.cells);
  ASSERT_EQ(draw->grid.origin, grid.origin);
  ASSERT_EQ(draw->grid.tiles, grid.tiles);
  const VkDeviceSize bytes = draw->gridOffset + grid.rgba.size();
  const std::vector<u32> data = drawWords(*draw, bytes);
  ASSERT_EQ(data.size(), bytes / 4);
  const auto* words = data.data();
  const auto* vertices = reinterpret_cast<const float*>(words + 8);
  const auto* indices = words + draw->indexOffset / 4;
  EXPECT_EQ(words[0], mesh.indices.size());
  EXPECT_EQ(words[1], 1u);
  EXPECT_EQ(words[2] | words[3] | words[4], 0u);
  EXPECT_EQ(std::memcmp(words + draw->gridOffset / 4, grid.rgba.data(), grid.rgba.size()), 0);
  double area = 0;
  for (u32 k = 0; k < words[0]; k += 3) {
    vec3 p[3];
    for (u32 j = 0; j < 3; ++j) {
      const u32 id = indices[k+j];
      ASSERT_LT(id, words[5]);
      const auto* v = vertices + id*8;
      p[j] = vec3(v[0], v[1], v[2]);
      EXPECT_NEAR(v[1], 1, 1e-4);
      EXPECT_NEAR(v[4], 1, 1e-4);
    }
    const vec3 n = hlslpp::cross(p[1]-p[0], p[2]-p[0]);
    EXPECT_GT(float(n.y), 0);
    area += float(n.y) * 0.5;
  }
  EXPECT_GE(area, 36);
  draw.reset();
  flow.advance(1);
  checkBudget(flow, true);
  EXPECT_EQ(test::gValidationErrors, errors);
}

// A coarse core (adaptive grid, A1) is full water read across from the
// fine bricks beside it, never meshed: the surface and optical grid come
// out as for the same tank solved fine throughout, on both paths. Read as
// air, the coarse bricks drew a seam along every level change.
TEST_F(CmsVolumeGpu, ACoarseCoreDrawsAsAFineOne) {
  REQUIRE_GPU();
  const auto& ctx = test::headless().ctx;
  const auto make = [](bool coarse) {
    VolumeFlow flow(carve({{vec3(0, 0, 0), vec3(32, 40, 32)}}), VolumeFlow::uniform({0, -9.81, 0}), fixedPoint(1));
    flow.fill({0, 0, 0}, {32, 28, 32});
    flow.advance(0);
    if (coarse) EXPECT_TRUE(flow.coarsen(1, {0, 0, 0}) && flow.coarsen(1, {2, 0, 2}));
    return flow;
  };
  VolumeFlow fine = make(false), coarse = make(true);
  const auto sorted = [](const VolumeSurface& m) {
    std::vector<std::array<float, 3>> p;
    for (const auto& v : m.positions) p.push_back({float(v.x), float(v.y), float(v.z)});
    std::sort(p.begin(), p.end());
    return p;
  };
  const VolumeSurface fineMesh = volumeSurface(fine), coarseMesh = volumeSurface(coarse);
  EXPECT_GT(fineMesh.indices.size(), 0u);
  EXPECT_EQ(coarseMesh.indices.size(), fineMesh.indices.size());
  EXPECT_EQ(sorted(coarseMesh), sorted(fineMesh));
  const VolumeGrid fineGrid = volumeGrid(fine), coarseGrid = volumeGrid(coarse);
  ASSERT_EQ(coarseGrid.cells, fineGrid.cells);
  EXPECT_EQ(coarseGrid.rgba, fineGrid.rgba);
  EXPECT_FALSE(volumeCubes(coarse).indices.empty());

  coarse.useGpu(&gpu(), true);
  coarse.advance(1);
  auto draw = gpu().draw(coarse, vec3(16, 20, 16), ctx.queueFamily);
  ASSERT_TRUE(draw);
  const VolumeSurface mesh = volumeSurface(coarse);
  const VolumeGrid grid = volumeGrid(coarse);
  EXPECT_EQ(mesh.indices.size(), fineMesh.indices.size());
  ASSERT_EQ(draw->grid.cells, grid.cells);
  const std::vector<u32> words = drawWords(*draw, draw->gridOffset + grid.rgba.size());
  ASSERT_EQ(words.size(), (draw->gridOffset + grid.rgba.size()) / 4);
  EXPECT_EQ(words[0], mesh.indices.size());
  EXPECT_EQ(std::memcmp(words.data() + draw->gridOffset / 4, grid.rgba.data(), grid.rgba.size()), 0);
  draw.reset();
  coarse.useGpu(nullptr);
}

TEST_F(CmsVolumeGpu, OnlyExposedGroundFilmsDisperse) {
  REQUIRE_GPU();
  for (bool onGpu : {false,true}) {
    auto settings = fixedPoint(1);
    settings.filmLifetime = 0.2;
    const auto gravity = VolumeFlow::uniform({0,-9.81,0});
    const auto density = carve({{vec3(-4,-128,-4),vec3(4,24,4)}});
    VolumeFlow falling(density,gravity,settings);
    if (onGpu) falling.useGpu(&gpu(),true);
    falling.fill({0,3,0},{1,4,1});
    falling.advance(25);
    EXPECT_EQ(falling.dispersed(),0) << onGpu;
    EXPECT_NEAR(falling.stored()+falling.dispersed(),falling.added(),1e-8);
    VolumeFlow slope([](const vec3& p) { return float((p.y + 0.6f*p.x)*0.85f); },gravity,settings);
    if (onGpu) slope.useGpu(&gpu(),true);
    slope.fill({-1,1,-1},{1,3,1});
    slope.advance(35);
    EXPECT_GT(slope.dispersed(),0) << onGpu;
    EXPECT_NEAR(slope.stored()+slope.dispersed(),slope.added(),1e-8);
    VolumeFlow still(carve({{vec3(-2,0,-2),vec3(2,8,2)}}),gravity,settings);
    if (onGpu) still.useGpu(&gpu(),true);
    still.fill({-2,0,-2},{2,2,2});
    still.advance(30);
    EXPECT_EQ(still.dispersed(),0);
    checkBudget(still,onGpu);
  }
}

TEST_F(CmsVolumeGpu, SwitchFilmAgingDuringFlow) {
  REQUIRE_GPU();
  for (bool onGpu : {false, true}) {
    auto settings = fixedPoint(1);
    settings.filmLifetime = 0.2;
    VolumeFlow flow([](const vec3& p) { return float((p.y + 0.6f*p.x)*0.85f); },
                    VolumeFlow::uniform({0,-9.81,0}), settings);
    if (onGpu) flow.useGpu(&gpu(), true);
    flow.fill({-1,1,-1},{1,3,1});
    flow.advance(2);
    flow.setFilmAging(false);
    flow.advance(30);
    EXPECT_EQ(flow.dispersed(), 0);
    checkBudget(flow, onGpu);
    flow.setFilmAging(true);
    flow.advance(12);
    const double loss = flow.dispersed();
    EXPECT_GT(loss, 0);
    EXPECT_GT(flow.stored(), 0);
    flow.setFilmAging(false);
    flow.advance(10);
    EXPECT_EQ(flow.dispersed(), loss);
    EXPECT_NEAR(flow.stored()+loss, flow.added(), 1e-8);
  }
}

TEST_F(CmsVolumeGpu, EvictRestoreAndContinue) {
  REQUIRE_GPU();
  const auto g = VolumeFlow::uniform({0,-9.81,0});
  const auto density = carve({{vec3(-5,-10,-5),vec3(5,16,5)}});
  VolumeFlow flow(density,g,fixedPoint(1));
  flow.useGpu(&gpu(),true);
  flow.fill({-2,3,-2},{2,7,2});
  flow.advance(6);
  WaterPages snapshot;
  snapshot.capture(flow);
  snapshot.park();
  for (const auto& page : snapshot.pages) EXPECT_TRUE(page.bytes.empty());
  const double before = flow.stored();
  flow.advance(5);
  const double reference = flow.volume({-5,-10,-5},{5,4,5});
  flow.evict();
  gpu().releaseStorage();
  EXPECT_EQ(flow.brickCount(),0u);
  EXPECT_EQ(gpu().deviceBytes(),0u);
  snapshot.restore(flow);
  EXPECT_EQ(flow.stored(),before);
  flow.advance(5);
  checkBudget(flow,true);
  EXPECT_NEAR(flow.volume({-5,-10,-5},{5,4,5}),reference,0.01);
  flow.activate({40,40,40},{88,88,88});
  flow.advance(1);
  const auto allocated = flow.brickCount();
  for (int i=0; i<40; ++i) flow.reclaimDry();
  EXPECT_LT(flow.brickCount(),allocated/2);
  flow.advance(1);
  checkBudget(flow,true);
}

TEST_F(CmsVolumeGpu, DownhillFilmReleasesItsTrail) {
  REQUIRE_GPU();
  for (double lifetime : {0., 3.}) {
    auto settings = fixedPoint(1);
    settings.filmLifetime = lifetime;
    VolumeFlow flow([](const vec3& p) { return float((p.y + 0.6f*p.x)*0.85f); },
                    VolumeFlow::uniform({0,-9.81,0}),settings);
    flow.useGpu(&gpu(),true);
    flow.fill({-4,2,-4},{4,10,4},[](const d3& p){
      return p[0]*p[0]+(p[1]-6)*(p[1]-6)+p[2]*p[2] < 16;
    });
    for (int t=1; t<=160; ++t) {
      flow.advance(1);
      flow.reclaimDry();
      if (t%40 == 0)
        std::printf("slope %.1f s tick %d: %zu bricks, %zu wet, %.3f held, %.3f dispersed, %.2f ms\n",
                    lifetime,t,flow.brickCount(),flow.stats().liquid,flow.stored(),flow.dispersed(),gpu().lastGpuMs());
      ASSERT_EQ(flow.stored()+flow.dispersed(),flow.added());
    }
    if (lifetime) EXPECT_GT(flow.dispersed(),0.5*flow.added());
    else EXPECT_EQ(flow.dispersed(),0);
  }
}

// Same gradient and pour as the exposed hillside, under a tunnel ceiling.
// The stream must reach the sump even if the trip takes longer than the film lifetime.
TEST_F(CmsVolumeGpu, CoveredSlopeFeedsDistantSump) {
  REQUIRE_GPU();
  auto settings = fixedPoint(1);
  settings.drag = 0.2;
  settings.filmLifetime = 3;
  VolumeFlow flow([](const vec3& p) {
    const float height = p.y + 0.6f*p.x;
    return std::min({height*0.85f, (14-height)*0.85f, 6-std::abs(float(p.z)), 65-float(p.x)});
  }, VolumeFlow::uniform({0,-9.81,0}),settings);
  flow.useGpu(&gpu(),true);
  flow.fill({-4,2,-4},{4,10,4},[](const d3& p){
    return p[0]*p[0]+(p[1]-6)*(p[1]-6)+p[2]*p[2] < 16;
  });
  for (int t=0; t<400; ++t) {
    flow.advance(1);
    flow.reclaimDry();
  }
  flow.syncCells();
  EXPECT_EQ(flow.dispersed(),0);
  checkBudget(flow,true);
  double sump = 0;
  for (int x=55; x<65; ++x)
    for (int y=-40; y<-20; ++y)
      for (int z=-6; z<6; ++z) sump += std::max(0.0f, flow.liquidAt(x,y,z));
  EXPECT_GT(sump,100);
}

// Islands (docs/forge-water.md#islands): a calm pool sleeps while a block
// of water falls in a separate shaft, its water stays exactly where it
// was, and a pour into it wakes it.
TEST_F(CmsVolumeGpu, ACalmPoolSleepsWhileAnotherMoves) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // Two shafts, 4 m of rock between them: no brick of one borders the other.
  const auto density = carve({{vec3(0.0f), vec3(2.0f, 4.0f, 2.0f)}, {vec3(6.0f, 0.0f, 0.0f), vec3(8.0f, 4.0f, 2.0f)}});
  auto settings = fixedPoint(0.25);
  settings.islandTicks = 10;
  VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), settings);
  flow.useGpu(&gpu(), true);
  const double pool = flow.fill({0, 0, 0}, {2, 1.5, 2});
  for (int t = 0; t < 40 && flow.stats().sleeping == 0; ++t) flow.advance(1);
  const size_t asleep = flow.stats().sleeping;
  ASSERT_GT(asleep, 0u) << "the pool settles and sleeps";

  // A block falls in the other shaft: the pool sleeps on.
  const double block = flow.fill({6, 2.5, 0}, {8, 3.5, 2});
  double fastest = 0;
  for (int t = 0; t < 20; ++t) {
    flow.advance(1);
    ASSERT_EQ(flow.stats().sleeping, asleep) << "tick " << t;
    ASSERT_EQ(flow.stats().islands, 2u) << "tick " << t;
    fastest = std::max(fastest, flow.maxSpeed());
  }
  EXPECT_GT(fastest, 1.0) << "the block fell";
  checkBudget(flow, true);
  EXPECT_EQ(flow.volume({0, 0, 0}, {2, 4, 2}), pool) << "the asleep pool kept every quantum";
  EXPECT_NEAR(flow.volume({6, 0, 0}, {8, 4, 2}), block, 1e-9);

  // Water poured over the pool wakes it.
  flow.fill({0, 3, 0}, {2, 3.5, 2});
  flow.advance(1);
  EXPECT_EQ(flow.stats().sleeping, 0u);
  flow.advance(10);
  checkBudget(flow, true);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Water running down a channel into an asleep pool wakes it before it
// arrives (the halo reaches it first): no quantum goes missing at the
// meeting, and the water ends where it does with islands off.
TEST_F(CmsVolumeGpu, WaterReachingAnAsleepPoolWakesIt) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  // A basin under the near end of a channel, which steps down to it.
  const auto density = carve({{vec3(0.0f), vec3(2.0f, 3.0f, 2.0f)},
                              {vec3(2.0f, 1.5f, 0.0f), vec3(5.0f, 3.0f, 2.0f)},
                              {vec3(5.0f, 2.0f, 0.0f), vec3(10.0f, 3.5f, 2.0f)}});
  const auto run = [&](u32 islandTicks, u32 restTicks, bool& slept, bool& woke) {
    auto settings = fixedPoint(0.25);
    settings.islandTicks = islandTicks;
    auto flow = std::make_unique<VolumeFlow>(density, VolumeFlow::uniform({0, -9.81, 0}), settings);
    flow->useGpu(&gpu(), true);
    flow->fill({0, 0, 0}, {2, 1, 2});
    flow->advance(restTicks);
    slept = flow->stats().sleeping > 0;
    flow->fill({8, 2, 0}, {10, 3, 2});
    woke = false;
    for (int t = 0; t < 120; ++t) {
      flow->advance(1);
      woke = woke || flow->stats().sleeping == 0;
      checkBudget(*flow, true);
    }
    return flow;
  };
  bool slept = false, woke = false;
  const auto with = run(10, 12, slept, woke);
  EXPECT_TRUE(slept) << "the pool settled and slept";
  EXPECT_TRUE(woke) << "the running water woke it";
  bool unused = false;
  const auto without = run(0, 12, unused, unused);
  for (const auto& [lo, hi] : {std::pair<d3, d3>{{0, 0, 0}, {2, 3, 2}}, {{2, 1.5, 0}, {5, 3, 2}}, {{5, 2, 0}, {10, 3.5, 2}}})
    EXPECT_NEAR(with->volume(lo, hi), without->volume(lo, hi), 1e-6);
  EXPECT_GT(with->volume({0, 0, 0}, {2, 3, 2}), 4.5) << "some of the block reached the basin";
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Air drag (Settings::terminalSpeed): a block falling down a deep shaft
// levels off near the terminal speed instead of accelerating towards the
// speed limit, on the GPU as on the CPU, and the fall costs fewer substeps.
TEST_F(CmsVolumeGpu, FallingWaterLevelsOffAtItsTerminalSpeed) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  const auto density = carve({{vec3(0.0f), vec3(2.0f, 128.0f, 2.0f)}});
  // The median of the last second's peak speeds: breakup spikes aside.
  const auto fall = [&](double terminal, bool onGpu, u32& substeps) {
    auto settings = fixedPoint(0.5);
    settings.terminalSpeed = terminal;
    settings.drag = 0;
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), settings);
    if (onGpu) flow.useGpu(&gpu(), true);
    flow.fill({0, 124, 0}, {2, 126, 2});
    std::vector<double> last;
    substeps = 0;
    for (int t = 0; t < 80; ++t) { // 4 s: 39 m/s in free fall
      flow.advance(1);
      substeps += flow.stats().substeps;
      if (t >= 60) last.push_back(flow.maxSpeed());
    }
    checkBudget(flow, onGpu);
    std::nth_element(last.begin(), last.begin() + last.size() / 2, last.end());
    return last[last.size() / 2];
  };
  u32 free = 0, braked = 0, cpu = 0;
  const double unbraked = fall(0, true, free);
  const double terminal = fall(10, true, braked);
  const double reference = fall(10, false, cpu);
  std::printf("the last second of a 4 s fall: %.1f m/s, %u substeps in all; with a 10 m/s terminal speed "
              "%.1f m/s, %u (CPU %.1f m/s, %u)\n", unbraked, free, terminal, braked, reference, cpu);
  EXPECT_GT(unbraked, 18.0);
  EXPECT_GT(terminal, 8.0) << "the drag brakes, it does not stop the water";
  EXPECT_LT(terminal, 12.0);
  EXPECT_NEAR(terminal, reference, 2.0);
  EXPECT_LT(braked, free * 0.85);
  EXPECT_EQ(test::gValidationErrors, 0);
}

// A plug of water falling 200 m down a round shaft leaves a thin film on
// its cut walls. The film stretches as it falls, and its tension once
// pulled through its free surface at 1/θ (up to 100×): 40-60 m/s faces
// beside 15 m/s water, and twice the substeps. Under a 20 m/s terminal
// speed nothing may run far past it, on either device.
TEST_F(CmsVolumeGpu, AFilmDownAShaftStaysNearItsTerminalSpeed) {
  REQUIRE_GPU();
  test::gValidationErrors = 0;
  const auto density = [](const vec3& p) {
    const float x = float(p.x), y = float(p.y), z = float(p.z);
    return std::min(5.0f - std::sqrt(x * x + z * z), std::min(y, 230.0f - y));
  };
  for (const bool onGpu : {false, true}) {
    auto settings = fixedPoint(1.0);
    settings.terminalSpeed = 20;
    settings.drag = 0.2;
    VolumeFlow flow(density, VolumeFlow::uniform({0, -9.81, 0}), settings);
    if (onGpu) flow.useGpu(&gpu(), true);
    flow.fill({-5, 200, -5}, {5, 225, 5});
    double fastest = 0;
    for (int t = 0; t < 120; ++t) { // 6 s: the plug falls about 90 m
      flow.advance(1);
      fastest = std::max(fastest, flow.maxSpeed());
    }
    std::printf("%s: %.1f m/s at most\n", onGpu ? "GPU" : "CPU", fastest);
    EXPECT_LT(fastest, 24.0) << (onGpu ? "GPU" : "CPU");
    EXPECT_GT(fastest, 12.0) << "it fell";
    checkBudget(flow, onGpu);
  }
  EXPECT_EQ(test::gValidationErrors, 0);
}
