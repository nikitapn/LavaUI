#pragma once
// A copy of a world that runs elsewhere, for whoever plays in it from here.
// Everybody else and all that moves is shown a little late, between two
// states that came. Oneself is guessed ahead: walked at once by the rules of
// the world, and put right by what it says, whatever was guessed since gone
// through again. Nothing else is guessed, and a guess touches nothing.
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <set>

#include "forge/net/link.hpp"
#include "forge/net/messages.hpp"

struct LFPhysics;

namespace forge::net {

class Remote : public Shown {
 public:
  /// `content`: folders to look in for the files the world is made of.
  /// `compute`: of the renderer that will draw it, for the water.
  /// `key`: what the server knows one by from an earlier time (key.hpp).
  Remote(std::unique_ptr<Link> link, std::string name, std::vector<std::filesystem::path> content, std::shared_ptr<Compute> compute = nullptr,
         Bytes key = {});
  ~Remote() override;

  enum class Stage { Greeting, Loading, Playing, Over };
  Stage stage() const { return stage_; }
  /// Why it is over.
  const std::string& failure() const { return failure_; }

  /// What `step` does while the picture of the water is not made yet. A test
  /// waits, for its water not to depend on how fast the machine is. To be set
  /// before the first step.
  LateWater lateWater = LateWater::Lag;

  /// Every 1/60 s, a little sooner or later by `pace`: what came goes in, one
  /// goes on by `input`, and it says what is to be seen changed. The answer is
  /// good until the next call.
  const Changes& step(const Input& input);
  /// How much faster than 1 to call `step`, for one's inputs to be there in
  /// time and not wait long.
  double pace() const { return pace_; }
  /// Sent at once, and answered in the changes of a later step.
  uint32_t ask(const Action& action);
  /// Who one is, once there.
  EntityId you() const { return you_; }

  struct Report {
    /// The newest tick heard of, and the one that is shown.
    Tick heard = 0;
    double shown = 0;
    /// Inputs that are guessed and not confirmed, and that wait over there.
    uint32_t ahead = 0, waiting = 0;
    /// How far off the last guess was, and the worst one, m.
    double off = 0, worst = 0;
    /// How often it was off by more than a centimetre.
    uint32_t corrections = 0;
    uint64_t received = 0;
    uint32_t packets = 0;
    /// Authoritative states kept for oneself and loose tracks visited last tick.
    size_t ownSnapshots = 0, looseVisited = 0;
  };
  Report report() const;
  /// The newest that was heard of it, not what is shown.
  std::optional<LooseState> heard(EntityId loose) const;

  Tick tick() const override { return ticks_; }
  const WorldSettings& settings() const override { return settings_; }
  std::vector<EntityId> everything() const override;
  std::vector<EntityId> machines() const override;
  std::optional<Thing> thing(EntityId id) const override;
  std::optional<LooseState> loose(EntityId id) const override;
  std::optional<PlayerState> player(EntityId id) const override;
  std::optional<MachineState> machine(EntityId id) const override;
  std::optional<GroundSpec> groundSpec() const override;
  std::shared_ptr<const LFCmsPlanet> planet() const override;
  bool writeCuts(const std::filesystem::path& file, std::string& error) const override;
  std::optional<double> sea() const override { return sea_; }
  const std::optional<Sky>& sky() const override { return sky_; }
  double skyTime(double between = 1) const override;
  WaterLook waterLook() override;
  void lookFrom(DVec3 eye) override;
  WaterReport water() const override;
  Hit cast(DVec3 origin, Vec3 ray) const override;
  std::optional<DVec3> groundAlong(DVec3 origin, Vec3 direction) const override;

 private:
  /// What was heard of something that moves, oldest first.
  template <class S>
  struct Track {
    struct At {
      double tick;
      S state;
    };
    std::deque<At> heard;
    S shown{};
    bool told = false;
    void hear(Tick tick, const S& state, bool latestOnly = false);
    bool show(double tick, S& out);
  };
  struct Body;
  struct Me;
  struct Copy;  // of the ground, and what is solid

  void fail(std::string why);
  void sure(const Bytes& message);
  void fresh(const Bytes& packet);
  void begin(const Welcome& welcome);
  void load();
  void loaded();
  void add(const Added& added);
  void take(EntityId id);
  void correct(const Fresh& head);
  void walk(const Input& input);
  void place(EntityId id, const LooseState& state);
  void embody(EntityId id);
  void show();
  void flow();
  Vec3 up(DVec3 at) const;

  std::unique_ptr<Link> link_;
  std::vector<std::filesystem::path> content_;
  std::shared_ptr<Compute> compute_;
  Stage stage_ = Stage::Greeting;
  std::string failure_;

  WorldSettings settings_;
  std::optional<double> sea_;
  std::optional<Sky> sky_;
  Welcome welcome_;
  /// What was dug, and the levels of the lakes, as far as they came.
  Bytes parts_;
  /// Of the rivers, not shown yet.
  std::optional<Bytes> rivers_;
  std::vector<Bytes> levels_;
  std::filesystem::path scratch_;
  std::unique_ptr<Copy> copy_;
  std::future<std::string> loading_;
  bool whole_ = false;
  /// Dug, and to be done as soon as nothing reads the ground.
  std::vector<Cut> digs_;
  /// The lakes do not know yet of what was dug.
  bool unfollowed_ = false;
  /// The water is to be looked at again on the new ground.
  bool look_ = false;
  /// Of when each tile of the water is that was heard of.
  std::map<uint64_t, Tick> tiles_;

  std::map<EntityId, Thing> things_;
  std::map<EntityId, Track<LooseState>> loose_;
  /// A track leaves after its last pose is shown, unless carried locally.
  std::set<EntityId> moving_;
  std::map<EntityId, Track<PlayerState>> players_;
  std::map<EntityId, std::pair<Tick, MachineState>> machines_;
  Changes changes_, next_;
  Tick ticks_ = 0;

  EntityId you_;
  std::unique_ptr<Me> me_;
  uint32_t asked_ = 0;

  Seen seen_;
  uint32_t sequence_ = 0;
  uint64_t got_ = 0;
  Tick newest_ = 0, corrected_ = 0;
  double now_ = 0;  ///< what the time is over there, as far as heard
  double pace_ = 1, waiting_ = 3;
  uint32_t quiet_ = 0;
  Report report_;
};

}  // namespace forge::net
