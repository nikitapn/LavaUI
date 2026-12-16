#include "voxel/cms/erosion_tile.hpp"
#include "parallel.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

// Keep every pass in step with shaders/erosion_tile.comp: same operations in
// the same order, so the GPU agrees with this reference to float rounding.

namespace cms::erosion {

void TileBatch::resize(u32 s, u32 t) {
  side = s;
  tiles = t;
  const size_t n = cells();
  terrain.assign(n, 0.0f);
  water.assign(n, 0.0f);
  sediment.assign(n, 0.0f);
  metric.assign(n * 4, 0.0f);
  inflow.assign(n, 0.0f);
  discharge.assign(n * 2, 0.0f);
}

namespace {

enum { L, R, B, T };

struct Passes {
  TileBatch& tb;
  TileFlow& fl;
  const TileParams& p;
  i32 side;

  size_t at(u32 t, i32 x, i32 y) const { return (size_t(t) * u32(side) + u32(y)) * u32(side) + u32(x); }
  float mx(size_t c) const { return tb.metric[c * 4]; }
  float my(size_t c) const { return tb.metric[c * 4 + 1]; }
  float area(size_t c) const { return tb.metric[c * 4 + 2]; }
  float& f(size_t c, int k) { return fl.flux[c * 4 + size_t(k)]; }
  float& v(size_t c, int k) { return fl.velocity[c * 4 + size_t(k)]; }
  // Squared discharge per metre of width.
  float stream(size_t c) { return (v(c, 0) * v(c, 0) + v(c, 1) * v(c, 1)) * (tb.water[c] * tb.water[c]); }

  void flux(u32 t, i32 x, i32 y) {
    const size_t c = at(t, x, y);
    const float d = tb.water[c];
    const float h = tb.terrain[c] + d;
    const i32 nx[4] = {x - 1, x + 1, x, x};
    const i32 ny[4] = {y, y, y - 1, y + 1};
    float sum = 0.0f;
    for (int k = 0; k < 4; ++k) {
      const bool inside = nx[k] >= 0 && nx[k] < side && ny[k] >= 0 && ny[k] < side;
      const size_t n = inside ? at(t, nx[k], ny[k]) : c;
      // A missing neighbour drains to a surface level with this ground.
      const float dh = inside ? h - (tb.terrain[n] + tb.water[n]) : d;
      const float length = k == L ? mx(n) : k == R ? mx(c) : k == B ? my(n) : my(c);
      const float width = k < B ? my(c) : mx(c);
      const float next = std::max(0.0f, f(c, k) + p.dt * p.gravity * dh * (width * width / length));
      f(c, k) = next;
      sum += next;
    }
    if (sum > 0.0f) {
      const float scale = std::min(1.0f, d * area(c) / (sum * p.dt));
      for (int k = 0; k < 4; ++k) f(c, k) *= scale;
    }
  }

