#pragma once

// Forge Build System Phase B4: 1D Pressurized Pipe Network Solver coupled to
// HybridWater (LayeredFlow + WaterBasins + GpuMpmSplash) with ballistic
// open-air outlet streams and exact 2^-16 m^3 volume conservation.

#include "voxel/cms/hybrid_water.hpp"
#include "voxel/cms/water_pages.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace cms {

class PipeNetwork {
public:
  static constexpr double kQuantum = LayeredFlow::kQuantum; // 2^-16 m^3

  enum class NodeKind : u8 {
    Junction = 0,
    Tank = 1,
    Intake = 2,
    Outlet = 3,
  };

  enum class EdgeKind : u8 {
    Pipe = 0,
    Valve = 1,
    Pump = 2,
    // Through a dam, from the Intake `u` to the Outlet `v`, whose
    // nozzleDiameter is the bore's. Not part of the pipes' pressures: it has
    // open water at both ends, and as much of it as its head pushes.
    Turbine = 3,
  };

  struct Node {
    u32      id = 0;
    vec3     pos{};          // World/host-local position (m)
    vec3     nozzleDir{};    // Outward nozzle unit vector (for Outlet ballistic jet)
    double   elev = 0.0;     // Hydraulic elevation along local gravity (m)
    NodeKind kind = NodeKind::Junction;
    // Tank parameters
    double   tankArea = 1.0;      // Cross-sectional area (m^2)
    double   tankBaseElev = 0.0;  // Bottom elevation (m)
    double   tankTopElev = 1.5;   // Top overflow elevation (m)
    u64      capQ = 0;            // Tank capacity in quanta
    u64      storedQ = 0;         // Current stored water in quanta
    // Intake/Outlet nozzle parameters
    double   nozzleDiameter = 0.18;
    // Live solved state
    double   head = 0.0;          // Total hydraulic head (m)
    bool     submerged = false;
  };

  struct Edge {
    u32      id = 0;
    u32      u = 0;               // Node index A
    u32      v = 0;               // Node index B
    EdgeKind kind = EdgeKind::Pipe;
    double   length = 1.0;        // Pipe length (m)
    double   diameter = 0.20;     // Inner diameter (m)
    double   roughness = 0.00015; // Darcy-Weisbach roughness (m)
    double   minorLossK = 0.2;    // Fitting loss coefficient
    // Valve state
    double   openFraction = 1.0;  // 0 = closed, 1 = open
    bool     checkValve = false;  // If true, clamps flow Q >= 0 (u -> v)
    // Pump state
    bool     pumpEnabled = true;
    double   pumpMaxHead = 30.0;  // Shutoff head H_max (m)
    double   pumpMaxFlow = 1.5;   // Free-delivery flow Q_max (m^3/s)
    // Live solved flow (m^3/s, positive from u -> v)
    double   flowM3s = 0.0;
    // Turbine only: between the water levels (m), and the share of the bore
    // this edge has, as one is drawn from several columns.
    double   headM = 0.0;
    double   share = 1.0;
  };

  // Visual ballistic water stream emitted from an open-air Outlet node.
  struct BallisticStream {
    u32  outletNodeId = 0;
    vec3 impactPos{};
    double flowM3s = 0.0;
    bool active = false;
    std::vector<vec3>  points;
    std::vector<float> radii;
  };

  struct Stats {
    u32    nodeCount = 0;
    u32    edgeCount = 0;
    u32    activeStreams = 0;
    u64    storedQuanta = 0;
    double totalFlowM3s = 0.0;
    double maxHeadMeters = 0.0;
  };

  PipeNetwork() = default;

  // Replace network topology (preserving storedQ on matching tank node IDs when possible).
  void setTopology(std::vector<Node> nodes, std::vector<Edge> edges);

  // Update a single edge's runtime valve/pump state without rebuilding topology.
  bool setValveState(u32 edgeId, double openFraction, bool checkValve);
  bool setPumpState(u32 edgeId, bool enabled, double maxHeadMeters);

  // Takes all water out of a tank, and says how much that was, in quanta.
  u64 emptyTank(u32 nodeId) {
    for (auto& n : nodes_)
      if (n.kind == NodeKind::Tank && n.id == nodeId) return std::exchange(n.storedQ, 0);
    return 0;
  }

  // Puts quanta into a tank, or takes them out where there are fewer than 0,
  // as far as it has room or water, and says how many that were.
  i64 tradeTank(u32 nodeId, i64 quanta) {
    for (auto& n : nodes_)
      if (n.kind == NodeKind::Tank && n.id == nodeId) {
        const i64 traded = std::clamp(quanta, -i64(n.storedQ), std::max<i64>(0, i64(n.capQ) - i64(n.storedQ)));
        n.storedQ = u64(i64(n.storedQ) + traded);
        return traded;
      }
    return 0;
  }

  void setGravity(double g) { gravity_ = g; } // m/s^2

  // Step 1D hydraulics and exchange exact 2^-16 m^3 quanta with `water`.
  // `density` is used to raycast open-air outlet ballistic arcs against voxel terrain.
  void step(double dt, HybridWater& water, const DensityFn& density,
            bool planet = false, double planetRadius = 0.0);

  // Exact volume stored in all tanks/pipes (in kQuantum units).
  u64 storedQuanta() const;
  double stored() const { return double(storedQuanta()) * kQuantum; }

  // .water v2 checkpoint persistence (WaterPages::kPipeState = 7).
  // Tanks by node id and turbines' flow and head by edge id. Restoring works before
  // setTopology too: until then the water is held, counted and captured.
  void capture(WaterPages& archive) const;
  void restore(const WaterPages& archive);

  const std::vector<Node>& nodes() const { return nodes_; }
  const std::vector<Edge>& edges() const { return edges_; }
  const std::vector<BallisticStream>& streams() const { return streams_; }
  Stats stats() const;

  // What a turbine passes of the free fall through its bore: the rest of the
  // section is blades, and the wake behind them.
  static constexpr double kTurbinePassage = 0.4;

private:
  void stepTurbines(double dt, HybridWater& water, bool planet, double planetRadius);

  std::vector<Node> nodes_;
  std::vector<Edge> edges_;
  std::vector<BallisticStream> streams_;
  double gravity_ = 9.81;

  double edgeResistance(const Edge& e) const;
  double edgeConductance(const Edge& e, double dH) const;
  double edgeFlow(const Edge& e, double hU, double hV) const;
  void traceBallisticStream(const Node& outlet, double flowM3s,
                            const HybridWater& water, const DensityFn& density,
                            bool planet, double planetRadius,
                            BallisticStream& out) const;
};

} // namespace cms
