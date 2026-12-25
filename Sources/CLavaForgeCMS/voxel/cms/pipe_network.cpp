#include "voxel/cms/pipe_network.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace cms {

namespace {

constexpr double kPi = 3.14159265358979323846;

double computeElevation(const vec3& pos, bool planet, double planetRadius) {
  if (planet && planetRadius > 0.0) {
    return double(hlslpp::length(pos)) - planetRadius;
  }
  return double(pos.y);
}

vec3 gravityDirAt(const vec3& pos, bool planet) {
  if (planet) {
    const float len = float(hlslpp::length(pos));
    if (len > 1e-4f) return -pos / len;
  }
  return vec3(0.0f, -1.0f, 0.0f);
}

} // namespace

void PipeNetwork::setTopology(std::vector<Node> nodes, std::vector<Edge> edges) {
  std::unordered_map<u32, u64> prevStored;
  prevStored.reserve(nodes_.size());
  for (const auto& n : nodes_) {
    if (n.kind == NodeKind::Tank && n.storedQ > 0) {
      prevStored[n.id] = n.storedQ;
    }
  }
  for (auto& n : nodes) {
    if (n.kind == NodeKind::Tank) {
      auto it = prevStored.find(n.id);
      if (it != prevStored.end() && n.storedQ == 0) {
        n.storedQ = std::min(it->second, n.capQ);
      }
      n.head = n.tankBaseElev + (n.tankArea > 1e-6 ? (double(n.storedQ) * kQuantum / n.tankArea) : 0.0);
    } else {
      n.head = n.elev;
    }
  }
  // A turbine keeps turning while something else is built.
  for (auto& e : edges) {
    if (e.kind != EdgeKind::Turbine) continue;
    for (const auto& was : edges_)
      if (was.id == e.id && was.kind == e.kind) e.flowM3s = was.flowM3s, e.headM = was.headM;
  }
  nodes_ = std::move(nodes);
  edges_ = std::move(edges);
  streams_.clear();
}

bool PipeNetwork::setValveState(u32 edgeId, double openFraction, bool checkValve) {
  for (auto& e : edges_) {
    if (e.id == edgeId && e.kind == EdgeKind::Valve) {
      e.openFraction = std::clamp(openFraction, 0.0, 1.0);
      e.checkValve = checkValve;
      return true;
    }
  }
  return false;
}

bool PipeNetwork::setPumpState(u32 edgeId, bool enabled, double maxHeadMeters) {
  for (auto& e : edges_) {
    if (e.id == edgeId && e.kind == EdgeKind::Pump) {
      e.pumpEnabled = enabled;
      e.pumpMaxHead = std::max(0.0, maxHeadMeters);
      return true;
    }
  }
  return false;
}

double PipeNetwork::edgeResistance(const Edge& e) const {
  const double D = std::max(0.02, e.diameter);
  const double A = 0.25 * kPi * D * D;
  // Smooth-turbulent Darcy friction factor approximation (~0.02 for steel pipes).
  const double f = 0.022;
  const double L = std::max(0.05, e.length);
  const double K = f * (L / D) + std::max(0.0, e.minorLossK);
  double R = K / (2.0 * gravity_ * A * A);
  if (e.kind == EdgeKind::Valve) {
    const double open = std::clamp(e.openFraction, 0.0, 1.0);
    if (open <= 1e-4) return 1e18; // closed
    R /= (open * open);
  }
  return std::max(1e-4, R);
}

