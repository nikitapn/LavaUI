#pragma once
// The terrain of a world: a CMS volume nobody looks at, and the blocks of
// triangles round whatever moves that make it solid.
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "forge/simulation.hpp"
#include "lava_forge_cms.h"
#include "lava_forge_physics.h"

namespace forge {

class Ground {
 public:
  /// `edits`: a file of what was dug, or empty.
  static std::unique_ptr<Ground> make(const GroundSpec& spec, const std::string& edits, LFPhysics* physics, std::string& error);
  ~Ground();
  Ground(const Ground&) = delete;
  Ground& operator=(const Ground&) = delete;

  LFCmsVolume* volume() const { return volume_; }
  /// Null when it is made from a recipe alone.
  const LFCmsPlanet* planet() const { return planet_.get(); }
  std::shared_ptr<const LFCmsPlanet> sharedPlanet() const { return planet_; }
  const GroundSpec& spec() const { return spec_; }
  /// 0 when it is flat.
  double radius() const { return lf_cms_planet_radius(volume_); }

  /// Something that needs what is within `need` of it now, and what is within
  /// `soon` before long.
  struct Anchor {
    DVec3 at;
    double need, soon;
  };
  /// Makes what is needed at once, and a little of the rest. How many blocks.
  uint32_t surround(std::span<const Anchor> anchors, Tick tick);
  /// The blocks something sleeps on stay: taking them away would wake it.
  void pin(DVec3 at, double reach);
  void unpin(DVec3 at, double reach);

  using Box = Aabb;
  /// Digs it out, or fills it in. Nobody may be reading the volume. What
  /// changed, or nothing when it is only painted, or there is nothing to take
  /// back.
  std::optional<Box> cut(const Cut& cut);
  bool solid(DVec3 at) const;
  /// Nobody filled it in or soiled it.
  bool natural(DVec3 at) const;
  /// Where a ray from anywhere meets it.
  std::optional<DVec3> along(DVec3 origin, Vec3 direction) const;

 private:
  struct Key {
    int32_t x, y, z;
    friend auto operator<=>(Key, Key) = default;
  };
  struct Block {
    LFPhysicsMesh* mesh = nullptr;
    uint64_t body = 0;
    uint32_t pins = 0;
    Tick used = 0;
  };
  Ground(const GroundSpec& spec, LFPhysics* physics) : spec_(spec), physics_(physics), volume_(lf_cms_create()) {}
  template <class F>
  void within(DVec3 at, double reach, F&& f) const;
  void fill(Key key, Block& block);
  void empty(Block& block);

  GroundSpec spec_;
  LFPhysics* physics_;
  LFCmsVolume* volume_;
  std::shared_ptr<const LFCmsPlanet> planet_;
  // In order, so that a world made again gives its bodies the same ids.
  std::map<Key, Block> blocks_;
  /// What each that can be taken back changed; nothing where one painted. Those
  /// to be kept are there as well, to be done again when one before them goes.
  struct Dug {
    std::optional<Box> box;
    std::optional<Cut> keep;
  };
  std::vector<Dug> dug_;
};

/// Boxes as triangles, seen from outside.
LFPhysicsMesh* meshOf(std::span<const BlocksSpec::Block> blocks);

}  // namespace forge
