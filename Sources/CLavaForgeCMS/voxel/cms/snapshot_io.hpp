#pragma once

#include "voxel/cms/field.hpp"
#include "page_io.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace cms::snapshot {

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

size_t save(std::ostream& out, const BrickField& field);

} // namespace cms::snapshot
