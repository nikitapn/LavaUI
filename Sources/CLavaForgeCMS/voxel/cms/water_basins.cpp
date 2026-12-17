#include "voxel/cms/water_lattice.hpp"

#include <algorithm>
#include <cmath>
#include <queue>

#include "voxel/cms/parallel.hpp"

namespace cms {

double WaterState::stored() const {
  double total = 0;
  for (const auto& basin : basins) total += basin.volume;
  return total;
}

double WaterBasin::capacity(double elevation) const {
  const double level = std::min(elevation, double(spill));
  double v = 0;
  for (const auto& c : columns) {
    if (c.bed >= level) break;
    v += (level - c.bed) * c.area;
  }
  return v;
}

double WaterBasin::elevation(double cubicMetres) const {
  // Between two consecutive bed heights the wetted area is constant.
  if (columns.empty()) return spill;
  double level = columns.front().bed, area = 0;
  for (const auto& c : columns) {
    const double layer = (c.bed - level) * area;
    if (layer > cubicMetres) return level + std::max(0.0, cubicMetres) / area;
    cubicMetres -= layer;
    area += c.area;
    level = c.bed;
  }
  return std::min(double(spill), level + std::max(0.0, cubicMetres) / area);
}

namespace {
using water::Lattice;
using water::forTwins;
using water::forNeighbours;
constexpr u32 outside = WaterBasin::outside;

// Solid angle of a rectangle on a unit cube face, integrated between the
// midpoints to adjacent vertices. Edge and corner vertices own pieces on
// two or three faces. A partially wet cell contributes only its wet pieces.
double footprint(const Lattice& lat, u32 slot, double radius) {
  const auto integral = [](double u, double v) {
    return std::atan2(u * v, std::sqrt(1 + u * u + v * v));
  };
  double omega = 0;
  forTwins(lat, slot, [&](size_t t) {
    const auto [face, i, j] = water::locate(lat, t);
    const double step = 1.0 / lat.n;
    const double u = 2 * i * step - 1, v = 2 * j * step - 1;
    const double l = std::max(-1.0, u - step), r = std::min(1.0, u + step);
    const double b = std::max(-1.0, v - step), a = std::min(1.0, v + step);
    omega += integral(r, a) - integral(l, a) - integral(r, b) + integral(l, b);
  });
  return omega * radius * radius;
}

// Each discovery points back towards an earlier one. Skip dry stretches
// of the path so the outlet of a depression knows which pool receives it.
struct Entry {
  u32 slot, outlet, receiver;
};

struct Drainage {
  Lattice lat;
  float sea;
  bool hasOcean = false;
  std::vector<float> bed, level;
  std::vector<u32> route, owner;
  std::vector<Entry> entries;
  HashMap<u32, u32> columnIndex; // route destination to column within its basin

  Drainage(const WaterGround& ground, float seaLevel)
      : lat{ground.cells(), ground.cells() + 1}, sea(seaLevel), bed(lat.slots()),
        level(lat.slots(), WaterMap::kDry), route(lat.slots(), outside), owner(lat.slots(), outside) {
    // Priority-Flood without an epsilon. Only original sea vertices that
    // remain submerged seed seawater. New pits need an open path to it.
    using Item = std::pair<float, u32>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
    const auto close = [&](u32 s, float h, u32 parent) {
      const bool lake = parent != outside && (!hasOcean || h > sea) && h > bed[s];
      const u32 receiver = parent == outside ? outside : route[parent];
      if (lake && level[parent] == bed[parent])
        entries.push_back({s, parent, receiver});
      forTwins(lat, s, [&](size_t t) {
        level[t] = h;
        route[t] = lake ? s : receiver;
        open.emplace(h, u32(t));
      });
    };
    for (u32 s = 0; s < bed.size(); ++s) {
      bed[s] = ground.edited() ? ground.height(s) : ground.base(s);
      if (level[s] == WaterMap::kDry && ground.base(s) <= sea && bed[s] <= sea)
        close(s, sea, outside);
    }
    hasOcean = !open.empty();
    if (!hasOcean) {
      // Match the baker's outlet on planets without a sea.
      const u32 low = u32(std::min_element(bed.begin(), bed.end()) - bed.begin());
      close(low, bed[low], outside);
    }
    while (!open.empty()) {
      const auto [h, s] = open.top();
      open.pop();
      forNeighbours(lat, s, [&](size_t w) {
        if (level[w] == WaterMap::kDry) close(u32(w), std::max(h, bed[w]), s);
      });
    }
  }

