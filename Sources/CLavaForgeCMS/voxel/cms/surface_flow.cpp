#include "voxel/cms/surface_flow.hpp"

#include <stdexcept>

#include "voxel/cms/parallel.hpp"

namespace cms {
namespace {
constexpr double gravity = 9.81;
constexpr double drag = 0.10; // per second, 10 s momentum decay time
// A wet vertex raises four whole quads to its head. A millimetre of
// runoff on a steep slope can thus look metres deep at the lower edge.
// Keep transporting this film, but omit it from both mesh and tint.
constexpr double visibleDepth = 0.01;
constexpr double dry = 1e-7; // metres, leave the residual in its owner
constexpr u32 missing = ~u32(0);
}

u32 SurfaceFlow::canonical(u32 slot) const {
  const auto [face, i, j] = water::locate(lat_, slot);
  if (!lat_.onSeam(i, j)) return slot;
  size_t twins[3];
  lat_.twins(face, i, j, twins);
  return u32(twins[0]);
}

std::pair<u32, u32> SurfaceFlow::address(u32 slot) const {
  const auto [face, i, j] = water::locate(lat_, canonical(slot));
  const u32 side = (lat_.side + tileSide - 1) / tileSide;
  return {(face * side + j / tileSide) * side + i / tileSide,
          (j % tileSide) * tileSide + i % tileSide};
}

u32 SurfaceFlow::find(u32 slot) const {
  const auto [tile, offset] = address(slot);
  const auto it = tiles_.find(tile);
  return it == tiles_.end() ? missing : it->second[offset] - 1;
}

u32 SurfaceFlow::ensure(const WaterGround& ground, u32 slot) {
  const auto [tile, offset] = address(slot);
  u32& entry = tiles_[tile][offset];
  if (!entry) {
    const double bed = ground.height(slot);
    cells_.push_back({canonical(slot), water::footprint(lat_, slot, radius_), bed, 0,
                      ground.base(slot) <= sea_ && bed <= sea_});
    entry = u32(cells_.size());
  }
  return entry - 1;
}

SurfaceFlow::SurfaceFlow(const WaterGround& ground, float seaLevel)
    : lat_{ground.cells(), ground.cells() + 1}, radius_(ground.radius()), sea_(seaLevel) {
  if (!(radius_ > 0) || !std::isfinite(sea_)) throw std::invalid_argument("invalid surface flow dimensions");
  // Start before any saved edits. Running equilibrium over the edits
  // first would send a breached lake straight past the surface solver.
  auto base = ground;
  base.clearDeltas();
  const auto seed = settleWater(base, sea_).state;
  initial_ = seed.stored();
  for (const auto& basin : seed.basins)
    for (const auto& c : basin.columns) {
      const u32 id = ensure(base, c.slot);
      cells_[id].volume = c.volume;
    }
}

void SurfaceFlow::expand(const WaterGround& ground, u32 index) {
  // An edge along a face seam occurs on both faces. Deduplicate by the
  // physical endpoints, also at cube corners (only three neighbours).
  std::array<u32, 4> neighbours;
  size_t count = 0;
  water::forTwins(lat_, cells_[index].slot, [&](size_t t) {
    const auto [face, i, j] = water::locate(lat_, t);
    const auto visit = [&](size_t s) {
      const u32 id = ensure(ground, u32(s));
      if (cells_[id].expanded) return; // the other endpoint built it
      for (size_t k = 0; k < count; ++k) if (neighbours[k] == id) return;
      neighbours[count++] = id;
    };
    if (i) visit(t - 1);
    if (i < lat_.n) visit(t + 1);
    if (j) visit(t - lat_.side);
    if (j < lat_.n) visit(t + lat_.side);
  });
  const auto direction = [&](u32 id) {
    const auto [f, i, j] = water::locate(lat_, cells_[id].slot);
    return PlanetAsset::direction(f, 2.0 * i / lat_.n - 1, 2.0 * j / lat_.n - 1);
  };
  const auto a = direction(index);
  for (size_t k = 0; k < count; ++k) {
    const u32 id = neighbours[k];
    const auto b = direction(id);
    const double chord = std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
    const double length = 2 * radius_ * std::asin(0.5 * chord);
    const double width = 0.5 * (cells_[index].area + cells_[id].area) / length;
    edges_.push_back({index, id, width, length});
  }
  cells_[index].expanded = true;
}

void SurfaceFlow::advance(const WaterGround& ground, u32 ticks) {
  if (ground.cells() != lat_.n || ground.radius() != radius_)
    throw std::invalid_argument("surface flow ground mismatch");
  // A cut can open the first path to the sea in a completely dry tile.
  for (const auto& [slot, delta] : ground.deltas()) {
    const u32 id = ensure(ground, slot);
    if (!cells_[id].expanded) expand(ground, id);
  }
  if (!ticks && ground.edited()) moving_ = true;
  for (auto& c : cells_) {
    const double bed = ground.height(c.slot);
    moving_ |= c.bed != bed;
    c.bed = bed;
    c.sea = ground.base(c.slot) <= sea_ && c.bed <= sea_;
    if (c.sea && c.volume > 0) {
      oceanOut_ += c.volume;
      c.volume = 0;
    }
  }
  // Pipe depth is capped by its length. Use a conservative lower bound
  // for cube-sphere spacing so new cells obey the same timestep.
  const double spacing = radius_ / lat_.n * 0.5;
  const u32 steps = std::max(1u, u32(std::ceil(tick * std::sqrt(gravity / spacing) * 4)));
  for (u32 t = 0; t < ticks; ++t)
    for (u32 i = 0; i < steps; ++i) step(ground, tick / steps);
}

void SurfaceFlow::step(const WaterGround& ground, double dt) {
  // Wake the one-ring before computing flux. Newly wet cells cannot
  // forward their inflow until the next substep.
  const size_t n = cells_.size();
  for (u32 i = 0; i < n; ++i)
    if (!cells_[i].expanded && cells_[i].volume > dry * cells_[i].area) expand(ground, i);
  for (auto& c : cells_) {
    c.head = c.sea ? sea_ : c.bed + c.volume / c.area;
    c.out = 0;
  }
  // Like erosion_tile.cpp, accelerate a pipe by the head difference.
  // Keep one signed discharge, with drag. Only the part above the higher
  // bed can cross the edge, so a lake cannot creep up a dry bank.
  for (auto& e : edges_) {
    auto& a = cells_[e.a];
    auto& b = cells_[e.b];
    const double depth = std::max(a.head, b.head) - std::max(a.bed, b.bed);
    if (depth <= dry || (a.sea && b.sea)) {
      e.flow = 0;
      continue;
    }
    const double section = e.width * std::min(depth, e.length);
    e.flow = (e.flow + dt * gravity * (a.head - b.head) * section / e.length) / (1 + drag * dt);
    auto& source = e.flow > 0 ? a : b;
    if (source.head <= std::max(a.bed, b.bed) + dry) e.flow = 0;
    source.out += std::abs(e.flow) * dt;
  }
  for (auto& c : cells_)
    c.scale = !c.sea && c.out > c.volume ? c.volume / c.out : 1;
  moving_ = false;
  for (auto& e : edges_) {
    if (!e.flow) continue;
    auto& source = cells_[e.flow > 0 ? e.a : e.b];
    auto& target = cells_[e.flow > 0 ? e.b : e.a];
    e.flow *= source.scale;
    const double v = source.sea ? std::abs(e.flow) * dt :
        std::min(source.volume, std::abs(e.flow) * dt);
    if (source.sea) oceanIn_ += v;
    else source.volume -= v;
    if (target.sea) oceanOut_ += v;
    else target.volume += v;
    moving_ |= v > 1e-9 * std::min(source.area, target.area);
  }
}

bool SurfaceFlow::exchange(const WaterGround* ground, u32 face, u32 i, u32 j, double volume) {
  if (ground && (ground->cells() != lat_.n || ground->radius() != radius_)) ground = nullptr;
  u32 corner[4];
  u32 count = 0;
  bool sea = false;
  for (u32 k = 0; k < 4; ++k) {
    const u32 slot = u32(lat_.slot(face, i + (k & 1), j + (k >> 1)));
    u32 id = find(slot);
    // The sea is implicit where the solver has not woken it (map()).
    if (id == missing && ground && ground->base(slot) <= sea_ && ground->height(slot) <= sea_) {
      sea = true;
      continue;
    }
    if (id == missing && volume < 0 && ground) id = ensure(*ground, slot);
    if (id == missing) continue;
    corner[count++] = id;
    sea = sea || cells_[id].sea;
  }
  if (!count && !sea) return false;
  volumetric_ += volume;
  moving_ = true;
  if (sea) {
    (volume > 0 ? oceanIn_ : oceanOut_) += std::abs(volume);
    return true;
  }
  if (volume < 0) {
    u32 low = corner[0];
    for (u32 k = 1; k < count; ++k)
      if (cells_[corner[k]].bed < cells_[low].bed) low = corner[k];
    cells_[low].volume -= volume;
    return true;
  }
  double held = 0;
  for (u32 k = 0; k < count; ++k) held += cells_[corner[k]].volume;
  if (held > 0) {
    const double keep = std::max(0.0, held - volume) / held;
    for (u32 k = 0; k < count; ++k) cells_[corner[k]].volume *= keep;
  }
  return true;
}

double SurfaceFlow::stored() const {
  double v = 0;
  for (const auto& c : cells_) v += c.volume;
  return v;
}

double SurfaceFlow::depth(u32 slot) const {
  const u32 id = find(slot);
  if (id == missing) return 0;
  const auto& c = cells_[id];
  return c.sea ? sea_ - c.bed : c.volume / c.area;
}

double SurfaceFlow::discharge(u32 from, u32 to) const {
  const u32 a = find(from), b = find(to);
  for (const auto& e : edges_) {
    if (e.a == a && e.b == b) return e.flow;
    if (e.a == b && e.b == a) return -e.flow;
  }
  return 0;
}

WaterMap SurfaceFlow::map(const WaterGround& ground) const {
  WaterMap map{lat_.n, float(sea_), {}};
  map.level.resize(size_t(6) * lat_.n * lat_.n, WaterMap::kDry);
  // Original sea samples are implicit, regardless of solver residency.
  parallelFor(6 * size_t(lat_.n), [&](size_t row) {
    const u32 face = u32(row / lat_.n), j = u32(row % lat_.n);
    for (u32 i = 0; i < lat_.n; ++i) {
      for (u32 k = 0; k < 4; ++k) {
        const size_t s = lat_.slot(face, i + (k & 1), j + (k >> 1));
        if (ground.base(s) <= sea_ && (!ground.edited() || ground.height(s) <= sea_)) {
          map.level[row * lat_.n + i] = float(sea_);
          break;
        }
      }
    }
  });
  for (const auto& c : cells_) {
    if (c.volume <= visibleDepth * c.area) continue;
    water::forTwins(lat_, c.slot, [&](size_t s) {
      const auto [face, i, j] = water::locate(lat_, s);
      for (u32 y = j ? j - 1 : j; y <= j && y < lat_.n; ++y)
        for (u32 x = i ? i - 1 : i; x <= i && x < lat_.n; ++x) {
          // A flat quad cannot represent a thin sheet on a steep bed.
          // Reject an uphill corner if extrapolating it across this cell
          // would exaggerate its depth by more than twentyfold. A lower
          // wet corner still contributes, including a pool at the foot.
          const double depth = c.volume / c.area;
          const double head = c.bed + depth;
          const size_t first = lat_.slot(face, x, y);
          const float low = std::min({ground.height(first), ground.height(first + 1),
                                      ground.height(first + lat_.side), ground.height(first + lat_.side + 1)});
          if (head - low > 20 * depth) continue;
          auto& level = map.level[(size_t(face) * lat_.n + y) * lat_.n + x];
          level = std::max(level, float(head));
        }
    });
  }
  return map;
}

} // namespace cms
