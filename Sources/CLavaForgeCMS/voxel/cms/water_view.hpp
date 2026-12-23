#pragma once

// The 2.5D water of some tiles as it stood at one moment, to ask how deep it
// is at a point: a copy, so that whoever wades in it asks on their own thread
// while the flood goes on, or after it was paged out.

#include "voxel/cms/layered_flow.hpp"

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace cms {

// Water at a point: elevations above the datum (a flat volume's y), and how
// it runs there, m/s in the volume's frame.
struct WaterAt {
  float surface = 0, floor = 0;
  vec3 velocity{};
};

class WaterView {
public:
  // The tiles within a tile's side of any of `centres`, or every wet one.
  // Reads the few back from the GPU that are only there.
  static std::shared_ptr<const WaterView> near(const LayeredFlow& flow, std::span<const vec3> centres);
  static std::shared_ptr<const WaterView> all(const LayeredFlow& flow);

  // Whether it was made for somewhere within `far` of `pos`.
  bool madeFor(const vec3& pos, float far) const;
  // Whether the flood had a tile over `pos`; its water there, if any stands
  // about that height. Feet a little under a floor still count, as a column
  // has one floor for a metre of slope.
  bool covers(const vec3& pos) const;
  std::optional<WaterAt> at(const vec3& pos) const;

private:
  struct Water {
    float floor, surface, vx, vz;
    u8 column; // of kTileCols
  };
  struct Tile {
    LayeredFlow::TileKey key;
    std::vector<Water> water;
  };
  LayeredFlow::Settings settings_;
  std::vector<vec3> centres_;
  HashMap<u64, Tile> tiles_;
  static_assert(LayeredFlow::kTileCols <= 256);

  static std::shared_ptr<WaterView> of(const LayeredFlow& flow, const std::vector<LayeredFlow::TileKey>& keys);
  const Tile* find(const vec3& pos, i32& lx, i32& lz, double& elev) const;
};

} // namespace cms
