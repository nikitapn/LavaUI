#include "levels.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace forge {

namespace {
constexpr float kDry = -std::numeric_limits<float>::infinity();

/// So many cells to a row, of six faces side by side in one line.
size_t rowOf(size_t cells) { return size_t(std::lround(std::sqrt(double(cells) / 6))); }
bool same(float a, float b) { return std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b); }
}  // namespace

// By turns: how many cells are as was to be expected, and how many after them
// stand at a level, which is named by its place among those named before, or
// 0 and its bits. To be expected is what was there; without that, what the
// cell above has.
std::vector<uint8_t> packLevels(std::span<const float> now, std::span<const float> then) {
  const size_t n = now.size(), row = rowOf(n);
  const bool whole = then.size() != n;
  const auto expected = [&](size_t i) { return !whole ? then[i] : i < row ? kDry : now[i - row]; };
  std::vector<uint8_t> out;
  const auto put = [&](size_t v) {
    for (; v > 127; v >>= 7) out.push_back(uint8_t(v | 128));
    out.push_back(uint8_t(v));
  };
  std::unordered_map<uint32_t, size_t> named;
  for (size_t i = 0; i < n;) {
    const size_t from = i;
    while (i < n && same(now[i], expected(i))) ++i;
    if (i == n) break;
    put(i - from);
    const size_t first = i;
    const float level = now[i];
    // Over a cell that is as expected too, if it is of the same lake.
    while (i < n && same(now[i], level) && (i == first || !same(level, expected(i)))) ++i;
    put(i - first);
    const uint32_t bits = std::bit_cast<uint32_t>(level);
    const auto [known, fresh] = named.try_emplace(bits, named.size() + 1);
    put(fresh ? 0 : known->second);
    if (fresh)
      for (int b = 0; b < 32; b += 8) out.push_back(uint8_t(bits >> b));
  }
  return out;
}

bool unpackLevels(std::span<const uint8_t> bytes, std::span<float> levels, bool whole) {
  const size_t n = levels.size(), row = rowOf(n);
  bool good = true;
  size_t at = 0, i = 0;
  const auto get = [&] {
    size_t v = 0;
    for (int shift = 0; shift < 35; shift += 7) {
      if (at == bytes.size()) break;
      const uint8_t b = bytes[at++];
      v |= size_t(b & 127) << shift;
      if (!(b & 128)) return v;
    }
    good = false;
    return size_t(0);
  };
  const auto expect = [&](size_t count) {
    if (count > n - i) return void(good = false);
    if (!whole) return void(i += count);
    for (; count; --count, ++i) levels[i] = i < row ? kDry : levels[i - row];
  };
  std::vector<float> named;
  while (good && at < bytes.size()) {
    expect(get());
    const size_t count = get(), name = get();
    float level = kDry;
    if (name == 0) {
      uint32_t bits = 0;
      if (bytes.size() - at < 4) return false;
      for (int b = 0; b < 32; b += 8) bits |= uint32_t(bytes[at++]) << b;
      named.push_back(level = std::bit_cast<float>(bits));
    } else if (name <= named.size()) {
      level = named[name - 1];
    } else {
      return false;
    }
    if (!good || count > n - i || !(level == kDry || std::abs(level) < 1e6f)) return false;
    std::fill_n(levels.begin() + ptrdiff_t(i), count, level);
    i += count;
  }
  if (good) expect(n - i);
  return good;
}

}  // namespace forge
