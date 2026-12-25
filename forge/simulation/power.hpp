#pragma once
// A direct-current circuit solved by nodal analysis: the voltages at which
// what flows into every node is what flows out, G V = I with G the
// conductances. Every node is measured from the ground.
#include <cstdint>
#include <optional>
#include <vector>

namespace forge {

class PowerGrid {
 public:
  /// Resistance inside a generator, which its volts sag over.
  static constexpr double kSourceOhms = 0.02;
  /// Copper of 50 mm2, there and back.
  static constexpr double kOhmsPerMetre = 2 * 1.72e-8 / 50e-6;

  int addNode() { return count_++; }
  void addLine(int a, int b, double ohms);
  /// An ideal transformer behind its windings' resistance, seen from `a`: `b`
  /// at `ratio` times the volts of `a`, and as much less current.
  void addTransformer(int a, int b, double ratio, double ohms);
  void addLoad(int node, double ohms);
  /// Never gives more than `maxWatts`: its volts fall until it does not, as a
  /// generator slows under too much load. Returns its place in `given`.
  int addSource(int node, double volts, double ohms, double maxWatts);

  struct Solution {
    std::vector<double> volts;
    std::vector<double> given;  ///< by each source, W
  };
  Solution solve() const;

 private:
  struct Line {
    int a, b;
    double siemens;
  };
  struct Winding {
    int a, b;
    double ratio, siemens;
  };
  struct Load {
    int node;
    double siemens;
  };
  struct Source {
    int node;
    double volts, ohms, maxWatts;
  };
  struct Factors;

  int count_ = 0;
  std::vector<Line> lines_;
  std::vector<Winding> windings_;
  std::vector<Load> loads_;
  std::vector<Source> sources_;
};

/// Time-stepped AC grid dynamics layered over PowerGrid: synchronous generator
/// inertia and speed-droop governors, induction motor direct-on-line inrush,
/// Variable Frequency Drives (VFDs), and under/over-frequency breaker trips.
class AcGrid {
 public:
  static constexpr double kNominalHz = 50.0;
  static constexpr double kUnderHz = 47.5;
  static constexpr double kOverHz = 52.5;
  /// How long frequency must stay outside [kUnderHz, kOverHz] before the
  /// island's generator breakers trip.
  static constexpr double kTripSeconds = 0.2;
  /// Short-term stator overload backed by rotor kinetic energy before the
  /// generator's internal impedance limits it.
  static constexpr double kTransientOverload = 3.0;
  /// Normalized thermal load (I / maxAmps)^2 at which a cable's insulation
  /// fails and burns open. 1.0 is steady-state rated ampacity.
  static constexpr double kCableMeltHeat = 1.5;

  struct CableGrade {
    double resistivity = 1.72e-8;  ///< ohm*m (copper: 1.72e-8, aluminum: 2.82e-8)
    double areaMm2 = 50.0;         ///< conductor cross-section, mm2
    double maxAmps = 180.0;        ///< continuous ampacity, A (0 = unrated)
    double maxVolts = 1200.0;      ///< insulation rating, V (0 = unrated)
    double thermalTau = 25.0;      ///< thermal time constant, s

    double ohmsPerMetre() const { return 2.0 * resistivity / (areaMm2 * 1e-6); }

    /// Cheap 6 mm2 copper for lights, PLCs, HMIs, and small loads (400 V).
    static constexpr CableGrade lightCopper() { return {1.72e-8, 6.0, 35.0, 500.0, 12.0}; }
    /// Heavy 50 mm2 copper feeder for 400 V motors and local distribution.
    static constexpr CableGrade heavyCopper() { return {1.72e-8, 50.0, 180.0, 1200.0, 25.0}; }
    /// Aluminum overhead line (ACSR): higher resistance, no copper, HV-rated.
    static constexpr CableGrade aluminumHv() { return {2.82e-8, 50.0, 200.0, 35000.0, 30.0}; }
    /// Thick 150 mm2 copper switchyard bus.
    static constexpr CableGrade heavyBus() { return {1.72e-8, 150.0, 400.0, 1200.0, 40.0}; }
  };

  struct CableState {
    double amps = 0.0;
    double lossWatts = 0.0;
    /// Normalized thermal load: 1.0 at continuous maxAmps, melts at kCableMeltHeat.
    double heat = 0.0;
    bool blown = false;
    bool arcFault = false;
  };

