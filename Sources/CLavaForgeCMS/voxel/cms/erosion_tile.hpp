#pragma once

// Level 2 of the planet baker, one batch of tiles at a time: hydraulic
// erosion with the virtual pipe model (Mei, Decaudin and Hu 2007) and
// thermal weathering, on square lattices of `side` vertices.
//
// A step runs six passes. Every pass writes only its own cell, so the
// result does not depend on the order cells run in, and the GPU kernels in
// shaders/erosion_tile.comp are the same functions:
//
//   flux       outflow through the four pipes, scaled so no cell drains
//              below empty. A pipe across the tile edge drains to a
//              surface level with the cell's ground, so rivers leave freely.
//   water      new depth from the net flow, velocity from the flow through
//              the cell, the sine of the ground slope and the lowest
//              neighbouring ground
//   erode      apply last step's thermal change, then dissolve ground into
//              suspended sediment below the transport capacity, never below
//              the lowest neighbour, or deposit above it. Digging pits would
//              bead channel beds into pits and bars.
//   transport  carry sediment back along the velocity (semi-Lagrangian)
//   settle     evaporate, then add rain and the fixed river inflows; below
//              sea level the surface is held at sea level
//   thermal    each pair of the eight neighbours steeper than the talus
//              slope exchanges ground; banks of running water fail at a
//              lower slope. Pairs compute the same amount with opposite
//              signs, so ground is conserved exactly.
//
// Cell spacing comes from the caller per cell, because a cube-sphere
// lattice is not uniform. `metric` holds, per vertex, the metres to the
// next vertex in +x and in +y and the cell's area.
//
// simulate() is the reference. GpuTileEroder runs the same steps on a
// Vulkan device and matches it to float rounding.

#include "util/types.hpp"

#include <vector>

namespace cms::erosion {

// Matches the uniform block in shaders/erosion_tile.comp.
struct TileParams {
  u32 side = 0;  // vertices per tile edge
  u32 tiles = 0; // tiles in the batch
  u32 pad0 = 0, pad1 = 0;
  // Stable to about 0.3 s at 4 m spacing. The run is a storm: heavy rain
  // makes channels in thousands of steps instead of millions.
  float dt = 0.25f;            // seconds per step
  float gravity = 9.81f;       // m/s²
  float rain = 1e-4f;          // metres of water per second on every cell
  float evaporation = 5e-4f;   // fraction of the water per second
  float capacity = 0.05f;      // sediment carried per (m/s of speed · sine of slope)
  float dissolve = 0.3f;       // fraction of the capacity deficit eroded per second
  float deposit = 0.5f;        // fraction of the excess deposited per second
  float depthScale = 0.5f;     // capacity reaches full strength at this water depth, m
  float minSine = 0.02f;       // capacity floor on flat ground, so sediment still moves
  float maxErode = 0.01f;      // metres of ground per cell and step at most
  float maxSpeed = 8.0f;       // m/s
  float minDepth = 1e-4f;      // shallower water has no velocity
  float talus = 0.8f;          // tangent of the angle of repose
  float thermal = 0.2f;        // fraction of the excess exchanged per second
  float seaLevel = 0.0f;       // metres
  // Banks undercut by a stream fail at a lower angle: a pair where either
  // cell carries more than wetFlow of discharge per metre of width (speed
  // times depth) uses wetTalus. Sheet flow is too shallow and lakes and the
  // sea are too still, so hillslopes and shores keep the dry angle.
  float wetTalus = 0.35f;
  float wetFlow = 0.05f;       // m²/s
  // Set by simulate(), not by callers: the weight each step adds to the
  // mean discharge, zero before averageStart().
  float average = 0.0f;
  float pad3 = 0.0f, pad4 = 0.0f;
};
static_assert(sizeof(TileParams) == 96);

// Per vertex, tile after tile, rows of `side`.
struct TileBatch {
  u32 side = 0, tiles = 0;
  std::vector<float> terrain;  // ground, metres
  std::vector<float> water;    // depth, metres
  std::vector<float> sediment; // suspended, metres of ground
  std::vector<float> metric;   // 4 per vertex: +x metres, +y metres, area m², unused
  std::vector<float> inflow;   // m³/s added each step, from outside the tile
  // Output: 2 per vertex, the mean unit discharge (velocity times depth)
  // along +x and +y from averageStart(steps) on, m²/s. One snapshot of a
  // storm sloshes; the mean says where water runs.
  std::vector<float> discharge;

  size_t cells() const { return size_t(side) * side * tiles; }
  void resize(u32 side, u32 tiles);
};

// The internal state the passes carry between steps. Zero at the start.
struct TileFlow {
  std::vector<float> flux;     // 4 per vertex: -x, +x, -y, +y, m³/s
  std::vector<float> velocity; // 4 per vertex: vx, vy, sine of slope, lowest neighbouring ground
  std::vector<float> scratch;  // thermal change, then transported sediment
};

// The step discharge starts averaging at: half way, on a multiple of the
// GPU's submission chunk so both backends average the same steps.
constexpr u32 kStepsPerSubmit = 64;
inline u32 averageStart(u32 steps) { return steps / 2 / kStepsPerSubmit * kStepsPerSubmit; }

void simulate(TileBatch& batch, const TileParams& params, u32 steps, TileFlow* flow = nullptr);

} // namespace cms::erosion
