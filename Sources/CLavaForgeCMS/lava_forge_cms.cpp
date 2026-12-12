// C API wrapper over cms::BrickField + cms::BrickMesher.

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/field.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

struct LFCmsVolume {
  cms::BrickField field;
  cms::BrickMesher mesher;
  std::vector<LFCmsVertex> vertices;

  void syncVertices() {
    const cms::ShadedMesh &m = mesher.mesh();
    const size_t n = m.positions.size();
    vertices.resize(n);
    const float invExtent = field.extent() > 0.0f ? (1.0f / field.extent()) : 1.0f;
    for (size_t i = 0; i < n; ++i) {
      const vec3 &p = m.positions[i];
      const vec3 &nm = m.normals[i];
      vertices[i].position[0] = p.x;
      vertices[i].position[1] = p.y;
      vertices[i].position[2] = p.z;
      vertices[i].normal[0] = nm.x;
      vertices[i].normal[1] = nm.y;
      vertices[i].normal[2] = nm.z;
      // Planar world-space UVs scaled by domain extent for basic texturing.
      vertices[i].uv[0] = p.x * invExtent * 4.0f;
      vertices[i].uv[1] = p.z * invExtent * 4.0f;
    }
  }
};

static void writeError(char *buf, size_t cap, const char *msg) {
  if (!buf || cap == 0) return;
  std::snprintf(buf, cap, "%s", msg ? msg : "unknown error");
}

extern "C" {

LFCmsVolume *lf_cms_create(void) { return new LFCmsVolume(); }

void lf_cms_destroy(LFCmsVolume *vol) { delete vol; }

void lf_cms_bake(LFCmsVolume *vol, LFCmsScene scene, float extent,
                 int32_t brick_depth) {
  if (!vol) return;
  vol->field.bake(static_cast<cms::Scene>(scene), extent, brick_depth);
  vol->mesher.rebuild(vol->field);
  vol->syncVertices();
}

void lf_cms_apply_sphere(LFCmsVolume *vol,
                         float cx, float cy, float cz, float radius,
                         int32_t add) {
  if (!vol || vol->field.empty()) return;
  cms::Stroke s{};
  s.add = (add != 0);
  s.isBox = false;
  s.sphere.center = vec3(cx, cy, cz);
  s.sphere.radius = radius;
  vol->field.applyStroke(s);
  vol->mesher.update(vol->field, s.aabbLo(), s.aabbHi());
  vol->syncVertices();
}

void lf_cms_apply_box(LFCmsVolume *vol,
                      float cx, float cy, float cz,
                      float hx, float hy, float hz,
                      const float *rot3x3, int32_t add) {
  if (!vol || vol->field.empty()) return;
  cms::Stroke s{};
  s.add = (add != 0);
  s.isBox = true;
  s.box.center = vec3(cx, cy, cz);
  s.box.half = vec3(hx, hy, hz);
  if (rot3x3) {
    std::memcpy(glm::value_ptr(s.box.rot), rot3x3, 9 * sizeof(float));
  } else {
    s.box.rot = mat3(1.0f);
  }
  vol->field.applyStroke(s);
  vol->mesher.update(vol->field, s.aabbLo(), s.aabbHi());
  vol->syncVertices();
}

int32_t lf_cms_undo(LFCmsVolume *vol) {
  if (!vol || vol->field.empty()) return 0;
  auto bounds = vol->field.undo();
  if (!bounds) return 0;
  vol->mesher.update(vol->field, bounds->lo, bounds->hi);
  vol->syncVertices();
  return 1;
}

int32_t lf_cms_raycast(const LFCmsVolume *vol,
                       float ox, float oy, float oz,
                       float dx, float dy, float dz,
                       float tmax, float out_hit[3]) {
  if (!vol || vol->field.empty()) return 0;
  auto hit = vol->field.raycast(vec3(ox, oy, oz), vec3(dx, dy, dz), tmax);
  if (!hit) return 0;
  if (out_hit) {
    out_hit[0] = hit->x;
    out_hit[1] = hit->y;
    out_hit[2] = hit->z;
  }
  return 1;
}

void lf_cms_set_uniform_level(LFCmsVolume *vol, int32_t level) {
  if (!vol) return;
  vol->mesher.setUniformLevel(level);
  if (!vol->field.empty()) {
    vol->mesher.rebuild(vol->field);
    vol->syncVertices();
  }
}

int32_t lf_cms_save(const LFCmsVolume *vol, const char *path,
                    char *error, size_t error_capacity) {
  if (!vol || !path) {
    writeError(error, error_capacity, "invalid volume or path");
    return -1;
  }
  try {
    std::ofstream out(path, std::ios::binary);
    if (!out) {
      writeError(error, error_capacity, "could not open file for writing");
      return -1;
    }
    vol->field.save(out);
    return 0;
  } catch (const std::exception &e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

int32_t lf_cms_load(LFCmsVolume *vol, const char *path,
                    char *error, size_t error_capacity) {
  if (!vol || !path) {
    writeError(error, error_capacity, "invalid volume or path");
    return -1;
  }
  try {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      writeError(error, error_capacity, "could not open file for reading");
      return -1;
    }
    vol->field.load(in);
    vol->mesher.rebuild(vol->field);
    vol->syncVertices();
    return 0;
  } catch (const std::exception &e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

void lf_cms_mesh_data(const LFCmsVolume *vol,
                      const LFCmsVertex **out_vertices,
                      uint32_t *out_vertex_count,
                      const uint32_t **out_indices,
                      uint32_t *out_index_count) {
  if (!vol) {
    if (out_vertices) *out_vertices = nullptr;
    if (out_vertex_count) *out_vertex_count = 0;
    if (out_indices) *out_indices = nullptr;
    if (out_index_count) *out_index_count = 0;
    return;
  }
  const cms::ShadedMesh &m = vol->mesher.mesh();
  if (out_vertices) *out_vertices = vol->vertices.data();
  if (out_vertex_count) *out_vertex_count = static_cast<uint32_t>(vol->vertices.size());
  if (out_indices) *out_indices = m.indices.data();
  if (out_index_count) *out_index_count = static_cast<uint32_t>(m.indices.size());
}

void lf_cms_stats(const LFCmsVolume *vol, LFCmsStats *out_stats) {
  if (!out_stats) return;
  std::memset(out_stats, 0, sizeof *out_stats);
  if (!vol) return;
  const cms::MeshStats &ms = vol->mesher.stats();
  out_stats->live_bricks = vol->field.liveBricks();
  out_stats->cached_bricks = ms.bricks;
  out_stats->remeshed_bricks = ms.remeshed;
  out_stats->triangles = ms.tris;
  out_stats->open_loops = ms.openLoops;
  out_stats->edit_count = vol->field.editCount();
  out_stats->last_remesh_ms = vol->mesher.lastRemeshMs();
}

}  // extern "C"
