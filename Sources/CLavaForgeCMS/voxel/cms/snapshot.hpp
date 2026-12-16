#pragma once

#include "voxel/cms/field.hpp"

#include <span>

namespace cms {

// Addresses on disk describe the authored tree, independent of recycled node
// IDs, the active cut and GPU slots. See docs/forge-voxel-paging.md.
struct SnapshotBrick {
  u8 depth;
  LatticeIndex index;
  Brick data;
};

// A v5 edit overlay. Opening reads the header, page directory and edit tree,
// which together locate every authored brick without touching a payload.
class SnapshotIndex {
public:
  struct Page {
    u64 offset;
    u32 storedBytes, decodedBytes, brickCount;
    u64 checksum;
    u32 firstEdit; // derived: index into edits()
  };
  // Pre-order of the edit tree, which is also Morton order of each edit's
  // first maximum-depth brick. Page records follow the same order.
  struct Edit {
    LatticeIndex index; // at `depth`
    u8 depth;
    u32 page, slot;
  };

  // Use a separate stream per concurrent reader.
  explicit SnapshotIndex(std::istream& in);
  const SourceIdentity& identity() const { return identity_; }
  float extent() const { return identity_.extent; }
  int depth() const { return identity_.brickDepth; }
  const std::vector<Page>& pages() const { return pages_; }
  const std::vector<Edit>& edits() const { return edits_; }

  // The edit covering a maximum-depth brick, if any. Exact: untouched space
  // between two edits of one page reports no edit.
  std::optional<size_t> find(LatticeIndex finestBrick) const;
  std::optional<size_t> pageFor(LatticeIndex finestBrick) const {
    const auto edit = find(finestBrick);
    return edit ? std::optional<size_t>(edits_[*edit].page) : std::nullopt;
  }
  std::vector<SnapshotBrick> readPage(std::istream& in, size_t page) const;

private:
  SourceIdentity identity_{};
  std::vector<Page> pages_;
  std::vector<Edit> edits_;
};

// For diagnostics: the terrain and recipe IDs as hex, the evaluator, extent
// and depth.
std::string describe(const SourceIdentity& id);

} // namespace cms
