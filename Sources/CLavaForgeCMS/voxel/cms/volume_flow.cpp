#include "voxel/cms/volume_flow.hpp"
#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/parallel.hpp"
#include "tracy/Tracy.hpp"
#include "voxel/cms/trace_memory.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace cms {
namespace {
constexpr i64 kBias = i64(1) << 20; // brick keys pack into 21 bits per axis
// Free-surface ghost distance floor, in cells. A side face of a surface
// oblique to the grid has a small upward component, so θ often falls far
// below 0.1 there; clamping it higher misplaces the surface and keeps a
// resting lake stirring. Lower still only makes the pressure system stiffer.
constexpr double kThetaMin = 0.01;
// How far up a column surface() looks for the free surface, in cells.
// A column full for longer is treated as under a roof: pressurised.
constexpr u32 kColumn = 32;
// Below this fraction an air cell's water is residue from the pressure
// tolerance. It would hover over a still surface, so it drops downhill.
constexpr double kMist = 1e-6;
// settle() pours only through a face within ~60° of straight down.
constexpr double kDownhill = 0.5;
// maxSpeed() ignores faces whose upwind cell is emptier than this: they
// carry almost nothing, and on a tilted grid the cut cells of a resting
// surface keep trading such traces.
constexpr double kWet = 1e-2;
// A cut cell or face below this fraction of open space counts as rock.
constexpr float kClosed = 1e-3f;

u32 nearIndex(int dx, int dy, int dz) { return u32((dx + 1) + 3 * ((dy + 1) + 3 * (dz + 1))); }
u32 local(i64 x, i64 y, i64 z) {
  return u32((x & 7) + VolumeFlow::side * ((y & 7) + VolumeFlow::side * (z & 7)));
}
// A cell's two tangential coordinates for `axis`, as an edge index.
u32 edgeIndex(u32 cell, int axis) {
  const u32 l[3] = {cell % 8, cell / 8 % 8, cell / 64};
  return l[(axis + 1) % 3] + 8 * l[(axis + 2) % 3];
}
} // namespace

VolumeFlow::d3 VolumeFlow::Gravity::operator()(const d3& p) const {
  if (!(toward > 0)) return vector;
  const d3 d{vector[0] - p[0], vector[1] - p[1], vector[2] - p[2]};
  const double l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  if (!(l > 0)) return d3{0, 0, 0};
  return d3{toward * d[0] / l, toward * d[1] / l, toward * d[2] / l};
}

VolumeFlow::Gravity VolumeFlow::uniform(d3 g) { return {g, 0}; }

VolumeFlow::Gravity VolumeFlow::towards(d3 centre, double g) { return {centre, g}; }

void VolumeFlow::syncCells() const {
  if (!summarized_) return;
  std::vector<u32> ids;
  for (u32 id = 0; id < bricks_.size(); ++id)
    if (bricks_[id].deviceOnly) ids.push_back(id);
  gpu_->download(*this, ids);
  summarized_ = false;
}

void VolumeFlow::useGpu(GpuVolumeFlow* gpu, bool resident) {
  syncCells();
  resident_ = gpu && resident;
  gpu_ = gpu;
  coldPressure_ = true;
  previousDt_ = transportSpeed_ = 0;
  for (auto& b : bricks_) b.dirty = true;
}

void VolumeFlow::setGravity(double g) {
  if (gravity_.toward > 0) {
    gravity_.toward = g;
    return;
  }
  auto& v = gravity_.vector;
  const double was = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  if (was > 0) for (double& x : v) x *= g / was;
}

VolumeFlow::VolumeFlow(DensityFn density, Gravity gravity, Settings settings)
    : density_(std::move(density)), gravity_(std::move(gravity)), set_(settings) {
  if (!density_ || !(set_.spacing > 0) || !(set_.tick > 0) || !(set_.cfl > 0) || !(set_.quantum >= 0))
    throw std::invalid_argument("invalid volume flow settings");
}

u64 VolumeFlow::pack(const std::array<i32, 3>& k) {
  return (u64(k[0] + kBias) << 42) | (u64(k[1] + kBias) << 21) | u64(k[2] + kBias);
}

u32 VolumeFlow::find(const std::array<i32, 3>& key) const {
  const auto it = index_.find(pack(key));
  return it == index_.end() ? none : it->second;
}

u32 VolumeFlow::ensure(const std::array<i32, 3>& key, bool sampleNow) {
  if (const u32 found = find(key); found != none) return found;
  const u32 id = makeAt(0, key);
  if (sampleNow) sample(bricks_[id]);
  return id;
}

// Cut-cell geometry from sub-samples half a cell apart: eight per cell for
// its open volume, four per face for its aperture. A smooth step over a
// quarter cell on each side of the surface keeps thin openings partial
// instead of flickering between open and shut. The step needs distances
// in metres, which a field need not give: a planet's density is its
// height difference over a Lipschitz bound, up to ten times smaller, and
// read as metres it opened a sheet of rock under every surface. So each
// cell rescales its samples by the field's own gradient, taken from its
// eight sub-samples.
void VolumeFlow::sample(Brick& b) {
  const double h = cellSize(b);
  const d3 o{b.key[0] * side * h, b.key[1] * side * h, b.key[2] * side * h};
  const auto at = [&](double x, double y, double z) { return double(density_(vec3(float(x), float(y), float(z)))); };
  const auto open = [&](double d, double scale) { return std::clamp(0.5 + d * scale / (0.5 * h), 0.0, 1.0); };
  constexpr double sub[2] = {0.25, 0.75};
  // Far from any surface every sample has the same sign: one read decides.
  // A density changes by at most a metre per metre along each axis (it is
  // a distance, or a planet's height over its Lipschitz bound, which only
  // understates one), so within a box of half side s it stays within 3s
  // of its centre's value. Most of a ball poured in the open is air, and
  // a brick costs thousands of reads otherwise. Past 1.5 h from a cell's
  // centre, its sub-samples' smooth step saturates too: the result is
  // what all twenty reads would give.
  const auto uniform = [&](u32 c, bool open) {
    const float v = open ? 1.0f : 0.0f;
    b.open[c] = v;
    b.area[0][c] = b.area[1][c] = b.area[2][c] = v;
  };
  // Every cell centre is then over 1.5 h out, as the cell test below asks.
  const double half = 0.5 * side * h;
  if (const double d = at(o[0] + half, o[1] + half, o[2] + half); std::abs(d) > 3 * half) {
    for (u32 c = 0; c < cells; ++c) uniform(c, d > 0);
    return;
  }
  for (i32 z = 0; z < side; ++z)
    for (i32 y = 0; y < side; ++y)
      for (i32 x = 0; x < side; ++x) {
        const u32 c = local(x, y, z);
        if (const double d = at(o[0] + (x + 0.5) * h, o[1] + (y + 0.5) * h, o[2] + (z + 0.5) * h);
            std::abs(d) > 3 * 0.5 * h) {
          uniform(c, d > 0);
          continue;
        }
        double v[8];
        for (u32 k = 0; k < 8; ++k)
          v[k] = at(o[0] + (x + sub[k & 1]) * h, o[1] + (y + sub[k >> 1 & 1]) * h, o[2] + (z + sub[k >> 2 & 1]) * h);
        double g[3] = {0, 0, 0};
        for (u32 k = 0; k < 8; ++k)
          for (int a = 0; a < 3; ++a) g[a] += (k >> a & 1 ? 0.25 : -0.25) * v[k] / (0.5 * h);
        const double slope = std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
        // Flat or saturated (deep in rock or air): the sign alone decides.
        const double scale = slope > 1e-6 ? 1 / slope : 1e6;
        double sum = 0;
        for (double d : v) sum += open(d, scale);
        const float fraction = geoStep(sum / 8);
        b.open[c] = fraction < kClosed ? 0.0f : fraction;
        // Every read of area[axis][c] is gated by usable(), which requires
        // open[c] > 0; solid cells need no face sub-samples.
        if (b.open[c] == 0.0f) {
          b.area[0][c] = b.area[1][c] = b.area[2][c] = 0.0f;
          continue;
        }
        for (int axis = 0; axis < 3; ++axis) {
          const int s = (axis + 1) % 3, t = (axis + 2) % 3;
          const i32 l[3] = {x, y, z};
          double faceSum = 0;
          for (double st : sub)
            for (double ss : sub) {
              d3 p;
              p[axis] = o[axis] + l[axis] * h;
              p[s] = o[s] + (l[s] + ss) * h;
              p[t] = o[t] + (l[t] + st) * h;
              faceSum += open(at(p[0], p[1], p[2]), scale);
            }
          const float area = geoStep(faceSum / 4);
          b.area[axis][c] = area < kClosed ? 0.0f : area;
        }
      }
}

VolumeFlow::Ref VolumeFlow::at(i64 x, i64 y, i64 z) const {
  const u32 b = find({i32(x >> 3), i32(y >> 3), i32(z >> 3)});
  return {b, local(x, y, z)};
}

VolumeFlow::Ref VolumeFlow::step(Ref r, int axis, int dir) const {
  i32 l[3] = {i32(r.cell % side), i32(r.cell / side % side), i32(r.cell / (side * side))};
  l[axis] += dir;
  if (l[axis] >= 0 && l[axis] < side) return {r.brick, local(l[0], l[1], l[2])};
  int d[3] = {0, 0, 0};
  d[axis] = dir;
  const u32 other = bricks_[r.brick].near[nearIndex(d[0], d[1], d[2])];
  return {other, local(l[0], l[1], l[2])};
}

std::array<i64, 3> VolumeFlow::coords(Ref r) const {
  const auto& k = bricks_[r.brick].key;
  return {i64(k[0]) * side + r.cell % side, i64(k[1]) * side + r.cell / side % side,
          i64(k[2]) * side + r.cell / (side * side)};
}

double VolumeFlow::capacity(Ref r) const {
  const double h = cellSize(bricks_[r.brick]);
  return bricks_[r.brick].open[r.cell] * h * h * h;
}

double VolumeFlow::fraction(Ref r) const {
  const double cap = capacity(r);
  return cap > 0 ? bricks_[r.brick].water[r.cell] / cap : 0;
}

void VolumeFlow::setReservoir(Reservoir reservoir, const Affected& affected) {
  reservoir_ = std::move(reservoir);
  const u64 old = epoch_++;
  if (!affected) return;
  // Bricks up to date and untouched by the change keep their cells.
  const double span = side * set_.spacing;
  for (auto& b : bricks_) {
    if (b.epoch != old) continue;
    const d3 lo{b.key[0] * span, b.key[1] * span, b.key[2] * span};
    if (!affected(lo, {lo[0] + span, lo[1] + span, lo[2] + span})) b.epoch = epoch_;
  }
}

void VolumeFlow::activate(const d3& lo, const d3& hi) {
  ZoneScopedN("VolumeFlow activate");
  refineIn(lo, hi);
  const double span = side * set_.spacing;
  i32 from[3], to[3];
  for (int a = 0; a < 3; ++a) {
    from[a] = i32(std::floor(lo[a] / span));
    to[a] = i32(std::floor(hi[a] / span));
  }
  const size_t before = bricks_.size();
  std::vector<u32> created;
  if (reservoir_) {
    // Only bricks near standing water (and their immediate neighbours, where
    // spill() can enter) need to be activated; empty air high above a lake or
    // deep rock far below its bed would otherwise stay allocated forever.
    const i32 nx = to[0] - from[0] + 1;
    const i32 ny = to[1] - from[1] + 1;
    const i32 nz = to[2] - from[2] + 1;
    if (nx > 0 && ny > 0 && nz > 0) {
      const auto idx = [&](i32 x, i32 y, i32 z) {
        return size_t(x) + size_t(nx) * (size_t(y) + size_t(ny) * size_t(z));
      };
      std::vector<u8> nearWater(size_t(nx) * size_t(ny) * size_t(nz), 0);
      for (i32 z = 0; z < nz; ++z)
        for (i32 y = 0; y < ny; ++y)
          for (i32 x = 0; x < nx; ++x) {
            const d3 o{(from[0] + x) * span, (from[1] + y) * span, (from[2] + z) * span};
            for (u32 k = 0; k < 9; ++k) {
              const d3 p = k == 8 ? d3{o[0] + 0.5 * span, o[1] + 0.5 * span, o[2] + 0.5 * span}
                                  : d3{o[0] + (k & 1 ? span : 0.0), o[1] + (k & 2 ? span : 0.0),
                                       o[2] + (k & 4 ? span : 0.0)};
              const auto s = reservoir_(p);
              if (s && s->depth > -span && s->above > -span) {
                nearWater[idx(x, y, z)] = 1;
                break;
              }
            }
          }
      for (i32 z = 0; z < nz; ++z)
        for (i32 y = 0; y < ny; ++y)
          for (i32 x = 0; x < nx; ++x) {
            bool want = false;
            for (i32 dz = -1; dz <= 1 && !want; ++dz)
              for (i32 dy = -1; dy <= 1 && !want; ++dy)
                for (i32 dx = -1; dx <= 1 && !want; ++dx) {
                  const i32 sx = x + dx, sy = y + dy, sz = z + dz;
                  if (sx >= 0 && sx < nx && sy >= 0 && sy < ny && sz >= 0 && sz < nz &&
                      nearWater[idx(sx, sy, sz)])
                    want = true;
                }
            if (!want) continue;
            const std::array<i32, 3> key{from[0] + x, from[1] + y, from[2] + z};
            if (find(key) == none) created.push_back(ensure(key, false));
          }
    }
  } else {
    for (i32 z = from[2]; z <= to[2]; ++z)
      for (i32 y = from[1]; y <= to[1]; ++y)
        for (i32 x = from[0]; x <= to[0]; ++x)
          if (find({x, y, z}) == none) created.push_back(ensure({x, y, z}, false));
  }
  parallelFor(created.size(), [&](size_t i) { sample(bricks_[created[i]]); });
  (void)before;
  ZoneValue(bricks_.size() - before);
}

