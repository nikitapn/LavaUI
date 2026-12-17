#pragma once

#include "voxel/cms/water_lattice.hpp"

namespace cms {

// Runtime virtual pipes on the dual cells of the water lattice. The
// solver owns all finite water once seeded. Only the sea has fixed head.
// Slot arguments are WaterGround vertex indices on any incident face.
class SurfaceFlow {
public:
  static constexpr u32 tileSide = 16;
  static constexpr double tick = 0.05; // seconds, subdivided for small cells

  SurfaceFlow(const WaterGround& ground, float seaLevel);
  // The caller holds the ground immutable during the batch. Re-read
  // sculpted beds before advancing, retaining volumes and unaffected flux.
  void advance(const WaterGround& ground, u32 ticks);
  WaterMap map(const WaterGround& ground) const;

  double depth(u32 slot) const;
  double discharge(u32 from, u32 to) const; // m³/s, positive towards to
  bool moving() const { return moving_; }
  size_t tiles() const { return tiles_.size(); }
  size_t columns() const { return cells_.size(); }
  double stored() const;
  double initial() const { return initial_; }
  double oceanIn() const { return oceanIn_; }
  double oceanOut() const { return oceanOut_; }

private:
  struct Cell {
    u32 slot;
    double area, bed, volume = 0;
    bool sea, expanded = false;
    double head = 0, out = 0, scale = 1;
  };
  struct Edge {
    u32 a, b;
    double width, length;
    double flow = 0;
  };
  // A zero entry has no cell yet. Indices survive vector growth when a
  // front wakes another tile, and copies need no pointer repair.
  using Tile = std::array<u32, tileSide * tileSide>;
  HashMap<u32, Tile> tiles_;
  std::vector<Cell> cells_;
  std::vector<Edge> edges_;
  water::Lattice lat_;
  double radius_, sea_, initial_ = 0, oceanIn_ = 0, oceanOut_ = 0;
  bool moving_ = false;

  u32 canonical(u32 slot) const;
  std::pair<u32, u32> address(u32 slot) const;
  u32 find(u32 slot) const;
  u32 ensure(const WaterGround& ground, u32 slot);
  void expand(const WaterGround& ground, u32 index);
  void step(const WaterGround& ground, double dt);
};

} // namespace cms
