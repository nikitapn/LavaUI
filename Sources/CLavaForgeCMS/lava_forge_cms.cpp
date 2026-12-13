// C API wrapper over cms::BrickField + cms::BrickMesher.

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/gpu_brick_mesh.hpp"
#include "voxel/cms/parallel.hpp"
#include "voxel/cms/stamp.hpp"
#include "tracy/Tracy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

static float smoothstepF(float e0, float e1, float x) {
  float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// Fast procedural fallback weights for unpainted (`LF_CMS_MAT_AUTO`) corners so
// painted materials blend smoothly into automatic slope/height terrain.
static void autoMaterialWeights(const vec3 &p, const vec3 &n,
                                float &wRock, float &wDirt, float &wSnow) {
  const float up = std::clamp(float(n.y), 0.0f, 1.0f);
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

struct LFCmsChunkMesh {
  std::vector<LFCmsVertex> vertices;
  std::vector<uint32_t> indices;
  // Of the triangles as a set (see triangleSetHash): a chunk re-split to the
  // same triangles is not dirty, whichever order they came back in. 0 empty.
  uint64_t hash = 0;
};

// Order-independent hash of a chunk's triangles: a sum of per-triangle
// mixes, since the GPU mesher's output order varies run to run. Lets a LOD
// refresh skip re-uploading chunks whose content did not change.
static uint64_t triangleSetHash(const LFCmsChunkMesh &ch) {
  uint64_t sum = 0;
  const auto *words = reinterpret_cast<const uint32_t *>(ch.vertices.data());
  constexpr size_t kTriWords = 3 * sizeof(LFCmsVertex) / sizeof(uint32_t);
  for (size_t t = 0, n = ch.vertices.size() / 3; t < n; ++t) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t w = 0; w < kTriWords; ++w) {
      h ^= words[t * kTriWords + w];
      h *= 0xFF51AFD7ED558CCDull;
      h ^= h >> 32;
    }
    sum += h;
  }
  return sum;
}

struct LFCmsVolume {
  static constexpr int kChunkSide = 4;
  static constexpr uint32_t kChunkCount = LF_CMS_MAX_CHUNKS;

  cms::BrickField field;
  cms::BrickMesher mesher;
  std::unique_ptr<cms::GpuBrickMesher> gpuMesher;
  bool useGpu = false;

  mutable std::vector<LFCmsVertex> vertices;
  mutable bool flatDirty = true;
  std::array<LFCmsChunkMesh, kChunkCount> chunks;
  uint64_t dirtyMask = 0;
  std::vector<uint32_t> dirtyList;

  std::vector<LFCmsDebugLine> debugLines;

  // Per brick, its triangles already split by chunk and turned into chunk
  // vertices. makeVertex blends eight corner materials per vertex, which was
  // most of a chunk sync, and a LOD refresh re-splits whole chunks for the
  // few bricks that changed in them. Valid while the brick's mesh version
  // matches and no edit touched the materials around it (forgetBrickChunks).
  // Both meshers keep one mesh per block, with versions that never collide.
  struct BrickChunks {
    uint64_t version = 0;
    std::vector<std::pair<uint32_t, std::vector<LFCmsVertex>>> parts; // chunk, vertices
  };
  cms::HashMap<u32, BrickChunks> brickChunks;
  bool adaptiveLod = true;
  float normalAngleDeg = 70.0f;
  bool viewLodEnabled = false;
  float pixelError = 2.0f;
  cms::LodView lastCutView{vec3(1e30f), 0.0f, 0.0f};

  bool gpuActive() const { return useGpu && gpuMesher != nullptr; }

  // The active mesher's per-block cache, whichever it is.
  template <class Fn> void forEachCachedBrick(Fn &&fn) const {
    if (gpuActive()) gpuMesher->forEachCachedBrick(fn);
    else mesher.forEachCachedBrick(fn);
  }
  size_t cachedBricks() const { return gpuActive() ? gpuMesher->cachedBricks() : mesher.cachedBricks(); }
  const std::vector<u32> &changedNodes() const {
    return gpuActive() ? gpuMesher->changedNodes() : mesher.changedNodes();
  }
  const cms::ShadedMesh &mesh() const { return gpuActive() ? gpuMesher->mesh() : mesher.mesh(); }

