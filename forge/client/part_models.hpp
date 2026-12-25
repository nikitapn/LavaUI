#pragma once
// What parts look like: shapes that are made here by the name parts.json has
// for them, and models out of .glb files. How one is moved by what the world
// says of its machine is for the view.
#include <span>
#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "forge/parts.hpp"
#include "lava_forge_render.h"

namespace forge {

struct Mesh {
  std::vector<LFVertex> vertices;
  std::vector<uint32_t> indices;
};

/// One mesh of a model, in the space of its part: metres from the middle of
/// its first cell.
struct ModelPiece {
  enum class Moves : uint8_t {
    No,
    Panel,   ///< slides up its Y as a gate opens
    Rotor,   ///< turns round its own Z, at `pivot`
    Glow,    ///< of a lamp
    Status,  ///< the light of a controller
    Screen,
  };
  Mesh mesh;
  Moves moves = Moves::No;
  /// Its mesh is round this place.
  Vec3 pivot{};
  Vec3 color{1, 1, 1};
  float metallic = 0, roughness = 0.45f;
};
struct PartModel {
  std::vector<ModelPiece> pieces;
  /// Plain blocks of what the part is said to be made from, without a seam
  /// between it and the next: made by `addBlocks`, and not in `pieces`.
  bool blocks = false;
};

/// By kind. `models`: the folder of the .glb files. What cannot be read is
/// left out, and said so in `wrong`.
std::map<std::string, PartModel, std::less<>> partModels(const Parts& parts, const std::filesystem::path& models, std::vector<std::string>& wrong);

/// Boards in a frame, a metre wide about its middle.
Mesh crateMesh();
/// Up its Y for a metre, and a metre out to all sides.
Mesh wireMesh();

/// What blocks are made from, as scenes number them, a square metre of it
/// over and over: sRGB, and how it is bent.
constexpr size_t kBlockMaterials = 4;
struct BlockMaterial {
  static constexpr uint32_t kSize = 256;
  std::vector<uint8_t> color, normal;
  float metallic, roughness;
};
BlockMaterial blockMaterial(size_t which);
struct Block {
  CellBox cells;
  size_t material = 0;
};
/// Blocks of a grid, metres: a mesh for each material. What is flat and of one
/// material is one rectangle however many blocks it goes over, with a texture
/// that goes on across them, and there is nothing between blocks that touch.
void addBlocks(std::array<Mesh, kBlockMaterials>& to, const Grid& grid, std::span<const Block> blocks);

/// Triangles of a glTF binary, node by node, each in the space of the whole.
/// Textures, skins and animations are not read. False with a reason.
struct ModelNode {
  std::string name;
  Vec3 at{};  ///< where the node is
  Mesh mesh;  ///< round it
  Vec3 color{1, 1, 1};
  float metallic = 0, roughness = 0.45f;
};
bool readModel(const std::filesystem::path& file, std::vector<ModelNode>& out, std::string& error);

}  // namespace forge
