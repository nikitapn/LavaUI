#pragma once

// A planet's rivers at rest: the network its baked channels hold, and a
// water surface along it to draw. Nothing is simulated.
//
// The bake stores the drainage area of every lattice vertex, not which
// neighbour it drains to. Every vertex a river drains to is itself a river,
// so flooding the river vertices alone from their mouths upstream gives the
// same routes as the baker's flood of the whole planet, at a fraction of
// its cost.

#include "voxel/cms/planet_asset.hpp"

#include <array>
#include <vector>

namespace cms {

struct RiverMesh {
  struct Vertex {
    float position[3]; // planet space
    float velocity[3]; // of the water, m/s
    float depth;       // metres to the ground; negative under the bank
    float across;      // -1 at the left bank to 1 at the right
  };
  std::vector<Vertex> vertices;
  std::vector<u32> indices;
};

class RiverNetwork {
public:
  // Reads the asset's finest level: every vertex above the sea that drains
  // at least `minArea` m². Empty without channels.
  RiverNetwork(const PlanetAsset& asset, double seaLevel, double minArea = 5e4);

  // The rivers within `reach` metres of `eye` (planet space).
  RiverMesh mesh(const vec3& eye, double reach) const;

  // One lattice vertex of a river. Nodes are ordered downstream first.
  static constexpr u32 none = ~u32(0);
  struct Node {
    PlanetAsset::Direction direction; // unit, smoothed along the river
    float bed;                        // stored ground, metres above the datum
    float area;                       // drained, m²; 0 where it ends, in the sea
    u32 downstream = none;            // none where it ends
    u32 upstream = none;              // the largest river that joins here
  };
  const std::vector<Node>& nodes() const { return nodes_; }

  // A cross-section of the river and the water standing in it.
  static constexpr u32 samples = 9;
  struct Section {
    PlanetAsset::Direction direction;
    vec3 side;     // unit, to the right looking downstream
    float half;    // metres from the middle to either end
    float level;   // the water's, metres above the datum
    float slope;   // of the water along the river, rise over run
    float area;
    std::array<float, samples> ground;
  };
  // Metres from the middle to the edge of the water where nothing confines
  // it, and how deep it stands there, by drainage area.
  static float halfWidth(float area);
  static float depth(float area);
  // The water's surface at sample `k`, metres above the datum.
  static float surface(const Section& section, u32 k);

  // One river from its source to its mouth or to the river it joins.
  struct Reach {
    u32 first, count; // sections
  };
  const std::vector<Reach>& reaches() const { return reaches_; }
  const std::vector<Section>& sections() const { return sections_; }

private:
  double radius_;
  std::vector<Node> nodes_;
  std::vector<Reach> reaches_;
  std::vector<Section> sections_;
};

} // namespace cms
