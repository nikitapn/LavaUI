#include "forge/net/key.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <unistd.h>
#include <xxhash.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>

namespace forge::net {

namespace {
constexpr size_t kKeyBytes = 32;
/// So many play from one machine at once.
constexpr int kAtOnce = 64;
}  // namespace

std::filesystem::path stateFolder() {
  if (const char* own = std::getenv("XDG_STATE_HOME"); own && *own) return std::filesystem::path(own) / "lavaforge";
  const char* home = std::getenv("HOME");
  return std::filesystem::path(home ? home : ".") / ".local/state/lavaforge";
}

Bytes playerKey(const std::filesystem::path& folder, const std::filesystem::path& invitation, std::string& error) {
  std::ifstream in(invitation, std::ios::binary);
  const std::string said(std::istreambuf_iterator<char>(in), {});
  // Its certificate: it is the same server at another address too.
  const size_t begins = said.find("-----BEGIN CERTIFICATE");
  if (begins == std::string::npos) {
    error = invitation.string() + " is no invitation.";
    return {};
  }
  const XXH128_hash_t hash = XXH3_128bits(said.data() + begins, said.size() - begins);
  char name[33];
  std::snprintf(name, sizeof name, "%016llx%016llx", static_cast<unsigned long long>(hash.high64), static_cast<unsigned long long>(hash.low64));

  // The files stay open and locked until the process ends: it is one player.
  static std::mutex mutex;
  static std::map<std::filesystem::path, Bytes> known;
  std::lock_guard lock(mutex);
  const auto stem = folder / name;
  if (const auto it = known.find(stem); it != known.end()) return it->second;
  std::error_code wrong;
  std::filesystem::create_directories(folder, wrong);
  for (int i = 0; i < kAtOnce; ++i) {
    const int file = open((stem.string() + "-" + std::to_string(i)).c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) break;
    if (flock(file, LOCK_EX | LOCK_NB) != 0) {
      close(file);
      continue;
    }
    Bytes key(kKeyBytes);
    if (read(file, key.data(), key.size()) == ssize_t(key.size())) return known[stem] = key;
    // New, or never written to its end.
    if (getrandom(key.data(), key.size(), 0) == ssize_t(key.size()) && ftruncate(file, 0) == 0 &&
        pwrite(file, key.data(), key.size(), 0) == ssize_t(key.size()))
      return known[stem] = key;
    close(file);
    break;
  }
  error = "What the server is to know this player by could not be kept in " + folder.string();
  return {};
}

}  // namespace forge::net