HashMap<u32, double> VolumeFlow::takeExchange() { return std::exchange(exchange_, {}); }

double VolumeFlow::boundaryFill(Ref r) const {
  const double d = bricks_[r.brick].depth[r.cell];
  return quantize(std::clamp(d / set_.spacing + 0.5, 0.0, 1.0) * capacity(r));
}

double VolumeFlow::boundaryPressure(Ref r, double dt) const {
  double g = 0;
  downAt(r, &g);
  return g * std::max(0.0, double(bricks_[r.brick].depth[r.cell])) * dt;
}

VolumeFlow::Ref VolumeFlow::beside(Ref r, int axis, int dir) const {
  const Ref s = step(r, axis, dir);
  if (s.valid() || !leveled()) return s;
  const double h = set_.spacing;
  d3 p = centre(r);
  p[axis] += dir * (0.5 * cellSize(bricks_[r.brick]) + 0.25 * h);
  const i64 x[3] = {i64(std::floor(p[0] / h)), i64(std::floor(p[1] / h)), i64(std::floor(p[2] / h))};
  if (const Ref fine = at(x[0], x[1], x[2]); fine.valid()) return fine;
  const u32 c = covering({i32(x[0] >> 3), i32(x[1] >> 3), i32(x[2] >> 3)});
  if (c == none) return {none, 0};
  const Brick& b = bricks_[c];
  const double hb = cellSize(b);
  i64 l[3];
  for (int a = 0; a < 3; ++a)
    l[a] = std::clamp<i64>(i64(std::floor((p[a] - double(b.key[a]) * side * h) / hb)), 0, side - 1);
  return {c, local(l[0], l[1], l[2])};
}

// From zero, the GPU multigrid's few cycles leave a deep column's pressure
// short: a 36 m tank moved at 0.1 m/s in its first tick, and kept moving
// for a second. Start where a resting body would be instead.
// A column is followed along the axis nearest to gravity, each cell
// counting its vertical share; a column that ends in air below is
// falling, and its pressure stays zero. Each cell is walked once.
void VolumeFlow::seedPressure(const std::vector<u32>& ids, double dt) {
  ZoneScopedN("VolumeFlow seed pressure");
  constexpr double full = 0.99;
  // Per visited brick, so an edit's cold start pays for its columns and
  // not the whole domain.
  struct Memo {
    std::array<float, cells> height; // water from the cell's floor up, m
    std::array<i8, cells> held;      // 1 standing on rock, 0 falling
  };
  std::vector<Memo> memos;
  HashMap<u32, u32> memoOf;
  const auto memo = [&](Ref r) -> Memo& {
    const auto [it, added] = memoOf.try_emplace(r.brick, u32(memos.size()));
    if (added) {
      Memo& m = memos.emplace_back();
      m.height.fill(-1.0f);
      m.held.fill(-1);
    }
    return memos[it->second];
  };
  // The CPU's water in a brick newer on the GPU is stale: a column ends
  // there, its water unknown, and holds nothing up.
  const auto known = [&](Ref r) { return r.valid() && !bricks_[r.brick].deviceOnly; };
  const auto column = [&](Ref r, int& axis, int& dir, double& rise) {
    const d3 down = downAt(r);
    axis = 0;
    for (int a = 1; a < 3; ++a)
      if (std::abs(down[a]) > std::abs(down[axis])) axis = a;
    dir = down[axis] > 0 ? 1 : -1;
    rise = cellSize(bricks_[r.brick]) * std::abs(down[axis]);
  };
  const auto filled = [&](Ref r) { return std::clamp(fraction(r), 0.0, 1.0); };
  std::vector<Ref> chain;
  const auto heightOf = [&](Ref start) {
    chain.clear();
    double base = 0;
    for (Ref r = start; chain.size() < 1u << 16;) {
      if (const float done = memo(r).height[r.cell]; done >= 0) {
        base = done;
        break;
      }
      chain.push_back(r);
      if (filled(r) < full) break;
      int axis, dir;
      double rise;
      column(r, axis, dir, rise);
      const Ref up = beside(r, axis, -dir);
      const bool open = dir > 0 ? usable(r, up, axis) : usable(up, r, axis);
      if (!open || !known(up) || fraction(up) <= 0) break;
      r = up;
    }
    for (size_t i = chain.size(); i-- > 0;) {
      int axis, dir;
      double rise;
      column(chain[i], axis, dir, rise);
      base += filled(chain[i]) * rise;
      memo(chain[i]).height[chain[i].cell] = float(base);
    }
    return double(memo(start).height[start.cell]);
  };
  const auto heldUp = [&](Ref start) {
    chain.clear();
    bool result = false;
    for (Ref r = start; chain.size() < 1u << 16;) {
      if (const i8 done = memo(r).held[r.cell]; done >= 0) {
        result = done;
        break;
      }
      chain.push_back(r);
      int axis, dir;
      double rise;
      column(r, axis, dir, rise);
      const Ref below = beside(r, axis, dir);
      // Rock, a closed face or the edge of the solver holds it up.
      const bool open = dir > 0 ? usable(below, r, axis) : usable(r, below, axis);
      if (!open || bricks_[below.brick].boundary[below.cell]) {
        result = true;
        break;
      }
      if (!known(below) || filled(below) < full) break;
      r = below;
    }
    for (Ref r : chain) memo(r).held[r.cell] = result ? 1 : 0;
    return result;
  };
  for (u32 id : ids) {
    for (u32 c = 0; c < cells; ++c) {
      Brick& b = bricks_[id];
      if (b.boundary[c] || b.open[c] <= 0 || b.water[c] <= 0 || b.pressure[c] != 0) continue;
      const Ref r{id, c};
      if (!heldUp(r)) continue;
      int axis, dir;
      double rise, g = 0;
      column(r, axis, dir, rise);
      downAt(r, &g);
      const double depth = heightOf(r) - 0.5 * rise;
      if (depth > 0) bricks_[id].pressure[c] = g * depth * dt;
    }
  }
}

// Whether the space straight up from a cell to the surface `depth` above
// its centre is open: a lake's water reaches down into it, and a cave
// roofed by rock under the lake stays out. Sampled every half cell from
// just past the cell's own extent, since a cut cell along a lake bed has
// its centre in the rock it is cut by; deeper than `reach` the rest is
// taken as open water.
bool VolumeFlow::openUp(Ref r, double depth) const {
  constexpr double reach = 32;
  const double h = set_.spacing;
  const auto x = coords(r);
  const d3 down = downAt(r);
  const double top = std::min(depth, reach);
  // Half the cell's width along `down`: as far as its own corners reach.
  const double own = 0.5 * h * (std::abs(down[0]) + std::abs(down[1]) + std::abs(down[2]));
  for (double s = own + 0.25 * h; s < top; s += 0.5 * h) {
    const vec3 p(float((x[0] + 0.5) * h - down[0] * s), float((x[1] + 0.5) * h - down[1] * s),
                 float((x[2] + 0.5) * h - down[2] * s));
    if (!(density_(p) > 0)) return false;
  }
  return true;
}

// A face between a reservoir and anything outside the pressure solve.
// Inside the reservoir, it rests. Into air beside or below, the reservoir
// spills at its hydrostatic pressure against the atmosphere, as a lake
// pours into a shaft opened under it, until that air fills and joins the
// solve. Into the air over its own surface it carries nothing up, or a
// resting lake would throw spray; water falling onto it still lands.
void VolumeFlow::spill(Ref lo, Ref hi, int axis, double dt) {
  double& u = bricks_[hi.brick].u[axis][hi.cell];
  const bool bl = bricks_[lo.brick].boundary[lo.cell], bh = bricks_[hi.brick].boundary[hi.cell];
  if (!bl && !bh) return;
  if (!usable(lo, hi, axis) || (bl && bh)) {
    u = 0;
    return;
  }
  const Ref b = bl ? lo : hi;
  const int out = bl ? 1 : -1; // from the reservoir toward the air, along +axis
  const d3 down = downAt(b);
  if (-out * down[axis] > 0.5) {
    // The air is above: only a fall into the reservoir.
    if (u * out > 0) u = 0;
    return;
  }
  u += out * boundaryPressure(b, dt) / set_.spacing;
}

// Boundary cells of bricks classified for an older epoch. A cell joining a
// reservoir hands it the solver's water it held; one leaving drops the
// reservoir's, which was never the solver's to count.
void VolumeFlow::classify() {
  ZoneScopedN("VolumeFlow classify");
  const double h = set_.spacing;
  std::vector<u32> todo;
  for (u32 id = 0; id < bricks_.size(); ++id) {
    if (bricks_[id].epoch != epoch_) todo.push_back(id);
  }
  if (todo.empty()) {
    ZoneValue(0);
    return;
  }
  if (summarized_) {
    std::vector<u32> changedBricks;
    for (u32 id : todo)
      if (bricks_[id].deviceOnly) changedBricks.push_back(id);
    gpu_->download(*this, changedBricks);
  }
  spillDirty_ = true;
  std::vector<std::vector<std::pair<u32, double>>> deltas(todo.size());
  std::vector<u8> changed(todo.size()), split(todo.size());
  parallelFor(todo.size(), [&](size_t i) {
    const u32 id = todo[i];
    Brick& b = bricks_[id];
    const double hb = cellSize(b);
    // A coarse brick holds no reservoir: one that would claim any of its
    // cells refines first, and its children are classified instead.
    if (b.level > 0) {
      for (u32 c = 0; c < cells && reservoir_ && !split[i]; ++c) {
        const auto s = reservoir_(centre({id, c}));
        split[i] = s && s->depth > -0.5 * hb && s->above >= 0;
      }
      if (!split[i]) b.epoch = epoch_;
      return;
    }
    b.epoch = epoch_;
    b.dirty = true;
    for (u32 c = 0; c < cells; ++c) {
      const Ref r{id, c};
      std::optional<Standing> s;
      if (reservoir_ && b.open[c] > 0) {
        s = reservoir_(centre(r));
        if (s && !(s->depth > -0.5 * h && s->above >= 0 && openUp(r, s->depth))) s.reset();
      }
      const bool was = b.boundary[c];
      if (was != bool(s) || (s && b.depth[c] != float(s->depth))) changed[i] = 1;
      if (s && !was && b.water[c] > 0) deltas[i].emplace_back(s->key, -b.water[c]);
      b.boundary[c] = s ? 1 : 0;
      b.source[c] = s ? s->key : 0;
      b.depth[c] = s ? float(s->depth) : 0.0f;
      if (s) b.water[c] = boundaryFill(r);
      else if (was) b.water[c] = 0;
    }
  });
  if (std::any_of(changed.begin(), changed.end(), [](u8 v) { return v != 0; })) coldPressure_ = true;
  for (const auto& list : deltas)
    for (const auto& [key, v] : list) {
      exchange_[key] += v;
      exchanged_ += v;
    }
  ZoneValue(todo.size());
  if (std::any_of(split.begin(), split.end(), [](u8 v) { return v != 0; })) {
    std::vector<u8> keep(bricks_.size(), 1);
    for (size_t i = 0; i < todo.size(); ++i)
      if (split[i]) this->split(todo[i]), keep[todo[i]] = 0;
    keep.resize(bricks_.size(), 1);
    compact(keep);
    coldPressure_ = true;
    classify(); // the children, behind the epoch
  }
}

static constexpr double sky = 32;

// Only disperse water skimming exposed ground. A thin stream can be the
// entire supply to a cave, and a long fall is not a hillside film.
bool VolumeFlow::exposedFilm(Ref r) {
  const double h = set_.spacing;
  const auto x = coords(r);
  const d3 centre{(x[0] + 0.5) * h, (x[1] + 0.5) * h, (x[2] + 0.5) * h};
  if (reservoir_) {
    // The planet bed also catches chambers taller than the local sky probe.
    const auto s = reservoir_(centre);
    if (s && (s->above < 0 || s->depth > -0.5 * h)) return false;
  }
  auto& b = bricks_[r.brick];
  if (b.open[r.cell] == 1) {
    const auto down = downAt(r);
    if (density_(vec3(float(centre[0] + 1.5*h*down[0]), float(centre[1] + 1.5*h*down[1]),
                      float(centre[2] + 1.5*h*down[2]))) > 0) return false;
  }
  auto& visible = b.sky[r.cell];
  if (!visible) visible = openUp(r, sky) ? 2 : 1;
  return visible == 2;
}

std::optional<u32> VolumeFlow::runoffKey(Ref r) {
  const double h = set_.spacing;
  Brick& b = bricks_[r.brick];
  const u32 c = r.cell;
  const d3 down = downAt(r);
  int axis = 0;
  for (int a = 1; a < 3; ++a)
    if (std::abs(down[a]) > std::abs(down[axis])) axis = a;
  const int dir = down[axis] > 0 ? 1 : -1;
  const Ref below = step(r, axis, dir);
  if (below.valid() && (dir > 0 ? usable(r, below, axis) : usable(below, r, axis))) return std::nullopt;
  if (!b.sky[c]) b.sky[c] = openUp(r, sky) ? 2 : 1;
  if (b.sky[c] != 2) return std::nullopt;
  const auto x = coords(r);
  const d3 centre{(x[0] + 0.5) * h, (x[1] + 0.5) * h, (x[2] + 0.5) * h};
  if (reservoir_) {
    const auto s = reservoir_(centre);
    if (s && s->depth > -0.5 * h) return std::nullopt;
  }
  return runoff_(centre);
}

