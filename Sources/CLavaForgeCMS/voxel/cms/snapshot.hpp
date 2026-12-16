#pragma once

#include "voxel/cms/field.hpp"

#include "voxel/cms/page_cache.hpp"

#include <span>

namespace cms {

// One complete generation of an edit file.
struct SnapshotRoot {
  u64 generation = 0, indexOffset = 0, indexBytes = 0, end = 0, indexChecksum = 0;
};

// Addresses on disk describe the authored tree, independent of recycled node
// IDs, the active cut and GPU slots. See docs/forge-voxel-paging.md.
struct SnapshotBrick {
  u8 depth;
  LatticeIndex index;
  Brick data;
};

// A v5 edit overlay. Opening reads the header, page directories and edit
// tree, which together locate every authored brick and every derived
// ancestor without touching a payload.
//
// Derived pages hold the ancestors of the edits, exactly as the field would
// derive them from the fine edits and the sources. They let a distant cut read
// one coarse brick instead of every fine page below it. They carry no user
// data: a writer may omit them and a reader may ignore them.
class SnapshotIndex {
public:
  struct Page {
    u64 offset;
    u32 storedBytes, decodedBytes, brickCount;
    u64 checksum;
    u32 firstEdit; // computed on open: index into edits() or derived()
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
  // The generation opened and the file's logical end in it.
  u64 generation() const { return generation_; }
  u64 end() const { return end_; }
  float extent() const { return identity_.extent; }
  int depth() const { return identity_.brickDepth; }
  const std::vector<Page>& pages() const { return pages_; }
  const std::vector<Edit>& edits() const { return edits_; }
  // Branch nodes of the edit tree in pre-order. Empty when the file stores
  // no derived pages.
  const std::vector<Page>& derivedPages() const { return derivedPages_; }
  const std::vector<Edit>& derived() const { return derived_; }

  // The edit covering a maximum-depth brick, if any. Exact: untouched space
  // between two edits of one page reports no edit.
  std::optional<size_t> find(LatticeIndex finestBrick) const;
  std::optional<size_t> pageFor(LatticeIndex finestBrick) const {
    const auto edit = find(finestBrick);
    return edit ? std::optional<size_t>(edits_[*edit].page) : std::nullopt;
  }
  // The File overloads are thread-safe.
  std::vector<SnapshotBrick> readPage(std::istream& in, size_t page) const;
  std::vector<SnapshotBrick> readPage(const page::File& file, size_t page) const;
  // Includes each brick's hidden crossing counts.
  std::vector<SnapshotBrick> readDerivedPage(const page::File& file, size_t page) const;

private:
  void open(std::istream& in, u64 size, const SnapshotRoot& root);
  std::vector<SnapshotBrick> decodePage(const std::vector<u8>& bytes, size_t page, bool derived) const;
  SourceIdentity identity_{};
  u64 generation_ = 0, end_ = 0;
  std::vector<Page> pages_, derivedPages_;
  std::vector<Edit> edits_, derived_;
};

// For diagnostics: the terrain and recipe IDs as hex, the evaluator, extent
// and depth.
std::string describe(const SourceIdentity& id);

} // namespace cms
