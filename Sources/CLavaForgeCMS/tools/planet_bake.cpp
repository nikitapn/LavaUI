#include "voxel/cms/planet_asset.hpp"

#include <charconv>
#include <cstdio>
#include <string_view>

int main(int argc, char** argv) {
  unsigned level = 4;
  if (argc == 3) {
    std::string_view arg = argv[2];
    auto [end, error] = std::from_chars(arg.data(), arg.data() + arg.size(), level);
    if (error != std::errc{} || end != arg.data() + arg.size()) level = ~0u;
  }
  if (argc < 2 || argc > 3 || level > cms::PlanetAsset::maxLevel) {
    std::fprintf(stderr, "usage: planet_bake output.planet [max-level 0..8]\n");
    return 2;
  }
  try {
    const auto id = cms::PlanetAsset::bake(argv[1], 10000, level, cms::PlanetAsset::synthetic);
    for (auto b : id) std::printf("%02x", b);
    std::puts("");
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
