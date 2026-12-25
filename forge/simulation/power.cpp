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

// MARK: AcGrid

int AcGrid::addNode() {
  topologyDirty_ = true;
  volts_.push_back(0.0);
  return count_++;
}

int AcGrid::addLine(int a, int b, double ohms) {
  lines_.push_back({a, b, ohms, 0.0, 0.0, 20.0});
  lineState_.push_back({});
  topologyDirty_ = true;
  return int(lines_.size()) - 1;
}

int AcGrid::addCable(int a, int b, double metres, const CableGrade& grade) {
  const double ohms = std::max(metres, 1e-3) * grade.ohmsPerMetre();
  lines_.push_back({a, b, ohms, grade.maxAmps, grade.maxVolts, grade.thermalTau});
  lineState_.push_back({});
  topologyDirty_ = true;
  return int(lines_.size()) - 1;
}

void AcGrid::replaceCable(int id) {
  CableState& st = lineState_.at(size_t(id));
  st = {};
  topologyDirty_ = true;
}

void AcGrid::addTransformer(int a, int b, double ratio, double ohms) {
  windings_.push_back({a, b, ratio, ohms});
  topologyDirty_ = true;
}

void AcGrid::addResistiveLoad(int node, double ohms) { loads_.push_back({node, ohms}); }

int AcGrid::addGenerator(const GeneratorSpec& spec) {
  genSpec_.push_back(spec);
  genState_.push_back({});
  topologyDirty_ = true;
  return int(genSpec_.size()) - 1;
}

int AcGrid::addMotor(const MotorSpec& spec) {
  motorSpec_.push_back(spec);
  motorState_.push_back({});
  return int(motorSpec_.size()) - 1;
}

void AcGrid::setGeneratorAvailable(int id, double availableWatts) {
  genSpec_.at(size_t(id)).availableWatts = std::max(0.0, availableWatts);
}

void AcGrid::setGeneratorEnabled(int id, bool enabled) { genState_.at(size_t(id)).enabled = enabled; }

void AcGrid::resetGenerator(int id) {
  GeneratorState& st = genState_.at(size_t(id));
  st.tripped = false;
  if (!topologyDirty_) {
    const int isl = islandOf(genSpec_.at(size_t(id)).node);
    if (isl >= 0 && islands_[size_t(isl)].tripped) {
      islands_[size_t(isl)].tripped = false;
      islands_[size_t(isl)].faultSeconds = 0.0;
      islands_[size_t(isl)].frequency = kNominalHz;
    }
  }
}

void AcGrid::setMotorOn(int id, bool on) { motorState_.at(size_t(id)).on = on; }

void AcGrid::resumeMotor(int id, bool on, double speed) {
  MotorState& st = motorState_.at(size_t(id));
  st.on = on, st.speed = speed;
  // One behind a drive turns as fast as that has ramped it.
  if (motorSpec_[size_t(id)].vfd) st.vfdRamp = speed;
}

void AcGrid::resumeIsland(int node, double frequency, double faultSeconds) {
  if (topologyDirty_) rebuildIslands();
  IslandState& is = islands_.at(size_t(nodeIsland_.at(size_t(node))));
  is.frequency = frequency, is.faultSeconds = faultSeconds;
}

void AcGrid::rebuildIslands() {
  const size_t n = size_t(count_);
  std::vector<int> parent(n);
  for (size_t i = 0; i < n; ++i) parent[i] = int(i);
  const auto find = [&](int x) {
    while (parent[size_t(x)] != x) x = parent[size_t(x)] = parent[size_t(parent[size_t(x)])];
    return x;
  };
  const auto unite = [&](int a, int b) {
    a = find(a), b = find(b);
    if (a != b) parent[size_t(a)] = b;
  };
  for (size_t i = 0; i < lines_.size(); ++i)
    if (!lineState_[i].blown) unite(lines_[i].a, lines_[i].b);
  for (const Winding& w : windings_) unite(w.a, w.b);

  const std::vector<int> oldNodeIsland = std::move(nodeIsland_);
  const std::vector<IslandState> oldIslands = std::move(islands_);

  nodeIsland_.assign(n, -1);
  islands_.clear();
  std::map<int, int> rootToIsland;
  for (size_t i = 0; i < n; ++i) {
    const int r = find(int(i));
    auto [it, inserted] = rootToIsland.emplace(r, int(islands_.size()));
    if (inserted) {
      IslandState state{};
      if (i < oldNodeIsland.size() && oldNodeIsland[i] >= 0 && size_t(oldNodeIsland[i]) < oldIslands.size())
        state = oldIslands[size_t(oldNodeIsland[i])];
      islands_.push_back(state);
    }
    nodeIsland_[i] = it->second;
  }
  topologyDirty_ = false;
}

