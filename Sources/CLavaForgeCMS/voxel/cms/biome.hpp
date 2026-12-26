#pragma once

// Surface layers on a planet, from where the ground sits and what its water
// did. The erosion bake stores drainage area and deposit beside elevation
// (see PlanetAsset::Flow); a planet without them still gets the climate,
// as if every slope were dry and untouched.
//
// Distances are planet units, which the shipped planets use as metres, and
// the climate lines are tuned for their relief of about ±1.5 km.

#include "voxel/cms/types.hpp"

namespace cms {

struct BiomeSample {
  float height = 0;   // above the planet's datum radius, see climateHeight
  float latitude = 0; // |sin latitude|: 0 at the equator, 1 at the poles
  float up = 1;       // ground normal . radial: 1 flat, 0 vertical
  float area = 0;     // upstream drainage area, square units
  float deposit = 0;  // ground the bake deposited (+) or eroded (-)
  float jitter = 0;   // noise in [-1, 1] that wanders the climate lines
};

// Weights sum to 1. Dirt and ice never overlap, nor do snow and grass, so
// each pair packs into one signed number (see packLayers).
struct SurfaceLayers {
  float rock = 1, dirt = 0, grass = 0, snow = 0, ice = 0;
};

// The height the climate goes by. The same erosion makes a larger planet's
// mountains higher, by about the root of its size, and the snowline goes up with
// them. One no larger than the shipped 10 km is as it is.
float climateHeight(double height, double radius);

SurfaceLayers planetLayers(const BiomeSample& s);
// Without air there is only dust, and rock where it is too steep for dust.
SurfaceLayers airlessLayers(const BiomeSample& s);

// The vertex carries two numbers: x = dirt - ice and y = snow - grass. Rock
// is what is left, which voxel_body.glsl recovers. Interpolating across a
// triangle stays meaningful because each pair's members never meet without
// rock between them.
inline vec2 packLayers(const SurfaceLayers& l) { return vec2(l.dirt - l.ice, l.snow - l.grass); }

} // namespace cms
