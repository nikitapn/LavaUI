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
  struct Stats { size_t residentBytes, pinnedBytes; u64 reads, evictions; };
  Stats stats() const;

private:
  struct Store;
  std::shared_ptr<Store> store_;
};

} // namespace cms
