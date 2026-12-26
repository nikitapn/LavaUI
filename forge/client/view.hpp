#pragma once
// A world as somebody sees it. It is told what changes and keeps what it needs
// to draw all of it: the simulation is asked only what something new is, so
// that a world which is somewhere else can be shown the same way.
#include <array>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "forge/client/figure.hpp"
#include "forge/client/held.hpp"
#include "forge/client/ground_view.hpp"
#include "forge/client/part_models.hpp"
#include "forge/client/screen_view.hpp"
#include "forge/client/ship_model.hpp"
#include "forge/client/water_view.hpp"

namespace forge {

class View {
 public:
  /// On the GPU of `renderNode` (/dev/dri/...), into buffers of the first of
  /// `modifiers` that it can.
  static std::unique_ptr<View> open(const std::string& renderNode, const std::vector<uint64_t>& modifiers, bool rayTracing, std::string& error);
  ~View();
  View(const View&) = delete;
  View& operator=(const View&) = delete;

  LFRenderer* renderer() const { return renderer_; }
  std::string device() const { return lf_renderer_device_name(renderer_); }
  /// For the worlds it is to show. They have to be gone before it is.
  std::shared_ptr<Compute> compute() const { return compute_; }

  /// Another world, as it is now, or none. False with a reason when its
  /// ground cannot be drawn; the rest of it is.
  bool show(Shown* world, const Camera& from, std::string& error);
  /// After each of its ticks.
  void apply(const Changes& changes);

  /// What is about to be built, and lines to help: seen through nothing.
  struct Ghost {
    struct Line {
      DVec3 from, to;
      Vec3 color;
    };
    Grid grid{};
    WorldId on = 0;
    std::vector<Piece> pieces;
    Vec3 color;
    std::vector<Line> lines;
    /// Seen through whatever is before them.
    std::vector<Line> over{};
  };
  struct Shot {
    Camera camera;
    /// How much of a tick has passed since the last one, 0 to 1.
    float between = 1;
    /// Whose eyes these are: not drawn.
    EntityId self;
    /// Who looks, and wears what the figure came with. Others have shirts of
    /// other colours. Nobody: all are dressed alike.
    EntityId mine{};
    uint32_t width = 0, height = 0;
    ScreenView::Touch touch{};
    const Ghost* ghost = nullptr;
    /// What they have in their hands.
    const Held* held = nullptr;
    /// Over flat ground, which has no sky: the light that is there to see by.
    bool studio = true;
    /// By another camera than the one before, at the same moment: what is loaded
    /// and how finely is left to that one, and nothing moves on.
    bool aside = false;
    /// Instead of what is usual, with nothing behind if it is so.
    std::optional<Lens> lens{};
  };
  /// Into a buffer of a target of the renderer. What lf_renderer_draw_target
  /// gives back: a sync_file, -1 when it waited, -2 when it failed.
  int draw(uint32_t target, uint32_t index, const Shot& shot);
  /// The picture round everything, where no sky is: an .hdr, a folder of six
  /// pictures, or nothing. False with the reason, and then it is as before.
  bool surround(const std::string& file, std::string& error);
  /// How fine the ground of a world is drawn (GroundView::coarse).
  void coarse(WorldId on, float pixels);
  /// Lines over a world that show how it is made, of whatever is shown from
  /// now on.
  struct Marks {
    bool bricks = false, octree = false, water = false;
  };
  void mark(WorldId on, Marks what) { marked_[on] = what; }
  /// Null without any that is looked at.
  const LFCmsStats* groundStats(WorldId on) const { return on < sides_.size() && sides_[on].ground ? &sides_[on].ground->stats() : nullptr; }
  /// What scripts do to things, for the pictures to come: where they are seen
  /// instead, and how. Who is not named is as it is. A loose thing is where it
  /// lies, whatever a script says.
  struct Played {
    Pose pose;
    Vec3 sides{1, 1, 1};
    std::array<float, 4> color{1, 1, 1, 1};
    /// Colour, bumps, metal and rough, glow: of the renderer, -1 for its own.
    std::array<int32_t, 4> textures{-1, -1, -1, -1};
    friend bool operator==(const Played&, const Played&) = default;
  };
  void play(std::map<EntityId, Played> all);
  const std::map<EntityId, Played>& played() const { return played_; }
  /// Of a lava lamp: one of its clips, to look at (LavaLamp::show).
  void show(EntityId lamp, LavaLamp::Show how, const std::string& clip, float time);
  /// None while nobody looks at one.
  std::optional<LavaLamp::At> playing(EntityId lamp) const;

  /// Between the last two ticks.
  Pose poseOf(EntityId loose, float between) const;
  DVec3 feetOf(EntityId player, float between) const;
  /// Nothing newer is on its way to what is drawn.
  bool settled() const;
  /// Of the world it was last drawn from.
  uint32_t groundChunks() const;
  /// How many other worlds were in the last picture by a picture of their own.
  uint32_t worldPictures() const { return pictured_; }

