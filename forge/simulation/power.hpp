#pragma once
// A direct-current circuit solved by nodal analysis: the voltages at which
// what flows into every node is what flows out, G V = I with G the
// conductances. Every node is measured from the ground.
#include <cstdint>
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

}  // namespace forge
