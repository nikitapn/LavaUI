// Serialises a .stvm module image.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "llvm/IR/Constants.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"

#include "stvm/bytecode.h"

namespace st {

struct TagBinding {
  std::string valuePath;
  std::string qualityPath;
  uint16_t valueGlobal = 0;
  uint16_t qualityGlobal = 0;
};

// Reads the `!st.tags` metadata IRGen attached for each VAR_EXTERNAL and
// resolves the referenced globals to their indices in the globals array.
inline std::vector<TagBinding> collectTags(
    llvm::Module &m,
    const std::unordered_map<const llvm::GlobalVariable *, uint16_t> &globalIdx) {
  std::vector<TagBinding> tags;
  llvm::NamedMDNode *md = m.getNamedMetadata("st.tags");
  if (!md) return tags;

  for (const llvm::MDNode *node : md->operands()) {
    if (node->getNumOperands() != 4) continue;
    TagBinding t;
    t.valuePath = llvm::cast<llvm::MDString>(node->getOperand(0))->getString().str();
    t.qualityPath = llvm::cast<llvm::MDString>(node->getOperand(1))->getString().str();

    auto resolve = [&](const llvm::Metadata *md_, uint16_t &out) {
      const auto *vam = llvm::dyn_cast<llvm::ValueAsMetadata>(md_);
      if (!vam) return false;
      const auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(vam->getValue());
      if (!gv) return false;
      auto it = globalIdx.find(gv);
      if (it == globalIdx.end()) return false;
      out = it->second;
      return true;
    };
    if (!resolve(node->getOperand(2), t.valueGlobal)) continue;
    if (!resolve(node->getOperand(3), t.qualityGlobal)) continue;
    tags.push_back(std::move(t));
  }
  return tags;
}

namespace detail {
inline void appendU16(std::vector<uint8_t> &v, uint16_t x) {
  v.push_back(static_cast<uint8_t>(x & 0xFF));
  v.push_back(static_cast<uint8_t>(x >> 8));
}
inline void appendU32(std::vector<uint8_t> &v, uint32_t x) {
  for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFF));
}
}  // namespace detail

// Lays out header, function table, tag table, code, globals and strings.
inline void writeModuleImage(std::vector<uint8_t> &out,
                             uint16_t entryFunc,
                             const std::vector<stvm_func_entry_t> &funcs,
                             const std::vector<std::vector<uint8_t>> &bodies,
                             const std::vector<uint32_t> &globalInit,
                             const std::vector<TagBinding> &tags) {
  using namespace detail;

  // String blob, de-duplicated: identical node paths share one entry.
  std::vector<uint8_t> strings;
  std::unordered_map<std::string, uint32_t> interned;
  auto intern = [&](const std::string &s) {
    auto it = interned.find(s);
    if (it != interned.end()) return it->second;
    const auto off = static_cast<uint32_t>(strings.size());
    strings.insert(strings.end(), s.begin(), s.end());
    strings.push_back(0);
    interned[s] = off;
    return off;
  };
  std::vector<std::pair<uint32_t, uint32_t>> tagOffsets;
  tagOffsets.reserve(tags.size());
  for (const auto &t : tags)
    tagOffsets.emplace_back(intern(t.valuePath), intern(t.qualityPath));

  uint32_t codeSize = 0;
  for (const auto &b : bodies) codeSize += static_cast<uint32_t>(b.size());

  out.clear();
  appendU32(out, STVM_MAGIC);
  appendU16(out, STVM_VERSION);
  appendU16(out, STVM_FLAG_REGISTER);
  appendU16(out, static_cast<uint16_t>(funcs.size()));
  appendU16(out, static_cast<uint16_t>(globalInit.size()));
  appendU16(out, entryFunc);
  appendU16(out, static_cast<uint16_t>(tags.size()));
  appendU32(out, codeSize);
  appendU32(out, static_cast<uint32_t>(strings.size()));

  for (const auto &e : funcs) {
    appendU32(out, e.code_offset);
    appendU32(out, e.code_size);
    out.push_back(e.num_params);
    out.push_back(e.num_locals);
    out.push_back(e.returns_value);
    out.push_back(0);
    appendU32(out, e.name_hash);
  }

  for (size_t i = 0; i < tags.size(); ++i) {
    appendU32(out, tagOffsets[i].first);
    appendU32(out, tagOffsets[i].second);
    appendU32(out, stvm_hash_name(tags[i].valuePath.c_str()));
    appendU16(out, tags[i].valueGlobal);
    appendU16(out, tags[i].qualityGlobal);
    appendU32(out, 0);
  }

  for (const auto &b : bodies) out.insert(out.end(), b.begin(), b.end());
  for (uint32_t g : globalInit) appendU32(out, g);
  out.insert(out.end(), strings.begin(), strings.end());
}

}  // namespace st
