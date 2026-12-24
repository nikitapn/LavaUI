#include "power.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

namespace forge {

void PowerGrid::addLine(int a, int b, double ohms) { lines_.push_back({a, b, 1 / std::max(ohms, 1e-6)}); }
void PowerGrid::addTransformer(int a, int b, double ratio, double ohms) {
  windings_.push_back({a, b, ratio, 1 / std::max(ohms, 1e-6)});
}
void PowerGrid::addLoad(int node, double ohms) { loads_.push_back({node, 1 / std::max(ohms, 1e-6)}); }
int PowerGrid::addSource(int node, double volts, double ohms, double maxWatts) {
  sources_.push_back({node, volts, ohms, maxWatts});
  return int(sources_.size()) - 1;
}

/// The conductance matrix eliminated once, fewest neighbours first. Cables
/// make trees with a few loops, which that keeps nearly as empty as they were:
/// work in proportion to the grid, not its cube.
struct PowerGrid::Factors {
  std::vector<int> order;
  std::vector<double> pivot;
  std::vector<std::vector<std::pair<int, double>>> rows;

  Factors(const PowerGrid& grid, const std::vector<char>& on) {
    const size_t n = size_t(grid.count_);
    // To ground, a trace of leakage, so that a loose cable is at 0 V and not
    // at no voltage at all.
    std::vector<double> own(n, 1e-9);
    // In order, so that the same grid is rounded the same way every time.
    std::vector<std::map<int, double>> near(n);
    const auto join = [&](int a, int b, double g) { near[a][b] += g, near[b][a] += g; };
    for (const Line& l : grid.lines_) {
      if (l.a == l.b) continue;
      own[l.a] += l.siemens, own[l.b] += l.siemens;
      join(l.a, l.b, l.siemens);
    }
    // Current siemens (Va - Vb / ratio) into `a`, a ratio'th of it out of `b`:
    // still symmetric, so it eliminates like a line.
    for (const Winding& w : grid.windings_) {
      own[w.a] += w.siemens, own[w.b] += w.siemens / (w.ratio * w.ratio);
      join(w.a, w.b, w.siemens / w.ratio);
    }
    for (const Load& l : grid.loads_) own[l.node] += l.siemens;
    for (size_t k = 0; k < grid.sources_.size(); ++k)
      if (on[k]) own[grid.sources_[k].node] += 1 / grid.sources_[k].ohms;

    // Nodes by how many neighbours they have, looked at again when taken.
    std::vector<std::vector<int>> buckets(1);
    const auto put = [&](int i) {
      const size_t d = near[i].size();
      if (buckets.size() <= d) buckets.resize(d + 1);
      buckets[d].push_back(i);
    };
    std::vector<char> done(n, 0);
    for (size_t i = 0; i < n; ++i) put(int(i));
    order.reserve(n);
    for (size_t d = 0; d < buckets.size();) {
      if (buckets[d].empty()) {
        ++d;
        continue;
      }
      const int i = buckets[d].back();
      buckets[d].pop_back();
      if (done[i] || near[i].size() != d) continue;
      done[i] = 1;
      std::vector<std::pair<int, double>> row(near[i].begin(), near[i].end());
      for (const auto& [j, g] : row) near[j].erase(i), own[j] -= g * g / own[i];
      for (size_t x = 0; x < row.size(); ++x)
        for (size_t y = x + 1; y < row.size(); ++y) join(row[x].first, row[y].first, row[x].second * row[y].second / own[i]);
      for (const auto& [j, g] : row) put(j), d = std::min(d, near[j].size());
      order.push_back(i);
      pivot.push_back(own[i]);
      rows.push_back(std::move(row));
    }
  }

  std::vector<double> solve(std::vector<double> v) const {
    for (size_t k = 0; k < order.size(); ++k) {
      const double flow = v[order[k]] / pivot[k];
      for (const auto& [j, g] : rows[k]) v[j] += g * flow;
    }
    for (size_t k = order.size(); k-- > 0;) {
      double sum = v[order[k]];
      for (const auto& [j, g] : rows[k]) sum += g * v[j];
      v[order[k]] = sum / pivot[k];
    }
    return v;
  }
};

PowerGrid::Solution PowerGrid::solve() const {
  const size_t n = sources_.size();
  std::vector<double> emf(n), given(n, 0), volts(size_t(count_), 0);
  // A source without power is still a coil across the line, but its breaker is
  // open: it must not be the others' load.
  std::vector<char> on(n);
  for (size_t k = 0; k < n; ++k) on[k] = sources_[k].maxWatts > 0, emf[k] = on[k] ? sources_[k].volts : 0;
  Factors factors(*this, on);
  for (int round = 0; round < 24; ++round) {
    std::vector<double> current(size_t(count_), 0);
    for (size_t k = 0; k < n; ++k)
      if (on[k]) current[sources_[k].node] += emf[k] / sources_[k].ohms;
    volts = factors.solve(std::move(current));
    bool settled = true, tripped = false;
    for (size_t k = 0; k < n; ++k) {
      const Source& s = sources_[k];
      given[k] = 0;
      if (!on[k]) continue;
      const double amps = (emf[k] - volts[s.node]) / s.ohms;
      if (amps < -1e-9) {  // pushed backwards by stronger ones
        on[k] = 0;
        settled = false, tripped = true;
        continue;
      }
      given[k] = volts[s.node] * amps;
      const double made = emf[k] * amps;
      if (made > s.maxWatts * 1.0001) {
        emf[k] *= std::sqrt(s.maxWatts / made);
        settled = false;
      }
    }
    if (settled) break;
    if (tripped) factors = Factors(*this, on);
  }
  return {std::move(volts), std::move(given)};
}

}  // namespace forge