double PipeNetwork::edgeFlow(const Edge& e, double hU, double hV) const {
  if (e.kind == EdgeKind::Turbine) return 0.0;
  if (e.kind == EdgeKind::Valve && e.openFraction <= 1e-4) return 0.0;

  if (e.kind == EdgeKind::Pump && e.pumpEnabled && e.pumpMaxHead > 0.0 && e.pumpMaxFlow > 1e-6) {
    // Pump curve: H_v - H_u = H_max * (1 - (Q / Q_max)^2) - R_int * Q * |Q|
    // => (H_max / Q_max^2 + R_int) * Q^2 = H_max - (H_v - H_u)
    const double Rint = edgeResistance(e);
    const double netHead = e.pumpMaxHead - (hV - hU);
    if (netHead <= 0.0) {
      // Pump cannot overcome static head; built-in check prevents backflow.
      return 0.0;
    }
    const double coeff = (e.pumpMaxHead / (e.pumpMaxFlow * e.pumpMaxFlow)) + Rint;
    const double pumped = std::sqrt(netHead / coeff);
    // Downhill it lets by at least what it does when it stands still.
    if (hU <= hV) return pumped;
    Edge still = e;
    still.pumpEnabled = false;
    return std::max(pumped, edgeFlow(still, hU, hV));
  }

  const double dH = hU - hV;
  const double R = edgeResistance(e);
  // Linearized low-flow regularization avoids infinite derivative at Q = 0.
  const double rLin = 0.05 * R;
  const double absH = std::abs(dH);
  // Solve R * Q^2 + rLin * Q - absH = 0
  const double qMag = (-rLin + std::sqrt(rLin * rLin + 4.0 * R * absH)) / (2.0 * R);
  double q = dH >= 0.0 ? qMag : -qMag;
  if (e.checkValve && q < 0.0) q = 0.0;
  return q;
}

double PipeNetwork::edgeConductance(const Edge& e, double dH) const {
  if (e.kind == EdgeKind::Turbine) return 0.0;
  if (e.kind == EdgeKind::Valve && e.openFraction <= 1e-4) return 0.0;
  const double R = edgeResistance(e);
  const double rLin = 0.05 * R;
  const double denom = std::sqrt(rLin * rLin + 4.0 * R * std::abs(dH));
  return denom > 1e-12 ? (1.0 / denom) : 0.0;
}

void PipeNetwork::traceBallisticStream(const Node& outlet, double flowM3s,
                                       const HybridWater& water, const DensityFn& density,
                                       bool planet, double planetRadius,
                                       BallisticStream& out) const {
  out.outletNodeId = outlet.id;
  out.flowM3s = flowM3s;
  out.points.clear();
  out.radii.clear();
  out.active = false;
  out.impactPos = outlet.pos;

  if (flowM3s <= 1e-5) return;

  const double d = std::max(0.04, outlet.nozzleDiameter);
  const double area = 0.25 * kPi * d * d;
  const double v0Mag = std::clamp(flowM3s / area, 0.25, 25.0);
  const vec3 dir = float(hlslpp::length(outlet.nozzleDir)) > 1e-4f
      ? hlslpp::normalize(outlet.nozzleDir)
      : vec3(0.0f, 0.0f, 1.0f);
  const float r0 = float(0.5 * d);

  vec3 p = outlet.pos;
  vec3 v = dir * float(v0Mag);
  out.points.push_back(p);
  out.radii.push_back(r0);

  const float stepDt = 0.04f;
  const int maxSteps = 64; // up to ~2.5 s of free fall (~30 m drop)
  for (int s = 0; s < maxSteps; ++s) {
    const vec3 g = gravityDirAt(p, planet) * float(gravity_);
    const vec3 nextV = v + g * stepDt;
    const vec3 nextP = p + (v + nextV) * (0.5f * stepDt);

    // Check terrain density (< 0 is solid rock) or wet water surface.
    bool hit = false;
    if (density && density(nextP) < 0.0f) {
      hit = true;
    } else {
      double surfElev = 0.0;
      u64 availQ = 0;
      bool isBnd = false;
      if (water.swe().queryWaterSurface3D(nextP, surfElev, availQ, isBnd)) {
        const double curElev = computeElevation(nextP, planet, planetRadius);
        if (curElev <= surfElev) hit = true;
      }
    }

    p = nextP;
    v = nextV;
    const float vMag = std::max(0.25f, float(hlslpp::length(v)));
    // Continuity: A * v = const => r(t) = r0 * sqrt(v0 / v(t)).
    const float r = std::clamp(r0 * std::sqrt(float(v0Mag) / vMag), r0 * 0.35f, r0 * 1.25f);
    out.points.push_back(p);
    out.radii.push_back(r);

    if (hit) break;
  }

  out.impactPos = out.points.back();
  out.active = out.points.size() >= 2;
}