void AcGrid::step(double dt) {
  if (dt <= 0.0) return;
  if (topologyDirty_) rebuildIslands();

  const size_t numIslands = islands_.size();
  std::vector<bool> islandHasOnline(numIslands, false);
  for (size_t k = 0; k < genSpec_.size(); ++k) {
    const GeneratorSpec& sp = genSpec_[k];
    const GeneratorState& st = genState_[k];
    const int isl = nodeIsland_[size_t(sp.node)];
    if (st.enabled && !st.tripped && sp.availableWatts > 1.0 && !islands_[size_t(isl)].tripped) {
      islandHasOnline[size_t(isl)] = true;
    }
  }
  for (size_t isl = 0; isl < numIslands; ++isl) {
    if (islandHasOnline[isl] && islands_[isl].frequency <= 0.0) {
      islands_[isl].frequency = kNominalHz;
    } else if (!islandHasOnline[isl]) {
      islands_[isl].frequency = 0.0;
      islands_[isl].faultSeconds = 0.0;
    }
  }

  // 1. Build the instantaneous nodal network for PowerGrid::solve().
  PowerGrid grid;
  for (int i = 0; i < count_; ++i) grid.addNode();
  for (size_t i = 0; i < lines_.size(); ++i)
    if (!lineState_[i].blown) grid.addLine(lines_[i].a, lines_[i].b, lines_[i].ohms);
  for (const Winding& w : windings_) grid.addTransformer(w.a, w.b, w.ratio, w.ohms);
  for (const ResistiveLoad& l : loads_) grid.addLoad(l.node, l.ohms);

  // Induction motors present an equivalent load resistance that drops sharply
  // at high slip (DOL locked-rotor inrush) or ramps smoothly behind a VFD.
  std::vector<double> motorOhms(motorSpec_.size(), 0.0);
  for (size_t k = 0; k < motorSpec_.size(); ++k) {
    const MotorSpec& sp = motorSpec_[k];
    const MotorState& st = motorState_[k];
    if (!st.on || sp.ratedWatts <= 0.0 || sp.volts <= 0.0) continue;
    double targetWatts = 0.0;
    if (sp.vfd) {
      const double eff = std::max(0.1, sp.vfd->efficiency);
      const double frac = std::min(sp.vfd->currentLimit, 0.15 + 0.85 * st.vfdRamp);
      targetWatts = (sp.ratedWatts / eff) * frac;
    } else {
      const double slip = std::clamp(1.0 - st.speed, 0.0, 1.0);
      // Real induction motors hold near locked-rotor current through most of
      // acceleration before falling sharply near synchronous speed.
      const double mult = 1.0 + std::max(0.0, sp.inrushFactor - 1.0) * std::pow(slip, 0.7);
      targetWatts = sp.ratedWatts * mult;
    }
    if (targetWatts > 1e-6) {
      motorOhms[k] = (sp.volts * sp.volts) / targetWatts;
      grid.addLoad(sp.node, motorOhms[k]);
    }
  }

  // Synchronous generators back short-term electrical overloads from rotor
  // kinetic energy; the swing equation below decelerates the island accordingly.
  std::vector<int> sourceIdx(genSpec_.size(), -1);
  for (size_t k = 0; k < genSpec_.size(); ++k) {
    const GeneratorSpec& sp = genSpec_[k];
    const GeneratorState& st = genState_[k];
    const int isl = nodeIsland_[size_t(sp.node)];
    const bool online = st.enabled && !st.tripped && sp.availableWatts > 1.0 && !islands_[size_t(isl)].tripped;
    const double transientMax = online ? sp.maxWatts * kTransientOverload : 0.0;
    sourceIdx[k] = grid.addSource(sp.node, sp.volts, sp.ohms, transientMax);
  }

  const PowerGrid::Solution solved = grid.solve();
  volts_ = solved.volts;

  // 1b. Update cable current, I^2 R heating, and insulation breakdown.
  for (size_t i = 0; i < lines_.size(); ++i) {
    const Line& l = lines_[i];
    CableState& st = lineState_[i];
    if (st.blown) {
      st.amps = 0.0;
      st.lossWatts = 0.0;
      st.heat = std::max(0.0, st.heat - st.heat * std::min(1.0, dt / std::max(0.5, l.thermalTau)));
      continue;
    }
    const double vA = volts_[size_t(l.a)];
    const double vB = volts_[size_t(l.b)];
    const double peakV = std::max(std::abs(vA), std::abs(vB));
    st.amps = std::abs(vA - vB) / std::max(l.ohms, 1e-6);
    st.lossWatts = st.amps * st.amps * l.ohms;

    if (l.maxVolts > 0.0 && peakV > l.maxVolts) {
      st.arcFault = true;
      st.blown = true;
      topologyDirty_ = true;
      continue;
    }
    if (l.maxAmps > 0.0) {
      const double ratio = st.amps / l.maxAmps;
      const double targetHeat = ratio * ratio;
      const double alpha = std::min(1.0, dt / std::max(0.5, l.thermalTau));
      st.heat += (targetHeat - st.heat) * alpha;
      if (st.heat >= kCableMeltHeat) {
        st.blown = true;
        topologyDirty_ = true;
      }
    }
  }

  // 2. Update motors from solved bus voltages.
  for (size_t k = 0; k < motorSpec_.size(); ++k) {
    const MotorSpec& sp = motorSpec_[k];
    MotorState& st = motorState_[k];
    st.volts = volts_[size_t(sp.node)];
    const double vRatio = sp.volts > 0.0 ? std::clamp(st.volts / sp.volts, 0.0, 1.5) : 0.0;
    if (st.on && motorOhms[k] > 0.0) {
      st.watts = (st.volts * st.volts) / motorOhms[k];
      if (sp.vfd) {
        if (vRatio > 0.5) {
          const double ramp = std::max(0.1, sp.vfd->rampSeconds);
          st.vfdRamp = std::min(1.0, st.vfdRamp + dt / ramp);
          st.speed = st.vfdRamp;
        } else {
          st.vfdRamp = 0.0;
          st.speed = std::max(0.0, st.speed - dt / std::max(0.1, sp.spinUpSeconds * 1.5));
        }
      } else {
        // Electromagnetic accelerating torque scales with V^2.
        const double accel = (vRatio * vRatio) * (dt / std::max(0.1, sp.spinUpSeconds));
        st.speed = std::clamp(st.speed + accel, 0.0, 1.0);
      }
    } else {
      st.watts = 0.0;
      st.vfdRamp = 0.0;
      st.speed = std::max(0.0, st.speed - dt / std::max(0.1, sp.spinUpSeconds * 1.5));
    }
  }

  // 3. Advance governors, integrate the swing equation per island, and check
  //    under/over-frequency protection relays.
  std::vector<double> islandMech(numIslands, 0.0);
  std::vector<double> islandElec(numIslands, 0.0);
  std::vector<double> islandKinetic(numIslands, 0.0);

  for (size_t k = 0; k < genSpec_.size(); ++k) {
    const GeneratorSpec& sp = genSpec_[k];
    GeneratorState& st = genState_[k];
    const int isl = nodeIsland_[size_t(sp.node)];
    st.volts = volts_[size_t(sp.node)];
    const bool online = st.enabled && !st.tripped && sp.availableWatts > 1.0 && !islands_[size_t(isl)].tripped;
    if (!online) {
      st.elecWatts = 0.0;
      st.mechWatts = 0.0;
      st.gate = std::max(0.0, st.gate - sp.governorRate * dt);
      continue;
    }

    st.elecWatts = solved.given[size_t(sourceIdx[k])];
    const double freq = islands_[size_t(isl)].frequency;
    // Proportional speed-droop governor around current load share, rate-limited
    // by the physical wicket gate / throttle actuator.
    const double loadShare = std::clamp(st.elecWatts / sp.availableWatts, 0.0, 1.0);
    const double droopGain = 1.0 / std::max(0.01, sp.droop);
    const double freqTerm = droopGain * ((kNominalHz - freq) / kNominalHz);
    const double targetGate = std::clamp(loadShare + freqTerm, 0.0, 1.0);
    const double maxStep = std::max(0.01, sp.governorRate) * dt;
    st.gate += std::clamp(targetGate - st.gate, -maxStep, maxStep);
    st.mechWatts = st.gate * sp.availableWatts;

    islandMech[size_t(isl)] += st.mechWatts;
    islandElec[size_t(isl)] += st.elecWatts;
    islandKinetic[size_t(isl)] += std::max(0.1, sp.inertiaSeconds) * std::max(1.0, sp.maxWatts);
  }

  for (size_t isl = 0; isl < numIslands; ++isl) {
    IslandState& is = islands_[isl];
    if (!islandHasOnline[isl] || islandKinetic[isl] <= 0.0) continue;
    // Swing equation: df/dt = f_nom * (P_mech - P_elec) / (2 * sum(H * S)).
    const double df = kNominalHz * ((islandMech[isl] - islandElec[isl]) / (2.0 * islandKinetic[isl])) * dt;
    is.frequency = std::clamp(is.frequency + df, 0.0, 100.0);

    if (is.frequency < kUnderHz || is.frequency > kOverHz) {
      is.faultSeconds += dt;
      if (is.faultSeconds >= kTripSeconds) {
        is.tripped = true;
        is.frequency = 0.0;
        for (size_t k = 0; k < genSpec_.size(); ++k) {
          if (nodeIsland_[size_t(genSpec_[k].node)] == int(isl) && genState_[k].enabled) {
            genState_[k].tripped = true;
          }
        }
      }
    } else {
      is.faultSeconds = std::max(0.0, is.faultSeconds - dt);
    }
  }
}

double AcGrid::nodeVolts(int node) const {
  return (node >= 0 && size_t(node) < volts_.size()) ? volts_[size_t(node)] : 0.0;
}

int AcGrid::islandOf(int node) const {
  if (node < 0 || size_t(node) >= nodeIsland_.size()) return -1;
  return nodeIsland_[size_t(node)];
}

double AcGrid::nodeFrequency(int node) const {
  const int isl = islandOf(node);
  return isl >= 0 ? islands_[size_t(isl)].frequency : 0.0;
}

double AcGrid::nodeFaultSeconds(int node) const {
  const int isl = islandOf(node);
  return isl >= 0 ? islands_[size_t(isl)].faultSeconds : 0.0;
}

bool AcGrid::nodeTripped(int node) const {
  const int isl = islandOf(node);
  return isl >= 0 ? islands_[size_t(isl)].tripped : false;
}

}  // namespace forge