  void markDirtyMask(uint64_t mask) {
    dirtyMask |= mask;
    dirtyList.clear();
    for (uint32_t c = 0; c < kChunkCount; ++c) {
      if (dirtyMask & (uint64_t(1) << c)) dirtyList.push_back(c);
    }
  }

  uint32_t chunkOfPoint(const vec3 &p) const {
    const float lo = field.domainLo();
    const float span = std::max(2.0f * field.extent(), 1e-4f);
    const vec3 t = hlslpp::clamp((p - vec3(lo)) / span, vec3(0.0f), vec3(0.9999f));
    const uint32_t cx = static_cast<uint32_t>(t.x * float(kChunkSide));
    const uint32_t cy = static_cast<uint32_t>(t.y * float(kChunkSide));
    const uint32_t cz = static_cast<uint32_t>(t.z * float(kChunkSide));
    return cx + cy * kChunkSide + cz * (kChunkSide * kChunkSide);
  }

  uint64_t chunksInBounds(const vec3 &loPt, const vec3 &hiPt) const {
    const float lo = field.domainLo();
    const float span = std::max(2.0f * field.extent(), 1e-4f);
    const vec3 t0 = hlslpp::clamp((loPt - vec3(lo)) / span, vec3(0.0f), vec3(0.9999f));
    const vec3 t1 = hlslpp::clamp((hiPt - vec3(lo)) / span, vec3(0.0f), vec3(0.9999f));
    const int x0 = int(t0.x * float(kChunkSide)), x1 = int(t1.x * float(kChunkSide));
    const int y0 = int(t0.y * float(kChunkSide)), y1 = int(t1.y * float(kChunkSide));
    const int z0 = int(t0.z * float(kChunkSide)), z1 = int(t1.z * float(kChunkSide));
    uint64_t mask = 0;
    for (int z = z0; z <= z1; ++z)
      for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x)
          mask |= (uint64_t(1) << uint32_t(x + y * kChunkSide + z * kChunkSide * kChunkSide));
    return mask;
  }

  LFCmsVertex makeVertex(const vec3 &p, const vec3 &nm,
                         float lo, float invCell, i64 maxIdx) const {
    LFCmsVertex v{};
    v.position[0] = p.x; v.position[1] = p.y; v.position[2] = p.z;
    v.normal[0] = nm.x;  v.normal[1] = nm.y;  v.normal[2] = nm.z;

    const vec3 g = (p - vec3(lo)) * invCell;
    const auto c0 = cms::LatticeIndex::floorClamped(g, maxIdx);
    const vec3 f = hlslpp::clamp(g - c0.asFloat(), vec3(0.0f), vec3(1.0f));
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
        default:
          if (!computedAuto) {
            autoMaterialWeights(p, nm, aRock, aDirt, aSnow);
            computedAuto = true;
          }
          wDirt += wt * aDirt;
          wSnow += wt * aSnow;
          break;
      }
    }
    v.uv[0] = wDirt - wIce;
    v.uv[1] = wSnow;
    return v;
  }

  void splitBrick(const cms::ShadedMesh &m, BrickChunks &bc,
                  float lo, float invCell, i64 maxIdx) const {
    bc.parts.clear();
    const size_t ic = m.indices.size();
    for (size_t i = 0; i + 2 < ic; i += 3) {
      const u32 i0 = m.indices[i], i1 = m.indices[i + 1], i2 = m.indices[i + 2];
      const vec3 c = (m.positions[i0] + m.positions[i1] + m.positions[i2]) * (1.0f / 3.0f);
      const uint32_t cid = chunkOfPoint(c);
      std::vector<LFCmsVertex> *part = nullptr;
      for (auto &[pc, verts] : bc.parts)
        if (pc == cid) { part = &verts; break; }
      if (!part) part = &bc.parts.emplace_back(cid, std::vector<LFCmsVertex>{}).second;
      part->push_back(makeVertex(m.positions[i0], m.normals[i0], lo, invCell, maxIdx));
      part->push_back(makeVertex(m.positions[i1], m.normals[i1], lo, invCell, maxIdx));
      part->push_back(makeVertex(m.positions[i2], m.normals[i2], lo, invCell, maxIdx));
    }
  }

  void pruneBrickChunks() {
    cms::HashMap<u32, BrickChunks> live;
    live.reserve(cachedBricks());
    forEachCachedBrick([&](u32 node, const cms::ShadedMesh &, uint64_t) {
      auto it = brickChunks.find(node);
      if (it != brickChunks.end()) live.emplace(node, std::move(it->second));
    });
    brickChunks = std::move(live);
  }

  /// An edit changed geometry or materials in [lo, hi]: vertices of bricks
  /// near it sample those corners, remeshed or not.
  void forgetBrickChunks(const vec3 &lo, const vec3 &hi) {
    std::vector<u32> stale;
    for (const auto &[node, bc] : brickChunks) {
      vec3 nlo, nhi;
      field.nodeBounds(node, nlo, nhi);
      if (hlslpp::any(nhi < lo) || hlslpp::any(nlo > hi)) continue;
      stale.push_back(node);
    }
    for (u32 node : stale) brickChunks.erase(node);
  }

  /// Rebuilds chunk meshes for all chunks in `mask` (default: all 64).
  void syncChunks(uint64_t mask = ~uint64_t(0)) {
    ZoneScopedN("CMS sync chunks");
    ZoneValue(uint64_t(__builtin_popcountll(mask)));
    const float lo = field.domainLo();
    const float invCell = field.cellSize() > 0.0f ? (1.0f / field.cellSize()) : 1.0f;
    const i64 maxIdx = field.cellsPerSide() - 1;

    for (uint32_t c = 0; c < kChunkCount; ++c) {
      if (mask & (uint64_t(1) << c)) {
        chunks[c].vertices.clear();
        chunks[c].indices.clear();
      }
    }

    {
      // The bricks this sync reads, in the mesher's order. Their entries are
      // all made before any is split: an insert can move the others.
      struct Visit {
        u32 node;
        const cms::ShadedMesh *mesh;
        uint64_t version;
        BrickChunks *chunks = nullptr;
      };
      std::vector<Visit> visits;
      forEachCachedBrick([&](u32 node, const cms::ShadedMesh &bm, uint64_t version) {
        if (bm.indices.empty()) return;
        vec3 blo, bhi;
        field.nodeBounds(node, blo, bhi);
        if ((chunksInBounds(blo, bhi) & mask) == 0) return;
        brickChunks[node];
        visits.push_back({node, &bm, version});
      });
      std::vector<Visit *> stale;
      for (Visit &v : visits) {
        v.chunks = &brickChunks.find(v.node)->second;
        if (v.chunks->version != v.version) stale.push_back(&v);
      }
      // Each brick's split writes only its own entry and reads the field.
      cms::parallelFor(stale.size(), [&](size_t i) {
        Visit &v = *stale[i];
        v.chunks->version = v.version;
        splitBrick(*v.mesh, *v.chunks, lo, invCell, maxIdx);
      });
      for (const Visit &v : visits) {
        for (const auto &[cid, verts] : v.chunks->parts) {
          if (!(mask & (uint64_t(1) << cid))) continue;
          LFCmsChunkMesh &ch = chunks[cid];
          const uint32_t base = static_cast<uint32_t>(ch.vertices.size());
          ch.vertices.insert(ch.vertices.end(), verts.begin(), verts.end());
          for (uint32_t i = 0; i < verts.size(); ++i) ch.indices.push_back(base + i);
        }
      }
      // Bricks the mesher stopped meshing leave entries behind; sweep them
      // once they outnumber the live ones noticeably.
      if (brickChunks.size() > cachedBricks() + 256) pruneBrickChunks();
      ZoneTextF("bricks split: %zu", stale.size());
    }
    uint64_t changed = 0;
    for (uint32_t c = 0; c < kChunkCount; ++c) {
      if (!(mask & (uint64_t(1) << c))) continue;
      const uint64_t h = triangleSetHash(chunks[c]);
      if (h != chunks[c].hash) changed |= uint64_t(1) << c;
      chunks[c].hash = h;
    }
    ZoneValue(uint64_t(__builtin_popcountll(changed)));
    markDirtyMask(changed);
    flatDirty = true;
  }

  /// Legacy flat vertex buffer for `lf_cms_mesh_data` (populated lazily).
  void syncFlatVertices() const {
    if (!flatDirty) return;
    const cms::ShadedMesh &m = mesh();
    const size_t n = m.positions.size();
    vertices.resize(n);
    const float lo = field.domainLo();
    const float invCell = field.cellSize() > 0.0f ? (1.0f / field.cellSize()) : 1.0f;
    const i64 maxIdx = field.cellsPerSide() - 1;
    for (size_t i = 0; i < n; ++i) {
      vertices[i] = makeVertex(m.positions[i], m.normals[i], lo, invCell, maxIdx);
    }
    flatDirty = false;
  }

  void rebuildAll() {
    ZoneScopedN("CMS rebuild all");
    brickChunks.clear(); // a bake or load replaces every material
    if (field.empty()) return;
    if (gpuActive()) gpuMesher->rebuild(field);
    else mesher.rebuild(field);
    syncChunks(~uint64_t(0));
  }

  void updateRegion(const vec3 &lo, const vec3 &hi, bool remesh) {
    ZoneScopedN("CMS update region");
    if (field.empty()) return;
    if (remesh || field.generated()) {
      if (gpuActive()) gpuMesher->update(field, lo, hi);
      else mesher.update(field, lo, hi);
    }
    const float margin = field.cellSize() * 2.0f;
    const auto [a, b] = field.updateBounds(lo - vec3(margin), hi + vec3(margin));
    forgetBrickChunks(a, b);
    uint64_t mask = chunksInBounds(a, b);
    // A storage limit can move the balanced cut beyond the brush.
    if (field.generated()) {
      for (u32 i : changedNodes()) {
        vec3 p, q;
        field.nodeBounds(i, p, q);
        mask |= chunksInBounds(p - vec3(margin), q + vec3(margin));
      }
    }
    syncChunks(mask);
  }
};

