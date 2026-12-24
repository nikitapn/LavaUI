// Standalone payload experiment for docs/forge-multiplayer.md.
// Uses the wall-hole test in test_layered_flow.cpp. No renderer or network.
#include "voxel/cms/layered_flow.hpp"
#include "voxel/sdf.hpp"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using namespace cms;
using Clock = std::chrono::steady_clock;
constexpr int ticks = 100;
constexpr double seconds = 5;
using Sample = std::array<int16_t, 3>;
using Tile =
    std::array<Sample, LayeredFlow::kTileCols * LayeredFlow::kMaxLayers>;
using View = std::array<Tile, 9>;
static_assert(sizeof(Tile) == 6144);

size_t compressed(const Tile &tile) {
  std::array<char, ZSTD_COMPRESSBOUND(sizeof(Tile))> buffer;
  size_t size =
      ZSTD_compress(buffer.data(), buffer.size(), &tile, sizeof tile, 1);
  if (ZSTD_isError(size))
    throw std::runtime_error(ZSTD_getErrorName(size));
  return size;
}

int16_t checked(long value) {
  if (value < INT16_MIN || value > INT16_MAX)
    throw std::range_error("sample out of range");
  return int16_t(value);
}

// Terrain and layer layout are fixed in this fixture. The wire protocol
// would need to identify their revision separately.
View sample(const LayeredFlow &flow) {
  View view{};
  for (int z = 0; z < 3; ++z)
    for (int x = 2; x < 5; ++x) {
      Tile &tile = view[z * 3 + x - 2];
      for (int j = 0; j < 16; ++j)
        for (int i = 0; i < 16; ++i) {
          LayeredFlow::ColumnSample layers[4];
          int n = flow.sampleTileColumn({0, x, z, 0}, i, j, layers);
          for (int k = 0; k < n; ++k) {
            const auto &w = layers[k];
            if (w.depth > 0.01f)
              tile[4 * (j * 16 + i) + k] = {checked(std::lround(w.depth * 100)),
                                            checked(std::lround(w.vx * 100)),
                                            checked(std::lround(w.vz * 100))};
          }
        }
    }
  return view;
}

void report(const std::vector<View> &views, int stride) {
  size_t total = 0, changed = 0, delta = 0, peak = 0, count = 0;
  for (int t = stride; t <= ticks; t += stride)
    for (size_t j = 0; j < views[t].size(); ++j) {
      const Tile &current = views[t][j];
      const Tile &old =
          views[t - stride][j]; // Optimistic baseline, immediately available.
      size_t size = compressed(current);
      total += size;
      if (current == old)
        continue;
      changed += size;
      peak = std::max(peak, size);
      ++count;
      Tile diff{};
      for (size_t i = 0; i < current.size(); ++i)
        for (size_t k = 0; k < current[i].size(); ++k)
          diff[i][k] = checked(current[i][k] - old[i][k]);
      delta += compressed(diff);
    }
  std::printf("%d Hz: %zu changed tiles, raw %.0f B/s, zstd %.1f B/s, changed "
              "zstd %.1f B/s, "
              "diff zstd %.1f B/s, largest compressed tile %zu B\n",
              20 / stride, count, sizeof(View) * 20.0 / stride, total / seconds,
              changed / seconds, delta / seconds, peak);
}
} // namespace

int main() {
  auto box = [](vec3 p, vec3 lo, vec3 hi) {
    return sdf::box(p, 0.5f * (lo + hi), 0.5f * (hi - lo));
  };
  LayeredFlow::Settings s;
  s.spacing = 1;
  s.tick = seconds / ticks;
  s.drag = 0.5;
  s.scanMinY = -2;
  s.scanMaxY = 30;
  s.sleepTicks = 0;
  s.emitDrops = false;
  LayeredFlow flow(
      [box](const vec3 &p) {
        float d = std::min(float(p.y), box(p, {0, 0, 0}, {60, 24, 60}));
        d = std::max(d, -box(p, {8, 0, 8}, {52, 30, 52}));
        return std::max(d, -box(p, {51, 4, 28}, {61, 7, 32}));
      },
      s);
  flow.activateBox(-4, -4, 76, 64);
  const double fill = flow.fillBox({8, 0, 8}, {52, 18, 52});
  if (std::abs(fill - 34848) > 200)
    throw std::runtime_error("unexpected tank volume");
  std::vector<double> times;
  std::vector<View> views;
  views.reserve(ticks + 1);
  views.push_back(sample(flow));
  for (int t = 0; t < ticks; ++t) {
    auto start = Clock::now();
    flow.advance(1);
    times.push_back(
        std::chrono::duration<double, std::milli>(Clock::now() - start)
            .count());
    views.push_back(sample(flow));
  }
  if (flow.volumeInBox(60, -16, 96, 76) <= 200)
    throw std::runtime_error("tank did not drain");
  std::sort(times.begin(), times.end());
  std::printf("CPU solver only: p50 %.3f ms, p95 %.3f ms, max %.3f ms\n",
              times[49], times[94], times.back());
  for (int stride : {1, 2, 4})
    report(views, stride);
}
