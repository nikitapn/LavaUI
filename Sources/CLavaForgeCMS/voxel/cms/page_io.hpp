#pragma once

#include <bit>
#include <cstring>
#include <istream>
#include <span>
#include <stdexcept>
#include <vector>
#include <zstd.h>

#include "util/types.hpp"
#include "voxel/cms/page_cache.hpp"

namespace cms::page {

static_assert(std::endian::native == std::endian::little,
              "voxel assets store little-endian scalars");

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
    if (size_t(end - p) < n) throw std::runtime_error("voxel data: truncated");
    std::memcpy(out, p, n);
    p += n;
  }
};

inline void readAt(std::istream& in, u64 offset, void* data, size_t bytes) {
  in.seekg(std::streamoff(offset), std::ios::beg);
  if (!in.read(static_cast<char*>(data), std::streamsize(bytes)))
    throw std::runtime_error("voxel page: truncated or not seekable");
}

// Equal sizes mark raw pages. The caller owns both the input and scratch
// space and can reuse the latter for a whole run of adjacent pages.
inline std::span<const u8> encode(std::span<const u8> raw, std::vector<u8>& scratch) {
  scratch.resize(ZSTD_compressBound(raw.size()));
  const auto n = ZSTD_compress(scratch.data(), scratch.size(), raw.data(), raw.size(), 1);
  if (ZSTD_isError(n)) throw std::runtime_error("voxel page: compression failed");
  return n < raw.size() ? std::span<const u8>(scratch.data(), n) : raw;
}

inline std::vector<u8> decode(std::vector<u8> bytes, size_t decoded) {
  if (bytes.size() == decoded) return bytes;
  std::vector<u8> raw(decoded);
  if (ZSTD_decompress(raw.data(), raw.size(), bytes.data(), bytes.size()) != decoded)
    throw std::runtime_error("voxel page: decompression failed");
  return raw;
}

// Thread-safe: many readers can share one File.
template<class Verify>
std::vector<u8> read(const File& file, u64 offset, size_t stored, size_t decoded, Verify verify) {
  std::vector<u8> bytes(stored);
  file.read(offset, bytes.data(), stored);
  if (!verify(bytes)) throw std::runtime_error("voxel page: checksum mismatch");
  return decode(std::move(bytes), decoded);
}

template<class Verify>
std::vector<u8> read(std::istream& in, u64 offset, size_t stored, size_t decoded, Verify verify) {
  std::vector<u8> bytes(stored);
  readAt(in, offset, bytes.data(), stored);
  if (!verify(bytes)) throw std::runtime_error("voxel page: checksum mismatch");
  if (stored == decoded) return bytes;
  std::vector<u8> raw(decoded);
  if (ZSTD_decompress(raw.data(), raw.size(), bytes.data(), bytes.size()) != decoded)
    throw std::runtime_error("voxel page: decompression failed");
  return raw;
}

} // namespace cms::page