static void writeError(char *buf, size_t cap, const char *msg) {
  if (!buf || cap == 0) return;
  std::snprintf(buf, cap, "%s", msg ? msg : "unknown error");
}

extern "C" {

LFCmsVolume *lf_cms_create(void) { return new LFCmsVolume(); }

void lf_cms_destroy(LFCmsVolume *vol) { delete vol; }

void lf_cms_set_cache_budget(LFCmsVolume *vol, size_t bytes) {
  if (vol) vol->field.setCacheBudget(bytes);
}

void lf_cms_cache_stats(const LFCmsVolume *vol, LFCmsCacheStats *out) {
  if (!out) return;
  if (!vol) {
    *out = {};
    return;
  }
  const auto stats = vol->field.cacheStats();
  *out = {stats.budgetBytes, stats.residentBytes, stats.pinnedBytes,
          stats.editedBytes, stats.evictions};
}

void lf_cms_bake(LFCmsVolume *vol, LFCmsScene scene, float extent,
                 int32_t brick_depth) {
  if (!vol) return;
  vol->field.bake(static_cast<cms::Scene>(scene), extent, brick_depth);
  vol->rebuildAll();
}

void lf_cms_generate(LFCmsVolume *vol, LFCmsScene scene, float extent,
                     int32_t max_depth, float eye_x, float eye_y, float eye_z,
                     float focal_px, float pixel_error) {
  if (!vol) return;
  vol->field.generate(static_cast<cms::Scene>(scene), extent, max_depth);
  vol->viewLodEnabled = true;
  vol->pixelError = std::clamp(pixel_error, 0.5f, 64.0f);
  vol->lastCutView = {vec3(eye_x, eye_y, eye_z), focal_px, vol->pixelError};
  vol->mesher.setUniformLevel(-1);
  vol->mesher.setView(vol->lastCutView);
  if (vol->gpuMesher) {
    vol->gpuMesher->setUniformLevel(-1);
    vol->gpuMesher->setView(vol->lastCutView);
  }
  vol->rebuildAll();
}

int32_t lf_cms_is_generated(const LFCmsVolume *vol) {
  return vol && vol->field.generated();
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
  vol->updateRegion(s.aabbLo(), s.aabbHi(), !s.paintOnly);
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
    // Column-major 3x3 from the C API: each column is a local->world basis
    // vector, stored as a row of BoxBrush::rot.
    s.box.rot = mat3(
      vec3(rot3x3[0], rot3x3[1], rot3x3[2]),
      vec3(rot3x3[3], rot3x3[4], rot3x3[5]),
      vec3(rot3x3[6], rot3x3[7], rot3x3[8]));
  } else {
    s.box.rot = mat3::identity();
  }
  vol->field.applyStroke(s);
  vol->updateRegion(s.aabbLo(), s.aabbHi(), !s.paintOnly);
}

