// A mesh's simpler versions, for drawing it far away.

#include "renderer_internal.hpp"
#include "simplify.hpp"

namespace lf {

void MeshStore::addLevels(uint32_t handle, const LFVertex *vertices, uint32_t vertexCount,
                          const uint32_t *indices, uint32_t indexCount) {
  LF_CPU_ZONE("Mesh levels");
  const auto it = meshes.find(handle);
  if (it == meshes.end() || !it->second.levels.empty()) return;
  const float radius = it->second.bounds.radius();
  if (!(radius > 0)) return;
  const std::vector<SimplerMesh> simpler =
      simplerMeshes(vertices, vertexCount, indices, indexCount, kMeshLevels - 1);
  if (simpler.empty()) return;
  // All in one submission, if the caller has none open.
  const bool own = !batch.active;
  if (own) beginBatch();
  std::vector<Mesh::Level> levels;
  for (const SimplerMesh &m : simpler) {
    char ignored[128];
    const uint32_t level = add(m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(),
                               uint32_t(m.indices.size()), ignored, sizeof ignored);
    if (!level) break;  // the finer ones do as well
    levels.push_back({level, m.error / radius});
  }
  // Without them on the GPU, their handles name nothing.
  if (own && !endBatch()) return;
  if (const auto mesh = meshes.find(handle); mesh != meshes.end()) mesh->second.levels = std::move(levels);
}

}  // namespace lf
