#pragma once

// Which parts of a planet's rivers the flood simulates, and what the rest of
// the network does about it.
//
// A river at rest is only drawn. Where the ground is dug or filled within
// reach of one, the sections around the edit go live: the flood gets the
// channel's water, a source where each river comes in and a drain where it
// leaves. Water backing up to a source moves it further upstream. What a
// drain no longer gets goes missing from the river below it: a wave that runs
// down to the sea at the speed a flood would, and so does its return.
//
// This class only decides. HybridWater holds the water, and the host carries
// Orders to it and Readings back.

#include "voxel/cms/hybrid_water.hpp"
#include "voxel/cms/rivers.hpp"

#include <array>
#include <functional>
#include <span>

namespace cms {

class LiveRivers {
public:
  explicit LiveRivers(const RiverNetwork& network);

  // Whether a lake or the sea stands over a point (planet space). It takes
  // and gives the flood's water itself, so rivers end and start at its shore.
  using Lake = std::function<bool(const vec3&)>;
  // Whether edits left the ground at a point other than it was.
  using Edited = std::function<bool(const vec3&)>;

  // The ground changed in this box: nowhere near a river, within a stretch
  // that is live already, or bringing more river to life (update() is due).
  enum class Touch { none, known, fresh };
  Touch edit(const vec3& lo, const vec3& hi);
  bool active() const { return !stretches_.empty(); }
  void clear();

  // For the flood: what stays (springs, drains) and what to do once.
  struct Orders {
    std::vector<HybridWater::Spring> springs;
    std::vector<HybridWater::Drain> drains;
    std::vector<vec3> fill, empty;
    std::vector<vec3> streams; // over every live channel (setStreams)
  };
  // Works out the live sections again after edit() or observe() asked for it.
  Orders update(const Lake& lake);
  // For a flood that has none of the water yet: the next update fills all.
  void refill() { live_.clear(); }

  struct Readings {
    double seconds = 0;           // simulated since the last ones
    std::vector<double> levels;   // springLevels, of update's springs
    std::vector<double> drained;  // m³ by drain
    std::vector<float> tiles;     // the water in each of the flood's tiles, m³
    bool splashing = false;
  };
  // Whether update() is due: the water reached a source, or a stretch nobody
  // edits any more has calmed down.
  bool observe(const Readings& r, const Edited& edited);
  // In and out have balanced for a while: simulating on changes nothing.
  bool steady() const { return calm_ >= 3; }
  void wake() { calm_ = 0, clock_ = 0; }

  // All of it, for a save. A flood that comes back with its water needs its
  // springs and drains again (update() is due), and nothing filled twice.
  std::vector<u32> save() const;
  // False, and unchanged, when it is of another network.
  bool load(std::span<const u32> words);

  // Runs the waves below the drains, whether or not anything is live still.
  struct Waves {
    bool redraw = false; // changes() look different now
    bool due = false;    // one reached a source: wake the flood and update()
  };
  Waves advance(double seconds);

  // Boxes round the sections whose water rose or fell by `by` metres since
  // they were last in here: what sleeps there may have to wake.
  std::vector<std::array<float, 6>> moved(float by);

  // How the network is to be drawn.
  RiverChanges changes() const;

  struct Source { u32 reach, section; double flow; float level; double lost = 0, over = 0; };
  struct Drain  { u32 reach, section; double flow; double arriving; double lost = 0; };
  const std::vector<Source>& sources() const { return sources_; }
  const std::vector<Drain>& drains() const { return drains_; }

private:
  using Direction = PlanetAsset::Direction;
  struct Ball { Direction centre; double radius; };
  // One edited place and the river brought to life around it.
  struct Stretch {
    std::vector<Ball> balls;
    std::vector<std::pair<vec3, vec3>> edits; // boxes
    void add(const vec3& lo, const vec3& hi);
  };
  struct Run { u32 reach, first, last; bool drains; };

  const RiverNetwork& network_;
  std::vector<Ball> bounds_; // by reach
  std::vector<Stretch> stretches_;
  std::vector<Run> live_;
  std::vector<Source> sources_;
  std::vector<Drain> drains_;
  // m³/s missing at each section of the network, and in what was last asked
  // to be drawn; only the reaches in `waves_` have any. Those are
  // in the order the water runs: a river after all that join it.
  std::vector<float> lost_, drawn_;
  std::vector<u32> waves_;
  std::vector<float> told_; // what moved() went by, of the reaches in `toldOf_`
  std::vector<u32> toldOf_;
  struct Join { u32 at, reach; };
  std::vector<u32> toMouth_; // by reach, the rivers it passes on its way down
  std::vector<std::vector<Join>> joins_; // by reach, from its source down
  double sinceDrawn_ = 0;
  bool moving_ = false, redraw_ = false;
  double clock_ = 0;
  std::vector<float> tilesThen_; // at the last look at the balance
  int calm_ = 0;

  Direction position(const RiverNetwork::Section& s) const;
  bool inside(const Direction& p) const;
  const Run* runAt(const std::vector<Run>& runs, u32 reach, u32 section) const;
  double arrivingLoss(u32 reach, u32 section) const; // from upstream
  void cover(u32 reach, u32 first, u32 last, std::vector<vec3>& out) const;
  HybridWater::Drain drainLine(const Drain& d) const;
};

} // namespace cms
