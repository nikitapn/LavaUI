#pragma once
// Small planets with water, baked for the tests.
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <string>

#include "forge/math.hpp"
#include "voxel/cms/erosion_refine.hpp"
#include "voxel/cms/planet_asset.hpp"
#include "voxel/cms/rivers.hpp"

namespace forge {

/// Gone with the test.
struct Files {
  std::filesystem::path path = std::filesystem::temp_directory_path() / ("forge-lakes-" + std::to_string(getpid()));
  Files() { std::filesystem::create_directories(path); }
  ~Files() { std::filesystem::remove_all(path); }
};
inline const Files& files() {
  static const Files f;
  return f;
}

/// A round lake of 40 m on a world of a kilometre, which is land at 100 m but
/// for a sea round its south pole.
struct LakePlanet {
  static constexpr double kRadius = 1000;
  inline static const DVec3 kMiddle = normalized(DVec3{1, 1, 0.3});

  static const std::filesystem::path& file() {
    static const std::filesystem::path made = [] {
      const auto path = files().path / "lake.planet";
      cms::PlanetAsset::bake(path, kRadius, 3, [](const cms::PlanetAsset::Direction& d) {
        const DVec3 v = normalized(DVec3{d[0], d[1], d[2]});
        if (v.y < -0.5) return -50.0;
        const double away = std::acos(std::clamp(dot(v, kMiddle), -1.0, 1.0)) * kRadius;
        return away < 40 ? 90.0 : 100.0;
      });
      return path;
    }();
    return made;
  }
  static DVec3 at(double height, double aside = 0) {
    return kMiddle * (kRadius + height) + normalized(cross(kMiddle, DVec3{0, 0, 1})) * aside;
  }
};

/// A small world with rivers.
struct RiverPlanet {
  static constexpr double kRadius = 2000;
  std::filesystem::path path = files().path / "rivers.planet";
  /// Below is in what a dig brings to life, and far is not.
  DVec3 at, below, far;
  double level = 0;
  RiverPlanet() {
    using namespace cms;
    const erosion::SphereGrid grid{PlanetAsset::cells << 2, kRadius};
    erosion::Params params;
    params.steps = 60;
    const auto result = erosion::erode(grid, erosion::synthetic(grid, params), params);
    const auto flow = erosion::flowOf(grid, erosion::snapshot(grid, params, result), 2);
    PlanetAsset::bake(path, kRadius, 2, [&](PlanetAsset::Direction d) { return grid.sample(result.elevation, d); },
                      std::cref(flow));
    const PlanetAsset asset(path);
    const RiverNetwork network(asset, 0);
    // The largest that runs all along, in a gentle valley.
    float best = 0;
    for (const auto& r : network.reaches())
      for (uint32_t i = 25; i + 25 < r.count; ++i) {
        bool runs = true;
        for (uint32_t j = i - 25; j <= i + 25; ++j) {
          const auto& q = network.sections()[r.first + j];
          runs &= q.level - *std::min_element(q.ground.begin() + 1, q.ground.end() - 1) < 1.5f * RiverNetwork::depth(q.area) + 0.5f &&
                  q.slope < 0.4f;
        }
        const auto& s = network.sections()[r.first + i];
        if (!runs || s.slope < 0.02f || s.area <= best) continue;
        const auto place = [](const auto& q) {
          return DVec3{q.direction[0], q.direction[1], q.direction[2]} * (kRadius + q.level);
        };
        best = s.area, at = place(s), below = place(network.sections()[r.first + i + 20]);
        for (uint32_t j = i; j < r.count; ++j)
          if (far = place(network.sections()[r.first + j]); length(far - at) > 175) break;
      }
  }
};

}  // namespace forge