  void partition(WaterState& state) {
    // The first entry to a connected depression is its lowest escape.
    // Equal-height alternatives may lead back into it across a flat.
    std::vector<u32> queue;
    for (const auto& e : entries) {
      if (owner[e.slot] != outside) continue;
      const u32 id = u32(state.basins.size());
      auto& basin = state.basins.emplace_back();
      basin.spill = level[e.slot];
      basin.outlet = e.outlet;
      if (e.receiver != outside) basin.downstream = owner[e.receiver];
      const auto add = [&](u32 s) {
        forTwins(lat, s, [&](size_t t) { owner[t] = id; });
        queue.push_back(s);
      };
      add(e.slot);
      while (!queue.empty()) {
        const u32 s = queue.back();
        queue.pop_back();
        basin.columns.push_back({route[s], bed[s], footprint(lat, s, state.radius)});
        forTwins(lat, s, [&](size_t t) {
          forNeighbours(lat, t, [&](size_t w) {
            if (owner[w] == outside && bed[w] < basin.spill && level[w] == basin.spill)
              add(u32(w));
          });
        });
      }
      std::sort(basin.columns.begin(), basin.columns.end(), [](const auto& a, const auto& b) {
        return a.bed == b.bed ? a.slot < b.slot : a.bed < b.bed;
      });
      for (u32 i = 0; i < basin.columns.size(); ++i)
        columnIndex.emplace(basin.columns[i].slot, i);
    }
  }

  // Follow a dry column's drainage path when an edit removed its pool.
  void pour(WaterState& state, u32 s, double volume) const {
    if (volume <= 0) return;
    const u32 dest = route[s];
    if (dest != outside) {
      auto& basin = state.basins[owner[dest]];
      basin.volume += volume;
      basin.columns[columnIndex.at(dest)].volume += volume;
    } else if (hasOcean) {
      state.oceanOut += volume;
    } else {
      state.runoff += volume;
    }
  }

  void remap(WaterState& state, const WaterState& previous) const {
    state.initial = previous.initial;
    state.oceanIn = previous.oceanIn;
    state.oceanOut = previous.oceanOut;
    state.runoff = previous.runoff;
    // Water displaced by a new wall goes to surviving columns of the
    // same pool, in proportion to their old volumes. A parcel exposed by
    // drainage instead follows its own outlet. Neither can cross a ridge.
    struct Share { double displaced = 0, retained = 0; };
    std::vector<Share> shares;
    for (const auto& old : previous.basins) {
      shares.assign(old.columns.size(), {});
      double measured = 0;
      for (const auto& c : old.columns) {
        measured += c.volume;
        if (owner[c.slot] != outside) shares[c.pool].retained += c.volume;
        else if (bed[c.slot] > c.bed) shares[c.pool].displaced += c.volume;
      }
      // Correct roundoff from reconstructing depths after the last solve.
      const double scale = measured > 0 ? old.volume / measured : 1;
      for (const auto& c : old.columns) {
        if (!c.volume) continue;
        const auto& share = shares[c.pool];
        double amount = c.volume * scale;
        if (share.retained > 0 && share.displaced > 0) {
          if (owner[c.slot] != outside) amount *= 1 + share.displaced / share.retained;
          else if (bed[c.slot] > c.bed) continue;
        }
        pour(state, c.slot, amount);
      }
    }
  }

  // A depression connected at its rim can have several independent
  // pools at lower levels. Sweep the beds from low to high. Each column
  // joins the lower components touching it at that height (a saddle).
  // Build the merge tree iteratively: long flat shores can be deep.
  void fillPartial(WaterBasin& basin) const {
    struct Pool {
      u32 root, parent = outside;
      double area = 0;
      double balance = 0; // surplus (+) or deficit (-) to reach this bed
      double surplus = 0, deficit = 0; // at the join, before sharing
      double top = WaterMap::kDry;
    };
    auto& cols = basin.columns;
    std::vector<Pool> pools;
    pools.reserve(cols.size());
    const auto root = [&](u32 k) {
      while (pools[k].root != k) {
        pools[k].root = pools[pools[k].root].root;
        k = pools[k].root;
      }
      return k;
    };
    const auto atJoin = [&](u32 child, u32 parent) {
      return pools[child].balance - pools[child].area *
          (double(cols[parent].bed) - cols[child].bed);
    };
    for (u32 i = 0; i < cols.size(); ++i) {
      const auto& c = cols[i];
      auto& pool = pools.emplace_back(Pool{i});
      pool.area = c.area;
      pool.surplus = c.volume;
      forTwins(lat, c.slot, [&](size_t t) {
        forNeighbours(lat, t, [&](size_t w) {
          if (owner[w] != owner[t]) return;
          const u32 neighbour = columnIndex.at(route[w]);
          if (neighbour >= i) return;
          const u32 child = root(neighbour);
          if (child == i) return;
          pools[child].parent = pools[child].root = i;
          pool.area += pools[child].area;
          const double available = atJoin(child, i);
          pool.surplus += std::max(0.0, available);
          pool.deficit += std::max(0.0, -available);
        });
      });
      pool.balance = pool.surplus - pool.deficit;
    }
    // Pass a common surface down through submerged saddles. At an exposed
    // saddle share only water that actually reached it among lower pools.
    for (size_t i = cols.size(); i-- > 0;) {
      auto& pool = pools[i];
      auto& c = cols[i];
      c.pool = u32(i);
      if (pool.parent != outside) {
        const auto& parent = pools[pool.parent];
        if (parent.top != WaterMap::kDry) {
          pool.top = parent.top;
          if (parent.top > cols[pool.parent].bed) c.pool = cols[pool.parent].pool;
        } else {
          const double available = atJoin(u32(i), pool.parent);
          const double transfer = available > 0 ? -available :
              -available * (parent.surplus / parent.deficit);
          pool.surplus += transfer;
          pool.balance += transfer;
        }
      }
      if (pool.top == WaterMap::kDry && pool.balance >= 0)
        pool.top = c.bed + pool.balance / pool.area;
      c.volume = std::max(0.0, pool.top - c.bed) * c.area;
    }
  }

