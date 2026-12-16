#pragma once

#include "voxel/cms/field.hpp"
#include "page_io.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace cms::snapshot {

constexpr char kMagic[4] = {'C', 'M', 'S', 'F'};
constexpr u32 kPagedVersion = 4;


inline u32 fnv1a(const u8* p, size_t n, u32 h = 2166136261u) {
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
  return h;
}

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
    default: throw std::runtime_error("BrickField::load: bad material mode");
  }
}

size_t savePaged(std::ostream& out, const BrickField& field, Scene scene);

} // namespace cms::snapshot
