// Byte-oriented code buffer with patchable relative branches.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace st {

class CodeBuffer {
 public:
  size_t size() const { return code_.size(); }
  const std::vector<uint8_t> &bytes() const { return code_; }

  void u8(uint8_t v) { code_.push_back(v); }
  void u16(uint16_t v) {
    code_.push_back(static_cast<uint8_t>(v & 0xFF));
    code_.push_back(static_cast<uint8_t>(v >> 8));
  }
  void u32(uint32_t v) {
    for (int i = 0; i < 4; ++i)
      code_.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
  }
  void f32(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    u32(bits);
  }

  // Reserves a 16-bit relative branch field and returns its offset. The rel16
  // is the last field of its instruction, so the branch is relative to site + 2.
  size_t reserveRel16() {
    size_t site = code_.size();
    u16(0);
    return site;
  }

  bool patchRel16(size_t site, size_t target) {
    long long rel = static_cast<long long>(target) - static_cast<long long>(site + 2);
    if (rel < -32768 || rel > 32767) return false;
    uint16_t r = static_cast<uint16_t>(static_cast<int16_t>(rel));
    code_[site] = static_cast<uint8_t>(r & 0xFF);
    code_[site + 1] = static_cast<uint8_t>(r >> 8);
    return true;
  }

 private:
  std::vector<uint8_t> code_;
};

}  // namespace st
