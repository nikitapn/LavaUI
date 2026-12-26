// Bakes a .planet tile pyramid. Without --erode the elevation is the
// synthetic test terrain; with it, level 1 of the erosion pipeline runs on
// seeded continents first, and --refine runs level 2 on the GPU after it or
// after a level 1 checkpoint (docs/forge-planet-assets.md#erosion-and-baking).
#include "voxel/cms/compute_device.hpp"
#include "voxel/cms/erosion.hpp"
#include "voxel/cms/erosion_refine.hpp"
#include "voxel/cms/gpu_erosion.hpp"
#include "voxel/cms/planet_asset.hpp"

#include <charconv>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace {

template <class T> bool parse(std::string_view s, T& out) {
  auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), out);
  return error == std::errc{} && end == s.data() + s.size();
}

int usage() {
  std::fprintf(stderr,
               "usage: planet_bake output.planet [max-level 0..8] [--radius m] [--erode] [--seed N] [--steps N]\n"
               "                   [--dt years] [--uplift m/yr] [--k erodibility] [--channel-area m2]\n"
               "                   [--diffusion m2/yr] [--critical-slope gradient] [--checkpoint path]\n"
               "                   [--refine] [--from checkpoint] [--erode-level N] [--refine-steps N]\n"
               "                   [--rain m/s] [--detail m] [--core N] [--halo N] [--tiles a,b,..]\n"
               "                   [--cpu] [--gpu name]\n"
               "\n"
               "--radius is 10000 if not given, and that of the checkpoint with --from.\n"
               "--refine runs level 2 at max-level, on level 1 from --from or from --erode at\n"
               "--erode-level (default 4). Without --refine, --erode runs level 1 at max-level\n"
               "and --from bakes a checkpoint made at max-level as it is.\n");
  return 2;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const char* output = argv[1];
  unsigned level = 4, erodeLevel = 4;
  double radius = 10000;
  bool erode = false, refine = false, cpu = false;
  std::string checkpoint, from, gpuName;
  cms::erosion::Params params;
  cms::erosion::RefineParams refineParams;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg = argv[i];
    const auto value = [&]() -> std::string_view { return i + 1 < argc ? argv[++i] : ""; };
    bool ok = true;
    if (arg == "--erode") erode = true;
    else if (arg == "--radius") ok = parse(value(), radius) && radius >= 1000 && radius <= 100000;
    else if (arg == "--seed") ok = parse(value(), params.seed);
    else if (arg == "--steps") ok = parse(value(), params.steps);
    else if (arg == "--dt") ok = parse(value(), params.dt);
    else if (arg == "--uplift") ok = parse(value(), params.uplift);
    else if (arg == "--k") ok = parse(value(), params.k);
    else if (arg == "--channel-area") ok = parse(value(), params.channelArea);
    else if (arg == "--diffusion") ok = parse(value(), params.diffusion);
    else if (arg == "--critical-slope") ok = parse(value(), params.criticalSlope);
    else if (arg == "--checkpoint") checkpoint = std::string(value());
    else if (arg == "--refine") refine = true;
    else if (arg == "--from") from = std::string(value());
    else if (arg == "--erode-level") ok = parse(value(), erodeLevel);
    else if (arg == "--refine-steps") ok = parse(value(), refineParams.steps);
    else if (arg == "--rain") ok = parse(value(), refineParams.erosion.rain);
    else if (arg == "--detail") ok = parse(value(), refineParams.detail);
    else if (arg == "--core") ok = parse(value(), refineParams.core);
    else if (arg == "--halo") ok = parse(value(), refineParams.halo);
    else if (arg == "--tiles") {
      // Comma-separated tile numbers, for a quick look at part of a planet.
      std::string_view list = value();
      while (ok && !list.empty()) {
        const size_t comma = list.find(',');
        u32 t = 0;
        ok = parse(list.substr(0, comma), t);
        refineParams.only.push_back(t);
        list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
      }
      ok = ok && !refineParams.only.empty();
    }
    else if (arg == "--cpu") cpu = true;
    else if (arg == "--gpu") gpuName = std::string(value());
    else ok = i == 2 && parse(arg, level);
    if (!ok || level > cms::PlanetAsset::maxLevel) return usage();
  }
  if (refine && erode && erodeLevel > level) return usage();
  if (erode && !from.empty()) {
    std::fprintf(stderr, "--erode and --from both supply level 1; pass one\n");
    return 2;
  }
  if (refine && !erode && from.empty()) {
    std::fprintf(stderr, "--refine needs --erode or --from\n");
    return 2;
  }
  try {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
    cms::ContentId id;
    std::optional<cms::erosion::Checkpoint> coarse;
    if (erode) {
      // The finest tile level has 64 << level intervals per face edge.
      const cms::erosion::SphereGrid grid(cms::PlanetAsset::cells << (refine ? erodeLevel : level), radius);
      std::fprintf(stderr, "level 1: %u vertices, %.1f m spacing\n", grid.size(),
                   2 * 3.14159265358979 * radius / (4.0 * grid.intervals()));
      auto terrain = cms::erosion::synthetic(grid, params);
      const auto result = cms::erosion::erode(grid, std::move(terrain), params, [&](unsigned step) {
        if (step % 10 == 0 || step == params.steps) std::fprintf(stderr, "step %u/%u, %.1f s\n", step, params.steps, seconds());
      });
      if (!checkpoint.empty()) cms::erosion::saveCheckpoint(checkpoint, grid, params, result);
      if (refine) {
        coarse = cms::erosion::snapshot(grid, params, result);
      } else {
        const auto flow = cms::erosion::flowOf(grid, cms::erosion::snapshot(grid, params, result), level);
        id = cms::PlanetAsset::bake(
          output, radius, level, [&](cms::PlanetAsset::Direction d) { return grid.sample(result.elevation, d); },
          std::cref(flow));
      }
    }
    if (!from.empty()) coarse = cms::erosion::loadCheckpoint(from);
    if (!from.empty() && !refine) {
      // Level 1 as it is, with its channels: the checkpoint's lattice must be
      // the finest level's.
      const cms::erosion::SphereGrid grid(coarse->intervals, coarse->radius);
      if (grid.intervals() != cms::PlanetAsset::cells << level)
        throw std::runtime_error("the checkpoint has " + std::to_string(grid.intervals()) +
                                 " intervals per face; bake it at the level with that many, or pass --refine");
      const std::vector<double> elevation(coarse->elevation.begin(), coarse->elevation.end());
      const auto flow = cms::erosion::flowOf(grid, *coarse, level);
      id = cms::PlanetAsset::bake(
        output, coarse->radius, level, [&](cms::PlanetAsset::Direction d) { return grid.sample(elevation, d); },
        std::cref(flow));
    }
    if (refine) {
      refineParams.level = level;
      refineParams.seed = coarse->params.seed;
      std::unique_ptr<cms::HeadlessDevice> device;
      std::unique_ptr<cms::erosion::GpuTileEroder> eroder;
      cms::erosion::Simulator simulate = [](cms::erosion::TileBatch& b, const cms::erosion::TileParams& p, u32 steps) {
        cms::erosion::simulate(b, p, steps);
      };
      if (!cpu) {
        device = std::make_unique<cms::HeadlessDevice>(cms::HeadlessDevice::Options{.name = gpuName});
        if (!device->ok()) throw std::runtime_error("no Vulkan compute device; pass --cpu to run level 2 on the CPU");
        eroder = std::make_unique<cms::erosion::GpuTileEroder>(device->context());
        simulate = [&](cms::erosion::TileBatch& b, const cms::erosion::TileParams& p, u32 steps) {
          eroder->simulate(b, p, steps);
        };
      }
      std::fprintf(stderr, "level 2: %u intervals per face on %s, %u steps\n", cms::PlanetAsset::cells << level,
                   cpu ? "the CPU" : device->name().c_str(), refineParams.steps);
      cms::erosion::RefineStats stats;
      const auto refined = cms::erosion::refine(*coarse, refineParams, simulate, &stats, [&](u32 done, u32 total) {
        std::fprintf(stderr, "tiles %u/%u, %.1f s\n", done, total, seconds());
      });
      std::fprintf(stderr, "%u tiles, %.0f inflow sites, lowered up to %.2f m, raised up to %.2f m\n", stats.tiles,
                   stats.inflowSites, stats.maxLowered, stats.maxRaised);
      id = cms::PlanetAsset::bake(
        output, coarse->radius, level, [&](cms::PlanetAsset::Direction d) { return refined.elevation.sample(d); },
        std::cref(refined.flow));
    }
    if (!erode && from.empty()) id = cms::PlanetAsset::bake(output, radius, level, cms::PlanetAsset::synthetic);
    if (erode || !from.empty()) std::fprintf(stderr, "baked in %.1f s\n", seconds());
    for (auto b : id) std::printf("%02x", b);
    std::puts("");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