// Water resting on open ground (rock, or the edge of the solver, below it
// along gravity) with open sky above and no standing water over it leaves
// for the surface solver: a stream out of a tunnel mouth runs on as surface
// flow instead of a film the solver would follow down the whole valley.
// Water under a lake stays, or a shaft would hand back what it drains.
void VolumeFlow::runoff() {
  if (!runoff_) return;
  ZoneScopedN("VolumeFlow runoff");
  for (const Ref r : active_) {
    Brick& b = bricks_[r.brick];
    const u32 c = r.cell;
    if (b.water[c] <= 0 || b.boundary[c] || b.level > 0) continue; // coarse water lies deep
    const auto key = runoffKey(r);
    if (!key) continue;
    exchange_[*key] -= b.water[c];
    exchanged_ -= b.water[c];
    b.water[c] = 0;
    b.dirty = true;
  }
}

// Back to the reservoir's level: what transport took out of a boundary
// cell the reservoir gave, and what it brought in the reservoir received.
void VolumeFlow::exchangeBoundary() {
  for (const Ref r : touched_) {
    Brick& b = bricks_[r.brick];
    if (!b.boundary[r.cell]) continue;
    const double target = boundaryFill(r);
    const double d = target - b.water[r.cell];
    if (d == 0) continue;
    exchange_[b.source[r.cell]] += d;
    exchanged_ += d;
    b.water[r.cell] = target;
  }
}

bool VolumeFlow::boundaryAt(i64 x, i64 y, i64 z) const {
  const Ref r = at(x, y, z);
  return r.valid() && bricks_[r.brick].boundary[r.cell];
}

float VolumeFlow::liquid(size_t brick, u32 cell) const {
  if (bricks_[brick].deviceOnly) syncCells();
  const Brick& b = bricks_[brick];
  if (!(b.open[cell] > 0)) return kRock;
  return float(std::clamp(fraction({u32(brick), cell}), 0.0, 1.0));
}

bool VolumeFlow::hasWater(size_t brick) const {
  const auto& b = bricks_[brick];
  if (b.deviceOnly) return b.wetCount != 0;
  for (u32 c = 0; c < cells; ++c)
    if (b.water[c] > 0 && !b.boundary[c] && liquid(brick, c) > 0) return true;
  return false;
}

std::array<u32, 27> VolumeFlow::neighbourhood(const std::array<i32, 3>& key) const {
  const u32 id = find(key);
  if (id != none) return bricks_[id].near;
  // Surface Nets can own an edge just outside the allocated domain.
  std::array<u32, 27> ids;
  for (int z = -1; z <= 1; ++z)
    for (int y = -1; y <= 1; ++y)
      for (int x = -1; x <= 1; ++x)
        ids[nearIndex(x, y, z)] = find({key[0] + x, key[1] + y, key[2] + z});
  return ids;
}

VolumeFlow::Ref VolumeFlow::atAnyLevel(i64 x, i64 y, i64 z) const {
  if (const Ref r = at(x, y, z); r.valid() || !leveled()) return r;
  const u32 c = covering({i32(x >> 3), i32(y >> 3), i32(z >> 3)});
  if (c == none) return {none, 0};
  const Brick& b = bricks_[c];
  const i64 l[3] = {(x - i64(b.key[0]) * side) >> b.level, (y - i64(b.key[1]) * side) >> b.level,
                    (z - i64(b.key[2]) * side) >> b.level};
  return {c, local(l[0], l[1], l[2])};
}

float VolumeFlow::liquidAt(i64 x, i64 y, i64 z) const {
  syncCells();
  const Ref r = atAnyLevel(x, y, z);
  return r.valid() ? liquid(r.brick, r.cell) : 0.0f;
}

bool VolumeFlow::usable(Ref lo, Ref hi, int axis) const {
  return lo.valid() && hi.valid() && bricks_[lo.brick].open[lo.cell] > 0 &&
         bricks_[hi.brick].open[hi.cell] > 0 && bricks_[hi.brick].area[axis][hi.cell] > 0;
}

double VolumeFlow::faceVelocity(bool previous, int axis, i64 x, i64 y, i64 z) const {
  Ref r = at(x, y, z);
  if (!r.valid()) {
    // Inside a coarse brick: the coarse face the point lies on or above.
    const u32 c = covering({i32(x >> 3), i32(y >> 3), i32(z >> 3)});
    if (c == none) return 0;
    const auto& b = bricks_[c];
    const i64 o[3] = {i64(b.key[0]) * side, i64(b.key[1]) * side, i64(b.key[2]) * side};
    const i64 p[3] = {x, y, z};
    i64 l[3];
    for (int a = 0; a < 3; ++a) l[a] = (p[a] - o[a]) >> b.level;
    r = {c, local(l[0], l[1], l[2])};
  }
  const auto& b = bricks_[r.brick];
  return (previous ? b.prev : b.u)[axis][r.cell];
}

// Trilinear in the staggered lattice of `axis` faces: face (i, j, k) of
// axis 0 sits at (i, j + ½, k + ½) cells, and likewise for the others.
double VolumeFlow::sampleFace(bool previous, int axis, const d3& p) const {
  double g[3];
  for (int a = 0; a < 3; ++a) g[a] = p[a] / set_.spacing - (a == axis ? 0 : 0.5);
  i64 base[3];
  double f[3];
  for (int a = 0; a < 3; ++a) {
    const double fl = std::floor(g[a]);
    base[a] = i64(fl);
    f[a] = g[a] - fl;
  }
  double sum = 0;
  for (int corner = 0; corner < 8; ++corner) {
    double w = 1;
    i64 c[3];
    for (int a = 0; a < 3; ++a) {
      const int bit = (corner >> a) & 1;
      c[a] = base[a] + bit;
      w *= bit ? f[a] : 1 - f[a];
    }
    if (w > 0) sum += w * faceVelocity(previous, axis, c[0], c[1], c[2]);
  }
  return sum;
}

double VolumeFlow::fill(const d3& lo, const d3& hi, const Region& where) {
  refineIn(lo, hi); // new water lands on level 0
  syncCells();
  const double h = set_.spacing;
  i64 from[3], to[3];
  for (int a = 0; a < 3; ++a) {
    from[a] = i64(std::ceil(lo[a] / h - 0.5));
    to[a] = i64(std::floor(hi[a] / h - 0.5));
  }
  // Every brick the water reaches first, sampled together: a brick takes
  // thousands of density reads (sample), a procedural planet's are slow,
  // and one at a time a 124 m ball took a minute on one core.
  {
    ZoneScopedN("VolumeFlow fill bricks");
    std::vector<u32> created;
    u32 last = none;
    std::array<i32, 3> lastKey{};
    for (i64 z = from[2]; z <= to[2]; ++z)
      for (i64 y = from[1]; y <= to[1]; ++y)
        for (i64 x = from[0]; x <= to[0]; ++x) {
          const std::array<i32, 3> key{i32(x >> 3), i32(y >> 3), i32(z >> 3)};
          if (last != none && key == lastKey) continue;
          if (where && !where({(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h})) continue;
          last = find(key);
          if (last == none) created.push_back(last = ensure(key, false));
          lastKey = key;
        }
    ZoneValue(created.size());
    parallelFor(created.size(), [&](size_t i) { sample(bricks_[created[i]]); });
    traceResident("flood fill bricks");
  }
  double poured = 0;
  for (i64 z = from[2]; z <= to[2]; ++z)
    for (i64 y = from[1]; y <= to[1]; ++y)
      for (i64 x = from[0]; x <= to[0]; ++x) {
        if (where && !where({(x + 0.5) * h, (y + 0.5) * h, (z + 0.5) * h})) continue;
        const u32 b = ensure({i32(x >> 3), i32(y >> 3), i32(z >> 3)});
        const Ref r{b, local(x, y, z)};
        if (bricks_[b].boundary[r.cell]) continue; // a reservoir's water
        const double add = quantize(capacity(r)) - bricks_[b].water[r.cell];
        if (add <= 0) continue;
        bricks_[b].age[r.cell] *= bricks_[b].water[r.cell] / (bricks_[b].water[r.cell] + add);
        bricks_[b].water[r.cell] += add;
        bricks_[b].dirty = true;
        poured += add;
      }
  added_ += poured;
  if (poured > 0) coldPressure_ = true;
  // The rock around the new water, so a reader sees its walls before the
  // first advance, not unallocated air.
  halo();
  return poured;
}

void VolumeFlow::setDensity(DensityFn density, const d3& lo, const d3& hi) {
  refineIn(lo, hi); // new rock and new openings too
  syncCells();
  ZoneScopedN("VolumeFlow setDensity");
  if (!density) throw std::invalid_argument("missing density");
  density_ = std::move(density);
  const double span = side * set_.spacing;
  std::vector<u32> touched;
  for (u32 id = 0; id < bricks_.size(); ++id) {
    auto& b = bricks_[id];
    bool touches = true;
    for (int a = 0; a < 3; ++a)
      touches = touches && b.key[a] * span <= hi[a] && (b.key[a] + 1) * span >= lo[a];
    if (!touches) {
      // An edit can open or cover the sky of a different brick.
      bool nearby = true;
      const double margin = std::max(sky, 1.5 * set_.spacing);
      for (int a = 0; a < 3; ++a)
        nearby = nearby && b.key[a] * span <= hi[a] + margin && (b.key[a] + 1) * span >= lo[a] - margin;
      if (nearby) {
        b.sky.fill(0);
        b.dirty = true;
      }
      continue;
    }
    touched.push_back(id);
  }
  if (!touched.empty()) {
    coldPressure_ = true;
    spillDirty_ = true;
    parallelFor(touched.size(), [&](size_t i) {
      auto& b = bricks_[touched[i]];
      sample(b);
      b.sky.fill(0);
      b.dirty = true;
      // Boundary cells hold a reservoir's own water: drop it and classify
      // them again against the new rock.
      for (u32 c = 0; c < cells; ++c)
        if (b.boundary[c]) b.water[c] = 0, b.boundary[c] = 0;
      b.epoch = 0;
    });
  }
  // Water in a cell that closed completely moves through the new rock to
  // the nearest open cell, the roomiest at that distance. Cells that merely
  // shrank stay over-full until the pressure solve pushes the excess out.
  constexpr u32 reach = 2 * side; // cells; beyond it the water is pending
  std::vector<std::pair<Ref, u32>> queue;
  HashMap<u64, char> seen;
  const auto cellKey = [&](Ref r) {
    const auto x = coords(r);
    return pack({i32(x[0]), i32(x[1]), i32(x[2])});
  };
  for (u32 id = 0; id < bricks_.size(); ++id)
    for (u32 c = 0; c < cells; ++c) {
      if (bricks_[id].water[c] <= 0 || bricks_[id].open[c] > 0) continue;
      queue.assign(1, {{id, c}, 0});
      seen.clear();
      seen[cellKey({id, c})] = 1;
      Ref best{none, 0};
      double room = -1;
      u32 found = reach + 1;
      for (size_t q = 0; q < queue.size(); ++q) {
        const auto [r, d] = queue[q];
        if (d >= found || d >= reach) break;
        for (int axis = 0; axis < 3; ++axis)
          for (int dir : {-1, 1}) {
            const Ref n = step(r, axis, dir);
            if (!n.valid() || !seen.emplace(cellKey(n), 1).second) continue;
            if (bricks_[n.brick].open[n.cell] <= 0) {
              queue.push_back({n, d + 1});
              continue;
            }
            found = d + 1;
            const double free = capacity(n) - bricks_[n.brick].water[n.cell];
            if (free > room) room = free, best = n;
          }
      }
      double& w = bricks_[id].water[c];
      if (best.valid()) {
        bricks_[best.brick].water[best.cell] += w;
        bricks_[best.brick].dirty = true;
      }
      else pending_ += w;
      w = 0;
    }
  ZoneValue(touched.size());
}

// The 26 neighbours of every brick holding the solver's own water, once.
// Only its own: a reservoir's would spread its boundary brick by brick
// until the whole lake were simulated.
void VolumeFlow::halo() {
  ZoneScopedN("VolumeFlow halo");
  std::vector<u32> created;
  // Newly created neighbours start dry. Only the first wet cell of an
  // unexpanded brick matters.
  const size_t count = bricks_.size();
  for (u32 id = 0; id < count; ++id) {
    if (bricks_[id].haloed) continue;
    if (bricks_[id].level > 0) continue; // inside the water: its neighbours exist
    if (!hasWater(id)) continue;
    bricks_[id].haloed = true;
    const auto key = bricks_[id].key;
    for (int dz = -1; dz <= 1; ++dz)
      for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
          const std::array<i32, 3> nb{key[0] + dx, key[1] + dy, key[2] + dz};
          if (find(nb) == none && covering(nb) == none) created.push_back(ensure(nb, false));
        }
  }
  parallelFor(created.size(), [&](size_t i) { sample(bricks_[created[i]]); });
}

// The substep's working set. Water moves only through faces of cells
// holding the solver's own water, and through a reservoir's faces into
// open space beside it, so every face pass visits those alone; dry bricks
// around the water, most of the allocation, cost nothing. A face leaving
// the set comes to rest, which keeps every face outside it at zero.
// The cells holding the solver's own water, with the bricks around them
// allocated and every brick classified against the reservoirs.
void VolumeFlow::allocate() {
  ZoneScopedN("VolumeFlow allocate");
  halo();
  classify(); // new bricks, new reservoir levels; may hand water over
}