void PipeNetwork::stepTurbines(double dt, HybridWater& water, bool planet, double planetRadius) {
  std::vector<vec3> ends;
  for (const auto& e : edges_)
    if (e.kind == EdgeKind::Turbine && e.u < nodes_.size() && e.v < nodes_.size())
      ends.push_back(nodes_[e.u].pos), ends.push_back(nodes_[e.v].pos);
  if (ends.empty()) return;
  water.swe().syncTilesUnder(ends);
  for (auto& e : edges_) {
    if (e.kind != EdgeKind::Turbine || e.u >= nodes_.size() || e.v >= nodes_.size()) continue;
    const Node &in = nodes_[e.u], &out = nodes_[e.v];
    const double bore = std::max(0.1, in.nozzleDiameter), area = 0.25 * kPi * bore * bore * e.share;
    double above = -1e30, below = -1e30;
    u64 avail = 0, unused = 0;
    bool lake = false;
    water.swe().ensurePipeIntakeTile3D(in.pos);
    const bool wet = water.swe().queryWaterSurface3D(in.pos, above, avail, lake) && avail > 0;
    if (!water.swe().queryWaterSurface3D(out.pos, below, unused, lake)) below = -1e30;
    // Into the open it falls from the middle of the bore.
    below = std::max(below, computeElevation(out.pos, planet, planetRadius));
    e.headM = wet ? std::max(0.0, above - below) : 0.0;
    // It shuts itself as the water falls to the top of the bore, before it
    // draws air. That also settles it on a river: it passes what comes and
    // holds the level, instead of emptying the pool and stopping.
    const double top = computeElevation(in.pos, planet, planetRadius) + 0.5 * bore;
    const double cover = std::clamp((above - top) / 0.35, 0.0, 1.0);
    const double target = wet && e.pumpEnabled
        ? kTurbinePassage * area * cover * std::sqrt(2.0 * gravity_ * e.headM) : 0.0;
    // Tonnes of water do not start or stop at once.
    e.flowM3s += (target - e.flowM3s) * (1.0 - std::exp(-dt / 0.8));
    if (target <= 0.0 && e.flowM3s < 1e-3) e.flowM3s = 0.0;
    const u64 taken = wet ? water.swe().withdrawToPipe3D(in.pos, u64(e.flowM3s * dt / kQuantum)) : 0;
    e.flowM3s = double(taken) * kQuantum / dt;
    if (taken) water.swe().depositFromMpm3D(out.pos, out.nozzleDir * float(e.flowM3s / area), taken);
  }
}

