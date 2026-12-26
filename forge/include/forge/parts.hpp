#pragma once
// What can be built, and how it stands on its grid: sizes, what of a part is
// solid, where its pipes begin, and what it is to water and electricity. The
// one list of them is a file the editor reads as well,
// Sources/LavaForgeCore/Resources/parts.json; how parts look is not read here.
#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "forge/math.hpp"

namespace forge {

/// A part the way scenes and the editor name it: by its construct, and by its
/// number in there.
struct PartRef {
  uint32_t construct = 0;
  uint32_t part = 0;
  friend constexpr auto operator<=>(PartRef, PartRef) = default;
};

using Cell = std::array<int, 3>;
inline Cell operator+(const Cell& a, const Cell& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
inline Cell operator-(const Cell& a, const Cell& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
struct CellBox {
  Cell lo, hi;  ///< both in it
  bool touches(const CellBox& o) const {
    for (size_t a = 0; a < 3; ++a)
      if (lo[a] > o.hi[a] || o.lo[a] > hi[a]) return false;
    return true;
  }
  friend bool operator==(const CellBox&, const CellBox&) = default;
};

/// A way along the grid: +X, -X, +Y, -Y, +Z, -Z.
using Way = uint8_t;
constexpr Way opposite(Way w) { return w ^ 1; }
inline Cell step(Way w) {
  Cell c{};
  c[w / 2] = w % 2 ? -1 : 1;
  return c;
}

struct PartDef {
  std::string id;
  /// Round its cells.
  CellBox bounds{};
  /// The cells it keeps to itself, as boxes.
  std::vector<CellBox> takes;
  /// What of them one bumps into: those it names, or all.
  std::vector<CellBox> solids;
  bool stopsWater = false;
  /// So many of its lowest cells go into the ground.
  std::optional<int> footing;

  /// Slides up the part's own Y when it opens, `travel` cells.
  struct Panel {
    CellBox cells{};
    int travel = 0;
  };
  std::optional<Panel> panel;

  enum class Carries : uint8_t { Water, Power, Structural };
  struct Port {
    uint8_t id = 0;
    Cell cell{};
    Way dir = 0;
    Carries kind = Carries::Water;
    float diameter = 0;  ///< m
    /// Whether two can face each other.
    bool fits(const Port& o) const { return kind == o.kind && (kind != Carries::Water || std::abs(diameter - o.diameter) <= 1e-3f); }
  };
  std::vector<Port> ports;

  struct Pipe {
    float length = 0, diameter = 0, roughness = 0;
  };
  /// All its ports are one place.
  struct Junction {
    float minorLossK = 0, diameter = 0;
  };
  struct Valve {
    float diameter = 0;
    bool checkValve = false;
  };
  struct Pump {
    float maxHeadMeters = 0, maxFlowM3s = 0, diameter = 0;
  };
  struct Intake {
    float maxFlowM3s = 0, diameter = 0;
  };
  struct Outlet {
    float nozzleDiameter = 0;
  };
  struct Tank {
    float capacityM3 = 0, baseHeight = 0, topHeight = 0;
  };
  std::variant<std::monostate, Pipe, Junction, Valve, Pump, Intake, Outlet, Tank> plumbing;

  struct Turbine {
    float volts = 0, maxWatts = 0, efficiency = 0, bore = 0, height = 0;
  };
  struct Load {
    float volts = 0, watts = 0;
  };
  /// Of a pump: started straight on the line it draws `inrush` times its watts,
  /// until it is up to speed.
  struct Motor {
    float volts = 0, watts = 0, inrush = 5, spinUpSeconds = 1;
  };
  struct Transformer {
    float low = 0, high = 0, ohms = 0, ironWatts = 0;
  };
  std::optional<Turbine> turbine;
  std::optional<Load> load;
  std::optional<Motor> motor;
  std::optional<Transformer> transformer;
  /// Of a generator: its volts, and the most it makes, W.
  struct Engine {
    float volts = 0, maxWatts = 0;
  };
  std::optional<Engine> engine;
  /// Charged from its side 0 with what is left over there, and gives to its
  /// side 1: the two are not one line. The most it takes or gives, W, and what
  /// it holds, J.
  struct Battery {
    float volts = 0, watts = 0, joules = 0;
  };
  std::optional<Battery> battery;
  /// Of a panel: the most it makes, W, and how high over the ground it turns, m.
  struct Solar {
    float volts = 0, maxWatts = 0, height = 0;
  };
  std::optional<Solar> solar;
  bool pole = false;
  /// Runs programs.
  bool controller = false, screen = false;
  /// Stands in the water and says how deep it is.
  bool floats = false;
  /// Drills straight down for a look at the rock.
  bool drill = false;
  /// Of an oil well: what makes it, what is put on it, and what shuts it in time.
  /// And what the oil goes through and is burnt in.
  enum class Oil : uint8_t { No, Rig, Head, Preventer, Separator, Generator, Injector, Mud, Water, Thumper };
  /// The end of a separator that gives water.
  static constexpr uint8_t kWaterEnd = 2;
  Oil oil = Oil::No;
  /// How fast one drills, m/s: a small one for a look is soon done.
  static constexpr double kExplores = 1, kDrills = 0.5;
  double speed() const { return drill ? kExplores : kDrills; }
  /// It only works on a well that an oil rig drilled.
  bool onWell() const { return oil == Oil::Head || oil == Oil::Injector; }
  /// A survey board, with a map on it.
  bool board = false;
  /// A radio mast, so many cells high over the ground.
  std::optional<float> mast;
  /// Where the wires are tied, by side: m from the origin of its model. A cable
  /// from here is no longer than `reach`.
  std::vector<std::vector<Vec3>> terminals;
  float reach = 40;

  /// The middle of its bounds at ground level, from the middle of its first
  /// cell, in cells: where its model has its origin.
  /// A pipe can end on it.
  bool pipes() const {
    for (const Port& p : ports)
      if (p.kind == Carries::Water) return true;
    return false;
  }
  Vec3 origin() const {
    return {float(bounds.lo[0] + bounds.hi[0]) / 2, float(bounds.lo[1] + footing.value_or(0)) - 0.5f, float(bounds.lo[2] + bounds.hi[2]) / 2};
  }
};

struct Parts {
  std::filesystem::path file;
  std::map<std::string, PartDef, std::less<>> all;
  const PartDef* find(std::string_view id) const {
    const auto it = all.find(id);
    return it == all.end() ? nullptr : &it->second;
  }
};
/// Null, with a reason, when it cannot be read.
std::shared_ptr<const Parts> readParts(const std::filesystem::path& file, std::string& error);

/// One of the 24 ways a part can be put on its grid, as scenes number them.
struct Turned {
  std::array<Cell, 3> axes;  ///< where X, Y and Z go

  static constexpr int kWays = 24;
  /// `index` under 24.
  static const Turned& at(int index);
  Cell operator()(const Cell& c) const;
  CellBox operator()(const CellBox& b) const;
  Way operator()(Way w) const;
  Quat turn() const;
};

/// A part on the grid of its construct.
struct Piece {
  uint32_t part = 0;
  std::string kind;
  Cell cell{};
  uint8_t rot = 0;
  /// Of a plain block: concrete, brick, dark stone or steel, as scenes number
  /// them.
  uint8_t material = 0;
  /// A box of the part's own cells, on the grid.
  CellBox on(const CellBox& own) const {
    const CellBox b = Turned::at(rot)(own);
    return {cell + b.lo, cell + b.hi};
  }
  friend bool operator==(const Piece&, const Piece&) = default;
};

/// How far from the middle of a grid anything is built, cells.
constexpr int kGridEnd = 1 << 20;

/// A construct's grid in the world.
struct Grid {
  Pose pose;
  float cell = 0.25f;

  Vec3 middle(const Cell& c) const { return Vec3{float(c[0]) + 0.5f, float(c[1]) + 0.5f, float(c[2]) + 0.5f} * cell; }
  /// Of a place in the world, in its space, m.
  DVec3 inside(DVec3 at) const;
  Cell cellAt(DVec3 at) const;
  /// `p` in metres from where the part's model has its origin.
  DVec3 point(const Piece& piece, const PartDef& def, Vec3 p) const {
    const Vec3 own = Turned::at(piece.rot).turn().turn(def.origin() * cell + p);
    return pose.at + DVec3(pose.turn.turn(middle(piece.cell) + own));
  }
  DVec3 out(Vec3 p) const { return pose.at + DVec3(pose.turn.turn(p)); }
  Quat turnOf(const Piece& piece) const { return pose.turn * Turned::at(piece.rot).turn(); }
};

/// Cells as the middle and half the size of a box in the grid's space, m.
inline std::pair<Vec3, Vec3> metres(const Grid& grid, const CellBox& box) {
  const Vec3 lo = grid.middle(box.lo), hi = grid.middle(box.hi), edge{grid.cell / 2, grid.cell / 2, grid.cell / 2};
  return {(lo + hi) * 0.5f, (hi - lo) * 0.5f + edge};
}

}  // namespace forge
