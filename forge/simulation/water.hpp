#pragma once
// The water of a world: a hybrid flood whose steps are worked out on a thread
// of their own, and taken in whole at the ticks where one is due.
#include <chrono>
#include <map>
#include <span>
#include <string>

#include "ground.hpp"

namespace forge {

/// The ticks from one step of the water to the next: 50 ms.
constexpr Tick kWaterEvery = 3;

struct Pipes {
  std::vector<LFCmsPipeNode> nodes;
  std::vector<LFCmsPipeEdge> edges;
};

class Water {
 public:
  static std::unique_ptr<Water> make(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings,
                                     float gravity, std::string& error);
  ~Water();
  Water(const Water&) = delete;
  Water& operator=(const Water&) = delete;

  /// What it does while one of its steps is out.
  enum class Turn {
    Nothing,  ///< none was out
    Taken,    ///< it is done, and what it found now counts
    Late,     ///< it is not done
    Failed,
  };
  Turn collect(std::string& failure);

  /// Only between steps.
  void setSprings(std::span<const LFCmsSpring> springs);
  void setPipes(const Pipes& pipes);
  void setSolids(std::span<const LFCmsSolid> solids);
  void pour(DVec3 at, float radius);
  void disturbed() { resting_ = false; }
  /// Where somebody or something wants to know of the water from the next
  /// step on.
  void watch(std::span<const DVec3> points);
  /// Works out the next 50 ms, or with `still` only what it looks like.
  void launch(bool still = false);

  struct At {
    /// How far it is up from the point, and how it runs.
    double over;
    Vec3 flow;
  };
  /// None in the dry. The same for all that ask between two steps.
  std::optional<At> at(DVec3 p) const;
  /// Whether it can say so: it only looks where it was told to.
  bool knows(DVec3 p) const;
  /// A step is out: the ground must stay as it is.
  bool out() const;
  struct Through {
    float flow, head;
  };
  Through turbine(uint32_t edge) const;
  /// Boxes round what moves.
  std::span<const Ground::Box> awake() const { return awake_; }
  WaterReport report() const {
    WaterReport r = report_;
    r.resting = resting_;
    return r;
  }
  const WaterSettings& settings() const { return settings_; }

  /// Between steps. Where in the file it ends, 0 when it failed.
  uint64_t save(const std::string& file, const std::string& edits, std::string& error) const;
  bool restore(const std::string& file, uint64_t end, const std::string& edits, uint64_t steps, std::string& error);

 private:
  Water(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings)
      : ground_(ground), compute_(std::move(compute)), settings_(settings) {}
  void read();

  Ground& ground_;
  std::shared_ptr<Compute> compute_;
  WaterSettings settings_;
  LFCmsFlood* flood_ = nullptr;
  bool out_ = false, still_ = false, failed_ = false;
  std::chrono::steady_clock::time_point since_;
  // Nothing moves and nothing was asked for: no step is worth making.
  bool resting_ = false, fed_ = false, unseen_ = false;
  std::map<uint32_t, Through> turbines_;
  std::vector<Ground::Box> awake_;
  WaterReport report_;
};

}  // namespace forge