void VolumeFlow::gather() {
  ZoneScopedN("VolumeFlow gather");
  allocate();
  // Only the CPU pressure solve needs an explicit list of wet cells.
  wet_.clear();
  for (u32 id = 0; id < bricks_.size(); ++id) {
    const Brick& b = bricks_[id];
    for (u32 c = 0; c < cells; ++c)
      if (b.water[c] > 0 && !b.boundary[c]) wet_.push_back({id, c});
  }
  if (spillDirty_) {
    spillDirty_ = false;
    spill_.clear();
    for (u32 id = 0; id < bricks_.size(); ++id)
      for (u32 c = 0; c < cells; ++c) {
        if (!bricks_[id].boundary[c]) continue;
        const Ref r{id, c};
        for (int axis = 0; axis < 3; ++axis)
          for (int dir : {-1, 1}) {
            const Ref n = step(r, axis, dir);
            if (!n.valid() || bricks_[n.brick].boundary[n.cell] || !(bricks_[n.brick].open[n.cell] > 0)) continue;
            if (!usable(dir < 0 ? n : r, dir < 0 ? r : n, axis)) continue;
            spill_.push_back({dir < 0 ? r : n, u8(axis)});
          }
      }
  }
  ++stamp_;
  const auto previous = std::move(faces_);
  faces_.clear();
  const auto add = [&](Ref hi, int axis) {
    if (!hi.valid() || !step(hi, axis, -1).valid()) return;
    u32& mark = bricks_[hi.brick].faceMark[size_t(axis) * cells + hi.cell];
    if (mark == stamp_) return;
    mark = stamp_;
    faces_.push_back({hi, u8(axis)});
  };
  for (const Ref r : wet_)
    for (int axis = 0; axis < 3; ++axis) {
      add(r, axis);
      add(step(r, axis, 1), axis);
    }
  for (const Face& f : spill_) add(f.hi, f.axis);
  for (const Face& f : previous) {
    Brick& b = bricks_[f.hi.brick];
    if (b.faceMark[size_t(f.axis) * cells + f.hi.cell] == stamp_) continue;
    b.u[f.axis][f.hi.cell] = 0;
    b.prev[f.axis][f.hi.cell] = 0;
  }
  gatherGraded();
}

// Advect each wet face semi-Lagrangian, then add gravity and drag. A face
// with no water on either side carries nothing and rests at zero.
double VolumeFlow::airDrag() const {
  if (!(set_.terminalSpeed > 0)) return 0;
  const auto& v = gravity_.vector;
  const double g = gravity_.toward > 0 ? gravity_.toward : std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
  return g / (set_.terminalSpeed * set_.terminalSpeed);
}

void VolumeFlow::velocities(double dt) {
  ZoneScopedN("VolumeFlow velocities");
  const double h = set_.spacing;
  for (const Face& f : faces_) bricks_[f.hi.brick].prev[f.axis][f.hi.cell] = bricks_[f.hi.brick].u[f.axis][f.hi.cell];
  for (const Graded& g : graded_) gradedU(g, true) = gradedU(g, false);
  const double damp = 1 / (1 + set_.drag * dt);
  // Inside a coarse region the water is full and deep: gravity and drag
  // without advection, speed before fidelity
  // (docs/forge-water.md#adaptive-volumetric-grid).
  const auto ballistic = [&](double& u, double previous, int axis, const d3& at) {
    u = airDragged((previous + dt * gravity_(at)[axis]) * damp, dt);
  };
  // A graded face joins centres offset across it too: gravity acts along
  // that line, over the distance along the face's axis, which balances a
  // hydrostatic pressure exactly. Gravity along the axis alone would leave
  // the offset half a fine cell of head unbalanced, and a vertical seam
  // between levels would never rest.
  for (const Graded& g : graded_) {
    const Ref lo = g.coarseHigh ? g.fine : g.coarse, hi = g.coarseHigh ? g.coarse : g.fine;
    double& u = gradedU(g, false);
    if (!gradedOpen(g) ||
        (bricks_[lo.brick].water[lo.cell] <= 0 && bricks_[hi.brick].water[hi.cell] <= 0)) {
      u = 0;
      continue;
    }
    const d3 a = centre(lo), b = centre(hi);
    const d3 mid{0.5 * (a[0] + b[0]), 0.5 * (a[1] + b[1]), 0.5 * (a[2] + b[2])};
    const d3 acc = gravity_(mid);
    const double along = (acc[0] * (b[0] - a[0]) + acc[1] * (b[1] - a[1]) + acc[2] * (b[2] - a[2])) /
                         (b[g.axis] - a[g.axis]);
    u = airDragged((gradedU(g, true) + dt * along) * damp, dt);
  }
  for (const Face& f : faces_) {
    const int axis = f.axis;
    const Ref hi = f.hi, lo = step(hi, axis, -1);
    const u32 id = hi.brick, c = hi.cell;
    double& u = bricks_[id].u[axis][c];
    if (!usable(lo, hi, axis) ||
        (bricks_[lo.brick].water[lo.cell] <= 0 && bricks_[id].water[c] <= 0) ||
        (bricks_[lo.brick].boundary[lo.cell] && bricks_[id].boundary[c])) {
      u = 0;
      continue;
    }
    if (bricks_[id].level > 0 || bricks_[lo.brick].level > 0) {
      d3 p = centre(hi);
      p[axis] -= 0.5 * cellSize(bricks_[id]);
      ballistic(u, bricks_[id].prev[axis][c], axis, p);
      continue;
    }
    const auto x = coords(hi);
    d3 p, v;
    for (int a = 0; a < 3; ++a) p[a] = (double(x[a]) + (a == axis ? 0 : 0.5)) * h;
    for (int a = 0; a < 3; ++a) {
      if (a == axis) {
        v[a] = bricks_[id].prev[axis][c];
        continue;
      }
      i64 q[3] = {x[0], x[1], x[2]};
      double sum = faceVelocity(true, a, q[0], q[1], q[2]);
      q[a] += 1;
      sum += faceVelocity(true, a, q[0], q[1], q[2]);
      q[axis] -= 1;
      sum += faceVelocity(true, a, q[0], q[1], q[2]);
      q[a] -= 1;
      sum += faceVelocity(true, a, q[0], q[1], q[2]);
      v[a] = sum / 4;
    }
    const d3 back{p[0] - dt * v[0], p[1] - dt * v[1], p[2] - dt * v[2]};
    const d3 g = gravity_(p);
    u = airDragged((sampleFace(true, axis, back) + dt * g[axis]) * damp, dt);
  }
}

// Height of the free surface above the centre of cell `r`, in metres
// along −g: a height function summing fractions up the grid axis closest
// to "up" while the cells stay wet. A surface smeared over several cells
// reads the same wherever its water sits within the column, so compaction
// along the column leaves it unchanged. Infinite when the column meets
// rock or runs out while still full: the water is under a roof,
// pressurised. (Starting the sum at the first full cell below, as height
// functions often do, measured worse against cut walls here.)
double VolumeFlow::surface(Ref r, const d3& down) const {
  int axis = 0;
  for (int a = 1; a < 3; ++a)
    if (std::abs(down[a]) > std::abs(down[axis])) axis = a;
  const int up = down[axis] > 0 ? -1 : 1;
  double sum = 0;
  bool full = true;
  Ref cur = r;
  for (u32 k = 0; k < kColumn; ++k) {
    const double f = std::clamp(fraction(cur), 0.0, 1.0);
    if (f < kWet) break;
    sum += f;
    full = full && f > 1 - 1e-9;
    const Ref n = step(cur, axis, up);
    if (!(up < 0 ? usable(n, cur, axis) : usable(cur, n, axis))) {
      if (full) return INFINITY;
      break;
    }
    cur = n;
    if (k + 1 == kColumn && full) return INFINITY;
  }
  return (sum - 0.5) * set_.spacing * std::abs(down[axis]);
}

// Whether the liquid over a cell ends at rock: walking up the grid axis
// nearest to "up" through liquid rows meets a closed face before any cell
// outside the solve. Rows must be classified.
bool VolumeFlow::roofed(Ref r, const d3& down) const {
  int axis = 0;
  for (int a = 1; a < 3; ++a)
    if (std::abs(down[a]) > std::abs(down[axis])) axis = a;
  const int up = down[axis] > 0 ? -1 : 1;
  Ref cur = r;
  for (u32 k = 0; k < kColumn; ++k) {
    const Ref n = step(cur, axis, up);
    if (!(up < 0 ? usable(n, cur, axis) : usable(cur, n, axis))) return true;
    if (bricks_[n.brick].row[n.cell] < 0) return false;
    cur = n;
  }
  return true;
}

bool VolumeFlow::submerged(Ref r, const d3& down) const {
  int axis = 0;
  for (int a = 1; a < 3; ++a)
    if (std::abs(down[a]) > std::abs(down[axis])) axis = a;
  const int up = down[axis] > 0 ? -1 : 1;
  // Only a real bubble (kRefill), under liquid at least as full with
  // liquid above that too, so the top two cells of a surface are never in
  // it: sloshing can leave the lower one emptier than the upper. A column
  // of bubbles closes at once, not a cell at a time from the top.
  if (fraction(r) >= kRefill) return false;
  // Through whole faces only: a cell cut by a wall can be half open yet
  // meet its neighbours through slivers, and filling it through those
  // took faces past the speed limit.
  for (int a = 0; a < 3; ++a) {
    if (bricks_[r.brick].area[a][r.cell] < 0.5f) return false;
    const Ref h = step(r, a, 1);
    if (!h.valid() || bricks_[h.brick].area[a][h.cell] < 0.5f) return false;
  }
  const Ref n = step(r, axis, up);
  if (!(up < 0 ? usable(n, r, axis) : usable(r, n, axis))) return false;
  if (bricks_[n.brick].row[n.cell] < 0 || fraction(n) < fraction(r)) return false;
  const Ref m = step(n, axis, up);
  return (up < 0 ? usable(m, n, axis) : usable(n, m, axis)) && bricks_[m.brick].row[m.cell] >= 0;
}

VolumeFlow::d3 VolumeFlow::downAt(Ref r, double* magnitude) const {
  const d3 g = gravity_(centre(r));
  const double l = std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
  if (magnitude) *magnitude = l;
  return l > 0 ? d3{g[0] / l, g[1] / l, g[2] / l} : d3{0, -1, 0};
}

