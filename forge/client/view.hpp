#pragma once
// A world as somebody sees it. It is told what changes and keeps what it needs
// to draw all of it: the simulation is asked only what something new is, so
// that a world which is somewhere else can be shown the same way.
#include <map>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "forge/client/ground_view.hpp"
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
  bool show(Shown* world, DVec3 eye, std::string& error);
  /// After each of its ticks.
  void apply(const Changes& changes);

  struct Shot {
    Camera camera;
    /// How much of a tick has passed since the last one, 0 to 1.
    float between = 1;
    /// Whose eyes these are: not drawn.
    EntityId self;
    uint32_t width = 0, height = 0;
  };
  /// Into a buffer of a target of the renderer. What lf_renderer_draw_target
  /// gives back: a sync_file, -1 when it waited, -2 when it failed.
  int draw(uint32_t target, uint32_t index, const Shot& shot);

  /// Between the last two ticks.
  Pose poseOf(EntityId loose, float between) const;
  DVec3 feetOf(EntityId player, float between) const;
  /// Nothing newer is on its way to what is drawn.
  bool settled() const { return (!ground_ || ground_->settled()) && water_->settled(); }
  uint32_t groundChunks() const { return ground_ ? ground_->chunks() : 0; }

 private:
  explicit View(LFRenderer* renderer) : renderer_(renderer) {}
  struct LooseLook {
    Vec3 middle, size;
    LooseState before, now;
    Tick moved = 0;
  };
  struct PersonLook {
    PlayerState before, now;
    Tick moved = 0;
  };
  struct LampLook {
    DVec3 at;
    float level = 0;
    bool on = true;
    bool glows = true;  ///< or it is a device, which only draws
  };
  struct Wire {
    DVec3 from, to;
  };
  void clear();
  void meet(EntityId id);
  void forget(EntityId id);
  void box(const Pose& pose, Vec3 size, Vec3 color, float emissive, DVec3 eye, std::vector<LFInstance>& into) const;
  void person(const PersonLook& who, float between, DVec3 eye, std::vector<LFInstance>& into) const;
  std::optional<LFSky> sky(DVec3 eye, float between, std::vector<LFLight>& lights) const;
  Vec3 up(DVec3 at) const;

  LFRenderer* renderer_;
  std::shared_ptr<Compute> compute_;
  uint32_t cube_ = 0;

  Shown* world_ = nullptr;
  std::unique_ptr<GroundView> ground_;
  std::unique_ptr<WaterView> water_;
  Tick tick_ = 0;
  Vec3 sun_{0, 1, 0};
  std::map<EntityId, LooseLook> loose_;
  std::map<EntityId, PersonLook> people_;
  std::map<EntityId, LampLook> lamps_;
  std::map<EntityId, Wire> wires_;
  /// What stands still, which the renderer keeps.
  std::map<EntityId, uint32_t> standing_;
};

}  // namespace forge
