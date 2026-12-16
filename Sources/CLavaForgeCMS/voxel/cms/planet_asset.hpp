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

  // Height is a deterministic function of a unit direction in planet space.
  // The baker keeps one decoded tile and the directory metadata in memory.
  static ContentId bake(const std::string& path, double radius, u32 level, const Height& height);
  static double synthetic(Direction dir);
  static Direction direction(u32 face, double u, double v);

  explicit PlanetAsset(const std::string& path, size_t budget = 64u << 20);
  TerrainSource source() const;
  double outerRadius() const;
  u32 levels() const;
  double elevation(u32 face, double u, double v, u32 level) const;
  struct Stats {
    size_t residentBytes, pinnedBytes;
    u64 reads, evictions; // reads include the roots and every prefetch
    u64 prefetchReads, prefetchHits;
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
