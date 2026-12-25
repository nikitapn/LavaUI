#pragma once
// Who is to know of what. The worlds are cut into cells, and somebody watches
// those that are near enough: so a change costs as much as there are who see
// it, however many there are elsewhere.
//
// Small things matter only from near by and large ones from far off, so there
// is a grid of cells for each of a few distances, and a thing is in one.
#include <array>
#include <span>
#include <unordered_map>
#include <vector>

#include "forge/simulation.hpp"

namespace forge::net {

/// Where something is, and from how far off it is to be known.
struct Reach {
  DVec3 middle;
  double metres = 0;
};
/// `at`: of what moves, which says itself where it is.
Reach reachOf(const Thing& thing, std::optional<DVec3> at = {});

class Nearby {
  struct Cell;

 public:
  /// Has to stay where it is while it watches.
  struct Watcher {
    /// What may have come near or gone since this was last emptied, some of it
    /// twice. Whether it is near is for `watches` to say.
    std::vector<EntityId> touched;

   private:
    friend class Nearby;
    struct Ring {
      std::optional<Spot> from;
      std::vector<Cell*> cells;
    };
    std::array<Ring, 5> rings_;
  };

  /// It is there, or is there now. Cheap while it stays in its cell.
  void put(EntityId id, Spot at, double reach);
  void take(EntityId id);
  /// From here from now on.
  void look(Watcher& w, Spot from);
  void leave(Watcher& w);

  std::span<Watcher* const> watching(EntityId id) const;
  bool watches(const Watcher& w, EntityId id) const;
  /// Where it was put last, for one that is there.
  const Spot* at(EntityId id) const;
  size_t cells() const;

 private:
  struct Name {
    int32_t x, y, z;
    WorldId on;
    friend bool operator==(const Name&, const Name&) = default;
  };
  struct Hash {
    size_t operator()(const Name& n) const;
    size_t operator()(EntityId id) const;
  };
  struct Cell {
    Name name;
    int level;
    std::vector<EntityId> things;
    std::vector<Watcher*> by;
  };
  struct Placed {
    Cell* cell;
    size_t slot;
    Spot at;
  };
  static Name nameOf(int level, Spot at);
  static double farOff(const Cell& cell, Spot from);
  Cell& cellOf(int level, const Name& name);
  void drop(Placed& placed);
  void enter(Watcher& w, Cell& cell);

  std::array<std::unordered_map<Name, Cell, Hash>, 5> levels_;
  std::unordered_map<EntityId, Placed, Hash> things_;
  std::vector<Watcher*> watchers_;
};

}  // namespace forge::net
