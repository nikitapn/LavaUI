#pragma once

#include "voxel/cms/field.hpp"
#include "voxel/cms/snapshot.hpp"
#include "page_io.hpp"

#include <array>
#include <functional>

#include <bit>
#include <cstring>
#include <stdexcept>

namespace cms {
class EditPages;
}

namespace cms::snapshot {

using Root = SnapshotRoot;

constexpr char kMagic[4] = {'C', 'M', 'S', 'F'};
// Only the current revision is read. The tag exists for clear errors.
constexpr u32 kVersion = 5;

// XXH3-64 for pages, spill records and the index.
u64 checksum(std::span<const u8> bytes);

using page::Writer;
using page::Reader;

inline void writeMaterials(Writer& w, const std::vector<u8>& mats) {
  const u8 first = mats.empty() ? 0 : mats[0];
  bool uniform = true;
  for (u8 m : mats) {
    if (m != first) { uniform = false; break; }
  }
  if (uniform && first == 0) {
    w.put(u8(0));
  } else if (uniform) {
    w.put(u8(1));
    w.put(first);
  } else {
    w.put(u8(2));
    w.put(mats.data(), mats.size());
  }
}

inline void readMaterials(Reader& r, std::vector<u8>& mats) {
  switch (r.get<u8>()) {
    case 0: break;
    case 1: mats.assign(kBrickVol, r.get<u8>()); break;
    case 2:
      mats.resize(kBrickVol);
      r.get(mats.data(), mats.size());
      break;
    default: throw std::runtime_error("CMS edits: bad material mode");
  }
}

// Layout: a 64-byte header with the source identity, two 48-byte root slots,
// then pages and indexes in any order. A root names one index and the
// logical end of the file; anything past it is an interrupted append.
constexpr u64 kSlotOffset[2] = {64, 112};
constexpr u64 kSlotBytes = 48;
constexpr u64 kDataStart = 160;

std::vector<u8> header(const SourceIdentity& id);
std::array<u8, kSlotBytes> slot(std::span<const u8> header, const Root& root);

struct Body {
  Root root;      // generation left for the caller
  u64 liveBytes;  // header, roots, referenced pages and the index
};
using Emit = std::function<void(std::span<const u8>)>;
// Pages and index for the field, written from file offset `base`. With an
// old index and the field's page addresses, clean pages are referenced
// instead of written again.
Body writeBody(const BrickField& field, u64 base, const SnapshotIndex* old, const EditPages* pages,
               const Emit& emit);
// A complete, compact file in generation 1.
size_t save(std::ostream& out, const BrickField& field);

} // namespace cms::snapshot