  void water(u32 t, i32 x, i32 y) {
    const size_t c = at(t, x, y);
    const float fromL = x > 0 ? f(at(t, x - 1, y), R) : 0.0f;
    const float fromR = x < side - 1 ? f(at(t, x + 1, y), L) : 0.0f;
    const float fromB = y > 0 ? f(at(t, x, y - 1), T) : 0.0f;
    const float fromT = y < side - 1 ? f(at(t, x, y + 1), B) : 0.0f;
    const float in = fromL + fromR + fromB + fromT;
    const float out = f(c, L) + f(c, R) + f(c, B) + f(c, T);
    const float d = tb.water[c];
    const float d1 = std::max(0.0f, d + p.dt * (in - out) / area(c));
    const float mean = 0.5f * (d + d1);
    const float wx = 0.5f * ((fromL - f(c, L)) + (f(c, R) - fromR));
    const float wy = 0.5f * ((fromB - f(c, B)) + (f(c, T) - fromT));
    float vx = 0.0f, vy = 0.0f;
    if (mean > p.minDepth) {
      vx = wx / (my(c) * mean);
      vy = wy / (mx(c) * mean);
      const float speed = std::sqrt(vx * vx + vy * vy);
      if (speed > p.maxSpeed) {
        vx *= p.maxSpeed / speed;
        vy *= p.maxSpeed / speed;
      }
    }
    // Central differences inside, one-sided along the tile edge.
    const auto& b = tb.terrain;
    float gx, gy;
    if (x == 0) gx = (b[at(t, 1, y)] - b[c]) / mx(c);
    else if (x == side - 1) gx = (b[c] - b[at(t, x - 1, y)]) / mx(at(t, x - 1, y));
    else gx = (b[at(t, x + 1, y)] - b[at(t, x - 1, y)]) / (mx(at(t, x - 1, y)) + mx(c));
    if (y == 0) gy = (b[at(t, x, 1)] - b[c]) / my(c);
    else if (y == side - 1) gy = (b[c] - b[at(t, x, y - 1)]) / my(at(t, x, y - 1));
    else gy = (b[at(t, x, y + 1)] - b[at(t, x, y - 1)]) / (my(at(t, x, y - 1)) + my(c));
    const float g2 = gx * gx + gy * gy;
    float lowest = b[c];
    for (i32 dy = -1; dy <= 1; ++dy)
      for (i32 dx = -1; dx <= 1; ++dx) {
        const i32 qx = x + dx, qy = y + dy;
        if (qx >= 0 && qx < side && qy >= 0 && qy < side) lowest = std::min(lowest, b[at(t, qx, qy)]);
      }
    tb.water[c] = d1;
    if (p.average > 0.0f) {
      tb.discharge[c * 2] += p.average * (vx * mean);
      tb.discharge[c * 2 + 1] += p.average * (vy * mean);
    }
    v(c, 0) = vx;
    v(c, 1) = vy;
    v(c, 2) = std::sqrt(g2 / (1.0f + g2));
    v(c, 3) = lowest;
  }

  void erode(u32 t, i32 x, i32 y) {
    const size_t c = at(t, x, y);
    float b = tb.terrain[c] + fl.scratch[c];
    float s = tb.sediment[c];
    const float vx = v(c, 0), vy = v(c, 1);
    const float speed = std::sqrt(vx * vx + vy * vy);
    const float depth = std::min(1.0f, tb.water[c] / p.depthScale);
    const float capacity = p.capacity * std::max(v(c, 2), p.minSine) * speed * depth;
    if (capacity > s) {
      // Never below the lowest neighbour: a pit would slow the water,
      // which deposits a bar below it, and the bed turns to beads.
      const float floor = std::max(0.0f, b - v(c, 3));
      const float e = std::min({p.dissolve * p.dt * (capacity - s), p.maxErode, floor});
      b -= e;
      s += e;
    } else {
      const float e = std::min(p.deposit * p.dt, 1.0f) * (s - capacity);
      b += e;
      s -= e;
    }
    tb.terrain[c] = b;
    tb.sediment[c] = s;
  }

  void transport(u32 t, i32 x, i32 y) {
    const size_t c = at(t, x, y);
    const float last = float(side - 1);
    const float px = std::clamp(float(x) - v(c, 0) * p.dt / mx(c), 0.0f, last);
    const float py = std::clamp(float(y) - v(c, 1) * p.dt / my(c), 0.0f, last);
    const i32 x0 = std::min(i32(px), side - 2), y0 = std::min(i32(py), side - 2);
    const float fx = px - float(x0), fy = py - float(y0);
    const auto& s = tb.sediment;
    const float lo = s[at(t, x0, y0)] * (1.0f - fx) + s[at(t, x0 + 1, y0)] * fx;
    const float hi = s[at(t, x0, y0 + 1)] * (1.0f - fx) + s[at(t, x0 + 1, y0 + 1)] * fx;
    fl.scratch[c] = lo * (1.0f - fy) + hi * fy;
  }