// Pressure projection over liquid cells. With π = p·dt/ρ a face moves by
// −Δπ/h; each row asks the net outflow to match its target: zero, or a
// share of any excess a cell holds beyond its open volume.
//
// Air is at atmospheric pressure on the free surface, a ghost-fluid
// distance θ (in cells) from the liquid centre along the face. θ comes
// from the liquid cell's surface height and the face's upward component,
// so the pressure an air face sees balances gravity along every axis and a
// resting surface stays at rest however the grid is turned. Air that is
// not above the surface (a breaking dam, the underside of a falling sheet,
// a dry cave) is atmospheric at its own centre, θ = 1, and water moves in.
// θ multiplies the unknown pressure, which keeps the surface implicit:
// a fixed ghost value would limit steps by the gravity wave speed.
void VolumeFlow::project(double dt) {
  ZoneScopedN("VolumeFlow project");
  const double h = set_.spacing;
  struct Row {
    Ref ref;
    double diag = 0, flux = 0, target = 0;
    u32 count = 0;
    // Six faces, or four fine ones on each side of a coarse cell.
    std::array<u32, 24> nb;
    std::array<double, 24> w;
    double hb = 0;     // the cell's edge, m
    bool air = false;  // beside air or a reservoir: not a sealed body
    bool vented = false; // beside air itself
    double known = 0;  // a·π of reservoir neighbours, moved to the right
    double height = 0; // of the free surface above the centre, m
    d3 down{};         // unit gravity
    double g = 0;      // its magnitude
  };
  std::vector<Row> rows;
  for (const Ref r : rowsHeld_) bricks_[r.brick].row[r.cell] = -1;
  rowsHeld_.clear();
  for (const Ref w : wet_) {
      const u32 id = w.brick, c = w.cell;
      auto& row = bricks_[id].row[c];
      if (bricks_[id].open[c] <= 0 || bricks_[id].boundary[c]) continue;
      // Liquid when the surface over its column lies above its centre: a
      // smeared surface is classified as a whole, not cell by cell, so no
      // cell flickers across a threshold as water settles within it.
      const double f = fraction({id, c});
      // A coarse cell is liquid by construction: a slight deficit fills
      // (the roofed rule below) instead of reading as a surface.
      if (f >= 1 - 1e-9 || bricks_[id].level > 0 || (f >= kWet && surface({id, c}, downAt({id, c})) >= 0)) {
        row = i32(rows.size());
        rows.push_back({{id, c}});
        rowsHeld_.push_back({id, c});
      }
  }
  stats_.liquid = rows.size();
  if (rows.empty()) return;

  // θ of the air at `dir` along `axis` from a liquid row. For a surface-layer
  // boundary cell (depth <= 0), the reservoir's own free surface crosses the
  // segment at (up + depth) / up when the liquid centre lies below it.
  const auto theta = [&](const Row& row, int axis, int dir) {
    const double up = -dir * row.down[axis] * row.hb;
    if (!(up > 0) || !(row.height < up)) return 1.0;
    return std::max(kThetaMin, row.height / up);
  };
  const auto bndTheta = [&](const Row& row, Ref n, int axis, int dir) {
    const double up = -dir * row.down[axis] * row.hb;
    const double d = bricks_[n.brick].depth[n.cell];
    if (up > 0 && up + d > 0) return std::max(kThetaMin, (up + d) / up);
    return theta(row, axis, dir);
  };
  for (auto& row : rows) {
    const Ref r = row.ref;
    row.hb = cellSize(bricks_[r.brick]);
    row.down = downAt(r, &row.g);
    bool besideAir = false;
    for (int axis = 0; axis < 3 && !besideAir; ++axis)
      for (int dir : {-1, 1}) {
        const Ref n = step(r, axis, dir);
        if (usable(dir < 0 ? n : r, dir < 0 ? r : n, axis) && bricks_[n.brick].row[n.cell] < 0 &&
            !(bricks_[n.brick].boundary[n.cell] && bricks_[n.brick].depth[n.cell] > 0.0f))
          besideAir = true;
      }
    if (besideAir) row.height = surface(r, row.down);
  }
  for (auto& row : rows) {
    const Ref r = row.ref;
    for (int axis = 0; axis < 3; ++axis)
      for (int dir : {-1, 1}) {
        const Ref n = step(r, axis, dir);
        const Ref lo = dir < 0 ? n : r, hi = dir < 0 ? r : n;
        if (!usable(lo, hi, axis)) continue;
        // Weights are face area over centre distance, in units of the
        // finest spacing h: 1 per open face at level 0.
        const double area = bricks_[hi.brick].area[axis][hi.cell];
        row.flux += dir * area * row.hb * row.hb * bricks_[hi.brick].u[axis][hi.cell];
        const double a = area * row.hb / h;
        const i32 other = bricks_[n.brick].row[n.cell];
        if (other >= 0) {
          row.diag += a;
          row.nb[row.count] = u32(other);
          row.w[row.count++] = a;
        } else if (bricks_[n.brick].boundary[n.cell] && bricks_[n.brick].depth[n.cell] > 0.0f) {
          // A submerged reservoir cell at its known hydrostatic pressure.
          // Boundary cells whose centre lies at or above the free surface
          // (depth <= 0) fall through to the ghost-fluid air branch so the
          // pressure zero sits on the actual surface instead of at the cell
          // centre above it.
          row.diag += a;
          row.known += a * boundaryPressure(n, dt);
          row.air = true;
        } else if (bricks_[n.brick].boundary[n.cell]) {
          row.diag += a / bndTheta(row, n, axis, dir);
          row.air = row.vented = true;
        } else {
          row.diag += a / theta(row, axis, dir);
          row.air = row.vented = true;
        }
      }
    // Shed any excess. A cell short of water with no air beside it and
    // rock above its column of liquid is an air pocket under a roof; air
    // is vented in this solver, so the pocket fills instead of sealing the
    // last of a flooded cave off forever. So is a bubble a splash left
    // deep in open water (submerged()): it rises and the surface drops,
    // where it once stayed for good (5 % of a poured ball's volume, and no
    // brick full enough to coarsen). A surface smeared over two cells must
    // not suck the upper one dry. Only a cell at least half open, and gently: a sliver
    // cut by an oblique wall fills through a sliver of a face, which takes
    // a jet.
    const double excess = bricks_[r.brick].water[r.cell] - capacity(r);
    // Match the GPU's time-based correction even when CFL subdivides a tick.
    const double correctionTime = std::max(dt, 0.2);
    if (excess > 0) row.target = 0.5 * excess / correctionTime;
    else if (!row.vented && bricks_[r.brick].open[r.cell] >= 0.5f && (submerged(r, row.down) || roofed(r, row.down)))
      row.target = 0.25 * excess / correctionTime;
  }

  // Faces across a level change: a fine cell's face on a quarter of a
  // coarse one, its centres 1.5 fine cells apart (Losasso et al. 2004).
  // Air on either side is atmospheric at its centre.
  for (const Graded& g : graded_) {
    if (!gradedOpen(g)) continue;
    const double hf = cellSize(bricks_[g.fine.brick]);
    const double area = gradedArea(g);
    const double a = area * hf / (1.5 * h);
    const double flux = area * hf * hf * gradedU(g, false);
    const i32 rf = bricks_[g.fine.brick].row[g.fine.cell], rc = bricks_[g.coarse.brick].row[g.coarse.cell];
    const double toFine = g.coarseHigh ? 1 : -1; // the face's side, seen from the fine cell
    const auto side = [&](i32 self, i32 other, double dir) {
      if (self < 0) return;
      Row& row = rows[size_t(self)];
      row.flux += dir * flux;
      row.diag += a;
      if (other >= 0) {
        row.nb[row.count] = u32(other);
        row.w[row.count++] = a;
      } else {
        row.air = row.vented = true;
      }
    };
    side(rf, rc, toFine);
    side(rc, rf, -toFine);
  }

  // A liquid body with no free surface (a full, sealed chamber) is defined
  // up to a constant and cannot shed excess. Pin one cell and ask for zero
  // net flow so the solve stays bounded.
  std::vector<u32> component(rows.size(), none), queue;
  for (u32 seed = 0; seed < rows.size(); ++seed) {
    if (component[seed] != none) continue;
    queue.assign(1, seed);
    component[seed] = seed;
    bool air = false;
    for (size_t q = 0; q < queue.size(); ++q) {
      const auto& row = rows[queue[q]];
      air = air || row.air;
      for (u32 k = 0; k < row.count; ++k)
        if (component[row.nb[k]] == none) component[row.nb[k]] = seed, queue.push_back(row.nb[k]);
    }
    if (air) continue;
    for (u32 i : queue) rows[i].target = 0;
    rows[seed].diag += std::max(rows[seed].diag, 1.0);
  }

  // Jacobi-preconditioned conjugate gradients, warm-started.
  const size_t n = rows.size();
  std::vector<double> x(n), r(n), z(n), p(n), ap(n);
  const auto multiply = [&](const std::vector<double>& in, std::vector<double>& out) {
    for (size_t i = 0; i < n; ++i) {
      double s = rows[i].diag * in[i];
      for (u32 k = 0; k < rows[i].count; ++k) s -= rows[i].w[k] * in[rows[i].nb[k]];
      out[i] = s;
    }
  };
  double norm = 0;
  for (size_t i = 0; i < n; ++i) {
    x[i] = bricks_[rows[i].ref.brick].pressure[rows[i].ref.cell];
    const double b = (rows[i].target - rows[i].flux) / h + rows[i].known;
    norm = std::max(norm, std::abs(b));
    r[i] = b;
  }
  multiply(x, ap);
  for (size_t i = 0; i < n; ++i) r[i] -= ap[i];
  const double goal = set_.tolerance * std::max(norm, 1e-12);
  const auto worst = [&] {
    double m = 0;
    for (double v : r) m = std::max(m, std::abs(v));
    return m;
  };
  u32 it = 0;
  double res = worst();
  if (res > goal) {
    for (size_t i = 0; i < n; ++i) p[i] = z[i] = r[i] / rows[i].diag;
    double rz = 0;
    for (size_t i = 0; i < n; ++i) rz += r[i] * z[i];
    for (; it < set_.iterations && res > goal; ++it) {
      multiply(p, ap);
      double pap = 0;
      for (size_t i = 0; i < n; ++i) pap += p[i] * ap[i];
      if (!(pap > 0)) break;
      const double alpha = rz / pap;
      for (size_t i = 0; i < n; ++i) x[i] += alpha * p[i], r[i] -= alpha * ap[i];
      res = worst();
      double next = 0;
      for (size_t i = 0; i < n; ++i) z[i] = r[i] / rows[i].diag, next += r[i] * z[i];
      const double beta = next / rz;
      rz = next;
      for (size_t i = 0; i < n; ++i) p[i] = z[i] + beta * p[i];
    }
  }
  stats_.iterations += it;
  stats_.residual = std::max(stats_.residual, norm > 0 ? res / norm : 0);
  for (size_t i = 0; i < n; ++i) bricks_[rows[i].ref.brick].pressure[rows[i].ref.cell] = x[i];

  for (const Face& f : faces_) {
        const int axis = f.axis;
        const Ref hi = f.hi, lo = step(hi, axis, -1);
        const u32 id = hi.brick, c = hi.cell;
        if (!usable(lo, hi, axis)) continue;
        const i32 rl = bricks_[lo.brick].row[lo.cell], rh = bricks_[id].row[c];
        if (rl < 0 && rh < 0) continue; // a reservoir's face is spill()'s
        // An air side takes the ghost value its liquid neighbour sees. Water
        // in tension at a free surface (a stretching film down a wall) does
        // not pull through it: the ghost stands at the air's centre. With a
        // surface a hundredth of a cell away, 1/θ made a film's slight
        // suction a 300 m/s² pull, and kept falling water at 40-60 m/s.
        const auto ghost = [&](i32 liquid, Ref other, int dir) {
          if (x[size_t(liquid)] < 0) return 0.0;
          const double t = bricks_[other.brick].boundary[other.cell]
                               ? bndTheta(rows[size_t(liquid)], other, axis, dir)
                               : theta(rows[size_t(liquid)], axis, dir);
          return -x[size_t(liquid)] * (1 - t) / t;
        };
        const bool bl = bricks_[lo.brick].boundary[lo.cell] && bricks_[lo.brick].depth[lo.cell] > 0.0f;
        const bool bh = bricks_[id].boundary[c] && bricks_[id].depth[c] > 0.0f;
        const double pl = rl >= 0 ? x[size_t(rl)] : bl ? boundaryPressure(lo, dt) : ghost(rh, lo, -1);
        const double ph = rh >= 0 ? x[size_t(rh)] : bh ? boundaryPressure(hi, dt) : ghost(rl, hi, 1);
        bricks_[id].u[axis][c] -= (ph - pl) / cellSize(bricks_[id]);
  }
  for (const Graded& g : graded_) {
    if (!gradedOpen(g)) continue;
    const i32 rf = bricks_[g.fine.brick].row[g.fine.cell], rc = bricks_[g.coarse.brick].row[g.coarse.cell];
    if (rf < 0 && rc < 0) continue;
    const double pf = rf >= 0 ? x[size_t(rf)] : 0, pc = rc >= 0 ? x[size_t(rc)] : 0;
    const double d = 1.5 * cellSize(bricks_[g.fine.brick]);
    gradedU(g, false) -= (g.coarseHigh ? pc - pf : pf - pc) / d;
  }
  extrapolate();
  // Extrapolation must not reach faces spill() owns.
  for (const Face& f : faces_) {
    const Ref hi = f.hi, lo = step(hi, f.axis, -1);
    if (bricks_[lo.brick].row[lo.cell] >= 0 || bricks_[hi.brick].row[hi.cell] >= 0) continue;
    if (bricks_[lo.brick].boundary[lo.cell] || bricks_[hi.brick].boundary[hi.cell]) spill(lo, hi, f.axis, dt);
  }
  // A safety net, not physics: one runaway face would otherwise shrink
  // every later substep towards zero. Transport stays bounded and exact.
  const auto limit = [&](double& u) {
    if (std::abs(u) > set_.speedLimit) {
      u = std::copysign(set_.speedLimit, u);
      ++stats_.limited;
    }
  };
  for (const Face& f : faces_) limit(bricks_[f.hi.brick].u[f.axis][f.hi.cell]);
  for (const Graded& g : graded_) limit(gradedU(g, false));
}

// Water in air cells just above the liquid rests on it; left ballistic,
// gravity's tangential part would slide it down any surface oblique to
// the grid and keep a lake circulating. Faces with no liquid side within
// a couple of cells of the liquid take the mean velocity of their known
// same-axis neighbours instead, layer by layer. Further out, falling water
// stays ballistic.
void VolumeFlow::extrapolate() {
  constexpr u32 layers = 2;
  // A face is known for this call when its mark is this call's stamp.
  const u32 known = ++knownStamp_;
  const auto isKnown = [&](Ref r, int axis) { return bricks_[r.brick].known[axis][r.cell] == known; };
  for (const Face& f : faces_) {
    const Ref hi = f.hi, lo = step(hi, f.axis, -1);
    if (!usable(lo, hi, f.axis)) continue;
    if (bricks_[hi.brick].row[hi.cell] >= 0 || bricks_[lo.brick].row[lo.cell] >= 0)
      bricks_[hi.brick].known[f.axis][hi.cell] = known;
  }
  struct Set {
    Ref ref;
    int axis;
    double u;
  };
  std::vector<Set> next;
  for (u32 layer = 0; layer < layers; ++layer) {
    next.clear();
    for (const Face& f : faces_) {
      const int axis = f.axis;
      const Ref hi = f.hi;
      if (isKnown(hi, axis)) continue;
      const Ref lo = step(hi, axis, -1);
      if (!usable(lo, hi, axis)) continue;
      if (bricks_[hi.brick].water[hi.cell] <= 0 && bricks_[lo.brick].water[lo.cell] <= 0) continue;
      double sum = 0;
      u32 count = 0;
      for (int a = 0; a < 3; ++a)
        for (int dir : {-1, 1}) {
          const Ref n = step(hi, a, dir);
          if (!n.valid() || !isKnown(n, axis)) continue;
          sum += bricks_[n.brick].u[axis][n.cell];
          ++count;
        }
      if (count) next.push_back({hi, axis, sum / count});
    }
    if (next.empty()) break;
    for (const auto& n : next) {
      bricks_[n.ref.brick].u[n.axis][n.ref.cell] = n.u;
      bricks_[n.ref.brick].known[n.axis][n.ref.cell] = known;
    }
  }
}

