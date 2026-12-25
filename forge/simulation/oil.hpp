#pragma once
// An oil field as one tank with a pressure, and a hole into it with whatever
// stands in that hole (docs/forge-geology.md).
#include "forge/math.hpp"

namespace forge {

struct OilField {
  /// Of its trap; which one it is goes by that.
  DVec3 middle;
  /// How high its rock begins where nothing is bent, and how high the water
  /// under the oil stands, m. Both like Geology::height.
  double rest = 0, water = 0;
  double pores = 0, oil = 0;         ///< m3
  double first = 0, pressure = 0;    ///< Pa

  bool any() const { return pores > 0; }
  /// What the rock bears before it cracks, Pa.
  double bears() const { return first * 1.35; }
  /// Of what was pressed in what is still there, m3, all that ever was, and how
  /// well it went through the rock and not past it, 0 to 1.
  double flood = 0, pushed = 0, swept = 1;
  /// The share of water in what comes up. Little for long, then nearly all.
  double wet() const;
  /// Says how much of it was water.
  double take(double amount);
  void put(double amount, double sweeps);
};

struct Bore {
  /// Oil flows into a hole this easily, m3/s for each Pa.
  static constexpr double kEase = 1e-8;
  /// Of the space round the pipe, m3, and what oil weighs, kg/m3.
  static constexpr double kHolds = 0.15, kOil = 850;
  static constexpr double kLight = 1000, kHeavy = 2000;
  /// The most that a pump's pressure is told of, m of water.
  static constexpr double kStandpipe = 60;

  double depth = 0;       ///< m
  double reach = 0;       ///< how far down the oil is, m; 0 where there is none
  double mud = kLight;    ///< kg/m3
  double oil = 0;         ///< the share of the hole that is oil and not mud
  double harm = 1;        ///< goes down when mud was pressed into the rock

  /// What is on top of it.
  struct Top {
    double open = 1;      ///< 0 shut, 1 nothing in the way
    bool pumps = false;   ///< mud goes round, and is to weigh this much
    double mud = kLight;
    bool lets = false;    ///< lets the mud out, as a finished well does
    double most = 1e9;    ///< there is room for so much where it goes, m3
  };
  struct Out {
    double flow = 0, oil = 0;  ///< all that comes up and the oil in it, m3/s
    double water = 0;          ///< from the rock, m3/s
    double pressure = 0;       ///< at the top, Pa
  };
  Out run(OilField* field, const Top& top, double seconds);
  /// Presses water in, `over` Pa at the top, and says how much went, m3.
  double inject(OilField& field, double over, double open, double sweeps, double most, double seconds);
  bool open() const { return reach > 0 && depth >= reach; }
  double weight(double wet = 0) const { return ((1 - oil) * mud + oil * (kOil + (kLight - kOil) * wet)) * 9.81 * reach; }
};

}  // namespace forge