  WaterMap draw() const {
    WaterMap map;
    map.cells = lat.n;
    map.seaLevel = sea;
    map.level.resize(size_t(6) * lat.n * lat.n);
    parallelFor(6 * size_t(lat.n), [&](size_t row) {
      const u32 face = u32(row / lat.n), j = u32(row % lat.n);
      for (u32 i = 0; i < lat.n; ++i) {
        float top = WaterMap::kDry;
        for (u32 c = 0; c < 4; ++c) {
          const size_t s = lat.slot(face, i + (c & 1), j + (c >> 1));
          if (level[s] > bed[s] || (hasOcean && level[s] == sea && bed[s] <= sea))
            top = std::max(top, level[s]);
        }
        map.level[row * lat.n + i] = top;
      }
    });
    return map;
  }
};

} // namespace

WaterSnapshot settleWater(const WaterGround& ground, double seaLevel, const WaterState* previous) {
  WaterSnapshot result;
  auto& state = result.state;
  state.cells = ground.cells();
  state.radius = ground.radius();
  state.seaLevel = float(seaLevel);
  if (previous && (previous->cells != state.cells || previous->seaLevel != state.seaLevel ||
                   previous->radius != state.radius)) previous = nullptr;

  WaterState seed;
  if (!previous && ground.edited()) {
    // A scene can open with saved edits but no water snapshot.
    auto base = ground;
    base.clearDeltas();
    seed = settleWater(base, seaLevel).state;
    previous = &seed;
  }
  Drainage graph(ground, state.seaLevel);
  graph.partition(state);
  if (previous) {
    graph.remap(state, *previous);
    // Track only the ocean columns that differ from their original
    // depth. If a dam cuts off an inlet, its contents become finite.
    for (u32 s = 0; s < graph.bed.size(); ++s) {
      const float base = std::max(0.0f, graph.sea - ground.base(s));
      const float now = graph.hasOcean && graph.level[s] == graph.sea
          ? std::max(0.0f, graph.sea - graph.bed[s]) : 0;
      if (now != base) state.oceanDepth[s] = now;
    }
    for (const auto& [s, depth] : previous->oceanDepth) {
      if (depth <= 0 || graph.owner[s] == outside) continue;
      size_t first = s;
      forTwins(graph.lat, s, [&](size_t t) { first = std::min(first, t); });
      if (first != s) continue;
      const double v = depth * footprint(graph.lat, s, state.radius);
      state.oceanIn += v;
      graph.pour(state, s, v);
    }
  }

  // Discovery order is downstream first. A spill can fill a lower lake
  // and spill again during this same equilibrium solve.
  for (size_t i = state.basins.size(); i-- > 0;) {
    auto& basin = state.basins[i];
    const double capacity = basin.capacity(basin.spill);
    if (!previous) basin.volume = capacity;
    if (basin.volume > capacity) {
      basin.overflow = basin.volume - capacity;
      basin.volume = capacity;
      graph.pour(state, basin.outlet, basin.overflow);
    }
    const bool full = basin.volume == capacity;
    if (!full && basin.volume > 0) graph.fillPartial(basin);
    for (auto& c : basin.columns) {
      if (full) c.volume = (double(basin.spill) - c.bed) * c.area;
      const double top = c.bed + c.volume / c.area;
      forTwins(graph.lat, c.slot, [&](size_t s) {
        graph.level[s] = c.volume > 0 ? float(top) : WaterMap::kDry;
      });
    }
  }
  if (!previous) state.initial = state.stored();
  result.map = graph.draw();
  return result;
}

WaterMap flood(const WaterGround& ground, double seaLevel) {
  return settleWater(ground, seaLevel).map;
}

} // namespace cms