  void settle(u32 t, i32 x, i32 y) {
    const size_t c = at(t, x, y);
    tb.sediment[c] = fl.scratch[c];
    float d = tb.water[c] * (1.0f - p.evaporation * p.dt) + p.dt * (p.rain + tb.inflow[c] / area(c));
    if (tb.terrain[c] < p.seaLevel) d = p.seaLevel - tb.terrain[c];
    tb.water[c] = d;
  }

  void thermal(u32 t, i32 x, i32 y) {
    const size_t c = at(t, x, y);
    const float b = tb.terrain[c];
    float delta = 0.0f;
    for (i32 dy = -1; dy <= 1; ++dy)
      for (i32 dx = -1; dx <= 1; ++dx) {
        const i32 qx = x + dx, qy = y + dy;
        if ((dx == 0 && dy == 0) || qx < 0 || qx >= side || qy < 0 || qy >= side) continue;
        const size_t q = at(t, qx, qy);
        const float diff = tb.terrain[q] - b;
        // Both cells of a pair measure it from the same owner.
        const size_t o = at(t, std::min(x, qx), std::min(y, qy));
        const float length = dx == 0 ? my(o) : dy == 0 ? mx(o) : std::sqrt(mx(o) * mx(o) + my(o) * my(o));
        const float talus = std::max(stream(c), stream(q)) > p.wetFlow * p.wetFlow ? p.wetTalus : p.talus;
        const float excess = std::abs(diff) - talus * length;
        if (excess > 0.0f) delta += (diff > 0.0f ? 0.5f : -0.5f) * p.thermal * p.dt * excess;
      }
    fl.scratch[c] = delta;
  }
};

template <class Fn>
void each(u32 side, u32 tiles, Fn fn) {
  parallelFor(size_t(tiles) * side, [&](size_t row) {
    const u32 t = u32(row / side);
    const i32 y = i32(row % side);
    for (i32 x = 0; x < i32(side); ++x) fn(t, x, y);
  });
}

} // namespace

void simulate(TileBatch& batch, const TileParams& params, u32 steps, TileFlow* flowState) {
  if (batch.side < 2 || batch.terrain.size() != batch.cells() || batch.metric.size() != batch.cells() * 4)
    throw std::runtime_error("erosion: invalid tile batch");
  TileFlow local;
  TileFlow& flow = flowState ? *flowState : local;
  const size_t n = batch.cells();
  if (flow.flux.size() != n * 4) flow.flux.assign(n * 4, 0.0f);
  if (flow.velocity.size() != n * 4) flow.velocity.assign(n * 4, 0.0f);
  if (flow.scratch.size() != n) flow.scratch.assign(n, 0.0f);
  batch.discharge.assign(n * 2, 0.0f);
  TileParams stepParams = params;
  const u32 from = averageStart(steps);
  Passes p{batch, flow, stepParams, i32(batch.side)};
  for (u32 step = 0; step < steps; ++step) {
    stepParams.average = step >= from ? 1.0f / float(steps - from) : 0.0f;
    each(batch.side, batch.tiles, [&](u32 t, i32 x, i32 y) { p.flux(t, x, y); });
    each(batch.side, batch.tiles, [&](u32 t, i32 x, i32 y) { p.water(t, x, y); });
    each(batch.side, batch.tiles, [&](u32 t, i32 x, i32 y) { p.erode(t, x, y); });
    each(batch.side, batch.tiles, [&](u32 t, i32 x, i32 y) { p.transport(t, x, y); });
    each(batch.side, batch.tiles, [&](u32 t, i32 x, i32 y) { p.settle(t, x, y); });
    each(batch.side, batch.tiles, [&](u32 t, i32 x, i32 y) { p.thermal(t, x, y); });
  }
  // The last thermal change belongs to the ground.
  for (size_t c = 0; c < n; ++c) {
    batch.terrain[c] += flow.scratch[c];
    flow.scratch[c] = 0.0f;
  }
}

} // namespace cms::erosion
