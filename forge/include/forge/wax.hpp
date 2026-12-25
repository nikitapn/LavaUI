#pragma once
// A lava lamp: the wax in the glass of one, what drives it, and how it is seen
// to move. The rules of a world know what a lamp is and where, and nothing of
// its blobs: they touch nobody, so each who looks at one makes them up.
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "forge/math.hpp"

namespace forge {

struct Wax {
  /// The inside of the glass, in the lamp's own space: what is in the lowest
  /// part of it is over the coil.
  Vec3 lo{-0.58f, 0, -0.58f}, hi{0.58f, 2.16f, 0.58f};
  /// How finely it is drawn.
  std::array<uint32_t, 3> cells{40, 72, 40};
  /// 0 to 1: less makes blobs reach farther towards each other.
  float threshold = 0.25f;
  /// A lamp as one is seen to be (LavaLamp), or a fluid of particles that the
  /// renderer moves.
  bool lamp = true;
  /// The light under it.
  float bulb = 4.8f;
  /// For the fluid; the lamp goes by the first five and how the liquid holds it back.
  struct Drive {
    float heater = 0.85f, cooling = 0.95f, room = 0.1f, buoyancy = 3.2f;
    /// As warm as this it neither rises nor sinks.
    float crossover = 0.48f;
    float tension = 0.55f, hotDrag = 0.65f, viscosity = 2, liquidDrag = 1.1f, diffusion = 0.05f, cohesion = 0.45f;
    uint32_t steps = 2;
    friend bool operator==(const Drive&, const Drive&) = default;
  };
  Drive drive{};
  /// What rises out of the pool, as somebody drew it (LampClip); empty for
  /// what it does by itself. JSON, as scenes and the editor have it.
  std::string clips{};
  friend bool operator==(const Wax&, const Wax&) = default;
};

/// Bones with a time each, in the space of what rises: from where it does so on
/// the pool, and with half the width of the glass for a length.
struct LampClip {
  struct Bone {
    std::string name;
    std::vector<float> at;
    std::optional<std::vector<float>> to;
    float radius = 0;
    std::optional<float> endRadius;
    /// Four radii along it, instead of those.
    std::optional<std::vector<float>> profile;
    std::optional<float> squash, heat;
  };
  struct Key {
    float time = 0;
    /// "linear", or it goes smoothly.
    std::optional<std::string> ease;
    std::vector<Bone> bones;
  };
  /// It is a blob of its own from then on.
  struct Release {
    float time = 0;
    std::string bone;
    std::optional<bool> roll;
  };
  std::string name;
  std::optional<float> weight, duration;
  std::optional<std::vector<float>> scale;
  std::vector<Key> keys;
  std::optional<std::vector<Release>> releases;

  /// Between the keys that have it, in numbers.
  struct Pose {
    Vec3 at, to;
    std::array<float, 4> radii{};
    float squash = 1;
    std::optional<float> heat;
    float ball() const;
  };
  std::optional<Pose> pose(const std::string& bone, float t) const;
  std::vector<std::string> bones() const;
  float length() const;

  /// Nothing with a reason when they make no sense. No text is no clips.
  static std::optional<std::vector<LampClip>> read(const std::string& json, std::string& error);
};

/// What a surface is drawn round: a point, or from here to there, as thick as
/// the four radii say.
struct WaxBone {
  uint32_t id = 0;
  Vec3 from, to;
  std::array<float, 4> radii{};
  float squash = 1, glow = 0;
};

/// A lamp's wax as a handful of bodies: a neck that pinches off is thinner than
/// what a grid can show in time. The coil heats the middle of the pool until a
/// plume grows out of it, on a stem that thins until it snaps. A blob rises
/// while it is warmer than the crossover, against drag, trades its heat with
/// the liquid, hangs under the cap, sinks, and goes into the pool. None of the
/// wax is ever lost.
class LavaLamp {
 public:
  explicit LavaLamp(const Wax& wax, uint64_t seed = 1);
  /// At most a tenth of a second. With none it is drawn as it is asked to be.
  void step(float seconds);
  /// Goes on with what is set now; not with another glass.
  void set(const Wax& wax);
  bool fits(const Wax& wax) const { return wax.lo == wax_.lo && wax.hi == wax_.hi; }
  const std::vector<WaxBone>& bones() const { return drawn_; }

  /// Somebody looks at one clip: it is held at a time, or plays from there,
  /// once or over and over, or the lamp chooses again.
  enum class Show : uint8_t { Off, Hold, Once, Loop };
  void show(Show how, const std::string& clip, float time);
  Show shown() const { return show_; }
  struct At {
    std::string clip;
    float time;
  };
  std::optional<At> playing() const;

  /// Of all the wax, which nothing changes; how many blobs are free, and how
  /// high the pool stands.
  float volume() const;
  size_t blobs() const { return bodies_.size(); }
  float poolTop() const;
  /// How wide the glass is in there.
  float glass(float y) const;

 private:
  struct Body {
    uint32_t id = 0;
    Vec3 at, velocity;
    float volume = 0, heat = 0;
    /// How much higher than wide, and how fast that changes.
    float stretch = 1, stretching = 0;
    /// Since it let go, and how long it has lain against another one.
    float age = 100, touching = 0;
    bool merging = false;
    float across() const;
    float up() const;
  };
  struct Plume {
    Body head;
    uint32_t stem = 0;
    Vec3 base;
    float most = 0, height = 0;
  };
  /// What is left of a stem: it stands, most grow a knob that drips, and it
  /// goes back into the pool.
  struct Stump {
    enum class Does : uint8_t { Stands, Drips, Sinks } does = Does::Stands;
    uint32_t stem = 0, knob = 0;
    Vec3 base;
    float top = 0, tip = 0, foot = 0;
    /// As it was drawn when it snapped.
    float topThen = 0, tipThen = 0;
    float heat = 0, age = 0, stands = 0, knobVolume = 0, knobMost = 0, neck = 1;
  };
  struct Playing {
    LampClip clip;
    float t = 0;
    Vec3 base;
    float unit = 1;
    std::map<std::string, uint32_t> ids;
    std::set<std::string> released;
    float reserved = 0;
    std::map<std::string, Vec3> last;
  };

  float height() const { return wax_.hi.y - wax_.lo.y; }
  float half() const;
  Vec3 middle() const;
  /// Of a blob that nothing has happened to.
  float usual() const;
  float random(float lo, float hi);
  uint32_t number() { return std::exchange(next_, next_ + 4); }
  void pass(float h);
  void begin(const LampClip& clip, float t);
  void beginAny();
  float unitOf(const LampClip& clip);
  void end();
  void play(float h);
  void rise(float h);
  void leave(float h);
  void move(Body& b, float h);
  void contain(Body& b) const;
  void press(float h);
  Vec3 placeOf(Vec3 local) const { return Vec3{playing_->base.x, poolTop(), playing_->base.z} + local * playing_->unit; }
  float stemAt(const Plume& p, bool head) const;
  Body knobOf(const Stump& s) const;
  std::vector<WaxBone> wanted() const;

  Wax wax_;
  std::vector<LampClip> clips_;
  std::vector<Body> bodies_;
  float pool_ = 0, poolHeat_ = 0, coreHeat_ = 0;
  std::optional<Plume> plume_;
  std::optional<Stump> stump_;
  std::optional<Playing> playing_;
  Show show_ = Show::Off;
  uint64_t random_;
  uint32_t next_ = 16;
  /// As drawn: a bone keeps its number while it changes what it is of, and
  /// goes to where it should be, so that nothing jumps.
  std::vector<WaxBone> drawn_;
};

}  // namespace forge
