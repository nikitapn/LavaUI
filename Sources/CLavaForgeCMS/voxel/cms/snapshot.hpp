#pragma once

#include "voxel/cms/field.hpp"

namespace cms {

// Addresses on disk describe the authored tree, independent of recycled node
// IDs, the active cut and GPU slots. See docs/forge-voxel-paging.md.
struct SnapshotBrick {
  u8 depth;
  LatticeIndex index;
  Brick data;
};

class SnapshotIndex {
public:
  struct Page {
    LatticeIndex first, last; // inclusive Morton interval in maximum-depth bricks
    u64 offset;
    u32 storedBytes, decodedBytes, brickCount, checksum;
  };

  // Only metadata is read at open. Use a separate stream per concurrent reader.
  explicit SnapshotIndex(std::istream& in);
  float extent() const { return extent_; }
  int depth() const { return depth_; }
  Scene scene() const { return scene_; }
  const std::vector<Page>& pages() const { return pages_; }

  // A page can span holes in the sparse tree. Confirm ownership after reading.
  std::optional<size_t> pageFor(LatticeIndex finestBrick) const;
  std::vector<SnapshotBrick> readPage(std::istream& in, size_t page) const;

private:
  float extent_;
  int depth_;
  Scene scene_;
  std::vector<Page> pages_;
};

} // namespace cms
