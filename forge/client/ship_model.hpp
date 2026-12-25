#pragma once
// What a ship looks like (ShipModel.swift): its painted hull, what is dark of
// it, the window, its lamps, and one metre of flame along +Z for each engine to
// stretch.
#include <array>
#include <vector>

#include "lava_forge_render.h"

namespace forge {

enum class ShipPiece { Paint, Dark, Glass, Glow, Flame };
constexpr size_t kShipPieces = 5;

struct ShipMesh {
  std::vector<LFVertex> vertices;
  std::vector<uint32_t> indices;
};
ShipMesh shipMesh(ShipPiece piece);

}  // namespace forge
