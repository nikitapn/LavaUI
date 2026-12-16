// Fixed camera samples make work counts comparable even when the worker
// speed changes. Time preparation separately from the simulated upload.
#include "lava_forge_cms.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string_view>

int main(int argc, char** argv) {
  if (argc > 2 || (argc == 2 && std::string_view(argv[1]) != "--dc")) {
    std::fprintf(stderr, "usage: cms_descent [--dc]\n");
    return 2;
  }
  using Clock = std::chrono::steady_clock;
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  auto* vol = owner.get();
  lf_cms_set_dual_contour(vol, argc == 2);
  constexpr float extent = 16384, pole = 10073.427734f;
  constexpr int budget = 4 * 1024 * 1024;
  bool initial = true;
  std::puts("height_m,prepare_ms,remesh_ms,assemble_ms,remeshed,live,triangles,dirty,bytes,batches");
  for (int height : {20000, 17000, 13000, 10500, 8500, 7000, 5500, 4000, 3000, 2000, 1400,
                     900, 600, 400, 250, 150, 90, 50, 25, 12, 4, 12, 25, 50, 90, 150, 90, 50, 25, 12, 4}) {
    const float y = pole + height;
    const float focal = 640 * (1 + 2 * std::clamp(y / extent - 1, 0.f, 1.f));
    const auto start = Clock::now();
    if (initial) {
      lf_cms_generate(vol, LF_CMS_SCENE_PLANET, extent, 13, 0, y, 0, focal, 32, nullptr, nullptr, 0);
      initial = false;
    } else {
      lf_cms_refresh_view(vol, 0, y, 0, focal, 32);
    }
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    LFCmsStats stats{};
    lf_cms_stats(vol, &stats);
    if (!stats.triangles || stats.open_loops) return 1;
    const uint32_t* ids;
    uint32_t count;
    lf_cms_dirty_chunks(vol, &ids, &count);
    int batches = 0, remaining = 0;
    size_t bytes = 0;
    for (uint32_t i = 0; i < count; ++i) {
      if (remaining <= 0) {
        ++batches;
        remaining = budget;
      }
      uint32_t nv, ni;
      lf_cms_chunk_mesh_data(vol, ids[i], nullptr, &nv, nullptr, &ni);
      const size_t chunk = nv * sizeof(LFCmsVertex) + ni * sizeof(uint32_t);
      bytes += chunk;
      remaining -= int(chunk);
    }
    std::printf("%d,%.3f,%.3f,%.3f,%u,%u,%u,%u,%zu,%d\n", height, ms, stats.last_remesh_ms,
                stats.last_assemble_ms, stats.remeshed_bricks, stats.live_bricks, stats.triangles,
                count, bytes, batches);
    lf_cms_clear_dirty_chunks(vol);
  }
}