  struct GeneratorSpec {
    int node = 0;
    double volts = 400.0;
    double ohms = PowerGrid::kSourceOhms;
    /// Nameplate rating, W (sets rotor inertia H * S and transient ceiling).
    double maxWatts = 50000.0;
    /// Mechanical power currently available from water/fuel, W.
    double availableWatts = 50000.0;
    /// Inertia constant H, seconds (hydro: 2-5 s, diesel: 1-2 s).
    double inertiaSeconds = 3.0;
    /// Speed-droop factor (0.05 = 5% droop) and wicket-gate travel rate (1/s).
    double droop = 0.05;
    double governorRate = 0.8;
  };

  struct VfdSpec {
    double rampSeconds = 4.0;
    double currentLimit = 1.15;  ///< multiple of rated watts
    double efficiency = 0.96;
  };

  struct MotorSpec {
    int node = 0;
    double volts = 400.0;
    double ratedWatts = 10000.0;
    /// Direct-on-line locked-rotor power multiple at standstill (slip = 1).
    double inrushFactor = 5.0;
    /// Time to spin up from 0 to rated speed at nominal voltage, s.
    double spinUpSeconds = 1.2;
    std::optional<VfdSpec> vfd = std::nullopt;
  };

  struct GeneratorState {
    bool enabled = true;
    bool tripped = false;
    double gate = 0.0;  ///< 0..1 of availableWatts
    double mechWatts = 0.0;
    double elecWatts = 0.0;
    double volts = 0.0;
  };

  struct MotorState {
    bool on = false;
    double speed = 0.0;    ///< 0..1 of synchronous speed
    double vfdRamp = 0.0;  ///< 0..1 soft-start ramp
    double watts = 0.0;
    double volts = 0.0;
  };

  struct IslandState {
    double frequency = 0.0;  ///< Hz, 0 when dead or tripped
    bool tripped = false;
    double faultSeconds = 0.0;
  };

  int addNode();
  int addLine(int a, int b, double ohms);
  int addCable(int a, int b, double metres, const CableGrade& grade);
  void replaceCable(int id);
  void addTransformer(int a, int b, double ratio, double ohms);
  void addResistiveLoad(int node, double ohms);
  int addGenerator(const GeneratorSpec& spec);
  int addMotor(const MotorSpec& spec);

  void setGeneratorAvailable(int id, double availableWatts);
  void setGeneratorEnabled(int id, bool enabled);
  /// Resets a tripped generator breaker (e.g. for black start).
  void resetGenerator(int id);
  void setMotorOn(int id, bool on);

  // A grid that is made anew goes on from where another one was.
  void resumeGenerator(int id, double gate) { genState_.at(size_t(id)).gate = gate; }
  void resumeMotor(int id, bool on, double speed);
  void resumeCable(int id, double heat) { lineState_.at(size_t(id)).heat = heat; }
  /// Of the island `node` is on, once everything is added.
  void resumeIsland(int node, double frequency, double faultSeconds);

  /// Advances the electrical network, governors, motors, and relays by `dt` s.
  void step(double dt);

  double nodeVolts(int node) const;
  double nodeFrequency(int node) const;
  bool nodeTripped(int node) const;
  const CableState& cable(int id) const { return lineState_.at(size_t(id)); }
  const GeneratorState& generator(int id) const { return genState_.at(size_t(id)); }
  const MotorState& motor(int id) const { return motorState_.at(size_t(id)); }
  int islandOf(int node) const;
  double nodeFaultSeconds(int node) const;
  const IslandState& island(int id) const { return islands_.at(size_t(id)); }
  size_t islandCount() const { return islands_.size(); }

 private:
  struct Line {
    int a, b;
    double ohms;
    double maxAmps = 0.0;
    double maxVolts = 0.0;
    double thermalTau = 20.0;
  };
  struct Winding {
    int a, b;
    double ratio, ohms;
  };
  struct ResistiveLoad {
    int node;
    double ohms;
  };

  void rebuildIslands();

  int count_ = 0;
  bool topologyDirty_ = true;
  std::vector<Line> lines_;
  std::vector<CableState> lineState_;
  std::vector<Winding> windings_;
  std::vector<ResistiveLoad> loads_;
  std::vector<GeneratorSpec> genSpec_;
  std::vector<GeneratorState> genState_;
  std::vector<MotorSpec> motorSpec_;
  std::vector<MotorState> motorState_;

  std::vector<double> volts_;
  std::vector<int> nodeIsland_;
  std::vector<IslandState> islands_;
};

}  // namespace forge
