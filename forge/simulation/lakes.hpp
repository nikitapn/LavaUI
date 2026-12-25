#pragma once
// The water of a planet that is not simulated: its sea and lakes, each at one
// level, and its rivers at rest. The flood takes from them and gives to them
// where it meets them, and the levels follow a little later, worked out on a
// thread of their own.
#include <chrono>
#include <future>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ground.hpp"

namespace forge {

class Lakes {
 public:
  /// Reads the whole planet at the map's detail: some seconds for a large one.
  /// `drawn`: somebody looks at them, and frees what is for that
  /// (lf_cms_water_trim). `resumes`: `resume` comes next with the levels, and
  /// none are worked out before.
  static std::unique_ptr<Lakes> make(Ground& ground, double sea, bool drawn, bool resumes, std::string& error);
  /// Of a world somewhere else, which says how high they stand (`levels`, from
  /// `packed`): nothing is worked out here.
  static std::unique_ptr<Lakes> copy(Ground& ground, double sea, std::span<const uint8_t> levels, std::string& error);
  ~Lakes();
  Lakes(const Lakes&) = delete;
  Lakes& operator=(const Lakes&) = delete;

  LFCmsWater* levels() const { return water_; }
  LFCmsRivers* rivers() const { return rivers_; }

  /// How far the water is up from a point, and how it runs. The deepest, where
  /// a river runs into a lake. `flooded`: the flood knows of this place, and
  /// only a river may still be there too.
  struct At {
    double over;
    Vec3 flow;
  };
  std::optional<At> at(DVec3 p, bool flooded = false) const;

  /// After the ground or a wall changed. Measures it on another thread, which
  /// the ground has to wait for: call until it is true, before the next cut.
  bool follow(bool wait);
  /// The dug ground reaches a river, or did when `follow` was last done.
  bool riverTouched() { return std::exchange(touched_, false); }

  /// What the flood took from each cell, m3, and what of its own water stands
  /// in the lakes' depth.
  void trade(std::span<const uint32_t> cells, std::span<const double> volumes);
  void hold(std::span<const uint32_t> cells, std::span<const double> volumes);

  enum class Turn { Nothing, New, Late, Failed };
  /// Once a step of the water. New levels count from the same step on every
  /// time, however soon they were ready.
  Turn turn(uint64_t step, bool wait, double giveUpSeconds, std::string& failure);
  /// Where the water of lakes and rivers is higher or lower than it was, or
  /// runs differently, since this was last asked.
  std::vector<Ground::Box> moved();
  /// The levels that just came are on another ground than those before.
  bool groundChanged() const { return solvedGround_; }

  /// For a copy: all the levels, and after a turn that brought new ones how
  /// they differ from those before.
  std::vector<uint8_t> packed() const;
  const std::vector<uint8_t>& packedChange() const { return packedChange_; }
  /// To a copy: such a change. After that call `refresh`, once the ground has
  /// been followed and before the next cut: New when they are to be seen.
  void tell(std::vector<uint8_t> change) { news_.push_back(std::move(change)); }
  Turn refresh(bool wait, std::string& failure);

  /// m3 in the lakes, what was handed to the flood in all, what the balance is
  /// off by, and what was traded where no water could be.
  double stored() const;
  double given() const;
  double error() const;
  double lost() const { return lost_; }

  /// For a save. What was traded and is not in the levels yet goes along.
  std::pair<std::vector<uint32_t>, std::vector<double>> owed() const;
  std::vector<uint32_t> liveRivers() const;
  const std::vector<uint32_t>& heldCells() const { return heldCells_; }
  const std::vector<double>& heldVolumes() const { return heldVolumes_; }
  /// From one: takes `water` and works out the levels on the ground as it is.
  bool resume(LFCmsWater* water, std::string& error);

 private:
  Lakes(Ground& ground, double sea, bool drawn) : planet_(ground), sea_(sea), drawn_(drawn) {}
  struct Solved {
    LFCmsWater* water;
    std::string error;
    std::vector<Ground::Box> moved;
    std::vector<uint8_t> change;
  };
  /// Nobody else may touch `told_` until it is done.
  std::future<Solved> solve(const LFCmsWater* previous);
  void apply(uint32_t cell, double volume);
  double waiting() const;

  Ground& planet_;
  double sea_;
  bool drawn_;
  LFCmsGround* ground_ = nullptr;
  bool survey(Ground& ground, std::string& error);

  LFCmsWater* water_ = nullptr;
  LFCmsRivers* rivers_ = nullptr;
  std::future<Solved> job_;
  std::chrono::steady_clock::time_point since_;
  uint64_t started_ = 0;
  bool wanted_ = false, touched_ = false;
  /// Dug since the last solve began; and before the one that is out, or in.
  bool newGround_ = false, solvedGround_ = false;
  /// Traded while the levels are being worked out, which reads them.
  std::map<uint32_t, double> queued_;
  std::vector<uint32_t> heldCells_;
  std::vector<double> heldVolumes_;
  double lost_ = 0;
  /// The levels that `moved` went by, and where they are others since.
  std::vector<float> told_;
  std::vector<Ground::Box> moved_;
  std::vector<uint8_t> packedChange_;
  /// Of a copy: its levels, which a job may be reading, and what came since.
  bool copy_ = false;
  std::vector<float> levels_;
  std::vector<std::vector<uint8_t>> news_;
};

}  // namespace forge
