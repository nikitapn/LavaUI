// Edit overlays bound to their sources. The layout is in snapshot.cpp and
// docs/forge-voxel-paging.md. Only the current revision is supported: older
// snapshots, including baked fields, are reported instead of migrated.

#include "voxel/cms/snapshot.hpp"
#include "snapshot_io.hpp"
#include "edit_pages.hpp"
#include "parallel.hpp"

#include <fstream>
#include <istream>
#include <ostream>
#include <stdexcept>

namespace cms {

size_t BrickField::save(std::ostream& out) const {
  EditPages::Batch batch(pages_.get(), workerCount());
  return snapshot::save(out, *this);
}

void BrickField::loadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("CMS edits: could not open " + path);
  auto index = std::make_shared<SnapshotIndex>(in);
  attachFile(std::make_shared<page::File>(path), std::move(index));
}

void BrickField::attachFile(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index) {
  attach(nullptr, std::move(file), std::move(index));
}

void BrickField::load(std::istream& in) {
  attach(&in, nullptr, std::make_shared<SnapshotIndex>(in));
}

void BrickField::attach(std::istream* in, std::shared_ptr<const page::File> file,
                        std::shared_ptr<const SnapshotIndex> index) {
  // Edits own final samples of one particular base. Keep this field's sources
  // when they match. Otherwise only a built-in preset can be recreated here.
  BrickField f;
  f.budgetBytes_ = budgetBytes_;
  f.editBudgetBytes_ = editBudgetBytes_;
  const auto& id = index->identity();
  if (identity_ && *identity_ == id) {
    f.generate(generator_, id.extent, id.brickDepth);
    f.identity_ = identity_;
  } else if (const auto scene = builtinScene(id)) {
    f.generate(*scene, id.extent, id.brickDepth);
  } else {
    throw std::runtime_error("CMS edits were made for " + describe(id) + ", but the volume has " +
                             (identity_ ? describe(*identity_) : std::string("no identified sources")));
  }
  if (file) f.pages_ = std::make_unique<EditPages>(file, index);

  // The index alone gives exact authored paths, even with no payload resident.
  const auto& edits = index->edits();
  std::vector<u32> nodes;
  nodes.reserve(edits.size());
  for (const auto& edit : edits) {
    u32 node = 0;
    for (int bit = edit.depth - 1; bit >= 0; --bit) {
      f.nodes_[node].uniform = 0;
      if (f.nodes_[node].isLeaf()) f.expandGenerated(node);
      node = f.nodes_[node].child0 + edit.index.octant(bit);
    }
    f.nodes_[node].uniform = 0;
    f.setEdited(node, true);
    if (file) f.pages_->bind(node, edit.page, edit.slot);
    nodes.push_back(node);
  }
  // The tree is complete, so every branch node now exists.
  if (file) {
    for (const auto& ancestor : index->derived()) {
      u32 node = 0;
      for (int bit = ancestor.depth - 1; bit >= 0; --bit)
        node = f.nodes_[node].child0 + ancestor.index.octant(bit);
      f.pages_->bindDerived(node, ancestor.page, ancestor.slot);
    }
  }
  // A borrowed stream may not outlive this call. Materialise every edit.
  if (!file) {
    for (size_t page = 0; page < index->pages().size(); ++page) {
      u32 entry = index->pages()[page].firstEdit;
      for (auto& edit : index->readPage(*in, page)) {
        const u32 node = nodes[entry++];
        const u32 slot = f.attachBrick(node);
        f.bricks_[slot] = std::move(edit.data);
        f.bricks_[slot].owner = node;
        f.markChanged(node);
      }
    }
    // The positive shell can belong to a later page.
    for (const Brick& b : f.bricks_) f.refreshOccupancy(b.owner);
  }
  f.trimEdits();
  *this = std::move(f);
}

} // namespace cms