struct LFCmsStamp {
  std::shared_ptr<const cms::SdfGrid> grid;
};

// Column-major 3x3 from the C API: each column is a local->world basis vector,
// stored as a row of the brush's `rot` (see BoxBrush::rot).
static mat3 rotationFromColumns(const float *rot3x3) {
  if (!rot3x3) return mat3::identity();
  return mat3(
    vec3(rot3x3[0], rot3x3[1], rot3x3[2]),
    vec3(rot3x3[3], rot3x3[4], rot3x3[5]),
    vec3(rot3x3[6], rot3x3[7], rot3x3[8]));
}

LFCmsStamp *lf_cms_stamp_bake(const float *positions, uint32_t vertex_count,
                              const uint32_t *indices, uint32_t index_count,
                              int32_t resolution, char *err, size_t err_cap) {
  try {
    std::string why;
    cms::SdfGrid grid = cms::bakeStamp(positions, vertex_count, indices, index_count,
                                       resolution, &why);
    if (grid.empty()) {
      writeError(err, err_cap, why.c_str());
      return nullptr;
    }
    auto *stamp = new LFCmsStamp();
    stamp->grid = std::make_shared<const cms::SdfGrid>(std::move(grid));
    return stamp;
  } catch (const std::exception &e) {
    writeError(err, err_cap, e.what());
    return nullptr;
  }
}

