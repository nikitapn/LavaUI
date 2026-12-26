#pragma once
// Models out of glTF 2.0 files, .glb or .gltf: meshes as they are in there, what they
// are made of, and where the file has them.
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "forge/surface.hpp"

namespace forge {

struct Glb {
  /// One for each part of a mesh that is made of something else. They are
  /// numbered as nodes first use them, the topmost first: scenes know them so.
  struct Mesh {
    std::string name;
    std::vector<PackedVec3> at, facing;
    std::vector<std::array<float, 2>> uv;
    std::vector<uint32_t> indices;
    Vec3 lo{}, hi{};
    Surface surface;
    bool unlit = false;
    /// Of `images`, -1 for none.
    int albedo = -1, bumps = -1, metal = -1, glow = -1;
    float bumpiness = 1;
  };
  struct Node {
    std::string name;
    /// Always an earlier one.
    int parent = -1;
    Vec3 at{}, scale{1, 1, 1};
    Quat turn;
    std::vector<uint32_t> meshes;
  };
  std::vector<Mesh> meshes;
  std::vector<Node> nodes;
  /// PNG or JPEG.
  std::vector<std::vector<uint8_t>> images;
  /// What is not read.
  std::vector<std::string> skipped;
};

/// The same one for as long as somebody has it and the file is as it was. Null
/// with the reason in `error`.
std::shared_ptr<const Glb> readGlb(const std::filesystem::path& file, std::string& error);

}  // namespace forge
