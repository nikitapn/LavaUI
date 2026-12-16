// Edit overlays bound to their sources. The layout is in snapshot.cpp and
// docs/forge-voxel-paging.md. Only the current revision is supported: older
// snapshots, including baked fields, are reported instead of migrated.

#include "voxel/cms/snapshot.hpp"
#include "snapshot_io.hpp"
#include "edit_pages.hpp"
#include "parallel.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <istream>
#include <libgen.h>
#include <ostream>
#include <stdexcept>
#include <unistd.h>

namespace cms {

size_t BrickField::save(std::ostream& out) const {
  EditPages::Batch batch(pages_.get(), workerCount());
  return snapshot::save(out, *this);
}

namespace {

void fail(const std::string& what) {
  throw std::runtime_error("CMS edits: " + what + ": " + std::strerror(errno));
}

struct Descriptor {
  int fd;
  explicit Descriptor(int fd) : fd(fd) {}
  ~Descriptor() { if (fd >= 0) ::close(fd); }
};

void writeAt(int fd, u64 offset, std::span<const u8> bytes) {
  while (!bytes.empty()) {
    const ssize_t n = ::pwrite(fd, bytes.data(), bytes.size(), off_t(offset));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) fail("write failed");
    bytes = bytes.subspan(size_t(n));
    offset += u64(n);
  }
}

// Data first, then the root that names it, each made durable before the
// next step, so a crash at any point leaves some complete generation.
void durable(int fd) {
  if (::fdatasync(fd) != 0) fail("sync failed");
}

std::shared_ptr<const SnapshotIndex> readIndex(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("CMS edits: could not open " + path);
  return std::make_shared<SnapshotIndex>(in);
}

} // namespace

BrickField::CommitResult BrickField::commit(const std::string& path, const CommitOptions& options) {
  if (!generated()) throw std::logic_error("CMS edits need a generated field; baked fields cannot be saved");
  if (!identity_) throw std::logic_error("CMS edits need identified sources; custom generators cannot be saved");
  EditPages::Batch batch(pages_.get(), workerCount());
  const auto stage = [&](std::string_view name) {
    if (options.interrupt) options.interrupt(name);
  };
  // Split a write so tests can stop halfway through it.
  const auto write = [&](int fd, u64 offset, std::span<const u8> bytes, std::string_view torn) {
    if (options.interrupt && bytes.size() > 1) {
      writeAt(fd, offset, bytes.first(bytes.size() / 2));
      stage(torn);
      writeAt(fd, offset + bytes.size() / 2, bytes.subspan(bytes.size() / 2));
    } else {
      writeAt(fd, offset, bytes);
    }
  };

  const bool same = pages_ && pages_->file() && pages_->index() && pages_->file()->sameFile(path);
  if (same && !options.compact) {
    const auto old = pages_->index();
    std::vector<u8> body;
    auto planned = snapshot::writeBody(*this, old->end(), old.get(), pages_.get(),
                                       [&](std::span<const u8> b) { body.insert(body.end(), b.begin(), b.end()); });
    // Rewrite once the file is mostly obsolete pages and indexes.
    const bool compactNow = planned.root.end > (1u << 20) && planned.root.end > 2 * planned.liveBytes;
    if (!compactNow) {
      Descriptor file(::open(path.c_str(), O_RDWR | O_CLOEXEC));
      if (file.fd < 0) fail("could not open " + path);
      // Anything past the published end is an interrupted append.
      if (::ftruncate(file.fd, off_t(old->end())) != 0) fail("could not truncate " + path);
      write(file.fd, old->end(), body, "data-torn");
      stage("data-written");
      durable(file.fd);
      stage("data-synced");
      planned.root.generation = old->generation() + 1;
      const auto head = snapshot::header(*identity_);
      const auto root = snapshot::slot(head, planned.root);
      write(file.fd, snapshot::kSlotOffset[planned.root.generation % 2], root, "root-torn");
      stage("root-written");
      durable(file.fd);
      stage("root-synced");
      rebindFile(pages_->file(), readIndex(path), true);
      return {body.size(), planned.root.generation, true};
    }
  }

  // A complete file beside the target. The rename publishes it whole, and an
  // open field keeps reading the replaced inode until it rebinds.
  std::string temp = path + ".XXXXXX";
  {
    Descriptor file(::mkstemp(temp.data()));
    if (file.fd < 0) fail("could not create a temporary file beside " + path);
  }
  u64 bytes = 0;
  try {
    {
      std::ofstream out(temp, std::ios::binary | std::ios::trunc);
      if (!out) fail("could not open " + temp);
      bytes = snapshot::save(out, *this);
      out.close();
      if (!out) fail("could not write " + temp);
    }
    stage("temp-written");
    {
      Descriptor file(::open(temp.c_str(), O_RDONLY | O_CLOEXEC));
      if (file.fd < 0 || ::fsync(file.fd) != 0) fail("could not sync " + temp);
    }
    stage("temp-synced");
    if (std::rename(temp.c_str(), path.c_str()) != 0) fail("could not replace " + path);
  } catch (...) {
    std::remove(temp.c_str());
    throw;
  }
  {
    std::string dir = path;
    Descriptor parent(::open(::dirname(dir.data()), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (parent.fd >= 0) ::fsync(parent.fd);
  }
  stage("renamed");
  rebindFile(std::make_shared<page::File>(path), readIndex(path), false);
  return {bytes, 1, false};
}

void BrickField::rebindFile(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index,
                            bool sameFile) {
  if (!pages_) pages_ = std::make_unique<EditPages>();
  pages_->rebind(file, index, sameFile);
  const auto walk = [&](const SnapshotIndex::Edit& e) {
    u32 node = 0;
    for (int bit = e.depth - 1; bit >= 0; --bit) node = nodes_[node].child0 + e.index.octant(bit);
    return node;
  };
  // Every edit is now clean on disk: resident copies can be released and
  // spill records are freed.
  for (const auto& e : index->edits()) pages_->bind(walk(e), e.page, e.slot);
  for (const auto& d : index->derived()) pages_->bindDerived(walk(d), d.page, d.slot);
  trimEdits();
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
