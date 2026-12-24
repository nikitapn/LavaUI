#pragma once
// What can be built: sizes, what of a part is solid, and what it is to water
// and electricity. The one list of them is a file the editor reads as well,
// Sources/LavaForgeCore/Resources/parts.json; how parts look is not read here.
#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "forge/math.hpp"

namespace forge {

using Cell = std::array<int, 3>;
struct CellBox {
  Cell lo, hi;  ///< both in it
};

struct PartDef {
  std::string id;
  /// Round its cells.
  CellBox bounds{};
  /// Its cells as boxes: those it names, or its bounds when it fills them, or
  /// each by itself.
  std::vector<CellBox> solids;
  bool stopsWater = false;
  int footing = 0;

  /// Slides up the part's own Y when it opens, `travel` cells.
  struct Panel {
    CellBox cells{};
    int travel = 0;
  };
  std::optional<Panel> panel;

  struct Turbine {
    float volts = 0, maxWatts = 0, efficiency = 0, bore = 0, height = 0;
  };
  struct Load {
    float volts = 0, watts = 0;
  };
  struct Transformer {
    float low = 0, high = 0, ohms = 0, ironWatts = 0;
  };
  std::optional<Turbine> turbine;
  std::optional<Load> load;
  std::optional<Transformer> transformer;
  bool pole = false;
  /// Where the wires are tied, by side: m from the origin of its model.
  std::vector<std::vector<Vec3>> terminals;
  /// It has pipes.
  bool plumbed = false;

  /// The middle of its bounds at ground level, from the middle of its first
  /// cell, in cells: where its model has its origin.
  Vec3 origin() const {
    return {float(bounds.lo[0] + bounds.hi[0]) / 2, float(bounds.lo[1] + footing) - 0.5f, float(bounds.lo[2] + bounds.hi[2]) / 2};
  }
};

using Parts = std::map<std::string, PartDef>;

/// Empty, with a reason, when it cannot be read.
Parts readParts(const std::filesystem::path& file, std::string& error);

/// One of the 24 ways a part can be put on its grid, as scenes number them.
struct Turned {
  std::array<Cell, 3> axes;  ///< where X, Y and Z go

  /// `index` under 24.
  static const Turned& at(int index);
  Cell operator()(const Cell& c) const;
  Quat turn() const;
};

}  // namespace forge
