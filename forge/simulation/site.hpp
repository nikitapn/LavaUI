#pragma once
// What stands near the way that is pointed along, as it is shown: for finding
// where parts go, before the world is asked.
#include <algorithm>
#include <optional>
#include <span>
#include <vector>

#include "forge/simulation.hpp"

namespace forge {

/// So near to something built, a part on the ground joins its grid, m.
constexpr double kJoins = 16;

struct Built {
  uint32_t construct;
  const Grid* grid;
  const Piece* piece;
  const PartDef* def;
  CellBox bounds;
};

inline bool overlap(const Piece& a, const PartDef& def, const Piece& b, const PartDef& other) {
  return std::ranges::any_of(def.takes, [&](const CellBox& x) {
    return std::ranges::any_of(other.takes, [&](const CellBox& y) { return a.on(x).touches(b.on(y)); });
  });
}

struct Site {
  std::vector<PiecesSpec> pieces;
  std::vector<Built> built;

  Site(const Shown& world, const Parts& parts, DVec3 a, DVec3 b, double within, WorldId on) : pieces(world.built(a, b, within, on)) {
    for (const PiecesSpec& p : pieces)
      for (const Piece& piece : p.pieces)
        if (const PartDef* def = parts.find(piece.kind)) built.push_back({p.construct, &p.grid, &piece, def, piece.on(def->bounds)});
  }
  Site(const Site&) = delete;
  Site& operator=(const Site&) = delete;

  /// But for the parts in `gone`, which are to go.
  bool fits(uint32_t construct, const Piece& piece, const PartDef& def, std::span<const uint32_t> gone = {}) const {
    const CellBox bounds = piece.on(def.bounds);
    return std::ranges::none_of(built, [&](const Built& b) {
      return b.construct == construct && b.bounds.touches(bounds) && std::ranges::find(gone, b.piece->part) == gone.end() && overlap(piece, def, *b.piece, *b.def);
    });
  }
  /// Another one is joined already to a port that looks `dir`, to `next`.
  bool taken(uint32_t construct, const PartDef::Port& port, const Cell& next, Way dir) const {
    return std::ranges::any_of(built, [&](const Built& b) {
      if (b.construct != construct || !b.bounds.touches({next, next})) return false;
      const Turned& turned = Turned::at(b.piece->rot);
      return std::ranges::any_of(b.def->ports, [&](const PartDef::Port& p) {
        return p.fits(port) && b.piece->cell + turned(p.cell) == next && turned(p.dir) == opposite(dir);
      });
    });
  }
  /// Whose grid a part on the ground there joins.
  const Built* joins(DVec3 at) const {
    const Built* near = nullptr;
    double best = kJoins;
    for (const Built& b : built) {
      const auto [middle, half] = metres(*b.grid, b.bounds);
      const DVec3 d = b.grid->inside(at) - DVec3(middle);
      const double off = length(DVec3{std::max(std::abs(d.x) - half.x, 0.0), std::max(std::abs(d.y) - half.y, 0.0), std::max(std::abs(d.z) - half.z, 0.0)});
      if (off < best) best = off, near = &b;
    }
    return near;
  }
};

/// Of a construct that is begun there.
inline Grid begun(DVec3 at, const WorldSettings& settings) {
  if (!(settings.planetRadius > 0)) return {};
  const Vec3 up(normalized(at));
  const Vec3 side = normalized(cross(std::abs(up.y) < 0.99f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}, up));
  return {{at, fromAxes(side, up, cross(side, up))}};
}

}  // namespace forge
