// C API wrapper over cms::BrickField + cms::BrickMesher.

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/field.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

static float smoothstepF(float e0, float e1, float x) {
  float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// Fast procedural fallback weights for unpainted (`LF_CMS_MAT_AUTO`) corners so
// painted materials blend smoothly into automatic slope/height terrain.
static void autoMaterialWeights(const vec3 &p, const vec3 &n,
                                float &wRock, float &wDirt, float &wSnow) {
  const float up = std::clamp(n.y, 0.0f, 1.0f);
  const float macro = noise::perlin(vec2(p.x * 0.045f, p.z * 0.045f));
  const float snowLine = -1.5f + macro * 5.0f;
  const float snowElev = smoothstepF(snowLine - 3.5f, snowLine + 3.5f, p.y);
  const float rawSnow = snowElev * smoothstepF(0.54f, 0.80f, up);
  const float rawDirt = (1.0f - snowElev * 0.85f) * smoothstepF(0.56f, 0.82f, up);
  const float rawRock = std::clamp(1.0f - std::max(rawSnow, rawDirt) * 0.92f, 0.0f, 1.0f);
  const float sum = std::max(rawRock + rawDirt + rawSnow, 1e-4f);
  wRock = rawRock / sum;
  wDirt = rawDirt / sum;
  wSnow = rawSnow / sum;
}

struct LFCmsVolume {
  cms::BrickField field;
  cms::BrickMesher mesher;
  std::vector<LFCmsVertex> vertices;
  std::vector<LFCmsDebugLine> debugLines;
  bool viewLodEnabled = false;
  float pixelError = 2.0f;
  cms::LodView lastCutView{vec3(1e30f), 0.0f, 0.0f};

  void syncVertices() {
    const cms::ShadedMesh &m = mesher.mesh();
    const size_t n = m.positions.size();
    vertices.resize(n);
    const float lo = field.domainLo();
    const float invCell = field.cellSize() > 0.0f ? (1.0f / field.cellSize()) : 1.0f;
    const int maxIdx = std::max(field.cellsPerSide() - 1, 0);
    for (size_t i = 0; i < n; ++i) {
      const vec3 &p = m.positions[i];
      const vec3 &nm = m.normals[i];
      vertices[i].position[0] = p.x;
      vertices[i].position[1] = p.y;
      vertices[i].position[2] = p.z;
      vertices[i].normal[0] = nm.x;
      vertices[i].normal[1] = nm.y;
      vertices[i].normal[2] = nm.z;

      // Trilinear sample of the 8 surrounding voxel corners' material IDs.
      const vec3 g = (p - vec3(lo)) * invCell;
      const cms::ivec3 c0 = glm::clamp(cms::ivec3(glm::floor(g)), cms::ivec3(0), cms::ivec3(maxIdx));
      const vec3 f = glm::clamp(g - vec3(c0), vec3(0.0f), vec3(1.0f));
      float aRock = 0.0f, aDirt = 0.0f, aSnow = 0.0f;
      bool computedAuto = false;
      float wDirt = 0.0f, wSnow = 0.0f, wIce = 0.0f;
      for (int k = 0; k < 8; ++k) {
        const cms::ivec3 off = cms::cornerOffset(k);
        const float wt = (off.x ? f.x : 1.0f - f.x) *
                         (off.y ? f.y : 1.0f - f.y) *
                         (off.z ? f.z : 1.0f - f.z);
        if (wt <= 0.0f) continue;
        const u8 mat = field.cornerMaterial(c0 + off);
        switch (mat) {
          case LF_CMS_MAT_ROCK:
            break;
          case LF_CMS_MAT_DIRT:
            wDirt += wt;
            break;
          case LF_CMS_MAT_SNOW:
            wSnow += wt;
            break;
          case LF_CMS_MAT_ICE:
            wIce += wt;
            break;
          default: // LF_CMS_MAT_AUTO
            if (!computedAuto) {
              autoMaterialWeights(p, nm, aRock, aDirt, aSnow);
              computedAuto = true;
            }
            wDirt += wt * aDirt;
            wSnow += wt * aSnow;
            break;
        }
      }
      // Encoded into uv so LFVertex stays 32 bytes:
      // uv.x = wDirt - wIce ([-1, +1]), uv.y = wSnow ([0, 1]),
      // wRock = max(0, 1 - wDirt - wIce - wSnow).
      vertices[i].uv[0] = wDirt - wIce;
      vertices[i].uv[1] = wSnow;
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
                         int32_t add, uint8_t material, int32_t paint_only) {
  if (!vol || vol->field.empty()) return;
  cms::Stroke s{};
  s.add = (add != 0);
  s.isBox = false;
  s.paintOnly = (paint_only != 0);
  s.material = material;
  s.sphere.center = vec3(cx, cy, cz);
  s.sphere.radius = radius;
  vol->field.applyStroke(s);
  if (!s.paintOnly) {
    vol->mesher.update(vol->field, s.aabbLo(), s.aabbHi());
  }
  vol->syncVertices();
}

void lf_cms_apply_box(LFCmsVolume *vol,
                      float cx, float cy, float cz,
                      float hx, float hy, float hz,
                      const float *rot3x3, int32_t add,
                      uint8_t material, int32_t paint_only) {
  if (!vol || vol->field.empty()) return;
  cms::Stroke s{};
  s.add = (add != 0);
  s.isBox = true;
  s.paintOnly = (paint_only != 0);
  s.material = material;
  s.box.center = vec3(cx, cy, cz);
  s.box.half = vec3(hx, hy, hz);
  if (rot3x3) {
    std::memcpy(glm::value_ptr(s.box.rot), rot3x3, 9 * sizeof(float));
  } else {
    s.box.rot = mat3(1.0f);
  }
  vol->field.applyStroke(s);
  if (!s.paintOnly) {
    vol->mesher.update(vol->field, s.aabbLo(), s.aabbHi());
  }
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

void lf_cms_set_lod(LFCmsVolume *vol, int32_t uniform_level,
                    int32_t adaptive, float normal_angle_deg,
                    int32_t view_lod, float pixel_error) {
  if (!vol) return;
  vol->mesher.setUniformLevel(uniform_level);
  vol->mesher.setLod(adaptive != 0, normal_angle_deg > 0.0f ? normal_angle_deg : 70.0f);
  vol->viewLodEnabled = (view_lod != 0);
  vol->pixelError = std::clamp(pixel_error, 0.5f, 64.0f);
  vol->lastCutView.eye = vec3(1e30f);
  if (!vol->viewLodEnabled) {
    vol->mesher.setView(std::nullopt);
  }
  if (!vol->field.empty()) {
    vol->mesher.rebuild(vol->field);
    vol->syncVertices();
  }
}

int32_t lf_cms_refresh_view(LFCmsVolume *vol,
                            float eye_x, float eye_y, float eye_z,
                            float focal_px, float pixel_error) {
  if (!vol || vol->field.empty() || !vol->viewLodEnabled ||
      vol->mesher.uniformLevel() >= 0) {
    return 0;
  }
  const cms::LodView v{vec3(eye_x, eye_y, eye_z), focal_px,
                       std::clamp(pixel_error, 0.5f, 64.0f)};
  const float step = 0.5f * vol->field.cellSize() * float(cms::kBrickCells);
  if (glm::length(v.eye - vol->lastCutView.eye) < step &&
      std::fabs(v.focalPx - vol->lastCutView.focalPx) < 1.0f &&
      std::fabs(v.pixelError - vol->lastCutView.pixelError) < 1e-3f) {
    return 0;
  }
  vol->lastCutView = v;
  vol->mesher.setView(v);
  vol->mesher.refreshView(vol->field);
  vol->syncVertices();
  return 1;
}

void lf_cms_set_collect_contours(LFCmsVolume *vol, int32_t on) {
  if (!vol) return;
  const bool want = (on != 0);
  if (vol->mesher.collectContours() == want) return;
  vol->mesher.setCollectContours(want);
  if (!vol->field.empty()) {
    vol->mesher.rebuild(vol->field);
    vol->syncVertices();
  }
}

static vec4 reasonColour(cms::CutReason r) {
  switch (r) {
    case cms::CutReason::Coarsest:       return {0.30f, 0.90f, 0.40f, 1.0f};
    case cms::CutReason::SecondCrossing: return {0.95f, 0.25f, 0.25f, 1.0f};
    case cms::CutReason::NormalAngle:    return {1.00f, 0.60f, 0.15f, 1.0f};
    case cms::CutReason::ViewError:      return {0.95f, 0.90f, 0.25f, 1.0f};
    case cms::CutReason::Balance:        return {0.80f, 0.35f, 0.95f, 1.0f};
    case cms::CutReason::Fixed:          return {0.35f, 0.72f, 0.95f, 1.0f};
  }
  return vec4(1.0f);
}

static void pushBox(std::vector<LFCmsDebugLine> &out,
                    const vec3 &lo, const vec3 &hi, const vec4 &col) {
  const vec3 c[8] = {
    {lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {hi.x, hi.y, lo.z}, {lo.x, hi.y, lo.z},
    {lo.x, lo.y, hi.z}, {hi.x, lo.y, hi.z}, {hi.x, hi.y, hi.z}, {lo.x, hi.y, hi.z},
  };
  static constexpr int e[12][2] = {
    {0,1},{1,2},{2,3},{3,0}, {4,5},{5,6},{6,7},{7,4}, {0,4},{1,5},{2,6},{3,7},
  };
  for (const auto &pair : e) {
    const vec3 &p0 = c[pair[0]], &p1 = c[pair[1]];
    out.push_back(LFCmsDebugLine{
      {p0.x, p0.y, p0.z}, {p1.x, p1.y, p1.z}, {col.r, col.g, col.b, col.a}
    });
  }
}

void lf_cms_debug_lines(LFCmsVolume *vol,
                        int32_t show_bricks,
                        int32_t show_octree,
                        int32_t show_contours,
                        const LFCmsDebugLine **out_lines,
                        uint32_t *out_count) {
  if (!vol || vol->field.empty()) {
    if (out_lines) *out_lines = nullptr;
    if (out_count) *out_count = 0;
    return;
  }
  vol->debugLines.clear();
  if (show_bricks) {
    const cms::BrickCut &cut = vol->mesher.cut();
    if (cut.matches(vol->field)) {
      const auto &nodes = vol->field.nodes();
      cut.forEachBlock(vol->field, [&](u32 node, cms::ivec3 origin) {
        if (nodes[node].bricksBelow == 0) return;
        const cms::CutReason why = cut.reasonOfBrick(origin);
        vec3 lo, hi;
        vol->field.nodeBounds(node, lo, hi);
        pushBox(vol->debugLines, lo, hi, reasonColour(why));
      });
    }
  }
  if (show_octree) {
    const auto &nodes = vol->field.nodes();
    for (u32 i = 0; i < nodes.size(); ++i) {
      const cms::FieldNode &n = nodes[i];
      if (!n.isLeaf()) continue;
      vec3 lo, hi;
      vol->field.nodeBounds(i, lo, hi);
      const vec4 col = n.hasBrick()
        ? vec4(0.55f, 0.85f, 1.0f, 0.65f)
        : vec4(0.35f, 0.40f, 0.48f, 0.25f);
      pushBox(vol->debugLines, lo, hi, col);
    }
  }
  if (show_contours) {
    for (const auto &s : vol->mesher.contours()) {
      vol->debugLines.push_back(LFCmsDebugLine{
        {s.a.x, s.a.y, s.a.z}, {s.b.x, s.b.y, s.b.z},
        {s.color.r, s.color.g, s.color.b, s.color.a}
      });
    }
  }
  if (out_lines) *out_lines = vol->debugLines.data();
  if (out_count) *out_count = static_cast<uint32_t>(vol->debugLines.size());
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
  if (!vol || vol->field.empty()) return;
  const cms::MeshStats &ms = vol->mesher.stats();
  out_stats->cells_per_side = static_cast<uint32_t>(vol->field.cellsPerSide());
  out_stats->cell_size = vol->field.cellSize();
  out_stats->live_bricks = vol->field.liveBricks();
  out_stats->cached_bricks = ms.bricks;
  out_stats->remeshed_bricks = ms.remeshed;
  out_stats->triangles = ms.tris;
  out_stats->open_loops = ms.openLoops;
  out_stats->edit_count = vol->field.editCount();
  out_stats->last_remesh_ms = vol->mesher.lastRemeshMs();
  out_stats->last_assemble_ms = vol->mesher.lastAssembleMs();
  const cms::BrickCut &cut = vol->mesher.cut();
  if (cut.matches(vol->field)) {
    const auto &nodes = vol->field.nodes();
    cut.forEachBlock(vol->field, [&](u32 node, cms::ivec3 origin) {
      if (nodes[node].bricksBelow == 0) return;
      const int idx = static_cast<int>(cut.reasonOfBrick(origin));
      if (idx >= 0 && idx < 6) ++out_stats->reason_counts[idx];
    });
  }
}

}  // extern "C"
