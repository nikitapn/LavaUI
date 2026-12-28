#pragma once

#include <string>

#if defined(__APPLE__)
#include <cstdint>
#include <cstdio>
#include <string_view>
#endif

namespace canvas::ipc {

/// `name` as `shm_open` can take it.
///
/// macOS allows 31 characters where Linux allows 255, and an arena's id says
/// more than fits. A longer name becomes a hash of itself, the same one in
/// the process that creates the object and in the one that opens it.
inline std::string shmObjectName(std::string name)
{
#if defined(__APPLE__)
  constexpr size_t kMaxName = 31; // PSHMNAMLEN, which no header exports
  if (name.size() > kMaxName) {
    uint64_t hash = 14695981039346656037u; // FNV-1a
    for (const unsigned char c : std::string_view(name)) {
      hash = (hash ^ c) * 1099511628211u;
    }
    char shorter[kMaxName + 1];
    std::snprintf(shorter, sizeof shorter, "/lava-%016llx",
                  static_cast<unsigned long long>(hash));
    return shorter;
  }
#endif
  return name;
}

}  // namespace canvas::ipc