void lf_cms_stamp_destroy(LFCmsStamp *stamp) { delete stamp; }

void lf_cms_stamp_bounds(const LFCmsStamp *stamp, float out_lo[3], float out_hi[3]) {
  if (!stamp || !stamp->grid) return;
  const vec3 lo = stamp->grid->lo(), hi = stamp->grid->hi();
  if (out_lo) { out_lo[0] = lo.x; out_lo[1] = lo.y; out_lo[2] = lo.z; }
  if (out_hi) { out_hi[0] = hi.x; out_hi[1] = hi.y; out_hi[2] = hi.z; }
}

void lf_cms_apply_stamp(LFCmsVolume *vol, const LFCmsStamp *stamp,
                        float cx, float cy, float cz,
                        const float *rot3x3, float scale, int32_t add,
                        uint8_t material, int32_t paint_only) {
  if (!vol || vol->field.empty() || !stamp || !stamp->grid || !(scale > 0.0f)) return;
  cms::Stroke s{};
  s.add = (add != 0);
  s.isStamp = true;
  s.paintOnly = (paint_only != 0);
  s.material = material;
  s.stamp.grid = stamp->grid;
  s.stamp.center = vec3(cx, cy, cz);
  s.stamp.rot = rotationFromColumns(rot3x3);
  s.stamp.scale = scale;
  vol->field.applyStroke(s);
  vol->updateRegion(s.aabbLo(), s.aabbHi(), !s.paintOnly);
}

int32_t lf_cms_undo(LFCmsVolume *vol) {
  if (!vol || vol->field.empty()) return 0;
  auto bounds = vol->field.undo();
  if (!bounds) return 0;
  vol->updateRegion(bounds->lo, bounds->hi, true);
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

int32_t lf_cms_set_gpu_context(LFCmsVolume *vol,
                               void *physical_device,
                               void *device,
                               void *queue,
                               uint32_t queue_family) {
  if (!vol || !physical_device || !device || !queue) return 0;
  // A replacement Vulkan device has no cached brick meshes. Rebuild from
  // the live field while the old device still exists to destroy its mesher.
  const bool rebuild = vol->gpuActive() && !vol->field.empty();
  try {
    cms::ComputeContext ctx{};
    ctx.physical = static_cast<VkPhysicalDevice>(physical_device);
    ctx.device = static_cast<VkDevice>(device);
    ctx.queue = static_cast<VkQueue>(queue);
    ctx.queueFamily = queue_family;
    vol->gpuMesher = std::make_unique<cms::GpuBrickMesher>(ctx);
    vol->gpuMesher->setUniformLevel(vol->mesher.uniformLevel());
    vol->gpuMesher->setLod(vol->adaptiveLod, vol->normalAngleDeg);
    if (!vol->viewLodEnabled) {
      vol->gpuMesher->setView(std::nullopt);
    } else if (vol->lastCutView.eye.x < 1e20f) {
      vol->gpuMesher->setView(vol->lastCutView);
    }
    if (rebuild) vol->rebuildAll();
    return 1;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "[cms] GPU mesher init failed (falling back to CPU): %s\n", e.what());
    vol->gpuMesher.reset();
    vol->useGpu = false;
    if (rebuild) vol->rebuildAll();
    return 0;
  }
}

