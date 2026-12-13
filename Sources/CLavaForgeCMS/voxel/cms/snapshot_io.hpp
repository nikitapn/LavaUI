#pragma once

#include "voxel/cms/field.hpp"

#include <bit>
#include <cstring>
#include <stdexcept>

namespace cms::snapshot {

static_assert(std::endian::native == std::endian::little,
              "the snapshot is written as the in-memory bytes of little-endian scalars");

constexpr char kMagic[4] = {'C', 'M', 'S', 'F'};
constexpr u32 kPagedVersion = 4;


inline u32 fnv1a(const u8* p, size_t n, u32 h = 2166136261u) {
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
  return h;
}

struct Writer {
  std::vector<u8> bytes;
  template <class T> void put(const T& v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    bytes.insert(bytes.end(), p, p + sizeof(T));
  }
  void put(const void* data, size_t n) {
    if (!n) return;
    const auto* p = static_cast<const u8*>(data);
    bytes.insert(bytes.end(), p, p + n);
  }
};

struct Reader {
  const u8* p;
  const u8* end;
  template <class T> T get() {
    T v;
    get(&v, sizeof(T));
    return v;
  }
  void get(void* out, size_t n) {
    if (size_t(end - p) < n) throw std::runtime_error("BrickField::load: truncated");
    std::memcpy(out, p, n);
    p += n;
  }
};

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