 private:
  explicit View(LFRenderer* renderer) : renderer_(renderer), screens_(std::make_unique<ScreenView>(renderer)) {}
  /// One of the worlds. What stands still there the renderer keeps.
  struct Side {
    std::unique_ptr<GroundView> ground;
    std::unique_ptr<WaterView> water;
    std::map<EntityId, uint32_t> standing;
    /// Seen, so that there is a view of its ground if it has any.
    bool met = false, drawn = false;
    float pixels = GroundView::kError;
    /// Where its detail is chosen for, while it is only in the sky.
    DVec3 detailFrom;
  };
  /// Another world as the eye sees it in the sky: from where in that one's own
  /// space, and which way it looks to have it ahead.
  struct Far {
    WorldId on = 0;
    int body = 0;
    DVec3 place;
    Camera camera;
    /// The picture's right where the eye is, the way to it, and the tangent of
    /// half its field of view.
    DVec3 right, ahead;
    double half = 0, away = 0;
  };
  /// What shines on a world, and what of a sky is over it.
  struct Look {
    LFSky sky;
    std::vector<LFLight> lights;
    /// How much of the sun shows at its ground, which is not what does at the eye.
    float sunShown = 1;
    std::vector<int> bodies;
  };
  struct LooseLook {
    Vec3 middle, size;
    LooseState before, now;
    Tick moved = 0;
    bool ship = false;
    std::optional<Guise> guise{};
    uint32_t material = 0;
  };
  struct WaxLook {
    WaxSpec is;
    WorldId on = 0;
    uint32_t volume = 0;
    std::optional<LavaLamp> lamp{};
    std::vector<LFBlob> blobs{};
    bool fresh = true;
  };
  /// What stands still and is seen through, which the renderer does not keep.
  struct Pane {
    Pose pose;
    Guise guise;
    WorldId on = 0;
    /// Of a model that has pictures on it.
    uint32_t material = 0;
  };
  /// A mesh of a file, and what of the file's pictures is on it, -1 for none.
  struct ModelLook {
    uint32_t mesh = 0;
    int32_t albedo = -1, bumps = -1, metal = -1, glow = -1;
    float bumpiness = 1;
    bool unlit = false;
    bool plain() const { return albedo < 0 && bumps < 0 && metal < 0 && glow < 0 && !unlit; }
  };
  struct Shining {
    LightSpec is;
    WorldId on = 0;
  };
  struct PersonLook {
    PlayerState before, now;
    Tick moved = 0;
    /// At the tick before, and now.
    Stride stepped, stride;
  };
  struct LampLook {
    DVec3 at;
    WorldId on = 0;
    float level = 0;
    bool lit = true;
    bool glows = true;  ///< or it is a device, which only draws
    bool part = false;  ///< which has its model
  };
  struct Wire {
    CableSpec is;
    WorldId on = 0;
    /// Between poles there are as many as both have insulators, once both are
    /// known to be there.
    std::vector<std::pair<DVec3, DVec3>> lines{};
    bool whole = false;
  };
  void clear();
  void meet(EntityId id);
  void hang(Wire& wire) const;
  /// A round bar from one place to another, as the eye has them.
  LFInstance bar(Vec3 from, Vec3 to, float radius) const;
  void hang(const Wire& wire, DVec3 eye, float pixel, std::vector<LFInstance>& into) const;
  void forget(EntityId id);
  void box(const Pose& pose, Vec3 size, Vec3 color, float emissive, DVec3 eye, std::vector<LFInstance>& into) const;
  const ModelLook* model(const Guise& guise);
  uint32_t materialOf(const Guise& guise, const std::array<int32_t, 4>& instead = {-1, -1, -1, -1});
  uint32_t shapeOf(const MeshSpec& from);
  void dressed(const Pose& pose, const Guise& guise, DVec3 eye, std::vector<LFInstance>& into, uint32_t material = 0) const;
  void drop(WaxLook& wax);
  void wax(DVec3 eye, WorldId on, double now, bool aside, std::vector<LFVolume>& volumes, std::vector<LFLight>& lights);
  void person(EntityId id, const PersonLook& who, bool mine, float between, DVec3 eye, std::vector<LFInstance>& into) const;
  void ship(const Pose& pose, const ShipState& state, const Surface& paint, double now, DVec3 eye, std::vector<LFInstance>& into, std::vector<LFLight>& lights) const;
  std::optional<Look> look(WorldId on, DVec3 eye, double time) const;
  std::vector<Far> others(const Shot& shot, double time) const;
  void picture(uint32_t index, const Far& far, double time, double now, float pixel, Look& into);
  Side& side(WorldId on, DVec3 eye, std::string& error);
  void origin(WorldId on, DVec3 eye) const;
  Vec3 up(DVec3 at, WorldId on) const;

  LFRenderer* renderer_;
  std::shared_ptr<Compute> compute_;
  std::unique_ptr<ScreenView> screens_;
  uint32_t cube_ = 0;
  Figure figure_;
  std::array<uint32_t, kShipPieces> ship_{};

