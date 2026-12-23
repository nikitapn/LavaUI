// Simpler versions of a mesh. No Vulkan here, so that it can be tested alone.

#pragma once

#include <cstdint>
#include <vector>

#include "lava_forge_render.h"

namespace lf {

struct SimplerMesh {
  std::vector<LFVertex> vertices;
  std::vector<uint32_t> indices;
  /// How far its surface is from the mesh's, at most, in the mesh's units.
  float error = 0;
};

/// `mesh` made simpler step by step, each time by enough to be worth it, and
/// at most `most` times. Seen where `error` is under a pixel, each has the
/// outline and about the surface of the mesh, whatever that is made of:
/// a pylon's beams are not left out for being thin.
std::vector<SimplerMesh> simplerMeshes(const LFVertex *vertices, uint32_t vertexCount,
                                       const uint32_t *indices, uint32_t indexCount, uint32_t most);

}  // namespace lf
