// Bakes a .planet tile pyramid. Without --erode the elevation is the
// synthetic test terrain; with it, level 1 of the erosion pipeline runs on
// seeded continents first (docs/forge-planet-assets.md#erosion-and-baking).
#include "voxel/cms/erosion.hpp"
#include "voxel/cms/planet_asset.hpp"

#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

namespace {

template <class T> bool parse(std::string_view s, T& out) {
  auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), out);
  return error == std::errc{} && end == s.data() + s.size();
}

int usage() {
  std::fprintf(stderr,
               "usage: planet_bake output.planet [max-level 0..8] [--erode] [--seed N] [--steps N]\n"
               "                   [--dt years] [--uplift m/yr] [--k erodibility] [--channel-area m2]\n"
               "                   [--diffusion m2/yr] [--critical-slope gradient] [--checkpoint path]\n");
  return 2;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const char* output = argv[1];
  unsigned level = 4;
  bool erode = false;
  std::string checkpoint;
  cms::erosion::Params params;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const auto value = [&]() -> std::string_view { return i + 1 < argc ? argv[++i] : ""; };
    bool ok = true;
    if (arg == "--erode") erode = true;
    else if (arg == "--seed") ok = parse(value(), params.seed);
    else if (arg == "--steps") ok = parse(value(), params.steps);
    else if (arg == "--dt") ok = parse(value(), params.dt);
    else if (arg == "--uplift") ok = parse(value(), params.uplift);
    else if (arg == "--k") ok = parse(value(), params.k);
    else if (arg == "--channel-area") ok = parse(value(), params.channelArea);
    else if (arg == "--diffusion") ok = parse(value(), params.diffusion);
    else if (arg == "--critical-slope") ok = parse(value(), params.criticalSlope);
    else if (arg == "--checkpoint") checkpoint = std::string(value());
    else ok = i == 2 && parse(arg, level);
    if (!ok || level > cms::PlanetAsset::maxLevel) return usage();
  }
  try {
    constexpr double radius = 10000;
    cms::ContentId id;
    if (erode) {
      using Clock = std::chrono::steady_clock;
      const auto start = Clock::now();
      // The finest tile level has 64 << level intervals per face edge.
      const cms::erosion::SphereGrid grid(cms::PlanetAsset::cells << level, radius);
      std::fprintf(stderr, "grid: %u vertices, %.1f m spacing\n", grid.size(),
                   2 * 3.14159265358979 * radius / (4.0 * grid.intervals()));
      auto terrain = cms::erosion::synthetic(grid, params);
      const auto result = cms::erosion::erode(grid, std::move(terrain), params, [&](unsigned step) {
        if (step % 10 == 0 || step == params.steps)
          std::fprintf(stderr, "step %u/%u, %.1f s\n", step, params.steps,
                       std::chrono::duration<double>(Clock::now() - start).count());
      });
      if (!checkpoint.empty()) cms::erosion::saveCheckpoint(checkpoint, grid, params, result);
      id = cms::PlanetAsset::bake(output, radius, level, [&](cms::PlanetAsset::Direction d) {
        return grid.sample(result.elevation, d);
      });
      std::fprintf(stderr, "baked in %.1f s\n", std::chrono::duration<double>(Clock::now() - start).count());
    } else {
      id = cms::PlanetAsset::bake(output, radius, level, cms::PlanetAsset::synthetic);
    }
    for (auto b : id) std::printf("%02x", b);
    std::puts("");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
