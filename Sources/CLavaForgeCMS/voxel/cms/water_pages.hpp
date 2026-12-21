#pragma once

#include "voxel/cms/surface_flow.hpp"
#include "voxel/cms/volume_flow.hpp"
#include "voxel/cms/page_io.hpp"

namespace cms {

// Each scene names an immutable root by its end offset. A torn append
// cannot replace the root the last published scene still references.
struct WaterPages {
  using Key = std::array<i32, 3>;
  struct Page {
    u32 kind;
    Key key;
    u32 raw;
    std::vector<u8> bytes;
    std::shared_ptr<page::File> file;
    u64 offset = 0, hash = 0;
    u32 stored = 0;
    std::vector<u8> read() const;
    std::vector<u8> decode() const;
  };
  std::vector<Page> pages;
  void add(u32 kind, Key key, const page::Writer& data);
  void capture(const VolumeFlow& flow);
  std::vector<Key> brickKeys() const; // level-0 bricks holding water or motion
  void park();
  void restore(VolumeFlow& flow) const;
  static constexpr u32 kHybridMeta = 5;
  static constexpr u32 kHybridTile = 6;
  static constexpr u32 kPipeState = 7;
  bool hasHybrid() const;
  void checkHybrid(double spacing, bool planet) const;
  void checkVolume(double spacing, double quantum, double lifetime) const;
  void capture(const WaterState& state, const std::optional<SurfaceFlow>& surface);
  void restore(WaterState& state, std::optional<SurfaceFlow>& surface) const;
  u64 commit(const std::string& path, u64 previousEnd, const std::string& edits) const;
  static WaterPages open(const std::string& path, u64 end, const std::string& edits);
};

} // namespace cms