// Upwind volume transfer through each open face. Every donor's outgoing
// transfers scale together so it never gives more than it holds, and
// each transfer leaves one cell exactly as it enters the other.
void VolumeFlow::transport(double dt) {
  ZoneScopedN("VolumeFlow transport");
  struct Move {
    Ref from, to;
    double volume;
  };
  std::vector<Move> moves;
  touched_.clear();
  for (const Face& f : faces_) {
    const double u = bricks_[f.hi.brick].u[f.axis][f.hi.cell];
    if (u == 0) continue;
    const Ref hi = f.hi, lo = step(hi, f.axis, -1);
    if (!usable(lo, hi, f.axis)) continue;
    const Ref from = u > 0 ? lo : hi, to = u > 0 ? hi : lo;
    const double fr = std::clamp(fraction(from), 0.0, 1.0);
    const double hb = cellSize(bricks_[hi.brick]);
    const double v = std::abs(u) * bricks_[hi.brick].area[f.axis][hi.cell] * hb * hb * dt * fr;
    if (!(v > 0)) continue;
    moves.push_back({from, to, v});
  }
  for (const Graded& g : graded_) {
    const double u = gradedU(g, false), area = gradedArea(g);
    if (u == 0 || !gradedOpen(g)) continue;
    const Ref lo = g.coarseHigh ? g.fine : g.coarse, hi = g.coarseHigh ? g.coarse : g.fine;
    const Ref from = u > 0 ? lo : hi, to = u > 0 ? hi : lo;
    const double hf = cellSize(bricks_[g.fine.brick]);
    const double v = std::abs(u) * area * hf * hf * dt * std::clamp(fraction(from), 0.0, 1.0);
    if (v > 0) moves.push_back({from, to, v});
  }
  // Each donor's outgoing total, then, once per donor, the share of it
  // the donor can pay: `out` holds the total, then that scale.
  for (const auto& m : moves) bricks_[m.from.brick].out[m.from.cell] = 0;
  for (const auto& m : moves) bricks_[m.from.brick].out[m.from.cell] += m.volume;
  ++stamp_;
  for (const auto& m : moves) {
    u32& mark = bricks_[m.from.brick].cellMark[m.from.cell];
    if (mark == stamp_) continue;
    mark = stamp_;
    double& out = bricks_[m.from.brick].out[m.from.cell];
    const double w = bricks_[m.from.brick].water[m.from.cell];
    out = out > w ? w / out : 1;
  }
  // Apply all debits before credits so water crossing two faces in
  // one step cannot carry the age of an incoming parcel out again.
  for (auto& m : moves) {
    m.volume *= bricks_[m.from.brick].out[m.from.cell];
    bricks_[m.from.brick].water[m.from.cell] -= m.volume;
    touched_.push_back(m.from);
  }
  for (const auto& m : moves) {
    auto& b = bricks_[m.to.brick];
    b.out[m.to.cell] = b.water[m.to.cell] * b.age[m.to.cell];
  }
  for (const auto& m : moves) {
    auto& b = bricks_[m.to.brick];
    b.out[m.to.cell] += m.volume * bricks_[m.from.brick].age[m.from.cell];
    b.water[m.to.cell] += m.volume;
    touched_.push_back(m.to);
  }
  for (const auto& m : moves) {
    auto& b = bricks_[m.to.brick];
    if (b.water[m.to.cell] > 0) b.age[m.to.cell] = float(b.out[m.to.cell] / b.water[m.to.cell]);
  }

  settle();
}

// Upwind transport smears a free surface over several cells. The column
// classification and height function already read such a stack as one
// surface; compacting it keeps the interface sharp for transport. Pour
// each air cell into the room of the neighbour below it, through the open
// face most aligned with gravity (the column's own axis, so no height
// changes). Mist (pressure-solve residue) drops whole, even into a full
// cell, whose excess the next projection pushes out. Cells are read
// before any moves, so water falls at most one cell per substep.
void VolumeFlow::settle() {
  ZoneScopedN("VolumeFlow settle");
  struct Drop {
    Ref from, to;
    double volume;
  };
  // Every cell that may hold the solver's water now: the wet ones of this
  // substep, and those transport just reached.
  ++stamp_;
  active_.clear();
  const auto consider = [&](Ref r) {
    u32& mark = bricks_[r.brick].cellMark[r.cell];
    if (mark == stamp_) return;
    mark = stamp_;
    active_.push_back(r);
  };
  for (const Ref r : wet_) consider(r);
  for (const Ref r : touched_) consider(r);
  std::vector<Drop> drops;
  for (const Ref r : active_) {
    const u32 id = r.brick, c = r.cell;
    const double w = bricks_[id].water[c];
    const double f = fraction(r);
    if (w <= 0 || bricks_[id].row[c] >= 0 || bricks_[id].boundary[c]) continue; // solved, or a reservoir's
    const d3 g = gravity_(centre(r));
    const double gl = std::sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
    Ref best{none, 0};
    double along = kDownhill * gl;
    for (int axis = 0; axis < 3; ++axis)
      for (int dir : {-1, 1}) {
        const Ref n = step(r, axis, dir);
        if (!usable(dir < 0 ? n : r, dir < 0 ? r : n, axis)) continue;
        if (dir * g[axis] > along) along = dir * g[axis], best = n;
      }
    if (!best.valid()) continue;
    const double room = capacity(best) - bricks_[best.brick].water[best.cell];
    const double v = f < kMist ? w : std::min(w, room);
    if (v > 0) drops.push_back({r, best, v});
  }
  // A cell can give to one neighbour and receive from another in the same
  // pass; limit by what it holds now so it never goes negative.
  for (const auto& d : drops)
    bricks_[d.from.brick].out[d.from.cell] = bricks_[d.from.brick].age[d.from.cell];
  for (const auto& d : drops) {
    double& from = bricks_[d.from.brick].water[d.from.cell];
    const double v = std::min(d.volume, from);
    from -= v;
    auto& to = bricks_[d.to.brick];
    const auto i = d.to.cell;
    if (v > 0) to.age[i] = float((to.age[i]*to.water[i] + v*bricks_[d.from.brick].out[d.from.cell]) /
                                 (to.water[i]+v));
    to.water[i] += v;
    touched_.push_back(d.to);
    consider(d.to);
  }
}

double VolumeFlow::maxSpeed() const {
  if (summarized_) return gpuMax_;
  double m = 0;
  for (u32 id = 0; id < bricks_.size(); ++id)
    for (int axis = 0; axis < 3; ++axis)
      for (u32 c = 0; c < cells; ++c) {
        const double u = bricks_[id].u[axis][c];
        if (std::abs(u) <= m) continue;
        const Ref lo = step({id, c}, axis, -1);
        const Ref from = u > 0 ? lo : Ref{id, c};
        if (from.valid() && fraction(from) >= kWet) {
          m = std::abs(u);
          fastestAt_ = centre({id, c});
          fastestAt_[size_t(axis)] -= 0.5 * cellSize(bricks_[id]);
        }
      }
  return m;
}

double VolumeFlow::rmsSpeed() const {
  if (summarized_) return gpuRms_;
  double weighted = 0, mass = 0;
  for (u32 id = 0; id < bricks_.size(); ++id) {
    for (u32 c = 0; c < cells; ++c)
      if (!bricks_[id].boundary[c]) mass += bricks_[id].water[c];
    for (int axis = 0; axis < 3; ++axis)
      for (u32 c = 0; c < cells; ++c) {
        const double u = bricks_[id].u[axis][c];
        if (u == 0) continue;
        const Ref lo = step({id, c}, axis, -1);
        const double w = (bricks_[id].boundary[c] ? 0.0 : bricks_[id].water[c]) +
                         (lo.valid() && !bricks_[lo.brick].boundary[lo.cell] ? bricks_[lo.brick].water[lo.cell] : 0.0);
        weighted += 0.5 * w * u * u; // each cell owns half of each of its faces
      }
  }
  return mass > 0 ? std::sqrt(weighted / mass) : 0;
}

double VolumeFlow::fastest() const {
  double m = 0;
  for (const Face& f : faces_) m = std::max(m, std::abs(bricks_[f.hi.brick].u[f.axis][f.hi.cell]));
  for (const Graded& g : graded_) {
    const Brick& b = bricks_[g.fine.brick];
    m = std::max(m, std::abs(g.coarseHigh ? b.edge[g.axis][edgeIndex(g.fine.cell, g.axis)] : b.u[g.axis][g.fine.cell]));
  }
  return m;
}

double VolumeFlow::substep(double dt) {
  ZoneScopedN("VolumeFlow substep");
  gather();
  velocities(dt);
  project(dt);
  transport(dt);
  exchangeBoundary();
  runoff();
  const double lifetime = filmLifetime();
  for (const Ref r : active_) {
    auto& b = bricks_[r.brick];
    const u32 i = r.cell;
    double speed2 = 0;
    for (auto& u : b.u) speed2 += u[i]*u[i];
    if (!lifetime || b.boundary[i] || b.water[i] <= 0) {
      b.age[i] = 0;
      continue;
    }
    b.age[i] = float(std::clamp(b.age[i] + (speed2 > 0.01 ? dt : -dt*0.25), 0.0, lifetime+1));
    if (b.age[i] >= lifetime && fraction(r) < 0.5 && speed2 > 0.01 && exposedFilm(r)) {
      const double v = b.age[i] >= lifetime + 1 ? b.water[i] :
          std::min(b.water[i], quantize(b.water[i]*dt*4 + set_.quantum));
      b.water[i] -= v;
      dispersed_ += v;
    }
  }
  ++stats_.substeps;
  return dt;
}

void VolumeFlow::evict() {
  VolumeFlow empty(density_,gravity_,set_);
  empty.aging_ = aging_;
  empty.reservoir_ = reservoir_;
  empty.runoff_ = runoff_;
  empty.useGpu(gpu_,resident_);
  *this = std::move(empty);
}

// Compact only after the front has left a substantial dry trail.
// Preserve all wet and reservoir bricks, plus their complete pressure
// halo. IDs change, so retire the old device allocation as a unit.
void VolumeFlow::reclaimDry() {
  if (++reclaimTicks_ < 40 || bricks_.size() < 64) return;
  reclaimTicks_ = 0;
  std::vector<u8> keep(bricks_.size());
  for (u32 id=0; id<bricks_.size(); ++id) {
    const auto& b = bricks_[id];
    if (!hasWater(id) && !std::any_of(b.boundary.begin(),b.boundary.end(),[](u8 v){return v != 0;})) continue;
    for (u32 n : b.near) if (n != none) keep[n] = 1;
  }
  const size_t live = std::count(keep.begin(),keep.end(),u8(1));
  if (live*5 > bricks_.size()*4) return;
  compact(keep);
}

void VolumeFlow::compact(const std::vector<u8>& keep) {
  syncCells();
  // The last solve's rows name cells by brick: release them while those
  // IDs still mean what they did.
  for (const Ref r : rowsHeld_)
    if (r.brick < bricks_.size()) bricks_[r.brick].row[r.cell] = -1;
  rowsHeld_.clear();
  std::vector<u32> remap(bricks_.size(),none);
  u32 dst = 0;
  for (u32 i=0; i<bricks_.size(); ++i) if (keep[i]) {
    remap[i] = dst;
    if (i != dst) bricks_[dst] = std::move(bricks_[i]);
    ++dst;
  }
  std::erase_if(faces_,[&](Face& f){
    f.hi.brick = remap[f.hi.brick];
    return !f.hi.valid();
  });
  bricks_.resize(dst);
  index_.clear();
  for (auto& level : coarse_) level.clear();
  for (u32 i=0; i<bricks_.size(); ++i) {
    auto& b = bricks_[i];
    if (b.level == 0) index_[pack(b.key)] = i;
    else coarse_[b.level - 1][pack({b.key[0] >> b.level, b.key[1] >> b.level, b.key[2] >> b.level})] = i;
    for (auto& n : b.near) if (n != none) n = remap[n];
    b.haloed = false;
    b.dirty = true;
  }
  spillDirty_ = true;
  if (gpu_) gpu_->releaseStorage();
  stats_.bricks = dst;
}

u32 VolumeFlow::findAt(u8 level, const std::array<i32, 3>& key) const {
  if (level == 0) return find(key);
  const auto& map = coarse_[level - 1];
  const auto it = map.find(pack({key[0] >> level, key[1] >> level, key[2] >> level}));
  return it == map.end() ? none : it->second;
}

bool VolumeFlow::leveled() const {
  for (const auto& level : coarse_)
    if (!level.empty()) return true;
  return false;
}

u32 VolumeFlow::covering(const std::array<i32, 3>& key) const {
  for (u8 level = 1; level <= kMaxLevel && !coarse_[level - 1].empty(); ++level) {
    const i32 mask = ~((1 << level) - 1);
    if (const u32 b = findAt(level, {key[0] & mask, key[1] & mask, key[2] & mask}); b != none) return b;
  }
  return none;
}

VolumeFlow::d3 VolumeFlow::centre(Ref r) const {
  const Brick& b = bricks_[r.brick];
  const double h = set_.spacing, hb = cellSize(b);
  const i64 l[3] = {r.cell % side, r.cell / side % side, r.cell / (side * side)};
  d3 p;
  for (int a = 0; a < 3; ++a) p[a] = double(b.key[a]) * side * h + (double(l[a]) + 0.5) * hb;
  return p;
}

double& VolumeFlow::gradedU(const Graded& g, bool previous) {
  Brick& b = bricks_[g.fine.brick];
  if (g.coarseHigh) return (previous ? b.edgePrev : b.edge)[g.axis][edgeIndex(g.fine.cell, g.axis)];
  return (previous ? b.prev : b.u)[g.axis][g.fine.cell];
}

// The open fraction of a graded face. The coarse side's aperture is its
// whole face's, a mean over the four; coarse bricks are open throughout,
// so a fine side's own aperture is the one that can close.
bool VolumeFlow::gradedOpen(const Graded& g) const {
  return gradedArea(g) > 0 && bricks_[g.fine.brick].open[g.fine.cell] > 0 &&
         bricks_[g.coarse.brick].open[g.coarse.cell] > 0;
}

double VolumeFlow::gradedArea(const Graded& g) const {
  if (!g.coarseHigh) return bricks_[g.fine.brick].area[g.axis][g.fine.cell];
  return bricks_[g.coarse.brick].area[g.axis][g.coarse.cell];
}