  Shown* world_ = nullptr;
  std::vector<Side> sides_;
  std::map<WorldId, Marks> marked_;
  WorldId from_ = 0;
  std::string surrounding_;
  std::array<uint32_t, LF_MAX_PICTURES> pictureSizes_{};
  uint32_t pictured_ = 0, frame_ = 0;
  Tick tick_ = 0;
  Vec3 sun_{0, 1, 0};
  std::map<EntityId, LooseLook> loose_;
  std::map<EntityId, Pane> panes_;
  std::map<EntityId, Played> played_;
  std::map<EntityId, WaxLook> waxes_;
  /// Taken away in this tick: who comes in its place goes on as it was.
  std::vector<WaxLook> gone_;
  double waxTime_ = 0;
  /// By file: its meshes, and the pictures it has, as colours and as numbers.
  struct ModelFile {
    std::vector<ModelLook> meshes;
    std::vector<int32_t> textures;
  };
  std::map<std::string, ModelFile> files_;
  std::map<EntityId, Shining> shining_;
  std::map<EntityId, PersonLook> people_;
  std::map<EntityId, LampLook> lamps_;
  struct GateLook {
    GateSpec spec;
    WorldId on = 0;
    float open = 0;
    bool part = false;
  };
  std::map<EntityId, GateLook> gates_;
  std::map<EntityId, Wire> wires_;

  // What is built. What of it never moves is in the group of its piece.
  struct Drawn {
    uint32_t mesh;
    ModelPiece::Moves moves;
    Vec3 pivot, color;
    float metallic, roughness, grow;
  };
  struct Model {
    std::vector<Drawn> pieces;
    bool blocks = false, moves = false;
    float travel = 0;  ///< of its panel, m
    float drills = 0;  ///< how fast it goes down, m/s
  };
  /// A part of which something moves or shines.
  struct Working {
    PartRef part;
    /// Its first cell's middle.
    Pose pose;
    const Model* model;
    WorldId on;
  };
  struct Rotor {
    double at = 0;
    float angle = 0, speed = 0;
    /// Of a drill: how deep it is, m, and how far down what hangs there is.
    double depth = -1;
    float hangs = 0;
    /// Of a thumper: when its weight fell last, and where its ears lie.
    double fell = -1e9;
    std::vector<DVec3> ears;
    /// Of a solar panel: how far over it leans.
    float leans = 0;
  };
  /// Turns one to the sun, or flat at night.
  void follow(Rotor& r, const Pose& pose, WorldId on, bool runs, double now) const;
  /// Where the hook of a drill is, m under the wheel.
  float hoist(const PartRef& part, const MachineState& s, double now, float grow, float speed);
  struct WellLook {
    DVec3 at;
    WorldId on = 0;
  };
  std::map<EntityId, WellLook> wells_;
  /// Of this picture, for what they light up.
  struct Flare {
    DVec3 at;
    WorldId on;
    float high;
    float reach = 30;
  };
  std::vector<Flare> flares_;
  /// Puffs that rise, swell and cool.
  void flame(Vec3 at, const Quat& turn, float high, int puffs, double now, std::vector<LFInstance>& into) const;
  void smoke(Vec3 at, const Quat& turn, float wide, float high, int puffs, double now, std::vector<LFInstance>& into) const;
  /// Fires come up and die down.
  struct FireLook {
    DVec3 at;
    WorldId on = 0;
    float size = 1;
    double from = 0, seen = 0;
  };
  std::map<std::array<int64_t, 4>, FireLook> fires_;
  void blaze(DVec3 eye, WorldId on, double now, std::vector<LFInstance>& into);
  /// The weight of a thumper, its dust, and the line of its ears. How long the rope is, m.
  float thump(const PartRef& part, const Pose& pose, const MachineState& s, WorldId on, DVec3 eye, double now, std::vector<LFInstance>& into);
  /// Oil that nobody holds back.
  void gush(const WellLook& well, float flow, bool burns, double now, DVec3 eye, std::vector<LFInstance>& into) const;
  /// Of these parts, once.
  void learn(const std::shared_ptr<const Parts>& parts);
  void unlearn();
  void build(EntityId id, const PiecesSpec& pieces, WorldId on);
  void work(DVec3 eye, WorldId on, double now, const ScreenView::Touch& touch, std::vector<LFInstance>& into);
  static LFInstance instance(const Drawn& piece, const Pose& part, DVec3 eye);
  std::shared_ptr<const Parts> learned_;
  std::map<std::string, Model, std::less<>> models_;
  std::array<uint32_t, kBlockMaterials> blockMaterials_{};
  std::array<int32_t, 2 * kBlockMaterials> blockTextures_{};
  std::map<EntityId, std::vector<uint32_t>> merged_;
  std::map<EntityId, std::vector<Working>> working_;
  std::map<std::pair<uint32_t, uint32_t>, Rotor> rotors_;
  HeldView held_;
  uint32_t crate_ = 0, ball_ = 0, sheet_ = 0, wire_ = 0;
};

}  // namespace forge