void PipeNetwork::step(double dt, HybridWater& water, const DensityFn& density,
                       bool planet, double planetRadius) {
  if (dt <= 0.0 || nodes_.empty() || edges_.empty()) {
    streams_.clear();
    return;
  }
  stepTurbines(dt, water, planet, planetRadius);
  if (std::all_of(edges_.begin(), edges_.end(), [](const Edge& e) { return e.kind == EdgeKind::Turbine; })) {
    streams_.clear();
    return;
  }

  const size_t N = nodes_.size();
  const size_t E = edges_.size();

  // Build adjacency list for fast nodal relaxation.
  std::vector<std::vector<u32>> adj(N);
  for (u32 ei = 0; ei < E; ++ei) {
    const auto& e = edges_[ei];
    if (e.u < N && e.v < N) {
      adj[e.u].push_back(ei);
      adj[e.v].push_back(ei);
    }
  }

  // 1. Update boundary conditions from HybridWater & tank fill levels.
  std::vector<bool> fixedHead(N, false);
  std::vector<u64> intakeAvailQ(N, 0);
  std::vector<bool> intakeActive(N, false);

  for (size_t i = 0; i < N; ++i) {
    auto& n = nodes_[i];
    n.elev = computeElevation(n.pos, planet, planetRadius);
    n.submerged = false;

    if (n.kind == NodeKind::Intake) {
      water.swe().ensurePipeIntakeTile3D(n.pos);
      double surfElev = n.elev;
      u64 availQ = 0;
      bool isBnd = false;
      if (water.swe().queryWaterSurface3D(n.pos, surfElev, availQ, isBnd) && availQ > 0) {
        n.submerged = true;
        n.head = surfElev;
        fixedHead[i] = true;
        intakeAvailQ[i] = availQ;
        intakeActive[i] = true;
      } else {
        // Dry intake: cannot supply water.
        n.head = n.elev;
        fixedHead[i] = false;
      }
    } else if (n.kind == NodeKind::Outlet) {
      double surfElev = n.elev;
      u64 availQ = 0;
      bool isBnd = false;
      if (water.swe().queryWaterSurface3D(n.pos, surfElev, availQ, isBnd)) {
        n.submerged = true;
        n.head = surfElev;
      } else {
        // Atmospheric discharge at nozzle elevation.
        n.head = n.elev;
      }
      fixedHead[i] = true;
    } else if (n.kind == NodeKind::Tank) {
      const double depth = n.tankArea > 1e-6 ? (double(n.storedQ) * kQuantum / n.tankArea) : 0.0;
      n.head = std::clamp(n.tankBaseElev + depth, n.tankBaseElev, n.tankTopElev);
      // Tank acts as a pressure-head boundary during the tick if it has water or room to fill.
      fixedHead[i] = true;
    }
  }

  // 2. Damped nodal Newton-Raphson / Gauss-Seidel solver for internal junction heads.
  //    Converges cleanly for trees, parallel pumps, loops, and closed valves.
  const int maxIters = 40;
  for (int iter = 0; iter < maxIters; ++iter) {
    double maxResidual = 0.0;
    for (size_t i = 0; i < N; ++i) {
      if (fixedHead[i]) continue;
      double netFlow = 0.0; // positive = flow into node i
      double dFlow_dH = 0.0;

      for (u32 ei : adj[i]) {
        const auto& e = edges_[ei];
        const bool isU = (e.u == i);
        const double hU = nodes_[e.u].head;
        const double hV = nodes_[e.v].head;
        const double q = edgeFlow(e, hU, hV); // positive u -> v
        netFlow += isU ? -q : q;

        // Derivative d(netFlow_i)/d(H_i) is negative; accumulate magnitude.
        if (e.kind == EdgeKind::Pump && e.pumpEnabled && e.pumpMaxHead > 0.0) {
          const double Rint = edgeResistance(e);
          const double coeff = (e.pumpMaxHead / std::max(1e-8, e.pumpMaxFlow * e.pumpMaxFlow)) + Rint;
          const double netH = e.pumpMaxHead - (hV - hU);
          if (netH > 1e-6) {
            const double pumped = 0.5 / std::sqrt(coeff * netH);
            dFlow_dH += hU > hV ? std::max(pumped, edgeConductance(e, hU - hV)) : pumped;
          } else {
            dFlow_dH += 1e-6;
          }
        } else {
          dFlow_dH += edgeConductance(e, hU - hV);
        }
      }

      if (dFlow_dH > 1e-12) {
        const double deltaH = std::clamp(netFlow / dFlow_dH, -10.0, 10.0);
        nodes_[i].head += 0.65 * deltaH;
        maxResidual = std::max(maxResidual, std::abs(netFlow));
      }
    }
    if (maxResidual < 1e-6) break;
  }

  // 3. Evaluate final edge flows and compute net boundary demand at each Intake, Outlet, and Tank.
  std::vector<double> nodeNetOutM3s(N, 0.0); // positive = water leaving network into world/tank
  for (auto& e : edges_) {
    if (e.kind == EdgeKind::Turbine) continue;
    if (e.u >= N || e.v >= N) { e.flowM3s = 0.0; continue; }
    e.flowM3s = edgeFlow(e, nodes_[e.u].head, nodes_[e.v].head);
    nodeNetOutM3s[e.u] -= e.flowM3s;
    nodeNetOutM3s[e.v] += e.flowM3s;
  }

  // 4. Exact 2^-16 m^3 quantum accounting across Intakes, Tanks, and Outlets!
  //    First compute total supply quanta available from intakes + draining tanks,
  //    and total demand quanta from filling tanks + outlets, scaling down if supply < demand
  //    so conservation is strictly exact (0-quanta drift).
  std::vector<u64> supplyQ(N, 0);
  std::vector<u64> demandQ(N, 0);
  u64 totalSupplyQ = 0;
  u64 totalDemandQ = 0;

  for (size_t i = 0; i < N; ++i) {
    const auto& n = nodes_[i];
    const double volM3 = nodeNetOutM3s[i] * dt; // >0 = flow into node i from pipes; <0 = flow out of node i into pipes
    if (n.kind == NodeKind::Intake) {
      if (intakeActive[i] && volM3 < 0.0) {
        const u64 want = u64(std::floor((-volM3) / kQuantum));
        const u64 avail = std::min(want, intakeAvailQ[i]);
        supplyQ[i] = avail;
        totalSupplyQ += avail;
      }
    } else if (n.kind == NodeKind::Tank) {
      if (volM3 < 0.0) {
        const u64 want = u64(std::floor((-volM3) / kQuantum));
        const u64 avail = std::min(want, n.storedQ);
        supplyQ[i] = avail;
        totalSupplyQ += avail;
      } else if (volM3 > 0.0) {
        const u64 want = u64(std::floor(volM3 / kQuantum));
        const u64 room = n.capQ > n.storedQ ? (n.capQ - n.storedQ) : 0;
        const u64 take = std::min(want, room);
        demandQ[i] = take;
        totalDemandQ += take;
      }
    } else if (n.kind == NodeKind::Outlet) {
      if (volM3 > 0.0) {
        const u64 want = u64(std::floor(volM3 / kQuantum));
        demandQ[i] = want;
        totalDemandQ += want;
      }
    }
  }

  const u64 transferQ = std::min(totalSupplyQ, totalDemandQ);
  streams_.clear();

  if (transferQ == 0) {
    // No net water transferred this tick; zero reported edge flows if dry.
    if (totalSupplyQ == 0) {
      for (auto& e : edges_)
        if (e.kind != EdgeKind::Turbine) e.flowM3s = 0.0;
    }
    return;
  }

  // Debit exact `transferQ` from intakes and draining tanks.
  u64 debitedQ = 0;
  for (size_t i = 0; i < N && debitedQ < transferQ; ++i) {
    if (supplyQ[i] == 0) continue;
    const u64 share = (totalSupplyQ == transferQ)
        ? supplyQ[i]
        : std::min(supplyQ[i], u64(std::floor(double(supplyQ[i]) * double(transferQ) / double(totalSupplyQ))));
    const u64 want = std::min(share, transferQ - debitedQ);
    if (want == 0) continue;

    if (nodes_[i].kind == NodeKind::Intake) {
      const u64 actual = water.swe().withdrawToPipe3D(nodes_[i].pos, want);
      debitedQ += actual;
    } else if (nodes_[i].kind == NodeKind::Tank) {
      const u64 actual = std::min(want, nodes_[i].storedQ);
      nodes_[i].storedQ -= actual;
      debitedQ += actual;
    }
  }

  // If rounding left a few quanta un-debited, top up from the first supplier with slack.
  for (size_t i = 0; i < N && debitedQ < transferQ; ++i) {
    if (supplyQ[i] == 0) continue;
    const u64 need = transferQ - debitedQ;
    if (nodes_[i].kind == NodeKind::Intake) {
      debitedQ += water.swe().withdrawToPipe3D(nodes_[i].pos, need);
    } else if (nodes_[i].kind == NodeKind::Tank) {
      const u64 actual = std::min(need, nodes_[i].storedQ);
      nodes_[i].storedQ -= actual;
      debitedQ += actual;
    }
  }

  // Credit exact `debitedQ` to filling tanks and outlets (with ballistic streams for open-air outlets).
  u64 creditedQ = 0;
  for (size_t i = 0; i < N && creditedQ < debitedQ; ++i) {
    if (demandQ[i] == 0) continue;
    const u64 share = (totalDemandQ == debitedQ)
        ? demandQ[i]
        : std::min(demandQ[i], u64(std::floor(double(demandQ[i]) * double(debitedQ) / double(totalDemandQ))));
    const u64 give = std::min(share, debitedQ - creditedQ);
    if (give == 0) continue;

    if (nodes_[i].kind == NodeKind::Tank) {
      const u64 room = nodes_[i].capQ > nodes_[i].storedQ ? (nodes_[i].capQ - nodes_[i].storedQ) : 0;
      const u64 actual = std::min(give, room);
      nodes_[i].storedQ += actual;
      creditedQ += actual;
    } else if (nodes_[i].kind == NodeKind::Outlet) {
      const double actualFlow = double(give) * kQuantum / dt;
      if (nodes_[i].submerged) {
        water.swe().depositFromMpm3D(nodes_[i].pos, nodes_[i].nozzleDir * float(actualFlow), give);
      } else {
        BallisticStream stream;
        traceBallisticStream(nodes_[i], actualFlow, water, density, planet, planetRadius, stream);
        water.swe().depositFromMpm3D(stream.impactPos, vec3(0.0f, 0.0f, 0.0f), give);
        if (stream.active) streams_.push_back(std::move(stream));
      }
      creditedQ += give;
    }
  }

  // Distribute any rounding remainder (`debitedQ - creditedQ`, at most a few quanta) so ledger stays exact.
  for (size_t i = 0; i < N && creditedQ < debitedQ; ++i) {
    if (demandQ[i] == 0) continue;
    const u64 rem = debitedQ - creditedQ;
    if (nodes_[i].kind == NodeKind::Tank) {
      const u64 room = nodes_[i].capQ > nodes_[i].storedQ ? (nodes_[i].capQ - nodes_[i].storedQ) : 0;
      const u64 actual = std::min(rem, room);
      nodes_[i].storedQ += actual;
      creditedQ += actual;
    } else if (nodes_[i].kind == NodeKind::Outlet) {
      const vec3 depositPos = (!nodes_[i].submerged && !streams_.empty() && streams_.back().outletNodeId == nodes_[i].id)
          ? streams_.back().impactPos
          : nodes_[i].pos;
      water.swe().depositFromMpm3D(depositPos, vec3(0.0f, 0.0f, 0.0f), rem);
      creditedQ += rem;
    }
  }
}