// Faces between a coarse brick and finer neighbours, found from the
// coarse side: where it has no same-level neighbour, the four finer
// bricks covering that side, cell by cell.
void VolumeFlow::gatherGraded() {
  graded_.clear();
  if (!leveled()) return;
  for (u32 id = 0; id < bricks_.size(); ++id) {
    const Brick& c = bricks_[id];
    if (c.level == 0) continue;
    const i32 span = 1 << c.level, half = span >> 1;
    for (int axis = 0; axis < 3; ++axis) {
      const int s = (axis + 1) % 3, t = (axis + 2) % 3;
      for (int dir : {-1, 1}) {
        int d[3] = {0, 0, 0};
        d[axis] = dir;
        if (c.near[nearIndex(d[0], d[1], d[2])] != none) continue;
        for (u32 q = 0; q < 4; ++q) {
          std::array<i32, 3> key = c.key;
          key[axis] += dir > 0 ? span : -half;
          key[s] += q & 1 ? half : 0;
          key[t] += q & 2 ? half : 0;
          const u32 f = findAt(u8(c.level - 1), key);
          if (f == none) continue;
          for (i32 lt = 0; lt < side; ++lt)
            for (i32 ls = 0; ls < side; ++ls) {
              i32 fl[3], cl[3];
              fl[axis] = dir > 0 ? 0 : side - 1;
              cl[axis] = dir > 0 ? side - 1 : 0;
              fl[s] = ls, fl[t] = lt;
              cl[s] = ((q & 1 ? side : 0) + ls) >> 1;
              cl[t] = ((q & 2 ? side : 0) + lt) >> 1;
              graded_.push_back({{f, local(fl[0], fl[1], fl[2])}, {id, local(cl[0], cl[1], cl[2])}, u8(axis),
                                 dir < 0});
            }
        }
      }
    }
  }
}

// A brick of any level at `key` (level-0 units), linked to its same-level
// neighbours. Unsampled.
u32 VolumeFlow::makeAt(u8 level, const std::array<i32, 3>& key) {
  if (const u32 found = findAt(level, key); found != none) return found;
  const u32 id = u32(bricks_.size());
  bricks_.emplace_back();
  Brick& b = bricks_[id];
  b.key = key;
  b.level = level;
  if (level == 0) index_[pack(key)] = id;
  else coarse_[level - 1][pack({key[0] >> level, key[1] >> level, key[2] >> level})] = id;
  const i32 span = 1 << level;
  for (int dz = -1; dz <= 1; ++dz)
    for (int dy = -1; dy <= 1; ++dy)
      for (int dx = -1; dx <= 1; ++dx) {
        const u32 other = findAt(level, {key[0] + dx * span, key[1] + dy * span, key[2] + dz * span});
        b.near[nearIndex(dx, dy, dz)] = other;
        if (other != none) {
          bricks_[other].near[nearIndex(-dx, -dy, -dz)] = id;
          bricks_[other].dirty = true; // its neighbour table changed
        }
      }
  // Bricks a level apart across a side list this one too (the GPU's Cross
  // table): the coarser brick over each side, the finer ones beside it.
  if (leveled())
    for (int axis = 0; axis < 3; ++axis)
      for (int dir : {-1, 1}) {
        const int s = (axis + 1) % 3, t = (axis + 2) % 3;
        if (level < kMaxLevel) {
          std::array<i32, 3> at = key, ckey;
          at[axis] += dir > 0 ? span : -1;
          for (int a = 0; a < 3; ++a) ckey[a] = at[a] & ~(2 * span - 1);
          if (const u32 c = findAt(u8(level + 1), ckey); c != none) bricks_[c].dirty = true;
        }
        if (level > 0)
          for (u32 q = 0; q < 4; ++q) {
            std::array<i32, 3> f = key;
            f[axis] += dir > 0 ? span : -(span >> 1);
            f[s] += q & 1 ? span >> 1 : 0;
            f[t] += q & 2 ? span >> 1 : 0;
            if (const u32 n = findAt(u8(level - 1), f); n != none) bricks_[n].dirty = true;
          }
      }
  bricks_[id].row.fill(-1);
  return id;
}

namespace {
// The eight children of a coarse cell, each a fine cell of one of the
// eight child bricks: coordinates 0..15 across the parent's span.
struct Fine {
  u32 child, cell;
};
Fine fineCell(i32 fx, i32 fy, i32 fz) {
  return {u32((fx >> 3) | ((fy >> 3) << 1) | ((fz >> 3) << 2)), local(fx, fy, fz)};
}
} // namespace

bool VolumeFlow::coarsen(u8 level, const std::array<i32, 3>& key) {
  if (level == 0 || level > kMaxLevel) return false;
  const i32 span = 1 << level, half = span >> 1;
  for (int a = 0; a < 3; ++a)
    if (key[a] & (span - 1)) return false;
  if (findAt(level, key) != none) return false;
  syncCells();
  constexpr double full = 1 - 1e-2; // as regrid() asks: settled, not exact
  constexpr float open = 1 - 1e-6f;
  std::array<u32, 8> child;
  for (u32 k = 0; k < 8; ++k) {
    child[k] = findAt(u8(level - 1), {key[0] + (k & 1 ? half : 0), key[1] + (k & 2 ? half : 0),
                                      key[2] + (k & 4 ? half : 0)});
    if (child[k] == none) return false;
    const Brick& c = bricks_[child[k]];
    for (u32 cell = 0; cell < cells; ++cell) {
      if (c.boundary[cell] || c.open[cell] < open || c.water[cell] < capacity({child[k], cell}) * full)
        return false;
      // Faces inside the group are open. Those on its low side may meet a
      // wall: a coarse face keeps the mean aperture of its four.
      const i32 l[3] = {i32(cell % side), i32(cell / side % side), i32(cell / (side * side))};
      for (int a = 0; a < 3; ++a) {
        const bool outer = l[a] == 0 && !(k >> a & 1);
        if (!outer && c.area[a][cell] < open) return false;
      }
    }
  }
  // Neighbours stay within one level: no side may meet bricks two finer.
  for (int axis = 0; axis < 3 && level >= 2; ++axis) {
    const int s = (axis + 1) % 3, t = (axis + 2) % 3;
    for (int dir : {-1, 1})
      for (u32 q = 0; q < 4; ++q) {
        std::array<i32, 3> quarter = key;
        quarter[axis] += dir > 0 ? span : -half;
        quarter[s] += q & 1 ? half : 0;
        quarter[t] += q & 2 ? half : 0;
        std::array<i32, 3> whole = key;
        whole[axis] += dir * span;
        if (findAt(u8(level - 1), quarter) == none && findAt(level, whole) == none && covering(quarter) == none)
          return false;
      }
  }
  const u32 id = makeAt(level, key);
  Brick& p = bricks_[id];
  for (i32 z = 0; z < side; ++z)
    for (i32 y = 0; y < side; ++y)
      for (i32 x = 0; x < side; ++x) {
        const u32 pc = local(x, y, z);
        double water = 0, aged = 0, pressure = 0;
        float openSum = 0;
        for (u32 k = 0; k < 8; ++k) {
          const Fine f = fineCell(2 * x + (k & 1), 2 * y + (k >> 1 & 1), 2 * z + (k >> 2 & 1));
          const Brick& c = bricks_[child[f.child]];
          water += c.water[f.cell];
          aged += c.age[f.cell] * c.water[f.cell];
          pressure += c.pressure[f.cell];
          openSum += c.open[f.cell];
        }
        p.water[pc] = water;
        p.age[pc] = water > 0 ? float(aged / water) : 0.0f;
        p.pressure[pc] = pressure / 8;
        // Rounded up to the next step: the parent holds what its children
        // did, and must have room for it.
        p.open[pc] = float(std::ceil(double(openSum) / 8 * kGeoSteps) / kGeoSteps);
        // The parent's low face is four fine low faces: its flux is theirs.
        for (int axis = 0; axis < 3; ++axis) {
          const int s = (axis + 1) % 3, t = (axis + 2) % 3;
          double flux = 0, prev = 0, area = 0;
          for (u32 k = 0; k < 4; ++k) {
            i32 f[3];
            f[axis] = 2 * (axis == 0 ? x : axis == 1 ? y : z);
            f[s] = 2 * (s == 0 ? x : s == 1 ? y : z) + i32(k & 1);
            f[t] = 2 * (t == 0 ? x : t == 1 ? y : z) + i32(k >> 1);
            const Fine fc = fineCell(f[0], f[1], f[2]);
            const Brick& c = bricks_[child[fc.child]];
            flux += c.u[axis][fc.cell] * c.area[axis][fc.cell];
            prev += c.prev[axis][fc.cell] * c.area[axis][fc.cell];
            area += c.area[axis][fc.cell];
          }
          p.area[axis][pc] = geoStep(area / 4);
          p.u[axis][pc] = area > 0 ? flux / area : 0;
          p.prev[axis][pc] = area > 0 ? prev / area : 0;
        }
      }
  // Faces that change kind. A finer neighbour below keeps its high faces
  // on the new coarse brick in its edge array; a same-level neighbour
  // above, whose low faces were graded, takes their mean flux.
  for (int axis = 0; axis < 3; ++axis) {
    const int s = (axis + 1) % 3, t = (axis + 2) % 3;
    for (u32 q = 0; q < 4; ++q) {
      std::array<i32, 3> below = key;
      below[axis] -= half;
      below[s] += q & 1 ? half : 0;
      below[t] += q & 2 ? half : 0;
      const u32 n = findAt(u8(level - 1), below);
      if (n == none) continue;
      const u32 k = (q & 1 ? 1u << s : 0) | (q & 2 ? 1u << t : 0); // the child against it
      for (u32 e = 0; e < side * side; ++e) {
        i32 l[3];
        l[axis] = 0, l[s] = i32(e % side), l[t] = i32(e / side);
        const u32 cell = local(l[0], l[1], l[2]);
        bricks_[n].edge[axis][e] = bricks_[child[k]].u[axis][cell];
        bricks_[n].edgePrev[axis][e] = bricks_[child[k]].prev[axis][cell];
      }
    }
    std::array<i32, 3> above = key;
    above[axis] += span;
    if (const u32 n = findAt(level, above); n != none)
      for (u32 e = 0; e < side * side; ++e) {
        i32 l[3];
        l[axis] = 0, l[s] = i32(e % side), l[t] = i32(e / side);
        double sum = 0, sumPrev = 0;
        for (u32 k4 = 0; k4 < 4; ++k4) {
          i32 f[3];
          f[axis] = side - 1;
          f[s] = 2 * l[s] + i32(k4 & 1);
          f[t] = 2 * l[t] + i32(k4 >> 1);
          const u32 k = (1u << axis) | (f[s] >= side ? 1u << s : 0) | (f[t] >= side ? 1u << t : 0);
          const u32 fc = local(f[0], f[1], f[2]);
          sum += bricks_[child[k]].edge[axis][edgeIndex(fc, axis)];
          sumPrev += bricks_[child[k]].edgePrev[axis][edgeIndex(fc, axis)];
        }
        bricks_[n].u[axis][local(l[0], l[1], l[2])] = sum / 4;
        bricks_[n].prev[axis][local(l[0], l[1], l[2])] = sumPrev / 4;
      }
  }
  p.dirty = true;
  std::vector<u8> keep(bricks_.size(), 1);
  for (u32 c : child) keep[c] = 0;
  compact(keep);
  coldPressure_ = true;
  return true;
}

// Children replace the parent; it is dropped by the caller's compact().
void VolumeFlow::split(u32 id) {
  const u8 level = u8(bricks_[id].level - 1);
  const i32 half = 1 << level;
  const auto key = bricks_[id].key;
  std::array<u32, 8> child;
  for (u32 k = 0; k < 8; ++k) {
    child[k] = makeAt(level, {key[0] + (k & 1 ? half : 0), key[1] + (k & 2 ? half : 0),
                              key[2] + (k & 4 ? half : 0)});
    sample(bricks_[child[k]]);
  }
  const Brick& p = bricks_[id]; // a deque: appending moved nothing
  const double q = set_.quantum;
  for (i32 z = 0; z < side; ++z)
    for (i32 y = 0; y < side; ++y)
      for (i32 x = 0; x < side; ++x) {
        const u32 pc = local(x, y, z);
        // Equal shares in whole quanta; the remainder to the first children.
        // On the CPU water need not be whole quanta: then the first child
        // takes what is left over exactly.
        const double w = p.water[pc];
        const double units = q > 0 ? w / q : 0;
        const bool whole = q > 0 && units == std::floor(units) && units < 9e15;
        const i64 base = whole ? i64(units) / 8 : 0, extra = whole ? i64(units) % 8 : 0;
        const double share = q > 0 ? std::floor(w / 8 / q) * q : w / 8;
        for (u32 k = 0; k < 8; ++k) {
          const Fine f = fineCell(2 * x + (k & 1), 2 * y + (k >> 1 & 1), 2 * z + (k >> 2 & 1));
          Brick& c = bricks_[child[f.child]];
          c.water[f.cell] = whole ? double(base + (i64(k) < extra ? 1 : 0)) * q
                                  : k == 0 ? w - 7 * share : share;
          c.age[f.cell] = p.age[pc];
          c.pressure[f.cell] = p.pressure[pc];
        }
      }
  // Fine faces on a parent face take its velocity; those halfway through a
  // parent cell interpolate between its two faces, which keeps every
  // child exactly as divergent as an eighth of its parent.
  const auto parentFace = [&](bool previous, int axis, const i32 at[3]) {
    const auto& u = previous ? p.prev : p.u;
    if (at[axis] < side) return u[axis][local(at[0], at[1], at[2])];
    int d[3] = {0, 0, 0};
    d[axis] = 1;
    const u32 next = p.near[nearIndex(d[0], d[1], d[2])];
    i32 wrapped[3] = {at[0], at[1], at[2]};
    wrapped[axis] = 0;
    if (next == none) { // no neighbour at this level: the cell's own low face
      wrapped[axis] = side - 1;
      return u[axis][local(wrapped[0], wrapped[1], wrapped[2])];
    }
    const auto& v = previous ? bricks_[next].prev : bricks_[next].u;
    return v[axis][local(wrapped[0], wrapped[1], wrapped[2])];
  };
  for (i32 fz = 0; fz < 2 * side; ++fz)
    for (i32 fy = 0; fy < 2 * side; ++fy)
      for (i32 fx = 0; fx < 2 * side; ++fx) {
        const Fine f = fineCell(fx, fy, fz);
        Brick& c = bricks_[child[f.child]];
        const i32 fine[3] = {fx, fy, fz};
        for (int axis = 0; axis < 3; ++axis) {
          i32 lo[3] = {fx >> 1, fy >> 1, fz >> 1};
          for (bool previous : {false, true}) {
            double v = parentFace(previous, axis, lo);
            if (fine[axis] & 1) {
              i32 hi[3] = {lo[0], lo[1], lo[2]};
              ++hi[axis];
              v = 0.5 * (v + parentFace(previous, axis, hi));
            }
            (previous ? c.prev : c.u)[axis][f.cell] = v;
          }
        }
      }
  // Faces that change kind, the reverse of coarsen(): a finer neighbour
  // below hands its edge faces to the children's low faces; a same-level
  // neighbour above, now coarser, gives each child edge its low face.
  for (int axis = 0; axis < 3; ++axis) {
    const int s = (axis + 1) % 3, t = (axis + 2) % 3;
    for (u32 k = 0; k < 8; ++k) {
      Brick& c = bricks_[child[k]];
      if (!(k >> axis & 1)) {
        std::array<i32, 3> below = c.key;
        below[axis] -= half;
        if (const u32 n = findAt(level, below); n != none)
          for (u32 e = 0; e < side * side; ++e) {
            i32 l[3];
            l[axis] = 0, l[s] = i32(e % side), l[t] = i32(e / side);
            c.u[axis][local(l[0], l[1], l[2])] = bricks_[n].edge[axis][e];
            c.prev[axis][local(l[0], l[1], l[2])] = bricks_[n].edgePrev[axis][e];
          }
      } else if (const u32 n = p.near[nearIndex(axis == 0, axis == 1, axis == 2)]; n != none) {
        for (u32 e = 0; e < side * side; ++e) {
          // The parent cell this child cell lies under, on its high side.
          const i32 ps = ((k >> s & 1 ? side : 0) + i32(e % side)) >> 1;
          const i32 pt = ((k >> t & 1 ? side : 0) + i32(e / side)) >> 1;
          i32 l[3];
          l[axis] = 0, l[s] = ps, l[t] = pt;
          c.edge[axis][e] = bricks_[n].u[axis][local(l[0], l[1], l[2])];
          c.edgePrev[axis][e] = bricks_[n].prev[axis][local(l[0], l[1], l[2])];
        }
      }
    }
  }
  for (u32 k : child) bricks_[k].dirty = true;
}

