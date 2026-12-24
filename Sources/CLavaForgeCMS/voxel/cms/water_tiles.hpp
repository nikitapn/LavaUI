#pragma once

// The 2.5D water sent somewhere else, tile by tile: what a tile holds packed
// into so few bytes that it fits a datagram, and a flood that is not stepped
// but shows the tiles it is given. A tile that is not there is dry.
//
// Water at rest still trades a quantum here and there. A depth is only said
// again once it moved by more than that, so that calm tiles stay the same
// bytes and are not sent again and again.

#include "voxel/cms/layered_flow.hpp"

#include <array>
#include <optional>
#include <span>
#include <vector>

namespace cms {

struct TileWater {
  struct Sheet {
    std::array<float, LayeredFlow::kTileCols> depth{}; // m
    std::array<i8, 16> vx{}, vz{};                     // of 4 x 4 columns each, kVelocity
  };
  static constexpr float kVelocity = 0.1f; // m/s, up to 12.7
  // By the layers of a column, lowest first, as both sides find them in the
  // same ground. A bit in `there` for each that holds any.
  u8 there = 0;
  std::array<Sheet, LayeredFlow::kMaxLayers> sheets{};

  // Never more than kMostBytes: rough water is said less exactly.
  static constexpr size_t kMostBytes = 1000;
  std::vector<u8> packed() const;
  static std::optional<TileWater> unpacked(std::span<const u8> bytes);
};

// A tile's key in 64 bits, of level 0.
u64 tileName(const LayeredFlow::TileKey& key);
std::optional<LayeredFlow::TileKey> tileOf(u64 name, const LayeredFlow::Settings& settings);

// What there is to send of the water round some points.
class WaterShare {
public:
  struct Tile {
    vec3 centre{};
    TileWater said;
    std::vector<u8> bytes;
    u64 version = 0; // goes up when the bytes change
  };
  // The tiles within `reach` of any point as they are now. Those that fell
  // dry stay, and say so, as long as somebody is that near.
  void copy(const LayeredFlow& flow, std::span<const vec3> points, float reach);
  const HashMap<u64, Tile>& tiles() const { return tiles_; }

private:
  HashMap<u64, Tile> tiles_;
  u64 versions_ = 0;
};

// The other end of it, over a flood of its own.
class WaterShown {
public:
  void put(const LayeredFlow::TileKey& key, TileWater water);
  // Goes half the way to what was put last. False once it is there.
  bool advance(LayeredFlow& flow);

private:
  struct Tile {
    LayeredFlow::TileKey key;
    TileWater target, now;
    bool moving = true;
  };
  HashMap<u64, Tile> tiles_;
};

} // namespace cms
