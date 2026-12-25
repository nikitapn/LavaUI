#pragma once
// The water of a world: a hybrid flood whose steps are worked out on a thread
// of their own, and taken in whole at the ticks where one is due.
#include <chrono>
#include <map>
#include <span>
#include <string>

#include "forge/water_look.hpp"
#include "ground.hpp"
#include "lakes.hpp"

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
                                     float gravity, bool restores, std::string& error);
  /// Of the same ground somewhere else: it is never stepped, and shows what it
  /// is given. `levels`: of the lakes over there, from `packedLevels`.
  static std::unique_ptr<Water> copy(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings,
                                     std::span<const uint8_t> levels, std::string& error);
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
  /// Between steps, after the ground changed: the lakes and rivers follow it.
  /// False while they are at it.
  bool follow(bool wait = false);
  /// Where lakes and rivers rose or fell since this was last asked.
  std::vector<Ground::Box> moved() { return lakes_ ? lakes_->moved() : std::vector<Ground::Box>{}; }
  /// What was dug at may open a lake from below.
  void opened(const Ground::Box& box);

  /// Only between steps.
  void setSprings(std::span<const LFCmsSpring> springs);
  void setPipes(const Pipes& pipes);
  /// What is in a tank runs out where it stands: before the pipes are set
  /// without it.
  void empty(uint32_t tank) { lf_cms_flood_empty_tank(flood_, tank); }
  /// Into one of the pipes' tanks, or out of it below 0, m3: how much it was,
  /// and how full it is now.
  std::pair<double, float> trade(uint32_t tank, double much) {
    float full = 0;
    const double was = lf_cms_flood_trade_tank(flood_, tank, much, &full);
    return {was, full};
  }
  void setSolids(std::span<const LFCmsSolid> solids);
  void pour(DVec3 at, float radius);
  void disturbed();
  /// Where somebody or something wants to know of the water from the next
  /// step on.
  void watch(std::span<const DVec3> points);
  /// Its tiles round these points are to be had after each step from the next.
  void share(std::span<const DVec3> points, float reach);
  /// Of the last step that counts. Borrowed until the next one does.
  std::span<const LFCmsWaterTile> shared() const { return shared_; }
  /// Goes up with every new one of those.
  uint64_t sharedAt() const { return sharedAt_; }
  /// Of a copy: what a tile holds from the next look on.
  bool put(uint64_t name, std::span<const uint8_t> bytes);
  /// For copies: how high all lakes stand, and what changed of that with the
  /// step that was last sent out, if anything did.
  std::vector<uint8_t> packedLevels() const { return lakes_ ? lakes_->packed() : std::vector<uint8_t>{}; }
  std::optional<std::vector<uint8_t>> levelsChanged() { return std::exchange(levelsChanged_, std::nullopt); }
  /// How the rivers differ from when they rest, and a number that goes up with
  /// it.
  std::vector<uint8_t> packedRivers() const;
  uint64_t riversChangedAt() const { return riversAt_ + wavesAt_; }
  /// To a copy.
  void tellLevels(std::vector<uint8_t> change) { if (lakes_) lakes_->tell(std::move(change)); }
  bool showRivers(std::span<const uint8_t> bytes);
  /// Of a copy, between its looks and once the ground was followed: takes in
  /// what was told of the lakes. False with a reason when that failed.
  bool refresh(std::string& failure);
  /// Of a copy: it does not look yet as it should.
  bool stale() const;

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
  void await() const;
  /// A step is out: the ground must stay as it is.
  bool out() const;
  struct Through {
    float flow, head;
  };
  Through turbine(uint32_t edge) const;
  /// How full a tank of the pipes is, 0 to 1.
  float tank(uint32_t node) const;
  /// Boxes round what moves.
  std::span<const Ground::Box> awake() const { return awake_; }
  WaterReport report() const;
  const std::vector<WaterBody>& bodies() const { return bodies_; }
  /// Whether thin films dry up, after `filmSeconds`. What has come to
  /// rest does so only once it is stirred.
  void age(bool ages);
  /// From its next step on, which comes even at rest.
  void markTiles(bool shown);
  std::span<const Line> marks() const { return marks_; }
  std::span<const Jet> jets() const { return jets_; }
  const WaterSettings& settings() const { return settings_; }
  /// From its next step on.
  void setGravity(float gravity) { gravity_ = gravity; }

  /// Between steps. Where in the file it ends, 0 when it failed.
  uint64_t save(const std::string& file, const std::string& edits, std::string& error) const;
  struct Restored {
    uint64_t end, steps;
    std::vector<uint32_t> heldCells;
    std::vector<double> heldVolumes;
    std::vector<uint32_t> rivers;
  };
  bool restore(const std::string& file, const Restored& from, const std::string& edits, std::string& error);
  const Lakes* lakes() const { return lakes_.get(); }

  WaterLook look();
  void lookFrom(DVec3 eye) { eye_ = eye; }

 private:
  Water(Ground& ground, std::shared_ptr<Compute> compute, const WaterSettings& settings)
      : ground_(ground), compute_(std::move(compute)), settings_(settings) {}
  void read();
  /// What it looks like has to be fetched before the next step.
  void show();
  void inspect();
  void pourOut();
  bool drawn() const { return copy_ || (compute_ && compute_->drawn()); }

  Ground& ground_;
  std::shared_ptr<Compute> compute_;
  WaterSettings settings_;
  std::optional<float> gravity_;
  std::unique_ptr<Lakes> lakes_;
  LFCmsFlood* flood_ = nullptr;
  bool copy_ = false;
  std::span<const LFCmsWaterTile> shared_;
  uint64_t sharedAt_ = 0;
  bool out_ = false, still_ = false, failed_ = false;
  std::chrono::steady_clock::time_point since_;
  // Nothing moves and nothing was asked for: no step is worth making.
  bool resting_ = false, fed_ = false, unseen_ = false;
  /// Rivers run through it: whether any does, and all as they will go on.
  bool live_ = false, steady_ = false;
  std::map<uint32_t, Through> turbines_;
  std::map<uint32_t, float> tanks_;
  std::vector<Ground::Box> awake_;
  WaterReport report_;
  std::vector<WaterBody> bodies_;
  bool marked_ = false;
  std::vector<Line> marks_;
  std::vector<Jet> jets_;
  std::string lakesFailure_;
  /// Looked at from, and where that was at the last step.
  DVec3 eye_, seenFrom_;
  std::unique_ptr<FloodLook> look_;
  std::optional<std::vector<uint8_t>> levelsChanged_;
  /// Of a copy: new lakes, and the flood is not drawn with them yet.
  bool newLakes_ = false;
  uint64_t lakesAt_ = 1, riversAt_ = 1, wavesAt_ = 1;
};

}  // namespace forge
