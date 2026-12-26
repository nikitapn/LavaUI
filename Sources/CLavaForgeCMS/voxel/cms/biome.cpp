#include "voxel/cms/biome.hpp"

#include <algorithm>
#include <cmath>

namespace cms {
namespace {

float smooth(float e0, float e1, float x) {
  const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// Climate lines, in planet units. The snowline falls from the equator to
// the datum at the poles; the band below it is too cold for grass and too
// warm for snow, which keeps the two apart (see packLayers).
constexpr float kSnowline = 700;
constexpr float kPolarSnowline = -60;
constexpr float kSnowlineWander = 150;
constexpr float kBand = 120;  // one climate step
constexpr float kHollowSnow = 0.7f; // steps lower that snow lies in hollows

} // namespace

float climateHeight(double height, double radius) { return float(height / std::sqrt(std::max(1.0, radius / 10000))); }

SurfaceLayers planetLayers(const BiomeSample& s) {
  // Water: log10 of drainage area, then what it did to the ground.
  const float logArea = std::log10(std::max(s.area, 0.0f) + 1.0f);
  const float wet = smooth(1.0f, 3.3f, logArea);    // 10 to 2,000 m²
  const float river = smooth(4.5f, 5.5f, logArea);  // trunk channels
  const float sediment = smooth(0.05f, 0.8f, s.deposit);
  const float eroded = smooth(0.3f, 2.0f, -s.deposit);

  // Loose cover only sits on gentle ground that water did not scour; a
  // riverbed that is also filling keeps half of its cover.
  const float gentle = smooth(0.62f, 0.85f, s.up);
  const float bare = std::max(eroded, river * (1 - 0.5f * sediment));
  const float cover = gentle * (1 - bare);

  // Climate, in steps above the snowline. Grass ends two steps below where
  // snow begins, so they never share a vertex.
  const float snowline = kSnowline + (kPolarSnowline - kSnowline) * s.latitude * s.latitude
                       + kSnowlineWander * s.jitter;
  const float cold = (s.height - snowline) / kBand + kHollowSnow * sediment;
  const float snowy = smooth(-0.5f, 0.5f, cold);
  const float warm = 1 - smooth(-3.5f, -2.5f, cold);

  // Glaciers: a catchment near the snowline carries ice down its valley,
  // further the bigger it is: up to two steps for 200,000 m², which keeps
  // ice in the alpine band, above the grass. Dirt is gone before ice appears.
  const float reach = 2.0f * std::clamp((logArea - 3.3f) / 2.0f, 0.0f, 1.0f);
  const float glacier = smooth(3.3f, 4.3f, logArea) * smooth(-0.5f, 0.5f, cold + reach);
  const float ice = smooth(0.4f, 0.9f, glacier) * smooth(0.35f, 0.6f, s.up);
  const float iceFree = 1 - smooth(0.0f, 0.4f, glacier);

  SurfaceLayers out;
  out.ice = ice;
  out.snow = snowy * gentle * (1 - ice);
  const float shore = smooth(-20.0f, 0.0f, s.height); // no grass on the seabed
  out.grass = warm * cover * (0.35f + 0.65f * std::max(wet, sediment)) * shore * iceFree;
  out.dirt = std::max(0.0f, cover - out.snow - out.grass) * iceFree;
  out.rock = std::max(0.0f, 1 - out.ice - out.snow - out.grass - out.dirt);
  return out;
}

SurfaceLayers airlessLayers(const BiomeSample& s) {
  const float t = std::clamp((s.up + 0.05f * s.jitter - 0.74f) / 0.14f, 0.0f, 1.0f);
  SurfaceLayers out;
  out.dirt = t * t * (3 - 2 * t);
  out.rock = 1 - out.dirt;
  return out;
}

} // namespace cms
