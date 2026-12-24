#pragma once
// The terrain of a world: a CMS volume nobody looks at, and the blocks of
// triangles round whatever moves that make it solid.
#include <map>
#include <memory>
#include <span>
#include <string>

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
  /// Digs a ball out of it, or fills one in. Nobody may be reading the volume.
  Box cut(DVec3 at, float radius, bool add);
  bool solid(DVec3 at) const;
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
};

/// Boxes as triangles, seen from outside.
LFPhysicsMesh* meshOf(std::span<const BlocksSpec::Block> blocks);

}  // namespace forge
