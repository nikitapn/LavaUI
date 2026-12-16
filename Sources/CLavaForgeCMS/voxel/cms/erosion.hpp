#pragma once

// Level 1 of the planet baker (docs/forge-planet-assets.md#erosion-and-baking):
// tectonic uplift and fluvial erosion over the whole sphere, on the CPU.
//
// The stream power law dh/dt = U - K A^m S (n = 1) is solved implicitly
// (Braun and Willett 2013): each step routes every vertex to its steepest
// neighbour, orders vertices from the outlets upstream and solves each one
// against its already updated receiver, so large time steps stay stable.
// Enclosed depressions are filled first (Priority-Flood+epsilon, Barnes et
// al. 2014): water spills through the lowest pass, and the cells below the
// spill level form a lake that does not erode.
//
// Three hillslope terms shape the ground between channels. Fluvial erosion
// fades in only as drainage area passes a channel threshold, so sheet flow
// cuts no single-cell rills. Linear diffusion (soil creep), solved
// implicitly, rounds ridges and fills one-cell notches. Slopes above a
// critical gradient fail, which bounds the relief the first two allow.
//
// The lattice is the planet asset's cube projection with n intervals per
// face edge. Vertices on seams and corners are shared, so routing crosses
// faces like any other edge and rivers need no stitching.

#include "voxel/cms/planet_asset.hpp"

#include <functional>
#include <span>
#include <string>
#include <vector>

namespace cms::erosion {

using Direction = PlanetAsset::Direction;

class SphereGrid {
public:
  SphereGrid(u32 n, double radius);
  u32 intervals() const { return n_; }
  double radius() const { return radius_; }
  u32 size() const { return u32(directions_.size()); }
  // i and j run from 0 to n along the face's U and V axes.
  u32 vertex(u32 face, u32 i, u32 j) const { return faces_[(size_t(face) * (n_ + 1) + j) * (n_ + 1) + i]; }
  const Direction& direction(u32 v) const { return directions_[v]; }
  // Vertices sharing a face quad: 8 inside a face and along an edge, 6 at a
  // cube corner. Symmetric.
  std::span<const u32> neighbours(u32 v) const {
    return {adjacency_.data() + offsets_[v], adjacency_.data() + offsets_[v + 1]};
  }
  // Metres to each neighbour, in the same order.
  std::span<const double> spacing(u32 v) const {
    return {spacing_.data() + offsets_[v], spacing_.data() + offsets_[v + 1]};
  }
  // Metres between two vertices on the sphere.
  double distance(u32 a, u32 b) const;
  // Square metres of the vertex's dual cell; sums to the sphere's area.
  double area(u32 v) const { return areas_[v]; }
  // Bilinear on the face that sampling prefers (X, then Y, then Z).
  double sample(std::span<const double> values, Direction d) const;

private:
  u32 n_;
  double radius_;
  std::vector<u32> faces_;
  std::vector<Direction> directions_;
  std::vector<u32> offsets_, adjacency_;
  std::vector<double> spacing_, areas_;
};

struct Params {
  u64 seed = 1;
  u32 steps = 200;
  double dt = 2e4;         // years per step
  double k = 2e-5;         // erodibility, m^(1-2m) per year
  double m = 0.5;          // drainage area exponent; the slope exponent is 1
  double uplift = 5e-4;    // peak rock uplift, metres per year
  double seaLevel = 0;     // metres relative to the mean radius
  double relief = 600;     // amplitude of the initial continents, metres
  // Erodibility scales by A² / (A² + Ac²): sheet flow from small areas does
  // not cut channels. Zero disables the threshold.
  double channelArea = 500; // m²
  double diffusion = 0.004; // hillslope diffusivity, m² per year; zero disables
  // Steeper ground fails: landslides cut it back to this gradient, and the
  // channels carry the debris away. Zero disables.
  double criticalSlope = 0.75;
};

// Elevation in metres above the mean radius and uplift in metres per year.
struct Terrain {
  std::vector<double> elevation, uplift;
};
// Seeded continents with uplift concentrated along ridged belts inland.
Terrain synthetic(const SphereGrid& grid, const Params& params);

// Hydrology of one elevation field.
struct Drainage {
  std::vector<double> water;  // filled surface: sea level offshore, spill level in lakes
  std::vector<u32> receiver;  // steepest descent on the water surface; outlets are their own
  std::vector<u32> stack;     // outlets first, every vertex after its receiver
  std::vector<double> area;   // upstream area including the vertex, m²
  // Land under a filled depression. Offshore vertices are below sea level instead.
  bool lake(u32 v, const std::vector<double>& h, double seaLevel) const {
    return h[v] > seaLevel && water[v] > h[v];
  }
};
Drainage drain(const SphereGrid& grid, const std::vector<double>& elevation, double seaLevel);

struct Result {
  std::vector<double> elevation;
  Drainage drainage;
};
// Runs params.steps steps. progress(step) may be empty.
Result erode(const SphereGrid& grid, Terrain terrain, const Params& params,
             const std::function<void(u32)>& progress = {});

// Checkpoints let level 2 rerun without level 1. Elevation, water surface
// and drainage area are stored as f32, receivers as u32, compressed and
// checksummed.
void saveCheckpoint(const std::string& path, const SphereGrid& grid, const Params& params, const Result& result);
struct Checkpoint {
  u32 intervals;
  double radius;
  Params params;
  std::vector<float> elevation, water, area;
  std::vector<u32> receiver;
};
Checkpoint loadCheckpoint(const std::string& path);
// The checkpoint saveCheckpoint would write, without the file.
Checkpoint snapshot(const SphereGrid& grid, const Params& params, const Result& result);

} // namespace cms::erosion