void lf_cms_set_use_gpu(LFCmsVolume *vol, int32_t use_gpu) {
  if (!vol) return;
  const bool want = (use_gpu != 0);
  if (vol->useGpu == want) return;
  vol->useGpu = want;
  if (!vol->field.empty()) {
    vol->rebuildAll();
  }
}

void lf_cms_set_uniform_level(LFCmsVolume *vol, int32_t level) {
  if (!vol) return;
  vol->mesher.setUniformLevel(level);
  if (vol->gpuMesher) vol->gpuMesher->setUniformLevel(level);
  vol->rebuildAll();
}

void lf_cms_set_lod(LFCmsVolume *vol, int32_t uniform_level,
                    int32_t adaptive, float normal_angle_deg,
                    int32_t view_lod, float pixel_error) {
  if (!vol) return;
  vol->adaptiveLod = (adaptive != 0);
  vol->normalAngleDeg = normal_angle_deg > 0.0f ? normal_angle_deg : 70.0f;
  vol->mesher.setUniformLevel(uniform_level);
  vol->mesher.setLod(vol->adaptiveLod, vol->normalAngleDeg);
  if (vol->gpuMesher) {
    vol->gpuMesher->setUniformLevel(uniform_level);
    vol->gpuMesher->setLod(vol->adaptiveLod, vol->normalAngleDeg);
  }
  vol->viewLodEnabled = (view_lod != 0);
  vol->pixelError = std::clamp(pixel_error, 0.5f, 64.0f);
  vol->lastCutView.eye = vec3(1e30f);
  if (!vol->viewLodEnabled) {
    vol->mesher.setView(std::nullopt);
    if (vol->gpuMesher) vol->gpuMesher->setView(std::nullopt);
  }
  vol->rebuildAll();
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
  if (float(hlslpp::length(v.eye - vol->lastCutView.eye)) < step &&
      std::fabs(v.focalPx - vol->lastCutView.focalPx) < 1.0f &&
      std::fabs(v.pixelError - vol->lastCutView.pixelError) < 1e-3f) {
    return 0;
  }
  // Only past the move threshold: an early-out every frame would bury the
  // refreshes that matter under thousands of empty zones.
  ZoneScopedN("CMS refresh view");
  vol->lastCutView = v;
  vol->mesher.setView(v);
  if (vol->gpuMesher) vol->gpuMesher->setView(v);
  if (vol->gpuActive()) vol->gpuMesher->refreshView(vol->field);
  else vol->mesher.refreshView(vol->field);
  // Only the chunks the remeshed or dropped blocks reach; the margin is
  // updateRegion's, for crossings a cell past a block's walls.
  uint64_t mask = 0;
  const float margin = vol->field.cellSize() * 2.0f;
  for (u32 node : vol->changedNodes()) {
    vec3 lo, hi;
    vol->field.nodeBounds(node, lo, hi);
    mask |= vol->chunksInBounds(lo - vec3(margin), hi + vec3(margin));
  }
  if (mask) vol->syncChunks(mask);
  // Only when a chunk really differs: the caller re-uploads what is dirty.
  return vol->dirtyMask != 0 ? 1 : 0;
}

