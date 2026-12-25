#pragma once

#include "voxel/cms/field_sources.hpp"

#include <array>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

namespace cms {

// Faces are +X, -X, +Y, -Y, +Z, -Z. The two other coordinates in cyclic
// order run from -1 to +1. A face has 2^level tiles along each axis.
class PlanetAsset {
public:
  struct ReadError : std::runtime_error { using std::runtime_error::runtime_error; };
  static constexpr u32 cells = 64;
  static constexpr size_t tileBytes = (cells + 1) * (cells + 1) * sizeof(float);
  static constexpr u32 maxLevel = 8;
  using Direction = std::array<double, 3>;
  using Height = std::function<double(Direction)>;

  // Where water runs, stored beside the elevation by an eroding bake. A
  // separate tile range with its own cache: geometry never reads it.
  struct Flow {
    // Downstream, as components along the unit lattice axes of the face's
    // U and V (not orthogonal near corners): unit length, or zero.
    float u = 0, v = 0;
    float area = 0;      // upstream drainage area, m²; 0 below 1 m²
    float deposit = 0;   // metres of ground the bake deposited (+) or eroded (-)
    float slope = 0;     // ground gradient, rise over run; stored up to 1
  };
  // 4 bytes per vertex. The direction scaled by the slope is one vector,
  // so it interpolates smoothly and costs no extra byte. Area keeps a sixth
  // of an octave, and deposit is square-root companded to ±16 m: 1 mm steps
  // near zero, 0.25 m at 16 m.
  struct FlowSample {
    i8 u = 0, v = 0;
    u8 area = 0;
    i8 deposit = 0;
    static FlowSample encode(const Flow& flow);
    Flow decode() const;
  };
  // Flow at lattice vertex (i, j) of `level`, both in [0, 64 << level]. A
  // coarse vertex should summarise its footprint, so it is the caller's
  // to aggregate: rivers vanish if coarse levels only point sample.
  using Channels = std::function<Flow(u32 face, u32 level, u32 i, u32 j)>;

  // Height is a deterministic function of a unit direction in planet space.
  // The baker keeps one decoded tile and the directory metadata in memory.
  static ContentId bake(const std::string& path, double radius, u32 level, const Height& height,
                        const Channels& channels = {});
  static double synthetic(Direction dir);
  static Direction direction(u32 face, double u, double v);

  explicit PlanetAsset(const std::string& path, size_t budget = 64u << 20);
  TerrainSource source() const;
  double radius() const; // the datum elevations are above
  double outerRadius() const;
  u32 levels() const;
  double elevation(u32 face, double u, double v, u32 level) const;
  bool hasChannels() const;
  // Bilinear in direction, log area and deposit. Throws without channels.
  Flow flow(u32 face, double u, double v, u32 level) const;
  // Tile (i, j) of `level` as stored, row by row, for whoever reads all of it.
  // Read past the cache: a scan of the planet would only wash it out, and its
  // lock costs more than a vertex does.
  using FlowTile = std::array<FlowSample, size_t(cells + 1) * (cells + 1)>;
  std::shared_ptr<const FlowTile> flowTile(u32 face, u32 level, u32 i, u32 j) const;
  struct Stats {
    size_t residentBytes, pinnedBytes;
    u64 reads, evictions; // reads include the roots and every prefetch
    u64 prefetchReads, prefetchHits;
    u64 flowReads; // channel tiles read, which elevation queries never cause
  };
  Stats stats() const;
  // Read ahead the tiles a cut from this view is likely to sample, nearest
  // first, within `budget` compressed bytes. The cut's cell width at a
  // distance d is about max(cellSize, pixelError * d / focalPx); a tile is
  // wanted where its level's error is within 1/32 of that. Edge probes stop
  // at 1/8, but corner samples near the surface refine further, and the
  // tighter bound measured twice the useful reads with the same amplification.
  // Replaces the previous read-ahead queue.
  void prefetch(const vec3& eye, float focalPx, float pixelError, float cellSize, size_t budget) const;

private:
  struct Store;
  std::shared_ptr<Store> store_;
};

} // namespace cms