// Coarse bricks touching the box, and a brick beyond, back to level 0.
void VolumeFlow::refineIn(const d3& lo, const d3& hi) {
  if (!leveled()) return;
  const double span = side * set_.spacing;
  for (bool any = true; any;) {
    any = false;
    std::vector<u8> keep(bricks_.size(), 1);
    const size_t count = bricks_.size();
    syncCells();
    for (u32 id = 0; id < count; ++id) {
      const Brick& b = bricks_[id];
      if (b.level == 0) continue;
      const double extent = span * (1 << b.level);
      bool touches = true;
      for (int a = 0; a < 3; ++a)
        touches = touches && b.key[a] * span <= hi[a] + span && b.key[a] * span + extent >= lo[a] - span;
      if (!touches) continue;
      split(id);
      keep.resize(bricks_.size(), 1);
      keep[id] = 0;
      any = true;
    }
    if (any) {
      keep.resize(bricks_.size(), 1);
      compact(keep);
      coldPressure_ = true;
    }
  }
}

// Each regrid: every tick on the CPU, every kGpuRegridTicks on the GPU.
// Settled: every cell rock, or full of the solver's own water. A coarse
// brick stays while it and a shell of `margin` bricks around it stay
// settled. A group of eight coarsens after qualifying for coarsenAfter
// ticks in a row with a shell widened by the bricks the fastest water
// crosses before the next regrid.
void VolumeFlow::regrid() {
  // Off, coarse bricks made by hand (coarsen()) stay: tests of the solver.
  if (set_.maxLevel == 0) return;
  ZoneScopedN("VolumeFlow regrid");
  // On the GPU, bricks it holds newer are judged by its summary, and the
  // cells come down only once the grid is about to change.
  constexpr double full = kSettled;
  const auto settledBrick = [&](u32 id, bool core) {
    const Brick& b = bricks_[id];
    for (u32 c = 0; c < cells; ++c) {
      if (b.boundary[c]) return false;
      // A sliver cut by a wall never refills (project()), and cannot be
      // in a coarse brick anyway: it does not keep the brick unsettled.
      if (b.open[c] < 0.5f && !core) continue;
      if (core && b.open[c] < 1 - 1e-6f) return false;
      if (b.water[c] < capacity({id, c}) * full) return false;
    }
    return true;
  };
  std::vector<u8> settled(bricks_.size()), core(bricks_.size());
  parallelFor(bricks_.size(), [&](size_t id) {
    const Brick& b = bricks_[id];
    if (summarized_ && b.deviceOnly) {
      settled[id] = b.gpuSettled;
      core[id] = b.gpuCore;
      return;
    }
    settled[id] = settledBrick(u32(id), false);
    core[id] = settled[id] && settledBrick(u32(id), true);
  });
  const double h = set_.spacing;
  const double speed = !set_.marginBySpeed ? 0 : gpu_ ? gpuMax_ : fastest();
  // The distance water can cover before the next regrid adds a brick once
  // it passes half of one: jitter of a few cm/s must not widen the shell.
  const double reach = speed * set_.tick * (gpu_ ? kGpuRegridTicks : 1) / (side * h);
  // Over budget: the thinnest shell grading allows, and no waiting.
  const bool over = set_.brickBudget > 0 && bricks_.size() > set_.brickBudget;
  // The speed term only decides what may coarsen; a coarse brick stays
  // while the base margin around it is settled. The fastest water anywhere
  // (a film down a far wall) otherwise refined every deep group whenever it
  // passed half a brick per regrid, and each refine and coarsen jolted the
  // water again: a live pour churned and never slept. Water that does come
  // close unsettles the bricks beside the group first, which refines it.
  const i32 base = over ? 1 : i32(std::ceil(set_.margin - 1e-9));
  const i32 grow = over ? 1 : base + i32(std::ceil(std::max(0.0, reach - 0.5)));
  const u32 after = over ? 1 : set_.coarsenAfter;
  // Every level-0 position within m bricks of the brick, covered by a
  // settled brick of any level.
  const auto shell = [&](const Brick& b, i32 m) {
    const i32 span = 1 << b.level;
    for (i32 z = b.key[2] - m; z < b.key[2] + span + m; ++z)
      for (i32 y = b.key[1] - m; y < b.key[1] + span + m; ++y)
        for (i32 x = b.key[0] - m; x < b.key[0] + span + m; ++x) {
          if (x >= b.key[0] && x < b.key[0] + span && y >= b.key[1] && y < b.key[1] + span &&
              z >= b.key[2] && z < b.key[2] + span)
            continue;
          u32 n = find({x, y, z});
          if (n == none) n = covering({x, y, z});
          // A brick split this tick is not measured yet: not settled.
          if (n == none || n >= settled.size() || !settled[n]) return false;
        }
    return true;
  };

  // Refine what no longer qualifies, coarsest first.
  std::vector<u8> keep(bricks_.size(), 1);
  bool refined = false;
  for (u8 level = kMaxLevel; level > 0; --level) {
    const size_t count = bricks_.size();
    for (u32 id = 0; id < count; ++id) {
      const Brick& b = bricks_[id];
      if (b.level != level || (id < keep.size() && !keep[id])) continue;
      const bool measured = id < settled.size(); // not a child split this tick
      if (level <= set_.maxLevel && measured && settled[id] && shell(b, base)) continue;
      syncCells(); // split() reads the cells; once, then a no-op
      split(id);
      keep.resize(bricks_.size(), 1);
      keep[id] = 0;
      refined = true;
    }
  }
  if (refined) {
    keep.resize(bricks_.size(), 1);
    compact(keep);
    coldPressure_ = true;
    return; // coarsen again from a settled state next tick
  }

  // Count each brick's settled ticks, then coarsen the groups whose eight
  // children all qualify.
  for (u32 id = 0; id < bricks_.size(); ++id) {
    Brick& b = bricks_[id];
    // In ticks: on the GPU a regrid comes every kGpuRegridTicks.
    const bool deep = b.level < set_.maxLevel && core[id] && shell(b, grow);
    b.deep = deep ? u16(std::min<u32>(b.deep + (gpu_ ? kGpuRegridTicks : 1u), 0xffffu)) : 0;
  }
  for (u8 level = 1; level <= set_.maxLevel; ++level) {
    const i32 span = 1 << level;
    std::vector<std::array<i32, 3>> groups;
    for (u32 id = 0; id < bricks_.size(); ++id) {
      const Brick& b = bricks_[id];
      if (b.level != level - 1 || b.deep < after) continue;
      const std::array<i32, 3> key{b.key[0] & ~(span - 1), b.key[1] & ~(span - 1), b.key[2] & ~(span - 1)};
      if (key != b.key) continue; // each group once, from its lowest child
      bool all = true;
      for (u32 k = 0; k < 8 && all; ++k) {
        const i32 half = span >> 1;
        const u32 c = findAt(u8(level - 1), {key[0] + (k & 1 ? half : 0), key[1] + (k & 2 ? half : 0),
                                             key[2] + (k & 4 ? half : 0)});
        all = c != none && bricks_[c].deep >= after;
      }
      if (all) groups.push_back(key);
    }
    for (const auto& key : groups) coarsen(level, key);
  }
}

void VolumeFlow::refine(size_t brick) {
  if (bricks_[brick].level == 0) return;
  syncCells();
  split(u32(brick));
  std::vector<u8> keep(bricks_.size(), 1);
  keep[brick] = 0;
  compact(keep);
  coldPressure_ = true;
}

void VolumeFlow::refineAll() {
  bool any = false;
  for (const auto& level : coarse_) any = any || !level.empty();
  if (!any) return;
  syncCells();
  // Coarsest first, so their children split in the same pass.
  std::vector<u8> keep;
  for (u8 level = kMaxLevel; level > 0; --level) {
    const size_t count = bricks_.size();
    for (u32 id = 0; id < count; ++id)
      if (bricks_[id].level == level && (keep.size() <= id || keep[id])) {
        split(id);
        keep.resize(bricks_.size(), 1);
        keep[id] = 0;
      }
  }
  keep.resize(bricks_.size(), 1);
  compact(keep);
  coldPressure_ = true;
}

void VolumeFlow::advance(u32 ticks) {
  ZoneScopedN("VolumeFlow advance");
  if (!ticks) {
    allocate();
    stats_.bricks = bricks_.size();
    return;
  }
  stats_.substeps = stats_.iterations = 0;
  stats_.limited = 0;
  stats_.residual = 0;
  if (gpu_) {
    // Regridding runs on the CPU between advances, every kGpuRegridTicks
    // ticks, from the GPU's per-brick summaries (Brick::gpuSettled).
    for (u32 done = 0; done < ticks;) {
      if (set_.maxLevel > 0 && regridTicks_ >= kGpuRegridTicks) {
        regridTicks_ = 0;
        regrid();
      }
      const u32 run = set_.maxLevel > 0 ? std::min(ticks - done, kGpuRegridTicks - regridTicks_) : ticks - done;
      gpu_->advance(*this, run);
      regridTicks_ += run;
      done += run;
    }
    countLevels();
    return;
  }
  const double h = set_.spacing;
  // Gravity can add √(g·h) within one substep; leave room for it.
  double g = 0;
  for (const auto& b : bricks_) {
    const double half = 0.5 * (1 << b.level);
    const d3 p{(b.key[0] + half) * side * h, (b.key[1] + half) * side * h, (b.key[2] + half) * side * h};
    const d3 a = gravity_(p);
    g = std::max(g, std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]));
  }
  for (u32 t = 0; t < ticks; ++t) {
    regrid();
    double left = set_.tick;
    while (left > 1e-12) {
      double dt = set_.cfl * h / (fastest() + std::sqrt(g * h) + 1e-9);
      if (dt >= left - 1e-9) dt = left;
      left -= substep(dt);
    }
  }
  countLevels();
}

void VolumeFlow::countLevels() {
  stats_.bricks = bricks_.size();
  stats_.coarse = 0;
  for (u8 l = 1; l <= kMaxLevel; ++l) {
    stats_.levels[l] = coarse_[l - 1].size();
    stats_.coarse += stats_.levels[l];
  }
  stats_.levels[0] = stats_.bricks - stats_.coarse;
}

void VolumeFlow::setLevels(u8 maxLevel, size_t brickBudget) {
  set_.maxLevel = std::min(maxLevel, kMaxLevel);
  set_.brickBudget = brickBudget;
  // Off: back to the uniform grid, which regrid() no longer runs to do.
  if (set_.maxLevel == 0) refineAll();
  countLevels();
}

double VolumeFlow::stored() const {
  if (summarized_) return gpuStored_;
  double s = 0;
  for (const auto& b : bricks_)
    for (u32 c = 0; c < cells; ++c)
      if (!b.boundary[c]) s += b.water[c];
  return s;
}

double VolumeFlow::volume(const d3& lo, const d3& hi, const Region& where) const {
  syncCells();
  double s = 0;
  for (u32 id = 0; id < bricks_.size(); ++id)
    for (u32 c = 0; c < cells; ++c) {
      const double w = bricks_[id].water[c];
      if (w == 0 || bricks_[id].boundary[c]) continue;
      const d3 p = centre({id, c});
      bool in = true;
      for (int a = 0; a < 3; ++a) in = in && p[a] >= lo[a] && p[a] <= hi[a];
      if (in && (!where || where(p))) s += w;
    }
  return s;
}

} // namespace cms