u64 PipeNetwork::storedQuanta() const {
  u64 sum = 0;
  for (const auto& n : nodes_) sum += n.storedQ;
  return sum;
}

void PipeNetwork::capture(WaterPages& archive) const {
  page::Writer w;
  w.put<u32>(1); // format version
  w.put<u32>(u32(nodes_.size()));
  for (const auto& n : nodes_) {
    w.put<u32>(n.id);
    w.put<u64>(n.storedQ);
  }
  // Saves from before turbines were kept end here.
  w.put<u32>(u32(std::count_if(edges_.begin(), edges_.end(), [](const Edge& e) { return e.kind == EdgeKind::Turbine; })));
  for (const auto& e : edges_)
    if (e.kind == EdgeKind::Turbine) w.put<u32>(e.id), w.put<double>(e.flowM3s), w.put<double>(e.headM);
  archive.add(WaterPages::kPipeState, {0, 0, 0}, w);
}

void PipeNetwork::restore(const WaterPages& archive) {
  for (const auto& p : archive.pages) {
    if (p.kind != WaterPages::kPipeState) continue;
    const auto raw = p.decode();
    page::Reader r{raw.data(), raw.data() + raw.size()};
    if (r.get<u32>() != 1) throw std::runtime_error("unknown pipe state version");
    std::vector<Node> tanks;
    for (u32 left = r.get<u32>(); left; --left) {
      Node n;
      n.id = r.get<u32>();
      n.kind = NodeKind::Tank;
      n.storedQ = n.capQ = r.get<u64>();
      if (n.storedQ) tanks.push_back(n);
    }
    std::vector<Edge> turbines;
    if (r.p != r.end) {
      for (u32 left = r.get<u32>(); left; --left) {
        Edge e;
        e.id = r.get<u32>();
        e.u = e.v = ~0u; // no ends: it passes nothing until the real one is told
        e.kind = EdgeKind::Turbine;
        e.flowM3s = r.get<double>();
        e.headM = r.get<double>(); // with the flow it is its power, before any step
        if (!std::isfinite(e.flowM3s) || e.flowM3s < 0 || !std::isfinite(e.headM) || e.headM < 0)
          throw std::runtime_error("invalid turbine state");
        turbines.push_back(e);
      }
    }
    if (r.p != r.end) throw std::runtime_error("invalid pipe state");
    // The saved state stands in for the network, and setTopology hands it to
    // the parts with the same ids: now if they are known, else when they are.
    auto nodes = std::exchange(nodes_, std::move(tanks));
    auto edges = std::exchange(edges_, std::move(turbines));
    if (!nodes.empty() || !edges.empty()) {
      for (auto& n : nodes) n.storedQ = 0;
      setTopology(std::move(nodes), std::move(edges));
    }
    return;
  }
}

PipeNetwork::Stats PipeNetwork::stats() const {
  Stats s{};
  s.nodeCount = u32(nodes_.size());
  s.edgeCount = u32(edges_.size());
  s.activeStreams = u32(streams_.size());
  s.storedQuanta = storedQuanta();
  for (const auto& e : edges_) s.totalFlowM3s += std::abs(e.flowM3s);
  for (const auto& n : nodes_) s.maxHeadMeters = std::max(s.maxHeadMeters, n.head);
  return s;
}

} // namespace cms