void lf_cms_set_collect_contours(LFCmsVolume *vol, int32_t on) {
  if (!vol) return;
  const bool want = (on != 0);
  if (vol->mesher.collectContours() == want) return;
  vol->mesher.setCollectContours(want);
  if (!vol->field.empty() && !vol->gpuActive()) {
    vol->rebuildAll();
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
    const cms::BrickCut &cut = vol->gpuActive() ? vol->gpuMesher->cut() : vol->mesher.cut();
    if (cut.matches(vol->field)) {
      const auto &nodes = vol->field.nodes();
      cut.forEachBlock(vol->field, [&](u32 node, cms::LatticeIndex origin) {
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
      if (!n.isLeaf() || (i != 0 && n.parent == ~0u)) continue;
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
    if (vol->field.generated() && !vol->mesher.cut().view() && vol->mesher.uniformLevel() < 0) {
      // A fresh handle has no camera yet. Avoid a full-depth build on load.
      vol->viewLodEnabled = true;
      vol->lastCutView = {vec3(0, 0, 4 * vol->field.extent()), 480, vol->pixelError};
      vol->mesher.setView(vol->lastCutView);
      if (vol->gpuMesher) vol->gpuMesher->setView(vol->lastCutView);
    }
    vol->rebuildAll();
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
  vol->syncFlatVertices();
  const cms::ShadedMesh &m = vol->mesh();
  if (out_vertices) *out_vertices = vol->vertices.data();
  if (out_vertex_count) *out_vertex_count = static_cast<uint32_t>(vol->vertices.size());
  if (out_indices) *out_indices = m.indices.data();
  if (out_index_count) *out_index_count = static_cast<uint32_t>(m.indices.size());
}

void lf_cms_dirty_chunks(const LFCmsVolume *vol,
                         const uint32_t **out_chunk_ids,
                         uint32_t *out_count) {
  if (!vol) {
    if (out_chunk_ids) *out_chunk_ids = nullptr;
    if (out_count) *out_count = 0;
    return;
  }
  if (out_chunk_ids) *out_chunk_ids = vol->dirtyList.data();
  if (out_count) *out_count = static_cast<uint32_t>(vol->dirtyList.size());
}

void lf_cms_chunk_mesh_data(const LFCmsVolume *vol,
                            uint32_t chunk_id,
                            const LFCmsVertex **out_vertices,
                            uint32_t *out_vertex_count,
                            const uint32_t **out_indices,
                            uint32_t *out_index_count) {
  if (!vol || chunk_id >= LFCmsVolume::kChunkCount) {
    if (out_vertices) *out_vertices = nullptr;
    if (out_vertex_count) *out_vertex_count = 0;
    if (out_indices) *out_indices = nullptr;
    if (out_index_count) *out_index_count = 0;
    return;
  }
  const LFCmsChunkMesh &ch = vol->chunks[chunk_id];
  if (out_vertices) *out_vertices = ch.vertices.data();
  if (out_vertex_count) *out_vertex_count = static_cast<uint32_t>(ch.vertices.size());
  if (out_indices) *out_indices = ch.indices.data();
  if (out_index_count) *out_index_count = static_cast<uint32_t>(ch.indices.size());
}

void lf_cms_clear_dirty_chunks(LFCmsVolume *vol) {
  if (!vol) return;
  vol->dirtyMask = 0;
  vol->dirtyList.clear();
}

void lf_cms_stats(const LFCmsVolume *vol, LFCmsStats *out_stats) {
  if (!out_stats) return;
  std::memset(out_stats, 0, sizeof *out_stats);
  if (!vol || vol->field.empty()) return;
  const bool gpu = vol->gpuActive();
  const cms::MeshStats &ms = gpu ? vol->gpuMesher->stats() : vol->mesher.stats();
  // The editor protocol still reports a 32-bit diagnostic.
  out_stats->cells_per_side = u32(std::min<i64>(vol->field.cellsPerSide(), UINT32_MAX));
  out_stats->cell_size = vol->field.cellSize();
  out_stats->live_bricks = vol->field.liveBricks();
  out_stats->cached_bricks = ms.bricks;
  out_stats->remeshed_bricks = ms.remeshed;
  out_stats->triangles = ms.tris;
  out_stats->open_loops = ms.openLoops;
  out_stats->edit_count = vol->field.editCount();
  out_stats->last_remesh_ms = gpu ? vol->gpuMesher->lastUploadMs() : vol->mesher.lastRemeshMs();
  out_stats->last_assemble_ms = gpu ? 0.0f : vol->mesher.lastAssembleMs();
  out_stats->last_gpu_ms = gpu ? vol->gpuMesher->lastGpuMs() : 0.0f;
  out_stats->using_gpu = gpu ? 1u : 0u;
  const cms::BrickCut &cut = gpu ? vol->gpuMesher->cut() : vol->mesher.cut();
  if (cut.matches(vol->field)) {
    const auto &nodes = vol->field.nodes();
    cut.forEachBlock(vol->field, [&](u32 node, cms::LatticeIndex origin) {
      if (nodes[node].bricksBelow == 0) return;
      const int idx = static_cast<int>(cut.reasonOfBrick(origin));
      if (idx >= 0 && idx < 6) ++out_stats->reason_counts[idx];
    });
  }
}

}  // extern "C"
