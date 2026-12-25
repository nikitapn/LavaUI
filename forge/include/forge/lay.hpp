#pragma once
// Pipes from one place to another, and rows of one part: what a brush draws,
// worked out from what is shown. The world is asked with what comes out.
#include <optional>
#include <vector>

#include "forge/snap.hpp"

namespace forge {

/// Where a pipe begins or ends: the first cell of its own.
struct PipeEnd {
  uint32_t construct = 0;
  Grid grid{};
  WorldId on = 0;
  Cell cell{};
  /// The way out of what it is joined to there. Without one it ends in the open.
  std::optional<Way> way{};
  /// To join a pipe by its side that one gives way to these.
  std::vector<uint32_t> away{};
  std::vector<Piece> put{};
};
/// An open port that is pointed at, the side of a pipe, a wall or the ground.
std::optional<PipeEnd> pipeEnd(const Shown& world, const Pointing& at);
/// The open port nearest to a place, within a third of a metre, or else the
/// place itself.
std::optional<PipeEnd> pipeEnd(const Shown& world, DVec3 at, WorldId on = 0);

/// A port that has nothing at it: the middle of its face, and the way out.
struct OpenPort {
  DVec3 at;
  Vec3 way;
};
std::vector<OpenPort> openPorts(const Shown& world, DVec3 at, double within, WorldId on = 0);

/// The shortest way with few bends, round what is built, and out of the ground
/// where that is not much farther. None when there is no way.
std::optional<Assemble> layPipe(const Shown& world, const PipeEnd& from, const PipeEnd& to);

/// So many of the first one as reach to a cell, along one or two of the axes
/// of the grid, and only where there is room. Nothing for less than one.
Assemble row(const Shown& world, const Placing& first, const Cell& to, WorldId on = 0);
/// The cell that is pointed at, as far from the first one as the pointer went
/// since, in the plane that faces `across`: the side of what that was put to.
Cell alongRow(const Placing& first, const Pointing& at, Way across);

}  // namespace forge
