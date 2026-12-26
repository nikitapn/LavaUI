// C API wrapper over cms::BrickField + cms::BrickMesher.

#include <map>
#include <atomic>
#include <mutex>
#include "lava_forge_cms.h"
#include "voxel/cms/vein.hpp"
#include "voxel/cms/collision_mesh.hpp"
#include "voxel/cms/compute_device.hpp"
#include "voxel/cms/water_tiles.hpp"
#include "voxel/cms/water_view.hpp"
#include "voxel/cms/biome.hpp"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/erosion_noise.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/gpu_brick_mesh.hpp"
#include "voxel/cms/parallel.hpp"
#include "voxel/cms/trace_memory.hpp"
#include "voxel/cms/procedural.hpp"
#include "voxel/cms/planet_asset.hpp"
#include "voxel/cms/snapshot.hpp"
#include "voxel/cms/stamp.hpp"
#include "voxel/cms/water_lattice.hpp"
#include "voxel/cms/live_rivers.hpp"
#include "voxel/cms/rivers.hpp"
#include "voxel/cms/water_map.hpp"
#include "voxel/cms/water_pages.hpp"
#include "voxel/cms/surface_flow.hpp"
#include "voxel/cms/volume_surface.hpp"
#include "voxel/cms/gpu_volume_flow.hpp"
#include "voxel/cms/hybrid_water.hpp"
#include "voxel/cms/pipe_network.hpp"
#include "voxel/planet.hpp"
#include "tracy/Tracy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstring>
#include <ext/stdio_filebuf.h>
#include <fstream>
#include <unistd.h>
#include <chrono>
#include <future>
#include <optional>
#include <bit>
#include <utility>
#include <numeric>
#include <memory>
#include <string>
#include <vector>

static float smoothstepF(float e0, float e1, float x) {
  float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// What a planet's biome reads at a point besides its normal: the water the
// bake recorded there and the noise that wanders the climate lines. Flat
// triangles repeat each point about six times, so callers cache these by
// exact position; they depend on nothing else, so the cache cannot make the
// result depend on the order vertices arrive in.
struct PlanetSite {
  float area = 0, deposit = 0, jitter = 0;
};
struct SiteKey {
  u32 x, y, z;
  bool operator==(const SiteKey&) const = default;
};
struct SiteKeyHash {
  using is_avalanching = void;
  u64 operator()(const SiteKey& k) const {
    return ankerl::unordered_dense::detail::hash_bytes(&k, sizeof k);
  }
};
using SiteCache = cms::HashMap<SiteKey, PlanetSite, SiteKeyHash>;

// `tolerance` lets a coarse block read the matching coarse flow level, as
// its geometry does. `flow` is empty unless the terrain stores channels.
static PlanetSite planetSite(const vec3& p, const vec3& radial, const cms::FlowFn& flow, float tolerance) {
  PlanetSite site;
  // Wanders the climate lines over a few hundred metres on a 10 km planet.
  site.jitter = float(cms::erosion::noise::fbm({radial.x, radial.y, radial.z}, 24.0, 3, 0x5eed));
  if (flow) {
    const cms::TerrainFlow f = flow(p, tolerance);
    site.area = f.area;
    site.deposit = f.deposit;
  }
  return site;
}

// Fast procedural fallback weights for unpainted (`LF_CMS_MAT_AUTO`) corners so
// painted materials blend smoothly into automatic slope/height terrain.
// A planet follows its climate and, when its terrain stores flow channels,
// its water (see cms::planetLayers).
static cms::SurfaceLayers autoMaterialWeights(const vec3 &p, const vec3 &n, const cms::BrickField& field,
                                              const cms::FlowFn& flow, float tolerance, SiteCache* sites) {
  if (field.isPlanet()) {
    const float r = float(field.planetRadius());
    const float d = hlslpp::length(p);
    const vec3 radial = p / std::max(d, 1e-6f);
    PlanetSite site;
    if (sites) {
      const SiteKey key{std::bit_cast<u32>(float(p.x)), std::bit_cast<u32>(float(p.y)), std::bit_cast<u32>(float(p.z))};
      auto [it, fresh] = sites->try_emplace(key);
      if (fresh) it->second = planetSite(p, radial, flow, tolerance);
      site = it->second;
    } else {
      site = planetSite(p, radial, flow, tolerance);
    }
    cms::BiomeSample s;
    s.height = cms::climateHeight(d - r, r);
    s.latitude = std::abs(float(radial.y));
    s.up = float(hlslpp::dot(n, radial));
    s.area = site.area;
    s.deposit = site.deposit;
    s.jitter = site.jitter;
    return field.isAirless() ? cms::airlessLayers(s) : cms::planetLayers(s);
  }
  const float up = std::clamp(float(n.y), 0.0f, 1.0f);
  const float macro = noise::perlin(vec2(p.x * 0.045f, p.z * 0.045f));
  const float snowLine = -1.5f + macro * 5.0f;
  const float snowElev = smoothstepF(snowLine - 3.5f, snowLine + 3.5f, p.y);
  const float rawSnow = snowElev * smoothstepF(0.54f, 0.80f, up);
  const float rawDirt = (1.0f - snowElev * 0.85f) * smoothstepF(0.56f, 0.82f, up);
  const float rawRock = std::clamp(1.0f - std::max(rawSnow, rawDirt) * 0.92f, 0.0f, 1.0f);
  const float sum = std::max(rawRock + rawDirt + rawSnow, 1e-4f);
  cms::SurfaceLayers out;
  out.rock = rawRock / sum;
  out.dirt = rawDirt / sum;
  out.snow = rawSnow / sum;
  return out;
}

struct LFCmsChunkMesh {
  vec3 origin{0};
  std::vector<LFCmsVertex> vertices;
  std::vector<uint32_t> indices;
  // Of the triangles as a set (see triangleSetHash): a chunk re-split to the
  // same triangles is not dirty, whichever order they came back in. 0 empty.
  uint64_t hash = 0;
};

// Order-independent hash of a chunk's triangles: a sum of per-triangle
// mixes, since the GPU mesher's output order varies run to run. Lets a LOD
// refresh skip re-uploading chunks whose content did not change.
static uint64_t triangleSetHash(const std::vector<LFCmsVertex>& vertices) {
  uint64_t sum = 0;
  constexpr size_t kTriWords = 3 * sizeof(LFCmsVertex) / sizeof(uint32_t);
  for (size_t t = 0, n = vertices.size() / 3; t < n; ++t) {
    uint32_t words[kTriWords];
    std::memcpy(words, &vertices[3 * t], sizeof words);
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t w = 0; w < kTriWords; ++w) {
      h ^= words[w];
      h *= 0xFF51AFD7ED558CCDull;
      h ^= h >> 32;
    }
    sum += h;
  }
  return sum;
}

struct LFCmsPlanet {
  cms::PlanetAsset asset;
};

struct LFCmsRecipe {
  cms::ProceduralRecipe recipe;
};

struct LFCmsVolume {
  cms::BrickField field;
  cms::BrickMesher mesher;
  std::unique_ptr<cms::GpuBrickMesher> gpuMesher;
  bool useGpu = false;
  // The device the mesher was given, for the volumetric water's GPU solver.
  std::optional<cms::ComputeContext> compute;

  mutable std::vector<LFCmsVertex> vertices;
  mutable std::vector<u32> flatIndices;
  mutable bool flatDirty = true;
  using Chunks = cms::HashMap<u32, std::shared_ptr<const LFCmsChunkMesh>>;
  Chunks chunks, nextChunks;
  std::vector<u32> chunkIds, dirtyList, nextIds, nextDirty;
  std::vector<LFCmsDebugLine> debugLines;

  // Keep shaded vertices in volume space so a split or merge can change
  // their chunk origin without resampling per-corner materials.
  struct BrickVertices {
    uint64_t version = 0, hash = 0;
    std::vector<LFCmsVertex> vertices;
  };
  cms::HashMap<u32, BrickVertices> brickChunks;
  bool adaptiveLod = true;
  float normalAngleDeg = 70.0f;
  bool viewLodEnabled = false;
  float pixelError = 2.0f;
  cms::LodView lastCutView{vec3(1e30f), 0.0f, 0.0f};

  std::vector<cms::Vein> veins;

  bool gpuActive() const { return useGpu && gpuMesher != nullptr; }

  // The active mesher's per-block cache, whichever it is.
  template <class Fn> void forEachCachedBrick(Fn &&fn) const {
    if (gpuActive()) gpuMesher->forEachCachedBrick(fn);
    else mesher.forEachCachedBrick(fn);
  }
  const cms::ShadedMesh &mesh() const { return gpuActive() ? gpuMesher->mesh() : mesher.mesh(); }

  // Materials come from the lattice of the brick that meshed the vertex.
  // A coarse block then shades from its own (possibly derived) brick and
  // never reads the fine edits beneath it, which an orbital view must not.
  LFCmsVertex makeVertex(const vec3 &p, const vec3 &nm,
                         float lo, float invCell, i64 maxIdx, i64 stride = 1,
                         SiteCache* sites = nullptr) const {
    LFCmsVertex v{};
    v.position[0] = p.x; v.position[1] = p.y; v.position[2] = p.z;
    v.normal[0] = nm.x;  v.normal[1] = nm.y;  v.normal[2] = nm.z;

    const vec3 g = (p - vec3(lo)) * (invCell / float(stride));
    const auto c0 = cms::LatticeIndex::floorClamped(g, (maxIdx + 1) / stride - 1);
    const vec3 f = hlslpp::clamp(g - c0.asFloat(), vec3(0.0f), vec3(1.0f));
    cms::SurfaceLayers autoW;
    bool computedAuto = false;
    float wDirt = 0.0f, wSnow = 0.0f, wIce = 0.0f, wGrass = 0.0f, wOil = 0.0f, wDug = 0.0f, wSoil = 0.0f;
    for (int k = 0; k < 8; ++k) {
      const cms::ivec3 off = cms::cornerOffset(k);
      const float wt = (off.x ? f.x : 1.0f - f.x) *
                       (off.y ? f.y : 1.0f - f.y) *
                       (off.z ? f.z : 1.0f - f.z);
      if (wt <= 0.0f) continue;
      const u8 mat = field.cornerMaterial((c0 + off) * stride, stride);
      switch (mat) {
        case LF_CMS_MAT_ROCK:
          wDug += wt;
          break;
        case LF_CMS_MAT_FILLED_ROCK:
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
        case LF_CMS_MAT_OIL:
          wOil += wt;
          break;
        default:
          if (mat == LF_CMS_MAT_AUTO) wSoil += wt;
          if (!computedAuto) {
            autoW = autoMaterialWeights(p, nm, field, flow, field.cellSize() * float(stride), sites);
            computedAuto = true;
          }
          wDirt += wt * autoW.dirt;
          wSnow += wt * autoW.snow;
          wIce += wt * autoW.ice;
          wGrass += wt * autoW.grass;
          break;
      }
    }
    // Two signed pairs, as cms::packLayers and voxel_body.glsl agree.
    // Beyond what those two can be, oil: 3 is all of it.
    v.uv[0] = wDirt - wIce + 3.0f * wOil;
    v.uv[1] = wSnow - wGrass;
    // Ore goes into how long the normal is, for there is no other place left:
    // 1 of iron makes it 2, and 1 of copper 3.
    if (!veins.empty() && wDug + wSoil > 0.0f) {
      double most = 0.0;
      uint32_t kind = 0;
      for (const cms::Vein& vein : veins)
        if (double share = vein.share(p.x, p.y, p.z); share > 0.0) {
          share *= double(wDug) + (wSoil > 0.0f ? double(wSoil) * vein.worn(p.x, p.y, p.z) : 0.0);
          if (share > most) most = share, kind = vein.is.kind;
        }
      const float longer = 1.0f + float(most) * float(kind);
      for (float& n : v.normal) n *= longer;
    }
    return v;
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

  // Each nonempty mesh block belongs to exactly one chunk. Walk up only
  // paths with geometry, so empty siblings and cached levels cost no draws.
  // A node index stays stable while selected. After recycling it, comparing
  // both the origin and triangle hash makes reuse a replacement.
  void syncChunks() {
    ZoneScopedN("CMS sync chunks");
    constexpr u32 maxBlocks = 64;
    struct Visit {
      u32 node;
      const cms::ShadedMesh* mesh;
      uint64_t version;
      BrickVertices* cached = nullptr;
    };
    const auto& nodes = field.nodes();
    std::vector<Visit> visits;
    cms::HashMap<u32, u32> counts;
    forEachCachedBrick([&](u32 node, const cms::ShadedMesh& bm, uint64_t version) {
      if (bm.indices.empty()) return;
      visits.push_back({node, &bm, version});
      for (u32 i = node; i != ~0u; i = nodes[i].parent) ++counts[i];
    });

    struct Group {
      u32 id;
      vec3 origin{0};
      std::vector<BrickVertices*> parts;
      size_t size = 0;
      uint64_t hash = 0;
      std::shared_ptr<const LFCmsChunkMesh> mesh;
    };
    cms::HashMap<u32, Group> groups;
    cms::HashMap<u32, BrickVertices> live;
    live.reserve(visits.size());
    // Populate first so dense storage cannot move once groups borrow pointers.
    for (const auto& v : visits) live.try_emplace(v.node);
    std::vector<Visit*> stale;
    for (auto& v : visits) {
      auto& part = live.at(v.node);
      const auto old = brickChunks.find(v.node);
      if (old != brickChunks.end() && old->second.version == v.version)
        part = std::move(old->second);
      else
        stale.push_back(&v);
      v.cached = &part;
      u32 id = v.node;
      while (nodes[id].parent != ~0u && counts.at(nodes[id].parent) <= maxBlocks)
        id = nodes[id].parent;
      auto& group = groups[id];
      group.id = id;
      group.parts.push_back(&part);
    }

    const float lo = field.domainLo();
    const float invCell = 1.0f / field.cellSize();
    const i64 maxIdx = field.cellsPerSide() - 1;
    cms::parallelFor(stale.size(), [&](size_t i) {
      const auto& v = *stale[i];
      auto& part = *v.cached;
      part.version = v.version;
      const i64 stride = field.generated() ? field.brickStride(nodes[v.node].depth) : 1;
      part.vertices.reserve(v.mesh->indices.size());
      SiteCache sites;
      for (u32 k : v.mesh->indices)
        part.vertices.push_back(makeVertex(v.mesh->positions[k], v.mesh->normals[k], lo, invCell, maxIdx, stride, &sites));
      part.hash = triangleSetHash(part.vertices);
    });

    // Hash in volume space, before translating to the local vertex buffer.
    // Pick the box point closest to zero, so subtracting the origin keeps
    // low bits for chunks on either side of the coordinate planes.
    std::vector<Group*> changed;
    for (auto& [id, g] : groups) {
      for (const auto* part : g.parts) {
        g.size += part->vertices.size();
        g.hash += part->hash;
      }
      vec3 a, b;
      field.nodeBounds(id, a, b);
      g.origin = hlslpp::clamp(vec3(0), a, b);
      auto old = chunks.find(id);
      if (old != chunks.end() && old->second->hash == g.hash &&
          old->second->vertices.size() == g.size && hlslpp::all(old->second->origin == g.origin))
        g.mesh = old->second;
      else
        changed.push_back(&g);
    }
    cms::parallelFor(changed.size(), [&](size_t i) {
      auto& g = *changed[i];
      auto ch = std::make_shared<LFCmsChunkMesh>();
      ch->origin = g.origin;
      ch->hash = g.hash;
      ch->vertices.reserve(g.size);
      ch->indices.resize(g.size);
      for (const auto* part : g.parts) {
        for (auto v : part->vertices) {
          for (int axis = 0; axis < 3; ++axis) v.position[axis] -= g.origin[axis];
          ch->vertices.push_back(v);
        }
      }
      std::iota(ch->indices.begin(), ch->indices.end(), 0u);
      g.mesh = std::move(ch);
    });
    brickChunks = std::move(live);
    nextIds.clear();
    nextDirty.clear();
    for (auto& [id, g] : groups) {
      nextChunks.emplace(id, std::move(g.mesh));
      nextIds.push_back(id);
    }
    for (const auto* g : changed) nextDirty.push_back(g->id);
    for (const auto& [id, ch] : chunks)
      if (!nextChunks.contains(id)) nextDirty.push_back(id);
    ZoneValue(nextDirty.size());
    flatDirty = true;
  }

  // Publication is the only handoff to the renderer. The old snapshot stays
  // readable while a worker builds the next one. Free it on the next worker.
  void publish() {
    ZoneScopedN("CMS publish");
    chunks.swap(nextChunks);
    chunkIds.swap(nextIds);
    dirtyList.insert(dirtyList.end(), nextDirty.begin(), nextDirty.end());
    std::sort(dirtyList.begin(), dirtyList.end());
    dirtyList.erase(std::unique(dirtyList.begin(), dirtyList.end()), dirtyList.end());
  }

  /// Legacy flat vertex buffer for `lf_cms_mesh_data` (populated lazily).
  void syncFlatVertices() const {
    if (!flatDirty) return;
    // Per brick, so materials match the chunks (see makeVertex).
    vertices.clear();
    const float lo = field.domainLo();
    const float invCell = field.cellSize() > 0.0f ? (1.0f / field.cellSize()) : 1.0f;
    const i64 maxIdx = field.cellsPerSide() - 1;
    const auto& nodes = field.nodes();
    forEachCachedBrick([&](u32 node, const cms::ShadedMesh& part, uint64_t) {
      const i64 stride = field.generated() ? field.brickStride(nodes[node].depth) : 1;
      SiteCache sites;
      for (u32 k : part.indices)
        vertices.push_back(makeVertex(part.positions[k], part.normals[k], lo, invCell, maxIdx, stride, &sites));
    });
    flatIndices.resize(vertices.size());
    std::iota(flatIndices.begin(), flatIndices.end(), 0u);
    flatDirty = false;
  }

  bool generated = false;
  // Whether anybody looks at the terrain (lf_cms_set_meshed).
  bool meshed = true;
  // What the water follows (lf_cms_ground_follow): an epoch, unique across
  // volumes, taken whenever the field is replaced (generate, bake, load),
  // and the bounds of every geometry edit and undo since.
  u64 fieldEpoch = 0;
  std::vector<cms::BrickField::Bounds> editLog;
  // Built structures (lf_cms_set_solids), replaced whole: a flood step keeps
  // the ones it started with. Where they change is in editLog too, since to
  // the water that is an edit like any other.
  std::shared_ptr<const cms::Solids> solids;
  void newField() {
    waitFlood();
    static std::atomic<u64> epochs{0};
    fieldEpoch = ++epochs;
    editLog.clear();
  }
  // The datum radius of a radial field, 0 otherwise. Set on the calling
  // thread when generation is requested or a file loads, so the renderer can
  // read it every frame without waiting for the worker.
  double planetRadius = 0;

  // 7D read-ahead. The planet handle may be released by the engine; the
  // asset shares its open file and tile cache with the field's source.
  std::optional<cms::PlanetAsset> terrain;
  // The terrain's flow query, built once: chunk building asks per vertex.
  cms::FlowFn flow;
  void setTerrain(const cms::PlanetAsset* asset) {
    terrain.reset();
    flow = {};
    if (!asset) return;
    terrain = *asset;
    flow = terrain->source().flow;
  }
  size_t readAhead = 32u << 20;
  vec3 velocity{0.0f}, sampleEye{0.0f};
  std::chrono::steady_clock::time_point sampleTime{};
  bool hasSample = false;
  float lastJobSeconds = 0.0f;
  // A failed cut can leave the mesher's cut half built. Start over.
  bool needsRebuild = false;

  // Smooth the camera velocity across refresh calls, whether or not they
  // start a cut, so prediction keeps working while a cut is in flight.
  void sampleCamera(const vec3& eye) {
    const auto now = std::chrono::steady_clock::now();
    if (hasSample) {
      const float dt = std::chrono::duration<float>(now - sampleTime).count();
      if (dt > 1.0f) velocity = vec3(0.0f);
      else if (dt > 1e-3f) velocity = 0.5f * velocity + 0.5f * (eye - sampleEye) / dt;
      else return;
    }
    hasSample = true;
    sampleEye = eye;
    sampleTime = now;
  }

  // Queue reads for a view, terrain and edits sharing the budget.
  void prefetchView(const cms::LodView& v) const {
    if (!readAhead) return;
    field.prefetch(v.eye, v.focalPx, v.pixelError, readAhead / 2);
    if (terrain) terrain->prefetch(v.eye, v.focalPx, v.pixelError, field.cellSize(), readAhead / 2);
  }
  // A failed tile read can interrupt a corner pass. Keep the published
  // chunks, but never reuse the partial cut or expose it through the C API.
  mutable std::string terrainError;
  void failTerrain(const cms::PlanetAsset::ReadError& error) const {
    terrainError = error.what();
    std::fprintf(stderr, "[cms] %s; reload terrain to retry\n", error.what());
  }

  bool asynchronous = false;
  std::future<void> pending;

  // A volumetric water step (lf_cms_flood_step) samples the field on its
  // own thread. Reads may overlap, writes may not: every writer, on this
  // thread or the cut worker, waits for the step first, and a step never
  // starts while a cut is in flight.
  std::shared_future<void> floodJob;
  // A ground follow (lf_cms_ground_follow) reads the field the same way,
  // on its own thread, under the same rules.
  std::shared_future<void> groundJob;
  void waitFlood() const {
    if (!floodJob.valid() && !groundJob.valid()) return;
    ZoneScopedN("CMS wait flood");
    if (floodJob.valid()) floodJob.wait();
    if (groundJob.valid()) groundJob.wait();
  }
  bool floodBusy() const {
    const auto busy = [](const std::shared_future<void>& job) {
      return job.valid() && job.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
    };
    return busy(floodJob) || busy(groundJob);
  }
  // A view refresh backed off for a water step. The next step waits until
  // it runs: steps follow each other closely, and a slow flood would
  // otherwise starve the terrain's LOD.
  bool cutWaiting = false;

  // The engine owns the published snapshot. One worker at a time owns the
  // mutable field, mesher and per-brick cache. Explicit edits/configuration
  // synchronise with that owner. A camera refresh never waits.
  template<class Fn> void schedule(Fn fn) {
    if (!terrainError.empty()) return;
    waitFlood();
    auto work = [this, fn = std::move(fn)] {
      ZoneScopedN("CMS prepare chunks");
      nextChunks.clear();
      fn();
      if (meshed) syncChunks();
    };
    if (asynchronous) {
      try {
        pending = std::async(std::launch::async, work);
        return;
      } catch (const std::system_error& e) {
        // An upload may still borrow the published chunks. Even if thread
        // creation fails, defer the swap until the owner polls or finishes.
        std::fprintf(stderr, "[cms] running mesh inline: %s\n", e.what());
        std::promise<void> ready;
        pending = ready.get_future();
        try {
          work();
          ready.set_value();
        } catch (...) {
          ready.set_exception(std::current_exception());
        }
        return;
      }
    }
    try {
      work();
      publish();
    } catch (const cms::PlanetAsset::ReadError& error) {
      failTerrain(error);
    } catch (const std::exception& e) {
      // Keep the last complete publication: an unreadable edit page must
      // never be replaced by generated terrain.
      std::fprintf(stderr, "[cms] mesh failed: %s\n", e.what());
      failCut();
    }
  }

  void failCut() {
    brickChunks.clear();
    nextChunks.clear();
    lastCutView.eye = vec3(1e30f);
    needsRebuild = true;
  }

  int finish(bool wait = true) {
    // An edit or a new field follows a waited finish on this thread.
    if (wait) waitFlood();
    if (!pending.valid()) return 0;
    if (!wait && pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return -1;
    try {
      pending.get();
      publish();
      return 1;
    } catch (const cms::PlanetAsset::ReadError& error) {
      failTerrain(error);
      return -2;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "[cms] background mesh failed: %s\n", e.what());
      failCut();
      return -2;
    }
  }

  void rebuild() {
    if (!meshed) return;
    ZoneScopedN("CMS rebuild all");
    brickChunks.clear();
    if (gpuActive()) gpuMesher->rebuild(field);
    else mesher.rebuild(field);
  }
  void rebuildAll() {
    if (!field.empty()) schedule([this] { rebuild(); });
  }

  void updateRegion(vec3 lo, vec3 hi, bool remesh) {
    schedule([this, lo, hi, remesh] {
      if (!meshed) return;
      ZoneScopedN("CMS update region");
      if (remesh || field.generated()) {
        if (gpuActive()) gpuMesher->update(field, lo, hi);
        else mesher.update(field, lo, hi);
      }
      const vec3 margin(field.cellSize() * 2.0f);
      const auto [a, b] = field.updateBounds(lo - margin, hi + margin);
      forgetBrickChunks(a, b);
    });
  }
};

static void writeError(char *buf, size_t cap, const char *msg) {
  if (!buf || cap == 0) return;
  std::snprintf(buf, cap, "%s", msg ? msg : "unknown error");
}

extern "C" {

LFCmsVolume *lf_cms_create(void) { return new LFCmsVolume(); }

void lf_cms_destroy(LFCmsVolume *vol) {
  if (vol) vol->finish();
  delete vol;
}

void lf_cms_set_async(LFCmsVolume *vol, int32_t enabled) {
  if (!vol) return;
  vol->finish();
  vol->asynchronous = enabled != 0;
}

int32_t lf_cms_poll(LFCmsVolume *vol) {
  return vol ? vol->finish(false) : 0;
}

void lf_cms_set_cache_budget(LFCmsVolume *vol, size_t bytes) {
  if (!vol) return;
  vol->finish();
  vol->field.setCacheBudget(bytes);
}

void lf_cms_set_edit_cache_budget(LFCmsVolume *vol, size_t bytes) {
  if (!vol) return;
  vol->finish();
  vol->field.setEditCacheBudget(bytes);
}

void lf_cms_set_read_ahead(LFCmsVolume *vol, size_t bytes) {
  if (!vol) return;
  vol->finish();
  vol->readAhead = bytes;
}

void lf_cms_cache_stats(const LFCmsVolume *vol, LFCmsCacheStats *out) {
  if (vol && vol->pending.valid()) vol->pending.wait();
  if (!out) return;
  if (!vol) {
    *out = {};
    return;
  }
  const auto stats = vol->field.cacheStats();
  *out = {stats.budgetBytes, stats.residentBytes, stats.pinnedBytes,
          stats.editedBytes, stats.evictions, stats.editBudgetBytes,
          stats.pinnedEditBytes, stats.decodedPageBytes, stats.pageReads,
          stats.pageEvictions, stats.spillWrites, stats.derivedPageReads,
          stats.prefetchReads, stats.prefetchHits};
  if (vol->terrain) {
    const auto t = vol->terrain->stats();
    out->tile_reads = t.reads;
    out->tile_prefetch_reads = t.prefetchReads;
    out->tile_prefetch_hits = t.prefetchHits;
  }
}

void lf_cms_bake(LFCmsVolume *vol, LFCmsScene scene, float extent,
                 int32_t brick_depth) {
  if (!vol) return;
  vol->finish();
  vol->terrainError.clear();
  vol->generated = false;
  vol->planetRadius = 0; // a baked field is never radial
  vol->setTerrain(nullptr);
  vol->newField();
  vol->schedule([=] {
    vol->field.bake(static_cast<cms::Scene>(scene), extent, brick_depth);
    vol->rebuild();
  });
}

// Without a focal length the volume keeps the cut its lf_cms_set_lod
// settings describe, like a baked field.
static void prepareGeneratedView(LFCmsVolume* vol, float eye_x, float eye_y, float eye_z,
                                 float focal_px, float pixel_error) {
  vol->finish();
  vol->terrainError.clear();
  vol->generated = true;
  if (!(focal_px > 0)) return;
  vol->viewLodEnabled = true;
  vol->pixelError = std::clamp(pixel_error, 0.5f, 64.0f);
  vol->lastCutView = {vec3(eye_x, eye_y, eye_z), focal_px, vol->pixelError};
  vol->mesher.setUniformLevel(-1);
  vol->mesher.setView(vol->lastCutView);
  if (vol->gpuMesher) {
    vol->gpuMesher->setUniformLevel(-1);
    vol->gpuMesher->setView(vol->lastCutView);
  }
}

// Read only metadata, and refuse a file made for other sources before the
// volume changes. The worker then attaches the same open file.
struct OpenedEdits {
  std::shared_ptr<const cms::page::File> file;
  std::shared_ptr<const cms::SnapshotIndex> index;
};

static OpenedEdits openEdits(const char* path, const cms::SourceIdentity& expected) {
  if (!path || !*path) return {};
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error(std::string("could not open ") + path);
  auto index = std::make_shared<const cms::SnapshotIndex>(in);
  auto file = std::make_shared<const cms::page::File>(path);
  if (index->identity() != expected) {
    throw std::runtime_error("edits were made for " + cms::describe(index->identity()) +
                             ", not " + cms::describe(expected));
  }
  return {std::move(file), std::move(index)};
}

int32_t lf_cms_generate(LFCmsVolume *vol, LFCmsScene scene, float extent,
                        int32_t max_depth, float eye_x, float eye_y, float eye_z,
                        float focal_px, float pixel_error, const char *edits,
                        char *error, size_t error_capacity) {
  try {
    if (!vol) throw std::invalid_argument("missing voxel volume");
    const auto s = static_cast<cms::Scene>(scene);
    if (s >= cms::Scene::Count) throw std::invalid_argument("invalid voxel scene");
    auto opened = openEdits(edits, cms::sceneIdentity(s, extent, max_depth));
    prepareGeneratedView(vol, eye_x, eye_y, eye_z, focal_px, pixel_error);
    vol->setTerrain(nullptr);
    vol->planetRadius = s == cms::Scene::Planet || s == cms::Scene::Moon ? planet::radius(extent) : 0;
    vol->newField();
    vol->schedule([=] {
      vol->field.generate(s, extent, max_depth);
      if (opened.index) vol->field.attachFile(opened.file, opened.index);
      vol->rebuild();
    });
    return 0;
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

LFCmsPlanet* lf_cms_planet_load(const char* path, char* error, size_t error_capacity) {
  try {
    if (!path) throw std::invalid_argument("missing planet path");
    return new LFCmsPlanet{cms::PlanetAsset(path)};
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

void lf_cms_planet_destroy(LFCmsPlanet* planet) { delete planet; }

double lf_cms_planet_outer_radius(const LFCmsPlanet* planet) {
  return planet ? planet->asset.outerRadius() : 0;
}

struct LFCmsWater {
  cms::WaterState state;
  std::optional<cms::SurfaceFlow> flow;
  cms::ContentId planet;
  cms::WaterChange change;
  // Basin and column of each lattice slot, for lf_cms_water_exchange.
  cms::HashMap<u32, std::pair<u32, u32>> columnOf;
  bool indexed = false;
  // Net m³ each pool has traded since this water was solved, keyed by
  // basin << 32 | pool, for lf_cms_water_drift.
  cms::HashMap<u64, double> traded;
  // m³ of the flood's water in each pool's depth that this solve counted
  // (lf_cms_ground_water's held), by the same key.
  cms::HashMap<u64, double> heldAtSolve;
  std::vector<u8> atlas;
  std::vector<LFCmsVertex> vertices;
  std::vector<u32> indices;
  std::vector<std::array<float, 6>> moved; // lf_cms_water_moved
};

// A follow in flight: the new deltas of the columns it measured, set on
// the ground when the engine polls. A copy of the ground follows nothing.
struct GroundFollow {
  std::shared_future<void> job;
  std::shared_ptr<std::vector<std::pair<size_t, float>>> deltas;
  bool cleared = false; // a new field dropped the old deltas
  GroundFollow() = default;
  GroundFollow(const GroundFollow&) {}
  GroundFollow& operator=(const GroundFollow&) = delete;
};

struct LFCmsGround {
  cms::WaterGround ground;
  cms::ContentId planet;
  // The volume and field epoch the edits were last read from, and how
  // many of its log's entries.
  const LFCmsVolume* volume = nullptr;
  u64 epoch = 0;
  size_t edits = 0;
  GroundFollow follow;
  ~LFCmsGround() {
    if (follow.job.valid()) follow.job.wait(); // it reads `ground`
  }
};

LFCmsGround* lf_cms_planet_ground(const LFCmsPlanet* planet, uint32_t level, char* error,
                                  size_t error_capacity) {
  try {
    if (!planet) throw std::invalid_argument("missing planet");
    return new LFCmsGround{cms::WaterGround::ofPlanet(planet->asset, level), planet->asset.source().id};
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

struct LFCmsRivers {
  cms::RiverNetwork network;
  cms::RiverMesh mesh, waves;
  std::vector<u32> waveReaches; // in `waves`, not in `mesh`; the mesh thread's
  // Its live stretches, on the caller's thread.
  cms::LiveRivers live;
  const LFCmsVolume* volume = nullptr; // whose edits they follow
  u64 epoch = 0;
  size_t edits = 0;
  u64 flood = 0;    // the serial of the flood that runs them
  bool due = false; // live.update()
  bool filled = false; // the flood has their water already, from a save
  // What the mesh, made on another thread, leaves out.
  std::mutex changesMutex;
  cms::RiverChanges changes;
  std::vector<std::array<float, 6>> moved; // lf_cms_rivers_moved
  LFCmsRivers(const cms::PlanetAsset& asset, double seaLevel) : network(asset, seaLevel), live(network) {}
};
static_assert(sizeof(cms::RiverMesh::Vertex) == sizeof(LFCmsVertex));

LFCmsRivers* lf_cms_planet_rivers(const LFCmsPlanet* planet, double sea_level, char* error, size_t error_capacity) {
  try {
    if (!planet) throw std::invalid_argument("missing planet");
    if (!std::isfinite(sea_level)) throw std::invalid_argument("sea level must be finite");
    return new LFCmsRivers(planet->asset, sea_level);
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

void lf_cms_rivers_destroy(LFCmsRivers* rivers) { delete rivers; }

void lf_cms_rivers_mesh(LFCmsRivers* rivers, const float eye[3], float reach, int32_t waves,
                        const LFCmsVertex** out_vertices,
                        uint32_t* out_vertex_count, const uint32_t** out_indices, uint32_t* out_index_count) {
  *out_vertices = nullptr;
  *out_indices = nullptr;
  *out_vertex_count = *out_index_count = 0;
  if (!rivers || !eye) return;
  cms::RiverChanges changes;
  {
    std::lock_guard lock(rivers->changesMutex);
    changes = rivers->changes;
  }
  using Part = cms::RiverNetwork::Part;
  if (!waves) {
    rivers->waveReaches.clear();
    for (const auto& l : changes.losses) rivers->waveReaches.push_back(l.reach);
    std::sort(rivers->waveReaches.begin(), rivers->waveReaches.end());
  }
  auto& mesh = waves ? rivers->waves : rivers->mesh;
  mesh = rivers->network.mesh(vec3(eye[0], eye[1], eye[2]), reach, changes, waves ? Part::only : Part::without,
                              rivers->waveReaches);
  *out_vertices = reinterpret_cast<const LFCmsVertex*>(mesh.vertices.data());
  *out_vertex_count = u32(mesh.vertices.size());
  *out_indices = mesh.indices.data();
  *out_index_count = u32(mesh.indices.size());
}

LFCmsGround* lf_cms_ground_copy(const LFCmsGround* ground) {
  return ground ? new LFCmsGround(*ground) : nullptr;
}

uint32_t lf_cms_ground_cells(const LFCmsGround* ground) { return ground ? ground->ground.cells() : 0; }

void lf_cms_ground_destroy(LFCmsGround* ground) { delete ground; }

// The top of the ground in the column along unit `d` from the planet's
// centre, as a radius: the first surface met falling from `top`, no lower
// than `bottom`. `density` is negative inside.
static double columnTop(const std::function<double(const vec3&)>& density, const vec3& d,
                        double top, double bottom) {
  double r = top;
  double v = density(d * float(r));
  if (!(v > 0)) return top; // buried: the column is solid to its top
  for (int step = 0; step < 4096 && r > bottom; ++step) {
    const double next = std::max(bottom, r - std::max(0.9 * v, 0.05));
    const double w = density(d * float(next));
    if (!(w > 0)) {
      // Bisect the bracket [next, r] to a centimetre.
      double lo = next, hi = r;
      while (hi - lo > 0.01) {
        const double mid = 0.5 * (lo + hi);
        (density(d * float(mid)) > 0 ? hi : lo) = mid;
      }
      return 0.5 * (lo + hi);
    }
    r = next;
    v = w;
  }
  return bottom;
}

// Overlapping boxes, merged where the union costs no more columns than
// the pair: a stroke of a large brush logs dozens of nearly equal boxes.
static void mergeBoxes(std::vector<cms::BrickField::Bounds>& boxes) {
  const auto volume = [](const vec3& lo, const vec3& hi) {
    const vec3 s = hlslpp::max(hi - lo, vec3(0.0f));
    return double(s.x) * s.y * s.z;
  };
  for (bool merged = true; merged;) {
    merged = false;
    for (size_t a = 0; a < boxes.size(); ++a)
      for (size_t b = a + 1; b < boxes.size(); ++b) {
        const vec3 lo = hlslpp::min(boxes[a].lo, boxes[b].lo), hi = hlslpp::max(boxes[a].hi, boxes[b].hi);
        if (volume(lo, hi) > volume(boxes[a].lo, boxes[a].hi) + volume(boxes[b].lo, boxes[b].hi)) continue;
        boxes[a] = {lo, hi};
        boxes[b] = boxes.back();
        boxes.pop_back();
        --b;
        merged = true;
      }
  }
}

int32_t lf_cms_ground_follow(LFCmsGround* ground, LFCmsVolume* vol) try {
  if (!ground || !vol) return 0;
  GroundFollow& follow = ground->follow;
  if (follow.job.valid()) {
    if (follow.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return -1;
    const auto job = std::exchange(follow.job, {});
    const auto deltas = std::exchange(follow.deltas, nullptr);
    bool changed = std::exchange(follow.cleared, false);
    job.get(); // a failed tile read lands in the catch below
    for (const auto& [slot, delta] : *deltas) changed = ground->ground.setDelta(slot, delta) || changed;
    return changed;
  }
  // A cut or generation in flight may be reading or replacing the field.
  if (vol->pending.valid() &&
      vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    return -1;
  if (!vol->terrainError.empty() || vol->field.empty() || !vol->field.generated() ||
      !vol->field.isPlanet())
    return 0;
  std::vector<cms::BrickField::Bounds> regions;
  if (ground->volume != vol || ground->epoch != vol->fieldEpoch) {
    // Another field: every edit it holds, saved ones included.
    follow.cleared = ground->ground.edited();
    ground->ground.clearDeltas();
    regions = vol->field.editedRegions();
    ground->volume = vol;
    ground->epoch = vol->fieldEpoch;
  } else {
    regions.assign(vol->editLog.begin() + std::min(ground->edits, vol->editLog.size()),
                   vol->editLog.end());
  }
  ground->edits = vol->editLog.size();
  if (regions.empty()) return std::exchange(follow.cleared, false);

  // Measuring a big edit's columns takes seconds: never on the engine's
  // frame. The job reads the field as a flood step does, so writers and
  // cuts wait for it (waitFlood, floodBusy), and reads `ground` only:
  // nothing changes it until this call applies the result.
  follow.deltas = std::make_shared<std::vector<std::pair<size_t, float>>>();
  follow.job = std::async(std::launch::async, [wg = &ground->ground, field = &vol->field,
                                               regions = std::move(regions), out = follow.deltas]() mutable {
    ZoneScopedN("CMS ground follow");
    ZoneValue(regions.size());
    mergeBoxes(regions);
    // Each column once, measured from above the highest box over it and
    // above its unedited ground (a box under the surface, a cave, must not
    // read as the column's top) down past the lowest.
    const double radius = wg->radius();
    struct Span { size_t slot; vec3 d; double top, bottom; };
    std::vector<Span> columns;
    std::vector<u32> index(wg->slots(), ~0u);
    {
      ZoneScopedN("CMS ground follow gather");
      for (const auto& b : regions) {
        double near = std::numeric_limits<double>::infinity(), far = 0;
        for (u32 k = 0; k < 8; ++k) {
          const vec3 p(k & 1 ? b.hi.x : b.lo.x, k & 2 ? b.hi.y : b.lo.y, k & 4 ? b.hi.z : b.lo.z);
          const double r = hlslpp::length(p);
          near = std::min(near, r), far = std::max(far, r);
        }
        wg->columnsThrough(b.lo, b.hi, [&](size_t slot, const vec3& d) {
          const double base = radius + wg->base(slot);
          const double top = std::max(far, base) + 4, bottom = std::min(near, base) - 4;
          u32& at = index[slot];
          if (at == ~0u) {
            at = u32(columns.size());
            columns.push_back({slot, d, top, bottom});
          } else {
            columns[at].top = std::max(columns[at].top, top);
            columns[at].bottom = std::min(columns[at].bottom, bottom);
          }
        });
      }
    }
    {
      ZoneScopedN("CMS ground follow columns");
      ZoneValue(columns.size());
      out->resize(columns.size());
      cms::parallelFor(columns.size(), [&](size_t k) {
        const Span& c = columns[k];
        const double now = columnTop([&](const vec3& p) { return double(field->sample(p)); }, c.d, c.top, c.bottom);
        const double was = columnTop([&](const vec3& p) { return double(field->sourceSample(p)); }, c.d, c.top, c.bottom);
        (*out)[k] = {c.slot, float(now - was)};
      });
    }
  }).share();
  vol->groundJob = follow.job;
  return -1;
} catch (const cms::PlanetAsset::ReadError& error) {
  vol->failTerrain(error);
  return 0;
}

static LFCmsWater* publishWater(std::unique_ptr<LFCmsWater> water, double radius) {
  const cms::LakeMesh lakes = cms::lakeSurfaces(water->change, radius);
  water->atlas = water->change.rgba();
  water->vertices.resize(lakes.positions.size());
  for (size_t v = 0; v < lakes.positions.size(); ++v) {
    const auto& p = lakes.positions[v];
    const auto& n = lakes.normals[v];
    water->vertices[v] = LFCmsVertex{{float(p.x), float(p.y), float(p.z)},
                                     {float(n.x), float(n.y), float(n.z)}, {lakes.lift[v], 0}};
  }
  water->indices = lakes.indices;
  return water.release();
}

LFCmsWater* lf_cms_ground_flow(const LFCmsGround* ground, double sea_level,
                               const LFCmsWater* previous, uint32_t ticks,
                               char* error, size_t error_capacity) {
  try {
    if (!ground || !std::isfinite(float(sea_level))) throw std::invalid_argument("invalid surface flow ground");
    auto water = std::make_unique<LFCmsWater>();
    water->planet = ground->planet;
    if (previous && previous->flow && previous->planet == ground->planet &&
        previous->change.cells == ground->ground.cells() && previous->change.seaLevel == float(sea_level))
      water->flow = previous->flow;
    else
      water->flow.emplace(ground->ground, float(sea_level));
    water->flow->advance(ground->ground, ticks);
    water->change = cms::changeWater(nullptr, 1, water->flow->map(ground->ground), cms::cellBeds(ground->ground));
    return publishWater(std::move(water), ground->ground.radius());
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

int32_t lf_cms_water_moving(const LFCmsWater* water) {
  return water && water->flow && water->flow->moving();
}

namespace {
// The column a map cell's water belongs to, as (basin, column): its wettest
// corner's, which sets the cell's level (WaterMap::level), else any of its
// corners' in a basin, to receive water. Null for the sea and dry land.
const std::pair<u32, u32>* waterColumnAt(LFCmsWater& water, u32 cell, bool* wet = nullptr) {
  const u32 n = water.change.cells;
  if (!n || cell >= 6u * n * n) return nullptr;
  auto& state = water.state;
  if (!water.indexed) {
    for (u32 b = 0; b < state.basins.size(); ++b)
      for (u32 k = 0; k < state.basins[b].columns.size(); ++k)
        water.columnOf.emplace(state.basins[b].columns[k].slot, std::pair{b, k});
    water.indexed = true;
  }
  const cms::water::Lattice lat{n, n + 1};
  const u32 face = cell / (n * n), j = cell / n % n, i = cell % n;
  const std::pair<u32, u32>* best = nullptr;
  double top = -INFINITY;
  for (u32 c = 0; c < 4; ++c) {
    const auto it = water.columnOf.find(u32(lat.slot(face, i + (c & 1), j + (c >> 1))));
    if (it == water.columnOf.end()) continue;
    const auto& col = state.basins[it->second.first].columns[it->second.second];
    const double t = col.volume > 0 ? col.bed + col.volume / col.area : -1e30;
    if (!best || t > top) best = &it->second, top = t;
  }
  if (wet) *wet = best && top > -1e30;
  return best;
}

// lf_cms_water_drift's key for the pool a cell's water belongs to.
std::optional<u64> waterPoolAt(LFCmsWater& water, u32 cell) {
  const auto* at = waterColumnAt(water, cell);
  if (!at) return std::nullopt;
  return u64(at->first) << 32 | water.state.basins[at->first].columns[at->second].pool;
}
} // namespace

LFCmsWater* lf_cms_ground_water(const LFCmsGround* ground, double sea_level,
                                const LFCmsWater* previous, float progress, uint32_t flags,
                                const uint32_t* held_cells, const double* held_volumes, uint32_t held_count,
                                char* error, size_t error_capacity) {
  try {
    if (!ground) throw std::invalid_argument("missing ground");
    if (!std::isfinite(sea_level)) throw std::invalid_argument("sea level must be finite");
    auto water = std::make_unique<LFCmsWater>();
    water->planet = ground->planet;
    if (previous && (previous->planet != ground->planet || previous->state.seaLevel != float(sea_level) ||
                     previous->state.cells != ground->ground.cells())) previous = nullptr;
    cms::HeldWater held;
    if (held_cells && held_volumes)
      for (u32 k = 0; k < held_count; ++k) held.emplace_back(held_cells[k], held_volumes[k]);
    auto snapshot = cms::settleWater(ground->ground, sea_level, previous ? &previous->state : nullptr, &held);
    water->state = std::move(snapshot.state);
    water->change = cms::changeWater(previous && !previous->change.to.empty() ? &previous->change : nullptr, progress, std::move(snapshot.map),
                                     cms::cellBeds(ground->ground), !(flags & LF_CMS_WATER_WET_AT_ONCE));
    // settleWater counts held water only against a previous state.
    if (previous)
      for (const auto& [cell, volume] : held)
        if (const auto key = waterPoolAt(*water, cell)) water->heldAtSolve[*key] += volume;
    return publishWater(std::move(water), ground->ground.radius());
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

const float* lf_cms_water_levels(const LFCmsWater* water, uint32_t* out_count) {
  if (out_count) *out_count = water ? u32(water->change.to.size()) : 0;
  return water && !water->change.to.empty() ? water->change.to.data() : nullptr;
}

LFCmsWater* lf_cms_ground_water_at(const LFCmsGround* ground, double sea_level, const LFCmsWater* previous,
                                   const float* levels, uint32_t count, char* error, size_t error_capacity) {
  try {
    if (!ground || !levels || !std::isfinite(float(sea_level))) throw std::invalid_argument("missing ground or levels");
    const u32 n = ground->ground.cells();
    if (count != 6u * n * n) throw std::invalid_argument("the levels are of another map");
    auto water = std::make_unique<LFCmsWater>();
    water->planet = ground->planet;
    water->state.cells = n, water->state.seaLevel = float(sea_level), water->state.radius = ground->ground.radius();
    cms::WaterMap map;
    map.cells = n, map.seaLevel = float(sea_level), map.level.assign(levels, levels + count);
    const bool on = previous && previous->change.cells == n && previous->change.seaLevel == float(sea_level);
    water->change = cms::changeWater(on ? &previous->change : nullptr, 1, std::move(map), cms::cellBeds(ground->ground), false);
    return publishWater(std::move(water), ground->ground.radius());
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

LFCmsWaterStats lf_cms_water_stats(const LFCmsWater* water) {
  if (!water) return {};
  if (water->flow) {
    const auto& f = *water->flow;
    const double stored = f.stored();
    return {0, f.initial(), stored, f.oceanIn(), f.oceanOut(), 0,
            stored + f.volumetric() + f.oceanOut() - f.oceanIn() - f.initial(), f.volumetric()};
  }
  const auto& s = water->state;
  return {u32(s.basins.size()), s.initial, s.stored(), s.oceanIn, s.oceanOut, s.runoff, s.error(),
          s.volumetric};
}

int32_t lf_cms_water_exchange(LFCmsWater* water, const LFCmsGround* ground, uint32_t cell,
                              double volume) {
  if (!water) return 0;
  const u32 n = water->change.cells;
  if (!n || cell >= water->change.to.size()) return 0;
  if (water->flow) {
    const u32 face = cell / (n * n), j = cell / n % n, i = cell % n;
    return water->flow->exchange(ground ? &ground->ground : nullptr, face, i, j, volume) ? 1 : 0;
  }
  auto& state = water->state;
  bool wet = false;
  const std::pair<u32, u32>* best = waterColumnAt(*water, cell, &wet);
  const float level = water->change.to[cell];
  if (!best || (!wet && volume > 0)) {
    if (std::isinf(level) || level != state.seaLevel) return 0;
    (volume > 0 ? state.oceanIn : state.oceanOut) += std::abs(volume);
    state.volumetric += volume;
    return 2;
  }
  auto& basin = state.basins[best->first];
  auto& here = basin.columns[best->second];
  state.volumetric += volume;
  double& traded = water->traded[u64(best->first) << 32 | here.pool];
  if (volume < 0) {
    here.volume -= volume;
    basin.volume -= volume;
    traded += volume;
    return 1;
  }
  // Drawn from the whole pool, as its level falls together. More than it
  // holds (the map lags the solver) leaves the shortfall in error().
  double pool = 0;
  for (const auto& c : basin.columns)
    if (c.pool == here.pool) pool += c.volume;
  const double take = std::min(volume, pool);
  if (pool > 0) {
    const double keep = (pool - take) / pool;
    for (auto& c : basin.columns)
      if (c.pool == here.pool) c.volume *= keep;
  }
  basin.volume -= take;
  traded += take;
  return 1;
}

float lf_cms_water_drift(LFCmsWater* water, const uint32_t* held_cells, const double* held_volumes,
                         uint32_t held_count) {
  if (!water) return 0;
  if (water->flow) return -1;
  // A pool falls by what it traded away, and rises by water the flood came
  // to hold in its depth since the solve: a pit at the shore filling from
  // the lake moves both alike, and the level shown stays right.
  cms::HashMap<u64, double> net = water->traded;
  for (const auto& [key, volume] : water->heldAtSolve) net[key] += volume;
  if (held_cells && held_volumes)
    for (u32 k = 0; k < held_count; ++k)
      if (const auto key = waterPoolAt(*water, held_cells[k])) net[*key] -= held_volumes[k];
  float most = 0;
  for (const auto& [key, change] : net) {
    // Below a cubic centimetre is rounding, not a change: skip the scan.
    if (std::abs(change) < 1e-6) continue;
    const auto& basin = water->state.basins[u32(key >> 32)];
    const u32 pool = u32(key);
    // The pool's surface: the columns it still wets. One left dry by the
    // trade has moved as far as can be seen. A pool all of whose water is
    // the flood's (a pit) holds none of its own, yet stands at its level.
    const bool held = water->heldAtSolve.contains(key);
    double area = 0;
    for (const auto& c : basin.columns)
      if (c.pool == pool && (c.volume > 0 || held)) area += c.area;
    if (!(area > 0)) return INFINITY;
    most = std::max(most, float(std::abs(change) / area));
  }
  return most;
}

float lf_cms_water_seconds(const LFCmsWater* water) { return water ? water->change.seconds : 0; }

void lf_cms_water_trim(LFCmsWater* water) {
  if (!water) return;
  water->atlas = {};
  water->vertices = {};
  water->indices = {};
}

void lf_cms_water_destroy(LFCmsWater* water) { delete water; }

const uint8_t* lf_cms_water_atlas(const LFCmsWater* water, uint32_t* out_cells,
                                  uint32_t* out_layers) {
  if (out_cells) *out_cells = water ? water->change.cells : 0;
  if (out_layers) *out_layers = water ? water->change.layers() : 0;
  return water && !water->atlas.empty() ? water->atlas.data() : nullptr;
}

void lf_cms_water_lakes(const LFCmsWater* water, const LFCmsVertex** out_vertices,
                        uint32_t* out_vertex_count, const uint32_t** out_indices,
                        uint32_t* out_index_count) {
  const bool any = water && !water->indices.empty();
  if (out_vertices) *out_vertices = any ? water->vertices.data() : nullptr;
  if (out_vertex_count) *out_vertex_count = any ? u32(water->vertices.size()) : 0;
  if (out_indices) *out_indices = any ? water->indices.data() : nullptr;
  if (out_index_count) *out_index_count = any ? u32(water->indices.size()) : 0;
}

// ---------------------------------------------------------------------------
// Volumetric water (W3's solver in the engine, W4). Until W5 hands water
// between the lakes and the solver, only pours put water in.

struct LFCmsFlood {
  LFCmsVolume* vol = nullptr;
  std::unique_ptr<cms::GpuVolumeFlow> gpu; // before flow: the flow uses it
  std::unique_ptr<cms::VolumeFlow> flow;
  // Forge Planetary Water v2 (LAVA_FORGE_HYBRID_WATER=1): 2.5D SWE + Bounded MLS-MPM.
  std::unique_ptr<cms::HybridWater> hybrid;
  // Forge Build System Phase B4: 1D pressurized pipe network coupled to HybridWater.
  std::unique_ptr<cms::PipeNetwork> pipes;
  mutable std::mutex pipesMutex;
  // The field epoch and edit-log entries the solver's geometry has seen.
  u64 epoch = 0;
  size_t edits = 0;
  struct Pour {
    vec3 centre;
    float radius;
  };
  std::vector<Pour> pours;
  std::vector<std::pair<vec3, u64>> spills; // from tanks that are gone
  std::vector<cms::HybridWater::Spring> springs; // copied into each job
  // The live stretches of the planet's rivers (lf_cms_rivers_run): their
  // springs go after the scene's, the orders to the next step, and its
  // readings back.
  static inline std::atomic<u64> serials{0};
  const u64 serial = ++serials;
  std::vector<cms::HybridWater::Spring> riverSprings;
  std::optional<cms::LiveRivers::Orders> riverOrders;
  cms::LiveRivers::Readings riverReadings;
  std::optional<cms::WaterPages> cold;
  // `cold` came from a file and no step has run yet: its columns will be made
  // from the ground and the structures as they are by then.
  bool loaded = false;
  cms::HashMap<u32,double> restored;
  u64 tick = 0;
  bool aging = false; // engine thread only, copied into each job
  // A hybrid flood's film lifetime while aging (lf_cms_flood_set_lifetime);
  // 0 there means VolumeFlow's default of 3 s, as for the volumetric solver.
  double filmSeconds = 0.0;
  double gravity = 9.81; // engine thread only, copied into each job
  // Diagnostics of a hybrid flood's last step (lf_cms_flood_islands,
  // lf_cms_flood_debug_lines); debugTiles is the engine thread's switch.
  std::vector<LFCmsWaterIsland> islands;
  std::vector<LFCmsDebugLine> tileLines;
  bool debugTiles = false;
  std::vector<std::array<float, 6>> awakeBoxes;
  bool drawn = true; // lf_cms_flood_set_drawn
  std::atomic<u64> drawings{0};
  // Whether the last step published a surface (lf_cms_flood_republished),
  // and the focus it was made for: a still flood is not meshed again until
  // something moves or the eye does (the map and the level of detail follow it).
  bool republished = true;
  bool published = false;
  vec3 publishedFocus{};
  bool wet = false; // whether anything was ever poured or activated: else steps are idle
  // Where the water is, for lf_cms_flood_edits_reach_water: boxes of the
  // bricks holding it, in the volume's metres, from the last completed
  // step or a saved archive. Written on the worker, read on the engine
  // thread. `checked`: edit-log entries already compared with it.
  std::mutex wetMutex;
  std::vector<std::array<float, 6>> wetBoxes;
  bool wetKnown = false;
  size_t checkedEdits = 0;
  void setWetBoxes(std::vector<std::array<float, 6>> boxes) {
    std::lock_guard lock(wetMutex);
    wetBoxes = std::move(boxes);
    wetKnown = true;
  }
  // The water round whoever stands in it (lf_cms_flood_watch): where they
  // are, and the last copy, whole once the flood was paged out.
  std::mutex viewMutex;
  std::vector<vec3> watched;
  std::shared_ptr<const cms::WaterView> view;
  // A step's copy, until it is polled: all that ask between two polls get
  // the same water, however early the step is done.
  std::optional<std::shared_ptr<const cms::WaterView>> nextView;
  // The same for others elsewhere (lf_cms_flood_share, _put).
  std::vector<vec3> sharedRound; // engine thread only, copied into each job
  float sharedReach = 0.0f;
  cms::WaterShare share; // the worker's
  std::vector<vec3> sharedLast;
  std::vector<LFCmsWaterTile> sharedTiles; // into `sharedBytes`, polled
  std::vector<std::vector<u8>> sharedBytes;
  std::vector<std::pair<cms::LayeredFlow::TileKey, cms::TileWater>> puts;
  cms::WaterShown shown;
  bool showing = false, copied = false; // only ever shows what it is given
  int32_t debugCubes = 0; // 0 = Surface Nets, 1 = solver cell cubes, 2 = + boundary cubes

  // The lakes and sea standing over the volume (lf_cms_flood_set_water),
  // as the solver's reservoirs: settled level and bed per map cell.
  struct Lakes {
    cms::WaterMap map; // its cells and levels
    std::vector<float> bed;
    double radius = 0;
    bool surface = false; // surface flow (W2): open ground takes runoff
  };
  std::shared_ptr<const Lakes> lakes;
  std::shared_ptr<const Lakes> applied; // what the solver last saw, for its worker
  bool lakesChanged = false;
  std::vector<std::pair<vec3, vec3>> activations;

  // A step's results, owned by its worker until lf_cms_flood_poll sees it end.
  std::shared_future<void> job, sleepJob;
  std::string failure;
  std::vector<LFCmsVertex> vertices;
  // Hybrid water meshes straight into these, kept across steps so a flood
  // that stops growing allocates nothing; lf_cms_flood_mesh hands them out
  // as LFCmsVertex, whose layout SurfaceVertex matches (asserted below).
  std::vector<cms::SurfaceVertex> hybridVertices;
  std::vector<u32> indices;
  cms::VolumeGrid grid;
  LFCmsFloodStats stats{};
  u32 graphicsFamily = VK_QUEUE_FAMILY_IGNORED;
  std::unique_ptr<cms::GpuFloodDraw> draw;
  std::vector<u32> exchangeCells;
  std::vector<double> exchangeVolumes;
  // The flood's own water in lakes' depth per map cell (lf_cms_flood_held),
  // measured after new lakes and about once a second: it reads tiles back.
  std::vector<u32> heldCells;
  std::vector<double> heldVolumes;
  bool heldMeasured = false;
  u64 heldTick = 0;

  bool busy() const {
    return (job.valid() && job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) ||
           (sleepJob.valid() && sleepJob.wait_for(std::chrono::seconds(0)) != std::future_status::ready);
  }
};

struct LFCmsCheckpoint {
  cms::WaterPages archive;
  std::unique_ptr<cms::PipeNetwork> pipes; // what a hybrid flood's pipes held
  std::unique_ptr<LFCmsWater> water;
  bool flood = false;
  u64 tick = 0;
  std::vector<LFCmsFlood::Pour> pours;
  std::vector<std::pair<vec3,vec3>> activations;
  cms::HashMap<u32,double> queued;
};

void lf_cms_checkpoint_destroy(LFCmsCheckpoint* save) { delete save; }
LFCmsWater* lf_cms_checkpoint_take_water(LFCmsCheckpoint* save) {
  return save ? save->water.release() : nullptr;
}
int32_t lf_cms_checkpoint_has_flood(const LFCmsCheckpoint* save) { return save && save->flood; }

void lf_cms_flood_set_gravity(LFCmsFlood* f, double gravity) {
  if (f && std::isfinite(gravity) && gravity > 0) f->gravity = gravity;
}

void lf_cms_flood_set_lifetime(LFCmsFlood* f, double seconds) {
  if (f && f->flow && !f->wet && std::isfinite(seconds) && seconds >= 0) {
    f->flow->setFilmLifetime(seconds);
    f->aging = seconds > 0;
  }
  // A hybrid flood takes it any time: each job applies it with the aging
  // switch (the solver only reads it between ticks).
  if (f && f->hybrid && std::isfinite(seconds) && seconds >= 0) {
    f->filmSeconds = seconds;
    f->aging = seconds > 0;
  }
}

void lf_cms_flood_set_levels(LFCmsFlood* f, uint32_t maxLevel, uint32_t brickBudget) {
  if (!f || !f->flow) return;
  if (f->job.valid()) f->job.wait();
  if (f->sleepJob.valid()) f->sleepJob.wait();
  f->flow->setLevels(u8(std::min<uint32_t>(maxLevel, cms::VolumeFlow::kMaxLevel)), brickBudget);
}

void lf_cms_flood_set_aging(LFCmsFlood* f, int32_t enabled) {
  if (f) f->aging = enabled != 0;
}

int32_t lf_cms_flood_sleep(LFCmsFlood* f, char* error, size_t capacity) {
  if (!f || (!f->flow && !f->hybrid) || f->busy() || f->job.valid() || !f->pours.empty() || !f->springs.empty() || !f->riverSprings.empty() ||
      !f->activations.empty() || f->cold)
    return 0;
  // A hybrid flood pages out only when every tile sleeps and nothing
  // splashes: until then its own sleep is already cheap, and the engine
  // asks again next step.
  if (f->hybrid && (f->hybrid->stats().activeSweTiles > 0 || f->hybrid->stats().mpmParticles > 0)) return 0;
  try {
    f->sleepJob = std::async(std::launch::async,[f] {
      ZoneScopedN("CMS flood sleep");
      try {
        cms::WaterPages archive;
        if (f->hybrid) {
          f->hybrid->capture(archive);
          archive.park();
          auto view = cms::WaterView::all(f->hybrid->swe());
          {
            std::lock_guard lock(f->viewMutex);
            f->view = std::move(view);
          }
          f->hybrid->evict();
          f->cold = std::move(archive);
          f->published = true; // the engine keeps drawing the last surface
          return;
        }
        f->flow->refineAll(); // pages hold level-0 bricks only
        archive.capture(*f->flow);
        archive.park();
        f->flow->evict();
        if (f->gpu) f->gpu->releaseStorage();
        f->cold = std::move(archive);
      } catch (const std::exception& e) {
        std::fprintf(stderr,"[cms] sleeping flood kept resident: %s\n",e.what());
      }
    }).share();
    f->vol->floodJob = f->sleepJob;
    return 1;
  } catch (const std::exception& e) {
    writeError(error,capacity,e.what());
    return -1;
  }
}

void lf_cms_checkpoint_attach(LFCmsCheckpoint* save, LFCmsFlood* f) {
  if (!save || !save->flood || !f || f->wet) return;
  const bool isHybridSave = save->archive.hasHybrid();
  if (f->hybrid && !isHybridSave) return;
  if (!f->hybrid && (isHybridSave || !f->flow)) return;
  // The pipes are never paged out with the flood: what they hold is theirs
  // from here on, even if the engine has yet to say what pipes there are.
  if (f->hybrid && save->pipes) {
    std::lock_guard<std::mutex> lock(f->pipesMutex);
    if (f->pipes && !f->pipes->nodes().empty()) save->pipes->setTopology(f->pipes->nodes(), f->pipes->edges());
    f->pipes = std::move(save->pipes);
  }
  f->cold = std::move(save->archive);
  f->loaded = true;
  f->tick = save->tick;
  f->pours = std::move(save->pours);
  f->activations = std::move(save->activations);
  f->restored = std::move(save->queued);
  f->wet = true;
  // The last terrain edit can be newer than the last completed tick. Hybrid
  // water comes back onto columns made from the terrain as it is: making them
  // again would only stop it.
  if (!f->hybrid) f->epoch = ~u64(0);
  // Where the saved water stands, before any step has run.
  std::vector<std::array<float, 6>> boxes;
  if (f->hybrid) {
    // Hybrid tile boxes are populated once restore() runs on the first step; mark wetKnown false
    // so any edit before the first step wakes the flood cleanly.
    std::lock_guard lock(f->wetMutex);
    f->wetBoxes.clear();
    f->wetKnown = false;
  } else {
    const float side = float(cms::VolumeFlow::side * f->flow->spacing());
    for (const auto& k : f->cold->brickKeys())
      boxes.push_back({k[0] * side, k[1] * side, k[2] * side, (k[0] + 1) * side, (k[1] + 1) * side, (k[2] + 1) * side});
    f->setWetBoxes(std::move(boxes));
  }
  f->checkedEdits = f->vol->editLog.size();
  save->flood = false;
}

int32_t lf_cms_flood_edits_reach_water(LFCmsFlood* f) {
  if (!f) return 0;
  const auto& log = f->vol->editLog;
  if (f->checkedEdits > log.size()) f->checkedEdits = 0; // a new field
  if (f->checkedEdits == log.size()) return 0;
  const size_t from = std::exchange(f->checkedEdits, log.size());
  std::lock_guard lock(f->wetMutex);
  if (!f->wetKnown) return f->wet ? 1 : 0;
  // A brick of margin: water reaches across a changed face into the
  // brick beside it, never further in one step.
  const float margin = float(f->hybrid ? (cms::LayeredFlow::kTileSide * f->hybrid->spacing())
                                       : (cms::VolumeFlow::side * f->flow->spacing()));
  for (size_t e = from; e < log.size(); ++e) {
    const auto& edit = log[e];
    const float lo[3] = {float(edit.lo.x) - margin, float(edit.lo.y) - margin, float(edit.lo.z) - margin};
    const float hi[3] = {float(edit.hi.x) + margin, float(edit.hi.y) + margin, float(edit.hi.z) + margin};
    for (const auto& b : f->wetBoxes)
      if (b[0] <= hi[0] && b[3] >= lo[0] && b[1] <= hi[1] && b[4] >= lo[1] && b[2] <= hi[2] && b[5] >= lo[2])
        return 1;
  }
  return 0;
}

uint64_t lf_cms_checkpoint_save(const char* path, u64 previousEnd, const char* edits,
    const LFCmsWater* water, LFCmsFlood* f, const u32* cells, const double* amounts,
    u32 count, char* error, size_t capacity) {
  try {
    if (!path || !edits || (!water && !f) || (count && (!cells || !amounts)))
      throw std::invalid_argument("incomplete water save arguments");
    if (f && f->job.valid()) f->job.wait();
    if (f && f->sleepJob.valid()) f->sleepJob.wait();
    if (f && !f->failure.empty()) throw std::runtime_error(f->failure);
    cms::WaterPages archive;
    cms::page::Writer w;
    w.put(u8(bool(water)));
    w.put(u8(bool(f)));
    if (water) {
      w.put(water->planet);
      w.put(water->change.cells);
      w.put(water->change.seaLevel);
      w.put(u8(bool(water->flow)));
    }
    if (f) {
      w.put(f->tick);
      w.put(u32(f->pours.size()));
      const auto point = [&](vec3 p){w.put(float(p.x)); w.put(float(p.y)); w.put(float(p.z));};
      for (const auto& p : f->pours) { point(p.centre); w.put(p.radius); }
      w.put(u32(f->activations.size()));
      for (const auto& [lo,hi] : f->activations) { point(lo); point(hi); }
      auto trade = f->restored;
      for (u32 i=0; i<count; ++i) trade[cells[i]] += amounts[i];
      // A finished but unpolled step still owns its trades. Once polled
      // the engine owns them until it updates the accepted lake snapshot.
      if (f->job.valid())
        for (size_t i=0; i<f->exchangeCells.size(); ++i) trade[f->exchangeCells[i]] += f->exchangeVolumes[i];
      w.put(u32(trade.size()));
      for (auto [cell,v] : trade) { w.put(cell); w.put(v); }
    }
    archive.add(0,{},w);
    if (water) archive.capture(water->state,water->flow);
    if (f) {
      if (f->cold) archive.pages.insert(archive.pages.end(),f->cold->pages.begin(),f->cold->pages.end());
      else if (f->hybrid) f->hybrid->capture(archive);
      else {
        f->flow->refineAll(); // pages hold level-0 bricks only
        archive.capture(*f->flow);
      }
      // Paged out or not: the cold pages have no pipes in them.
      if (f->hybrid) {
        std::lock_guard<std::mutex> lock(f->pipesMutex);
        if (f->pipes) f->pipes->capture(archive);
      }
    }
    return archive.commit(path,previousEnd,edits);
  } catch (const std::exception& e) {
    writeError(error,capacity,e.what());
    return 0;
  }
}

LFCmsCheckpoint* lf_cms_checkpoint_open(const char* path, u64 end, const char* edits,
    const LFCmsPlanet* planet, double sea, int32_t surface, double spacing, double lifetime,
    int32_t gpu, char* error, size_t capacity) {
  try {
    if (!path || !edits) throw std::invalid_argument("missing checkpoint path");
    auto save = std::make_unique<LFCmsCheckpoint>();
    auto& archive = save->archive;
    archive = cms::WaterPages::open(path,end,edits);
    if (archive.pages.front().kind != 0) throw std::runtime_error("missing water metadata");
    const auto data = archive.pages.front().decode();
    cms::page::Reader r{data.data(),data.data()+data.size()};
    const bool lakes = r.get<u8>();
    save->flood = r.get<u8>();
    if (lakes) {
      auto& w = save->water;
      w = std::make_unique<LFCmsWater>();
      w->planet = r.get<cms::ContentId>();
      w->change.cells = r.get<u32>();
      w->change.seaLevel = r.get<float>();
      const bool pipes = r.get<u8>();
      if (!planet || planet->asset.source().id != w->planet || float(sea) != w->change.seaLevel ||
          pipes != bool(surface) || w->change.cells != (64u << std::min(4u,planet->asset.levels()-1)))
        throw std::runtime_error("water planet, sea level, lattice or surface solver mismatch");
      archive.restore(w->state,w->flow);
      if (pipes != bool(w->flow) || (!pipes && (w->state.cells != w->change.cells ||
          w->state.seaLevel != w->change.seaLevel))) throw std::runtime_error("invalid water map state");
    }
    if (save->flood) {
      save->tick = r.get<u64>();
      const auto point = [&]() {
        const auto p = r.get<std::array<float,3>>();
        return vec3(p[0],p[1],p[2]);
      };
      for (u32 n=r.get<u32>(); n; --n) save->pours.push_back({point(),r.get<float>()});
      for (u32 n=r.get<u32>(); n; --n) {
        const auto lo = point();
        save->activations.emplace_back(lo,point());
      }
      for (u32 n=r.get<u32>(); n; --n) {
        const auto cell = r.get<u32>();
        save->queued.emplace(cell,r.get<double>());
      }
      if (archive.hasHybrid()) {
        archive.checkHybrid(spacing, planet != nullptr);
        save->pipes = std::make_unique<cms::PipeNetwork>();
        save->pipes->restore(archive);
      } else {
        archive.checkVolume(spacing, gpu ? cms::GpuVolumeFlow::kQuantum : 0, lifetime);
      }
    }
    if (r.p != r.end || (!lakes && !save->flood)) throw std::runtime_error("invalid water metadata");
    std::erase_if(archive.pages, [](const auto& p) {
      return p.kind != 1 && p.kind != 2 && p.kind != cms::WaterPages::kHybridMeta &&
             p.kind != cms::WaterPages::kHybridTile;
    });
    return save.release();
  } catch (const std::exception& e) {
    writeError(error,capacity,e.what());
    return nullptr;
  }
}

static std::unique_ptr<LFCmsFlood> newFlood(LFCmsVolume* vol) {
  vol->finish();
  if (!vol->terrainError.empty() || vol->field.empty()) return nullptr;
  auto flood = std::make_unique<LFCmsFlood>();
  flood->vol = vol;
  flood->epoch = vol->fieldEpoch;
  flood->edits = flood->checkedEdits = vol->editLog.size(); // its ground has them
  return flood;
}

static void makeHybrid(LFCmsFlood& flood, double spacing, bool gpu) {
  LFCmsVolume* vol = flood.vol;
  cms::HybridWater::Settings hs;
  hs.spacing = spacing;
  hs.mpmDx = float(std::clamp(0.5 * spacing, 0.25, 1.0));
  // Calm water takes fewer, longer steps; LAVA_FORGE_WATER_LOCAL_STEPS=0
  // steps it all alike, to compare.
  const char* localSteps = std::getenv("LAVA_FORGE_WATER_LOCAL_STEPS");
  hs.localSteps = !(localSteps && localSteps[0] == '0');
  hs.planet = vol->field.isPlanet();
  hs.planetRadius = vol->field.planetRadius();
  const float ext = vol->field.extent();
  if (hs.planet && hs.planetRadius > 0.0) {
    // Elevations are metres above datum radius, never +/-extent through the core.
    hs.scanMinY = std::max(-0.5 * hs.planetRadius, -256.0);
    hs.scanMaxY = std::max(double(ext) - hs.planetRadius, 256.0);
  } else {
    hs.scanMinY = -double(ext);
    hs.scanMaxY = double(ext);
  }
  const cms::ComputeContext* ctx = (gpu && vol->compute) ? &*vol->compute : nullptr;
  flood.hybrid = std::make_unique<cms::HybridWater>([vol](const vec3& p) { return vol->field.sample(p); }, hs, ctx);
  flood.hybrid->swe().setEdited([vol](const vec3& lo, const vec3& hi) { return vol->field.editedIn(lo, hi); });
  flood.hybrid->setSolids(vol->solids);
  std::fprintf(stderr,
               "[cms] hybrid water v2 active (2.5D SWE + Bounded MLS-MPM, spacing=%.2f m, %s, %s R=%.0f)\n",
               spacing, ctx ? "GPU" : "CPU", hs.planet ? "planet" : "flat", hs.planetRadius);
}

LFCmsFlood* lf_cms_flood_create_hybrid(LFCmsVolume* vol, double spacing, int32_t gpu, char* error, size_t capacity) {
  try {
    if (!vol || !(spacing > 0)) throw std::invalid_argument("missing voxel volume");
    if (gpu && !vol->compute) throw std::runtime_error("the volume has no device for its water");
    auto flood = newFlood(vol);
    if (!flood) throw std::runtime_error(vol->terrainError.empty() ? "no terrain for the water" : vol->terrainError);
    makeHybrid(*flood, spacing, gpu != 0);
    if (gpu && (!flood->hybrid->gpuSwe() || !flood->hybrid->mpm()))
      throw std::runtime_error("the device does not run both water solvers");
    return flood.release();
  } catch (const std::exception& e) {
    writeError(error, capacity, e.what());
    return nullptr;
  }
}

void lf_cms_flood_set_drawn(LFCmsFlood* flood, int32_t enabled) {
  if (flood && !flood->busy()) flood->drawn = enabled != 0;
}

uint64_t lf_cms_flood_drawings(const LFCmsFlood* flood) { return flood ? flood->drawings.load() : 0; }

int32_t lf_cms_flood_wait(LFCmsFlood* flood, double seconds) {
  if (!flood || !flood->job.valid()) return 1;
  return flood->job.wait_for(std::chrono::duration<double>(std::max(seconds, 0.0))) == std::future_status::ready;
}

uint32_t lf_cms_flood_awake_boxes(const LFCmsFlood* flood, const float** out) {
  if (out) *out = nullptr;
  if (!flood || flood->busy() || flood->awakeBoxes.empty()) return 0;
  if (out) *out = flood->awakeBoxes.front().data();
  return uint32_t(flood->awakeBoxes.size());
}

LFCmsFlood* lf_cms_flood_create(LFCmsVolume* vol, double spacing, int32_t use_gpu) {
  ZoneScopedN("CMS flood create");
  if (!vol || !(spacing > 0)) return nullptr;
  auto flood = newFlood(vol);
  if (!flood) return nullptr;
  const char* hybridEnv = std::getenv("LAVA_FORGE_HYBRID_WATER");
  if (hybridEnv && hybridEnv[0] == '1') {
    makeHybrid(*flood, spacing, use_gpu != 0);
    return flood.release();
  }
  cms::VolumeFlow::Settings settings;
  settings.spacing = spacing;
  // Water falling down a deep shaft arrives as fast spray, not a 60 m/s
  // slug that would cost eight substeps a tick for everything awake.
  settings.terminalSpeed = 20;
  if (use_gpu && vol->compute) {
    try {
      flood->gpu = std::make_unique<cms::GpuVolumeFlow>(*vol->compute);
      settings.quantum = cms::GpuVolumeFlow::kQuantum;
      // A second of calm puts a body of water to sleep while others move.
      settings.islandTicks = 20;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "[cms] volumetric water on the CPU: %s\n", e.what());
    }
  }
  // Toward the planet's centre, the volume's origin; down a flat volume's y.
  const auto gravity = vol->field.isPlanet() ? cms::VolumeFlow::towards({0, 0, 0})
                                             : cms::VolumeFlow::uniform({0, -9.81, 0});
  flood->flow = std::make_unique<cms::VolumeFlow>(
      [vol](const vec3& p) { return vol->field.sample(p); }, gravity, settings);
  if (flood->gpu) flood->flow->useGpu(flood->gpu.get(), true);
  return flood.release();
}

void lf_cms_flood_bind_graphics(LFCmsFlood* flood, u32 family) {
  if (flood && flood->hybrid) {
    // Hybrid water runs and publishes on the volume's compute device, and
    // needs the graphics family to share each publication with. When the
    // volume has moved to a new device, the old one is about to go.
    if (flood->job.valid()) flood->job.wait();
    if (flood->sleepJob.valid()) flood->sleepJob.wait();
    const cms::ComputeContext* now = flood->vol->compute ? &*flood->vol->compute : nullptr;
    if (flood->hybrid->device() && (!now || now->device != flood->hybrid->device())) {
      flood->draw.reset();
      try {
        flood->hybrid->moveTo(now);
      } catch (const std::exception& e) {
        std::fprintf(stderr, "[cms] flood device switch: %s\n", e.what());
      }
    }
    flood->graphicsFamily = family;
    flood->published = false; // a new device draws nothing yet: publish next step
    return;
  }
  if (!flood || !flood->gpu) return;
  if (flood->job.valid()) flood->job.wait();
  if (flood->sleepJob.valid()) flood->sleepJob.wait();
  if (flood->graphicsFamily != VK_QUEUE_FAMILY_IGNORED) {
    // Detach while the old device is alive so useGpu can snapshot the cells.
    flood->draw.reset();
    flood->flow->useGpu(nullptr);
    flood->gpu.reset();
    if (flood->vol->compute) {
      try {
        flood->gpu = std::make_unique<cms::GpuVolumeFlow>(*flood->vol->compute);
        flood->flow->useGpu(flood->gpu.get(), true);
      } catch (const std::exception& e) {
        std::fprintf(stderr, "[cms] flood device switch: %s\n", e.what());
      }
    }
  }
  flood->graphicsFamily = family;
}

int32_t lf_cms_flood_take_draw(LFCmsFlood* flood, LFCmsFloodDraw* out) {
  if (!out || !flood || (!flood->flow && !flood->hybrid) || flood->busy() || !flood->draw) return 0;
  auto& draw = *flood->draw;
  out->buffer = draw.buffer;
  out->ready = draw.ready;
  out->index_offset = draw.indexOffset;
  out->grid_offset = draw.gridOffset;
  for (int a = 0; a < 3; ++a) {
    out->grid.origin[a] = i32(draw.grid.origin[a]);
    out->grid.cells[a] = draw.grid.cells[a];
  }
  out->grid.tiles = draw.grid.tiles;
  out->grid.width = draw.grid.width;
  out->grid.height = draw.grid.height;
  // A hybrid grid can be coarser than its columns (HybridWater::gridLayout).
  out->grid.spacing = float(draw.grid.cell > 0.0 ? draw.grid.cell
                            : flood->hybrid ? flood->hybrid->spacing() : flood->flow->spacing());
  out->owner = flood->draw.release();
  return 1;
}

void lf_cms_flood_release_draw(void* owner) { delete static_cast<cms::GpuFloodDraw*>(owner); }

int32_t lf_cms_flood_republished(const LFCmsFlood* flood) {
  return flood && !flood->busy() && !flood->republished ? 0 : 1;
}

void lf_cms_flood_destroy(LFCmsFlood* flood) {
  if (!flood) return;
  if (flood->job.valid()) flood->job.wait();
  if (flood->sleepJob.valid()) flood->sleepJob.wait();
  delete flood;
}

static void writeWater(LFCmsWaterAt* out, float surface, float floor, const vec3& v) {
  if (out) *out = {surface, floor, {float(v.x), float(v.y), float(v.z)}};
}

int32_t lf_cms_flood_watch(LFCmsFlood* flood, const float* points, uint32_t count) {
  if (!flood || !flood->hybrid) return 0;
  const bool resting = !flood->job.valid() && !flood->busy() && !flood->cold && flood->wet;
  std::lock_guard lock(flood->viewMutex);
  flood->watched.clear();
  bool reaches = true;
  for (uint32_t i = 0; i < count; ++i) {
    const vec3 at(points[i * 3], points[i * 3 + 1], points[i * 3 + 2]);
    flood->watched.push_back(at);
    reaches = reaches && flood->view && flood->view->madeFor(at, 6.0f);
  }
  return resting && !reaches;
}

int32_t lf_cms_flood_share(LFCmsFlood* flood, const float* points, uint32_t count, float reach) {
  if (!flood || !flood->hybrid) return 0;
  const bool resting = !flood->job.valid() && !flood->busy() && !flood->cold && flood->wet;
  flood->sharedRound.clear();
  for (uint32_t i = 0; i < count; ++i) flood->sharedRound.push_back(vec3(points[i * 3], points[i * 3 + 1], points[i * 3 + 2]));
  flood->sharedReach = reach;
  if (!resting) return 0;
  return std::any_of(flood->sharedRound.begin(), flood->sharedRound.end(), [&](const vec3& p) {
    return std::none_of(flood->sharedLast.begin(), flood->sharedLast.end(), [&](const vec3& q) { return float(hlslpp::length(p - q)) < 0.1f * reach; });
  });
}

uint32_t lf_cms_flood_shared(const LFCmsFlood* flood, const LFCmsWaterTile** out) {
  if (!flood) return 0;
  if (out) *out = flood->sharedTiles.data();
  return uint32_t(flood->sharedTiles.size());
}

int32_t lf_cms_flood_put(LFCmsFlood* flood, uint64_t name, const uint8_t* bytes, uint32_t size) {
  if (!flood || !flood->hybrid) return 0;
  const auto key = cms::tileOf(name, flood->hybrid->swe().settings());
  auto water = size ? cms::TileWater::unpacked({bytes, size}) : cms::TileWater{};
  if (!key || !water) return 0;
  flood->copied = true;
  flood->puts.emplace_back(*key, std::move(*water));
  return 1;
}

int32_t lf_cms_flood_changing(const LFCmsFlood* flood) { return flood && (flood->showing || !flood->puts.empty()); }

int32_t lf_cms_flood_water_at(LFCmsFlood* flood, const float pos[3], LFCmsWaterAt* out) {
  if (!flood) return -1;
  std::shared_ptr<const cms::WaterView> view;
  {
    std::lock_guard lock(flood->viewMutex);
    view = flood->view;
  }
  const vec3 at(pos[0], pos[1], pos[2]);
  if (!view || !view->covers(at)) return -1;
  const auto w = view->at(at);
  if (!w) return 0;
  writeWater(out, w->surface, w->floor, w->velocity);
  return 1;
}

int32_t lf_cms_rivers_water_at(LFCmsRivers* rivers, const float pos[3], LFCmsWaterAt* out) {
  if (!rivers) return 0;
  std::lock_guard lock(rivers->changesMutex);
  const auto w = rivers->network.at(vec3(pos[0], pos[1], pos[2]), rivers->changes);
  if (!w) return 0;
  writeWater(out, w->surface, w->floor, w->velocity);
  return 1;
}

int32_t lf_cms_water_at(const LFCmsWater* water, const float pos[3], LFCmsWaterAt* out) {
  if (!water || water->change.to.empty()) return 0;
  const vec3 at(pos[0], pos[1], pos[2]);
  cms::WaterMap cells;
  cells.cells = water->change.cells;
  const size_t c = cells.cell(at);
  if (c >= water->change.to.size() || c >= water->change.bed.size()) return 0;
  const float level = water->change.to[c], bed = water->change.bed[c];
  const double elevation = double(hlslpp::length(at)) - water->state.radius;
  // Well below the bed is a cave under the lake.
  if (!std::isfinite(level) || elevation > level || elevation < double(bed) - 4) return 0;
  writeWater(out, level, bed, vec3(0.0f));
  return 1;
}

void lf_cms_flood_pour(LFCmsFlood* flood, float x, float y, float z, float radius) {
  if (flood && radius > 0) flood->pours.push_back({vec3(x, y, z), radius});
}

int32_t lf_cms_flood_set_springs(LFCmsFlood* flood, const LFCmsSpring* springs, uint32_t count) {
  if (!flood || !flood->hybrid || (count && !springs)) return 0;
  flood->springs.clear();
  for (uint32_t i = 0; i < count; ++i) {
    const auto& s = springs[i];
    if (std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.z) && std::isfinite(s.flow) && s.flow > 0)
      flood->springs.push_back({vec3(s.x, s.y, s.z), double(s.flow)});
  }
  return 1;
}

float lf_cms_spring_radius(float flow) { return float(cms::HybridWater::springRadius(flow)); }

int32_t lf_cms_flood_step(LFCmsFlood* flood, uint32_t ticks, float focus_x, float focus_y,
                          float focus_z) {
  if (!flood) return 0;
  LFCmsVolume* vol = flood->vol;
  if (flood->busy() || vol->floodBusy() || vol->cutWaiting) return -1;
  if (vol->pending.valid() && vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    return -1;
  if (!vol->terrainError.empty() || vol->field.empty()) return 0;
  bool hasPipes = false;
  {
    std::lock_guard<std::mutex> lock(flood->pipesMutex);
    hasPipes = flood->pipes && !flood->pipes->edges().empty();
  }
  if (!flood->wet && flood->pours.empty() && flood->spills.empty() && flood->activations.empty() && flood->springs.empty() && !flood->riverOrders &&
      flood->riverSprings.empty() && !hasPipes && flood->puts.empty())
    return 0;

  // The geometry the edits since the last step changed, read on this
  // thread; a new field changes all of it.
  std::vector<cms::BrickField::Bounds> regions;
  if (flood->epoch != vol->fieldEpoch) {
    const vec3 far(1e30f);
    regions.push_back({-far, far});
    flood->epoch = vol->fieldEpoch;
  } else {
    regions.assign(vol->editLog.begin() + std::min(flood->edits, vol->editLog.size()), vol->editLog.end());
  }
  // Making the columns of a hybrid flood again would stop the water in them:
  // round every dam, as those are set after the save is read.
  if (std::exchange(flood->loaded, false) && flood->hybrid) regions.clear();
  flood->edits = vol->editLog.size();
  flood->wet = true;
  auto pours = std::exchange(flood->pours, {});
  auto spills = std::exchange(flood->spills, {});
  auto activations = std::exchange(flood->activations, {});
  auto puts = std::exchange(flood->puts, {});
  const bool touched = flood->copied && (!puts.empty() || flood->showing || !regions.empty());
  auto rivers = std::exchange(flood->riverOrders, std::nullopt);
  if (rivers) flood->riverSprings = rivers->springs;
  auto springs = flood->springs;
  springs.insert(springs.end(), flood->riverSprings.begin(), flood->riverSprings.end());
  std::shared_ptr<const LFCmsFlood::Lakes> lakes;
  if (std::exchange(flood->lakesChanged, false)) lakes = flood->lakes;

  const vec3 focus(focus_x, focus_y, focus_z);
  flood->job = std::async(std::launch::async, [flood, vol, regions = std::move(regions),
                                               pours = std::move(pours), spills = std::move(spills), ticks, focus, aging = flood->aging,
                                               filmSeconds = flood->filmSeconds, gravity = flood->gravity,
                                               debugTiles = flood->debugTiles, solids = vol->solids, springs = std::move(springs),
                                               rivers = std::move(rivers), sceneSprings = flood->springs.size(),
                                               activations = std::move(activations), puts = std::move(puts), touched,
                                               shareRound = flood->sharedRound, shareReach = flood->sharedReach,
                                               lakes = std::move(lakes)] {
    ZoneScopedN("CMS flood step");
    const auto start = std::chrono::steady_clock::now();
    try {
      const auto density = [vol](const vec3& p) { return vol->field.sample(p); };
      if (flood->hybrid) {
        cms::HybridWater& hw = *flood->hybrid;
        hw.setSolids(solids); // before any column is made; `regions` has what changed
        if (flood->cold) {
          hw.restore(*flood->cold);
          flood->cold.reset();
        }
        if (lakes) {
          ZoneScopedN("CMS hybrid lakes");
          cms::LayeredFlow::TileFilter filter;
          const auto& before = flood->applied;
          if (before && before->map.cells == lakes->map.cells && before->surface == lakes->surface &&
              before->radius == lakes->radius && !lakes->map.level.empty()) {
            auto changed = std::make_shared<std::vector<u8>>(lakes->map.level.size(), 0);
            size_t count = 0;
            for (size_t c = 0; c < changed->size(); ++c) {
              if (std::bit_cast<u32>(before->map.level[c]) != std::bit_cast<u32>(lakes->map.level[c]) ||
                  before->bed[c] != lakes->bed[c]) {
                (*changed)[c] = 1;
                ++count;
              }
            }
            if (!count) {
              filter = [](const cms::LayeredFlow::TileKey&) { return false; };
            } else {
              const cms::LayeredFlow* swePtr = &hw.swe();
              filter = [changed, lakes, swePtr](const cms::LayeredFlow::TileKey& tk) {
                constexpr double pts[5][2] = {{0.5, 0.5}, {15.5, 0.5}, {0.5, 15.5}, {15.5, 15.5}, {8.0, 8.0}};
                for (const auto& pt : pts) {
                  vec3 datumPos, upDir;
                  swePtr->columnRay(tk, pt[0], pt[1], datumPos, upDir);
                  const size_t cell = lakes->map.cell(upDir);
                  if (cell != ~size_t(0) && (*changed)[cell]) return true;
                }
                return false;
              };
            }
          }
          flood->applied = lakes;
          constexpr double kBedMargin = 4.0;
          if (lakes->map.cells && !lakes->map.level.empty()) {
            hw.setReservoir3D([lakes](const vec3&, const vec3& upDir) -> std::optional<cms::LayeredFlow::Standing> {
              const size_t cell = lakes->map.cell(upDir);
              if (cell == ~size_t(0)) return std::nullopt;
              const float level = lakes->map.level[cell];
              if (!std::isfinite(level)) return std::nullopt;
              const double bed = lakes->bed[cell];
              return cms::LayeredFlow::Standing{u32(cell), double(level), bed - kBedMargin, bed};
            }, std::move(filter));
          } else {
            hw.setReservoir3D({});
          }
        }
        if (!regions.empty()) {
          ZoneScopedN("CMS hybrid setDensity");
          auto merged = regions;
          mergeBoxes(merged);
          const double margin = 2.0 * hw.spacing();
          std::vector<std::array<double, 6>> boxes;
          boxes.reserve(merged.size());
          for (const auto& r : merged) {
            boxes.push_back({double(r.lo.x) - margin, double(r.lo.y) - margin, double(r.lo.z) - margin,
                             double(r.hi.x) + margin, double(r.hi.y) + margin, double(r.hi.z) + margin});
          }
          hw.setDensity(density, boxes);
        }
        if (!activations.empty()) {
          ZoneScopedN("CMS hybrid activate");
          for (const auto& [lo, hi] : activations) {
            hw.activateBox3D({double(lo.x), double(lo.y), double(lo.z)},
                             {double(hi.x), double(hi.y), double(hi.z)});
          }
        }
        for (const auto& pour : pours) hw.pourSphere(pour.centre, pour.radius);
        for (const auto& [at, quanta] : spills) hw.swe().depositFromMpm3D(at, vec3(0.0f), quanta);
        if (rivers) {
          ZoneScopedN("CMS hybrid rivers");
          hw.drainAt(rivers->empty);
          hw.fillTo(rivers->fill);
          hw.setStreams(rivers->streams);
          hw.setDrains(rivers->drains);
          flood->riverReadings = {};
        }
        hw.setSprings(springs);
        hw.setGravity(gravity);
        hw.setFilmLifetime(aging ? (filmSeconds > 0.0 ? filmSeconds : 3.0) : 0.0);
        {
          std::lock_guard<std::mutex> lock(flood->pipesMutex);
          if (flood->pipes && !flood->pipes->edges().empty()) {
            const auto& hs = hw.settings();
            cms::DensityFn dens = [vol, &solids](const vec3& p) -> float {
              const float d = vol ? vol->field.sample(p) : float(p.y);
              return solids ? std::min(d, solids->distance(p, std::max(d, 0.0f) + 0.01f)) : d;
            };
            flood->pipes->setGravity(gravity);
            flood->pipes->step(hs.tick * double(ticks), hw, dens, hs.planet, hs.planetRadius);
          }
        }
        for (const auto& [key, water] : puts) flood->shown.put(key, water);
        if (touched) flood->showing = flood->shown.advance(hw.swe());
        hw.advance(ticks);
        flood->tick += ticks;
        if (!shareRound.empty()) {
          ZoneScopedN("CMS water shared");
          flood->share.copy(hw.swe(), shareRound, shareReach);
        }
        std::vector<vec3> watched;
        {
          std::lock_guard lock(flood->viewMutex);
          watched = flood->watched;
          if (watched.empty()) flood->nextView.emplace();
        }
        if (!watched.empty()) {
          ZoneScopedN("CMS water view");
          auto view = cms::WaterView::near(hw.swe(), watched);
          std::lock_guard lock(flood->viewMutex);
          flood->nextView = std::move(view);
        }
        if (springs.size() > sceneSprings) {
          auto& r = flood->riverReadings;
          r.seconds += ticks * hw.settings().tick;
          r.levels.assign(hw.springLevels().begin() + sceneSprings, hw.springLevels().end());
          const auto drained = hw.takeDrained();
          r.drained.resize(drained.size());
          for (size_t d = 0; d < drained.size(); ++d) r.drained[d] += drained[d];
          r.tiles = hw.swe().tileWater();
          r.splashing = hw.stats().mpmParticles > 0;
        }

        flood->exchangeCells.clear();
        flood->exchangeVolumes.clear();
        auto trades = hw.takeExchange();
        // On their way when it was saved, and still owed to the lakes.
        for (auto [cell, v] : flood->restored) trades[cell] += v;
        flood->restored.clear();
        for (const auto& [cell, v] : trades) {
          if (v == 0.0) continue;
          flood->exchangeCells.push_back(cell);
          flood->exchangeVolumes.push_back(v);
        }
        // What the flood holds in the lakes' depth moves only as fast as
        // they fill a pit, and measuring reads tiles back: once a second,
        // and at once when the lakes change under it.
        const u64 heldEvery = std::max<u64>(1, u64(std::lround(1.0 / hw.settings().tick)));
        flood->heldMeasured = lakes || flood->tick >= flood->heldTick + heldEvery;
        if (flood->heldMeasured) {
          ZoneScopedN("CMS hybrid held");
          flood->heldTick = flood->tick;
          flood->heldCells.clear();
          flood->heldVolumes.clear();
          for (const auto& [cell, v] : hw.swe().heldByReservoirs()) {
            flood->heldCells.push_back(cell);
            flood->heldVolumes.push_back(v);
          }
        }

        // Mesh on the GPU when the renderer can take a publication; the CPU
        // mesh is the fallback (no GPU, no graphics family yet, or a budget
        // outgrown this step) and needs every wet tile downloaded.
        flood->draw.reset();
        const auto& now = hw.stats();
        const bool still = !(touched && !ticks) && now.activeSweTiles == 0 && now.mpmParticles == 0 && flood->published &&
                           double(hlslpp::length(focus - flood->publishedFocus)) < 8.0;
        flood->republished = !still;
        if (!still && flood->drawn) {
          ++flood->drawings;
          if (flood->graphicsFamily != VK_QUEUE_FAMILY_IGNORED)
            flood->draw = hw.buildDraw(focus, flood->graphicsFamily);
          if (flood->draw) {
            flood->hybridVertices.clear();
            flood->indices.clear();
            flood->grid = {};
          } else {
            hw.buildSurfaceInto(flood->hybridVertices, flood->indices, &focus);
            flood->grid = hw.buildGrid(focus, 256);
          }
          flood->published = true;
          flood->publishedFocus = focus;
        }

        // LAVA_FORGE_WATER_LOG=1: once a second, what the splash solver
        // holds and how much of it falls fast enough to draw as streaks,
        // for telling "nothing falls" from "nothing is drawn" in a scene.
        static const bool waterLog = [] {
          const char* e = std::getenv("LAVA_FORGE_WATER_LOG");
          return e && e[0] == '1';
        }();
        if (waterLog && flood->tick % std::max<u64>(1, u64(std::lround(1.0 / hw.settings().tick))) == 0) {
          size_t fast = 0;
          float fastest = 0.0f;
          if (auto* mpm = hw.mpm()) {
            for (const auto& p : mpm->downloadParticles()) {
              const float v = float(hlslpp::length(p.vel));
              fastest = std::max(fastest, v);
              fast += (p.flags & 1u) && p.submergeAge <= 0.0f && v >= cms::GpuMpmSplash::kStreakMinSpeed;
            }
          }
          std::fprintf(stderr,
                       "[water] tick %llu: %u particles, %zu fast enough to streak (fastest %.1f m/s); %.3f m^3 "
                       "handed to particles in all; max speed %.1f m/s; drawn on the %s; eye %.1f %.1f %.1f\n",
                       static_cast<unsigned long long>(flood->tick), hw.stats().mpmParticles, fast, fastest,
                       hw.swe().dropped(), hw.stats().maxSpeed,
                       flood->draw ? "GPU" : (flood->republished ? "CPU" : "last publication"), float(focus.x), float(focus.y),
                       float(focus.z));
        }

        const auto& st = hw.stats();
        LFCmsFloodStats out{};
        out.added = hw.added();
        double pipeStored = 0.0;
        {
          std::lock_guard<std::mutex> lock(flood->pipesMutex);
          if (flood->pipes) pipeStored = flood->pipes->stored();
        }
        out.stored = hw.stored() + pipeStored;
        out.pending = hw.pending();
        out.exchanged = hw.exchanged();
        out.dispersed = hw.dispersed();
        out.error = out.stored + out.pending + out.dispersed - out.added - out.exchanged;
        out.bricks = uint32_t(st.sweTiles + st.mpmBricks);
        out.liquid = uint32_t(st.wetColumns + st.mpmParticles);
        out.substeps = st.substeps;
        out.max_speed = st.maxSpeed;
        out.seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
        out.gpu = hw.hasGpu() ? 1 : 0;
        out.sleeping_bricks = uint32_t(st.sleepingSweTiles);
        out.device_bytes = st.deviceBytes;
        flood->stats = out;
        {
          ZoneScopedN("CMS hybrid islands");
          std::vector<cms::LayeredFlow::TileDebug> tiles;
          const auto put = [](float* dst, const vec3& v) {
            dst[0] = float(v.x), dst[1] = float(v.y), dst[2] = float(v.z);
          };
          const auto islands = hw.swe().islands(&tiles);
          flood->awakeBoxes.clear();
          for (const auto& td : tiles) {
            if (td.activity == cms::LayeredFlow::kTileAsleep) continue;
            vec3 lo = td.corners[0], hi = lo;
            for (const auto& c : td.corners) lo = hlslpp::min(lo, c), hi = hlslpp::max(hi, c);
            flood->awakeBoxes.push_back({float(lo.x), float(lo.y), float(lo.z), float(hi.x), float(hi.y), float(hi.z)});
          }
          if (!debugTiles) tiles.clear();
          flood->islands.clear();
          for (const auto& is : islands) {
            LFCmsWaterIsland w{};
            put(w.centre, is.centre);
            put(w.lo, is.lo);
            put(w.hi, is.hi);
            w.volume = is.volume;
            w.tiles = is.tiles;
            w.awake = is.awake;
            w.costly = is.costly;
            flood->islands.push_back(w);
          }
          // Twelve edges a tile, drawn a little inside it so neighbours'
          // boxes do not share lines.
          flood->tileLines.clear();
          constexpr float kColours[3][4] = {{0.30f, 0.55f, 1.00f, 1.0f},  // asleep
                                            {0.30f, 0.95f, 0.40f, 1.0f},  // awake
                                            {1.00f, 0.25f, 0.20f, 1.0f}}; // costly
          for (const auto& td : tiles) {
            vec3 mid(0.0f);
            for (const auto& c : td.corners) mid += c;
            mid /= 8.0f;
            std::array<vec3, 8> k;
            for (int c = 0; c < 8; ++c) k[c] = mid + (td.corners[c] - mid) * 0.96f;
            for (int a = 0; a < 8; ++a)
              for (int bit : {1, 2, 4}) {
                if (a & bit) continue;
                LFCmsDebugLine line{};
                put(line.a, k[a]);
                put(line.b, k[a | bit]);
                std::copy(kColours[td.activity], kColours[td.activity] + 4, line.color);
                flood->tileLines.push_back(line);
              }
          }
        }
        flood->setWetBoxes(hw.wetBoxes());
        flood->failure.clear();
        return;
      }
      cms::VolumeFlow& flow = *flood->flow;
      if (flood->cold) {
        flood->cold->restore(flow);
        flood->cold.reset();
      }
      if (lakes) {
        ZoneScopedN("CMS flood lakes");
        // Only bricks over map cells whose water changed are classified
        // again: surface flow publishes several times a second.
        cms::VolumeFlow::Affected affected;
        const auto& before = flood->applied;
        if (before && before->map.cells == lakes->map.cells && before->surface == lakes->surface &&
            before->radius == lakes->radius && !lakes->map.level.empty()) {
          auto changed = std::make_shared<std::vector<u8>>(lakes->map.level.size(), 0);
          size_t count = 0;
          for (size_t c = 0; c < changed->size(); ++c)
            if (std::bit_cast<u32>(before->map.level[c]) != std::bit_cast<u32>(lakes->map.level[c]) ||
                before->bed[c] != lakes->bed[c])
              (*changed)[c] = 1, ++count;
          affected = [changed, lakes](const cms::VolumeFlow::d3& lo, const cms::VolumeFlow::d3& hi) {
            for (u32 k = 0; k < 8; ++k) {
              const vec3 p(float(k & 1 ? hi[0] : lo[0]), float(k & 2 ? hi[1] : lo[1]), float(k & 4 ? hi[2] : lo[2]));
              const size_t cell = lakes->map.cell(hlslpp::normalize(p));
              if (cell != ~size_t(0) && (*changed)[cell]) return true;
            }
            return false;
          };
          if (!count) affected = [](const cms::VolumeFlow::d3&, const cms::VolumeFlow::d3&) { return false; };
        }
        // The cubemap lookup depends only on resolution. Level changes
        // already invalidate the affected bricks through setReservoir.
        const bool remap = !before || before->surface != lakes->surface || before->map.cells != lakes->map.cells;
        flood->applied = lakes;
        // Water over a cell centre: the map cell's settled level, above its
        // bed. The sea's cells too. The bed is the lowest lattice corner;
        // real ground between corners dips below it, and cut cells along
        // the floor reach below it too. Taking those for the solver's own
        // water would grow the solver along the whole lake bed, so the
        // floor sits kBedMargin lower, as the shaders' water test does
        // (water.glsl): only a shaft or cave deeper than that is the
        // solver's to fill and pay for.
        constexpr double kBedMargin = 4;
        if (remap) flow.setRunoff(lakes->surface && lakes->map.cells
            ? cms::VolumeFlow::Runoff([map = cms::WaterMap{.cells = lakes->map.cells}](const cms::VolumeFlow::d3& p) -> std::optional<u32> {
                const double r = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
                if (!(r > 0)) return std::nullopt;
                const size_t cell = map.cell(vec3(float(p[0] / r), float(p[1] / r), float(p[2] / r)));
                if (cell == ~size_t(0)) return std::nullopt;
                return u32(cell);
              })
            : cms::VolumeFlow::Runoff{});
        flow.setReservoir([lakes](const cms::VolumeFlow::d3& p) -> std::optional<cms::VolumeFlow::Standing> {
          const double r = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
          if (!(r > 0)) return std::nullopt;
          const size_t cell = lakes->map.cell(vec3(float(p[0] / r), float(p[1] / r), float(p[2] / r)));
          if (cell == ~size_t(0)) return std::nullopt;
          const float level = lakes->map.level[cell];
          // Dry columns still carry the bed for cave protection. Their
          // negative infinite depth excludes them from reservoir exchange.
          const double height = r - lakes->radius;
          return cms::VolumeFlow::Standing{u32(cell), double(level) - height,
                                           height - (double(lakes->bed[cell]) - kBedMargin)};
        }, affected);
      }
      // Re-sample existing bricks touched by terrain edits first, then
      // allocate any newly activated bricks once against the updated density.
      if (!regions.empty()) {
        ZoneScopedN("CMS flood setDensity");
        const double margin = 2 * flow.spacing();
        for (const auto& r : regions)
          flow.setDensity(density, {double(r.lo.x) - margin, double(r.lo.y) - margin, double(r.lo.z) - margin},
                          {double(r.hi.x) + margin, double(r.hi.y) + margin, double(r.hi.z) + margin});
      }
      if (!activations.empty()) {
        ZoneScopedN("CMS flood activate");
        for (const auto& [lo, hi] : activations)
          flow.activate({lo.x, lo.y, lo.z}, {hi.x, hi.y, hi.z});
      }
      if (!pours.empty()) {
        ZoneScopedN("CMS flood pour");
        for (const auto& pour : pours) {
          const double c[3] = {pour.centre.x, pour.centre.y, pour.centre.z};
          const double r = pour.radius;
          flow.fill({c[0] - r, c[1] - r, c[2] - r}, {c[0] + r, c[1] + r, c[2] + r},
                    [c, r](const cms::VolumeFlow::d3& p) {
                      const double dx = p[0] - c[0], dy = p[1] - c[1], dz = p[2] - c[2];
                      return dx * dx + dy * dy + dz * dz <= r * r;
                    });
        }
        cms::traceResident("flood pour");
      }
      {
        ZoneScopedN("CMS flood advance");
        flow.setFilmAging(aging);
        flow.advance(ticks);
        flood->tick += ticks;
        if (ticks) flow.reclaimDry();
        ZoneValue(flow.brickCount());
        cms::traceResident("flood advance");
      }
      flood->exchangeCells.clear();
      flood->exchangeVolumes.clear();
      auto trades = flow.takeExchange();
      for (auto [cell,v] : flood->restored) trades[cell] += v;
      flood->restored.clear();
      for (const auto& [cell, v] : trades) {
        if (v == 0) continue;
        flood->exchangeCells.push_back(cell);
        flood->exchangeVolumes.push_back(v);
      }

      flood->draw.reset();
      if (flood->gpu && !flood->debugCubes && flood->graphicsFamily != VK_QUEUE_FAMILY_IGNORED)
        flood->draw = flood->gpu->draw(flow, focus, flood->graphicsFamily);
      cms::traceResident("flood surface");
      if (flood->draw) {
        flood->vertices.clear();
        flood->indices.clear();
        flood->grid = {};
      } else {
        ZoneScopedN("CMS flood surface");
        const cms::VolumeSurface surface = flood->debugCubes > 0
            ? cms::volumeCubes(flow, flood->debugCubes >= 2)
            : cms::volumeSurface(flow);
        flood->vertices.resize(surface.positions.size());
        for (size_t v = 0; v < surface.positions.size(); ++v) {
          const auto& p = surface.positions[v];
          const auto& n = surface.normals[v];
          flood->vertices[v] = LFCmsVertex{{p.x, p.y, p.z}, {n.x, n.y, n.z}, {0, 0}};
        }
        flood->indices = surface.indices;
      }
      if (!flood->draw) {
        ZoneScopedN("CMS flood grid");
        flood->grid = cms::volumeGrid(flow, 256, focus);
      }

      const auto& st = flow.stats();
      LFCmsFloodStats out{};
      out.added = flow.added();
      out.stored = flow.stored();
      out.pending = flow.pending();
      out.exchanged = flow.exchanged();
      out.dispersed = flow.dispersed();
      out.error = out.stored + out.pending + out.dispersed - out.added - out.exchanged;
      out.bricks = uint32_t(st.bricks);
      out.liquid = uint32_t(st.liquid);
      out.substeps = st.substeps;
      out.iterations = st.iterations;
      out.residual = st.residual;
      out.max_speed = flow.maxSpeed();
      const auto at = flow.fastestAt();
      for (int a = 0; a < 3; ++a) out.fastest_at[a] = float(at[size_t(a)]);
      out.rms_speed = flow.rmsSpeed();
      out.limited = uint32_t(st.limited);
      out.seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
      out.gpu = flood->gpu ? 1 : 0;
      for (int l = 0; l < 4; ++l) out.level_bricks[l] = uint32_t(st.levels[l]);
      out.islands = uint32_t(st.islands);
      out.sleeping_bricks = uint32_t(st.sleeping);
      out.host_bytes = flow.hostBytes();
      out.device_bytes = flood->gpu ? flood->gpu->deviceBytes() : 0;
      flood->stats = out;
      {
        std::vector<std::array<float, 6>> boxes;
        const float side = float(cms::VolumeFlow::side * flow.spacing());
        for (size_t b = 0; b < flow.brickCount(); ++b) {
          if (!flow.hasWater(b)) continue;
          const auto& k = flow.brickKey(b);
          const float span = float(1 << flow.brickLevel(b));
          boxes.push_back({k[0] * side, k[1] * side, k[2] * side, (k[0] + span) * side, (k[1] + span) * side,
                           (k[2] + span) * side});
        }
        flood->setWetBoxes(std::move(boxes));
      }
      flood->failure.clear();
    } catch (const cms::PlanetAsset::ReadError& error) {
      flood->failure = error.what();
    } catch (const std::exception& e) {
      flood->failure = e.what();
    }
  }).share();
  vol->floodJob = flood->job;
  return 1;
}

int32_t lf_cms_rivers_follow(LFCmsRivers* rivers, const LFCmsVolume* vol) {
  if (!rivers || !vol) return 0;
  if (rivers->volume == vol && rivers->epoch == vol->fieldEpoch && rivers->edits == vol->editLog.size()) return 0;
  if (vol->floodBusy() ||
      (vol->pending.valid() && vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready))
    return -1;
  if (!vol->terrainError.empty() || vol->field.empty() || !vol->field.isPlanet()) return 0;
  std::vector<cms::BrickField::Bounds> regions;
  if (rivers->volume != vol || rivers->epoch != vol->fieldEpoch || rivers->edits > vol->editLog.size()) {
    // Another field: every edit it holds, saved ones included. The boxes of
    // coarse nodes hold those of the finer ones that say where the edit is.
    rivers->due |= rivers->live.active();
    rivers->live.clear();
    auto all = vol->field.editedRegions();
    if (vol->solids)
      for (const auto& b : vol->solids->boxes()) {
        const auto r = cms::Solids::bounds(b);
        all.push_back({vec3(float(r[0]), float(r[1]), float(r[2])), vec3(float(r[3]), float(r[4]), float(r[5]))});
      }
    for (const auto& r : all) {
      const auto holds = [&](const auto& o) {
        return &o != &r && hlslpp::all(r.lo <= o.lo) && hlslpp::all(o.hi <= r.hi) && hlslpp::any(o.hi - o.lo < r.hi - r.lo);
      };
      if (float(r.hi.x - r.lo.x) < 16 || std::none_of(all.begin(), all.end(), holds)) regions.push_back(r);
    }
    rivers->volume = vol;
    rivers->epoch = vol->fieldEpoch;
  } else {
    regions.assign(vol->editLog.begin() + rivers->edits, vol->editLog.end());
  }
  rivers->edits = vol->editLog.size();
  mergeBoxes(regions);
  bool reached = false;
  for (const auto& r : regions) {
    const auto touch = rivers->live.edit(r.lo, r.hi);
    reached |= touch != cms::LiveRivers::Touch::none;
    rivers->due |= touch == cms::LiveRivers::Touch::fresh;
  }
  return reached || rivers->due;
}

void lf_cms_rivers_wake(LFCmsRivers* rivers) {
  if (rivers) rivers->live.wake();
}

uint32_t lf_cms_rivers_moved(LFCmsRivers* rivers, float by, const float** out_boxes) {
  if (!rivers || !out_boxes) return 0;
  rivers->moved = rivers->live.moved(by);
  *out_boxes = rivers->moved.empty() ? nullptr : rivers->moved[0].data();
  return u32(rivers->moved.size());
}
uint32_t lf_cms_water_moved(LFCmsWater* water, float by, float* told, uint32_t count, const float** out_boxes) {
  if (!water) return 0;
  const auto& level = water->change.to;
  if (!told) return u32(level.size());
  if (out_boxes) *out_boxes = nullptr;
  const u32 n = water->change.cells;
  if (!out_boxes || count != level.size() || water->change.bed.size() != level.size() || !n) return 0;
  water->moved.clear();
  constexpr float slack = 1.5f; // m: a thing that floats reaches out of the water
  constexpr u32 most = 8;       // cells in one box, along a row
  for (u32 face = 0; face < 6; ++face)
    for (u32 j = 0; j < n; ++j) {
      u32 open = 0; // cells in the box being made
      float lo = 0, hi = 0;
      const auto close = [&](u32 end) {
        if (!open) return;
        std::array<float, 6> box;
        box.fill(-INFINITY);
        for (u32 c = 0; c < 3; ++c) box[c] = INFINITY;
        const u32 axis = face / 2;
        for (u32 k = 0; k < 8; ++k) {
          double d[3];
          d[axis] = face % 2 ? -1 : 1;
          d[(axis + 1) % 3] = 2.0 * (k & 1 ? end : end - open) / n - 1;
          d[(axis + 2) % 3] = 2.0 * (k & 2 ? j + 1 : j) / n - 1;
          const double r = (water->state.radius + (k & 4 ? hi : lo)) / std::hypot(d[0], d[1], d[2]);
          for (u32 c = 0; c < 3; ++c)
            box[c] = std::min(box[c], float(d[c] * r) - slack), box[c + 3] = std::max(box[c + 3], float(d[c] * r) + slack);
        }
        water->moved.push_back(box);
        open = 0;
      };
      for (u32 i = 0; i < n; ++i) {
        const size_t c = (size_t(face) * n + j) * n + i;
        const float was = told[c], now = level[c];
        if (was == now) {
          close(i);
          continue;
        }
        if (std::isnan(was)) {
          told[c] = now;
          close(i);
          continue;
        }
        const bool both = std::isfinite(was) && std::isfinite(now);
        if (both && std::abs(was - now) < by) {
          close(i);
          continue;
        }
        told[c] = now;
        // Where it came or went, down to the bed.
        const float top = both ? std::max(was, now) : std::isfinite(was) ? was : now;
        const float bottom = both ? std::min(was, now) : std::min(top, water->change.bed[c]);
        lo = open ? std::min(lo, bottom) : bottom;
        hi = open ? std::max(hi, top) : top;
        if (++open == most) close(i + 1);
      }
      close(n);
    }
  *out_boxes = water->moved.empty() ? nullptr : water->moved[0].data();
  return u32(water->moved.size());
}
uint32_t lf_cms_rivers_save(const LFCmsRivers* rivers, uint32_t* out, uint32_t capacity) {
  if (!rivers) return 0;
  const auto words = rivers->live.save();
  if (out) std::copy_n(words.begin(), std::min<size_t>(words.size(), capacity), out);
  return u32(words.size());
}
int32_t lf_cms_rivers_load(LFCmsRivers* rivers, const LFCmsFlood* flood, const uint32_t* words, uint32_t count) {
  if (!rivers || !flood || (count && !words) || (count && !rivers->live.load({words, count}))) return 0;
  rivers->filled = !count;
  rivers->flood = flood->serial; // which has their water
  rivers->due = rivers->live.active();
  std::lock_guard lock(rivers->changesMutex);
  rivers->changes = rivers->live.changes();
  return 1;
}
// Sets what is drawn, and says which of the meshes that is.
static uint32_t showRivers(LFCmsRivers& rivers, cms::RiverChanges changes) {
  std::lock_guard lock(rivers.changesMutex);
  // A river that joins the waves, or is done with them, changes meshes.
  const bool same = std::equal(changes.losses.begin(), changes.losses.end(), rivers.changes.losses.begin(),
                               rivers.changes.losses.end(), [](const auto& a, const auto& b) { return a.reach == b.reach; });
  rivers.changes = std::move(changes);
  return same ? LF_CMS_RIVERS_WAVES : LF_CMS_RIVERS_REDRAW;
}

uint32_t lf_cms_rivers_changes(LFCmsRivers* rivers, uint8_t* out, uint32_t capacity) {
  if (!rivers) return 0;
  std::lock_guard lock(rivers->changesMutex);
  const auto bytes = rivers->network.pack(rivers->changes);
  if (out) std::copy_n(bytes.begin(), std::min<size_t>(bytes.size(), capacity), out);
  return u32(bytes.size());
}

int32_t lf_cms_rivers_show(LFCmsRivers* rivers, const uint8_t* bytes, uint32_t count) {
  if (!rivers || (count && !bytes)) return -1;
  auto changes = rivers->network.unpack({bytes, count});
  if (!changes) return -1;
  const auto alike = [](const auto& a, const auto& b) { return a.reach == b.reach && a.first == b.first && a.last == b.last; };
  const bool hidden = !std::equal(changes->hidden.begin(), changes->hidden.end(), rivers->changes.hidden.begin(),
                                  rivers->changes.hidden.end(), alike);
  return int32_t(showRivers(*rivers, std::move(*changes)) | (hidden ? LF_CMS_RIVERS_REDRAW : 0u));
}

uint32_t lf_cms_rivers_advance(LFCmsRivers* rivers, double seconds) {
  if (!rivers) return 0;
  const auto waves = rivers->live.advance(seconds);
  rivers->due |= waves.due;
  uint32_t state = waves.due ? LF_CMS_RIVERS_WAKE : 0u;
  if (waves.redraw) state |= showRivers(*rivers, rivers->live.changes());
  return state;
}

uint32_t lf_cms_rivers_run(LFCmsRivers* rivers, LFCmsFlood* flood) {
  if (!rivers || !flood || !flood->hybrid) return 0;
  auto& live = rivers->live;
  const LFCmsVolume* vol = flood->vol;
  const auto state = [&] {
    return (live.active() ? LF_CMS_RIVERS_LIVE : 0u) | (live.active() && live.steady() ? LF_CMS_RIVERS_STEADY : 0u);
  };
  if (flood->busy() || flood->riverOrders || !flood->lakes || vol->floodBusy() ||
      (vol->pending.valid() && vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready))
    return live.active() ? LF_CMS_RIVERS_LIVE : 0u;
  if (rivers->flood != flood->serial) {
    rivers->flood = flood->serial;
    if (live.active()) {
      live.refill();
      rivers->due = true;
    }
  } else if (flood->riverReadings.seconds > 0) {
    rivers->due |= live.observe(std::exchange(flood->riverReadings, {}), [&](const vec3& p) {
      // Stored distances are rounded: only a point that changed sides counts.
      // So does one where something is built.
      if (vol->solids && vol->solids->distance(p, 0.5f) < 0.5f) return true;
      const float now = vol->field.sample(p), was = vol->field.sourceSample(p);
      return (now < 0) != (was < 0) && std::abs(now - was) > 0.15f;
    });
  }
  if (!rivers->due) return state();
  rivers->due = false;
  ZoneScopedN("CMS live rivers");
  flood->riverOrders = live.update([lakes = flood->lakes](const vec3& p) {
    const size_t cell = lakes->map.cell(p / float(hlslpp::length(p)));
    if (cell == ~size_t(0) || lakes->map.level.empty()) return false;
    const float level = lakes->map.level[cell];
    return std::isfinite(level) && level > double(hlslpp::length(p)) - lakes->radius - 0.3;
  });
  if (std::exchange(rivers->filled, false)) flood->riverOrders->fill.clear();
  {
    std::lock_guard lock(rivers->changesMutex);
    rivers->changes = live.changes();
  }
  return state() | LF_CMS_RIVERS_REDRAW;
}

int32_t lf_cms_flood_poll(LFCmsFlood* flood, char* error, size_t error_capacity) {
  if (!flood || !flood->job.valid() || flood->busy()) return 0;
  ZoneScopedN("CMS flood poll");
  flood->job = {};
  {
    std::lock_guard lock(flood->viewMutex);
    if (flood->nextView) flood->view = std::move(*flood->nextView);
    flood->nextView.reset();
  }
  flood->sharedTiles.clear(), flood->sharedBytes.clear();
  flood->sharedLast = flood->sharedRound;
  if (!flood->sharedRound.empty()) {
    for (const auto& [name, tile] : flood->share.tiles()) {
      flood->sharedBytes.push_back(tile.bytes);
      flood->sharedTiles.push_back({name, {float(tile.centre.x), float(tile.centre.y), float(tile.centre.z)}, tile.version, nullptr, 0, tile.said.there != 0});
    }
    for (size_t i = 0; i < flood->sharedTiles.size(); ++i)
      flood->sharedTiles[i].bytes = flood->sharedBytes[i].data(), flood->sharedTiles[i].size = uint32_t(flood->sharedBytes[i].size());
  }
  if (!flood->failure.empty()) {
    writeError(error, error_capacity, flood->failure.c_str());
    return -1;
  }
  return 1;
}

void lf_cms_flood_mesh(const LFCmsFlood* flood, const LFCmsVertex** out_vertices,
                       uint32_t* out_vertex_count, const uint32_t** out_indices,
                       uint32_t* out_index_count) {
  const bool ok = flood && !flood->busy() && !flood->indices.empty();
  static_assert(sizeof(cms::SurfaceVertex) == sizeof(LFCmsVertex));
  static_assert(offsetof(cms::SurfaceVertex, normal) == offsetof(LFCmsVertex, normal));
  static_assert(offsetof(cms::SurfaceVertex, uv) == offsetof(LFCmsVertex, uv));
  const bool hybrid = ok && flood->hybrid;
  const LFCmsVertex* vertices =
      hybrid ? reinterpret_cast<const LFCmsVertex*>(flood->hybridVertices.data()) : flood->vertices.data();
  const size_t vertexCount = hybrid ? flood->hybridVertices.size() : flood->vertices.size();
  if (out_vertices) *out_vertices = ok ? vertices : nullptr;
  if (out_vertex_count) *out_vertex_count = ok ? uint32_t(vertexCount) : 0;
  if (out_indices) *out_indices = ok ? flood->indices.data() : nullptr;
  if (out_index_count) *out_index_count = ok ? uint32_t(flood->indices.size()) : 0;
}

uint32_t lf_cms_flood_islands(const LFCmsFlood* flood, const LFCmsWaterIsland** out) {
  if (out) *out = nullptr;
  if (!flood || flood->busy() || flood->islands.empty()) return 0;
  if (out) *out = flood->islands.data();
  return uint32_t(flood->islands.size());
}

void lf_cms_flood_set_debug_tiles(LFCmsFlood* flood, int32_t enabled) {
  if (flood) flood->debugTiles = enabled != 0;
}

uint32_t lf_cms_flood_debug_lines(const LFCmsFlood* flood, const LFCmsDebugLine** out) {
  if (out) *out = nullptr;
  if (!flood || flood->busy() || flood->tileLines.empty()) return 0;
  if (out) *out = flood->tileLines.data();
  return uint32_t(flood->tileLines.size());
}

void lf_cms_flood_set_debug_cubes(LFCmsFlood* flood, int32_t mode) {
  if (flood) flood->debugCubes = mode;
}

const uint8_t* lf_cms_flood_grid(const LFCmsFlood* flood, LFCmsFloodGrid* out) {
  if (out) *out = {};
  if (!flood || flood->busy() || flood->grid.empty()) return nullptr;
  if (out) {
    for (int i = 0; i < 3; ++i) {
      out->origin[i] = int32_t(flood->grid.origin[i]);
      out->cells[i] = flood->grid.cells[i];
    }
    out->tiles = flood->grid.tiles;
    out->width = flood->grid.width;
    out->height = flood->grid.height;
    out->spacing = float(flood->grid.cell > 0.0 ? flood->grid.cell
                         : flood->hybrid ? flood->hybrid->spacing() : flood->flow->spacing());
  }
  return flood->grid.rgba.data();
}

void lf_cms_flood_set_water(LFCmsFlood* flood, const LFCmsWater* water) {
  if (!flood) return;
  auto lakes = std::make_shared<LFCmsFlood::Lakes>();
  if (water && water->change.cells && water->change.bed.size() == water->change.to.size()) {
    lakes->map.cells = water->change.cells;
    lakes->map.seaLevel = water->change.seaLevel;
    lakes->map.level = water->change.to;
    lakes->bed = water->change.bed;
    lakes->radius = water->flow ? water->flow->radius() : water->state.radius;
    lakes->surface = bool(water->flow);
  }
  // No map: no water stands anywhere, every boundary cell lets go.
  if (lakes->map.level.empty()) lakes->map.cells = 0;
  flood->lakes = std::move(lakes);
  flood->lakesChanged = true;
}

int32_t lf_cms_flood_activate(LFCmsFlood* flood, const float lo[3], const float hi[3]) {
  if (!flood || !flood->lakes || !flood->lakes->map.cells || !lo || !hi) return 0;
  constexpr float largest = 96; // m along an axis: a stamp of a mountain is not a dig
  constexpr float margin = 2;   // m, to take in the rock a cut just thinned
  for (int a = 0; a < 3; ++a)
    if (!(hi[a] - lo[a] <= largest)) return 0;
  // Water must stand over the box, above its lowest point.
  const auto& lakes = *flood->lakes;
  double lowest = INFINITY;
  float top = -INFINITY;
  for (u32 k = 0; k < 9; ++k) {
    const vec3 p = k == 8 ? vec3(0.5f * (lo[0] + hi[0]), 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2]))
                          : vec3(k & 1 ? hi[0] : lo[0], k & 2 ? hi[1] : lo[1], k & 4 ? hi[2] : lo[2]);
    const double r = hlslpp::length(p);
    if (!(r > 0)) continue;
    lowest = std::min(lowest, r - lakes.radius);
    top = std::max(top, lakes.map.sample(p / float(r)));
  }
  if (!(double(top) > lowest)) return 0;
  flood->activations.push_back({vec3(lo[0] - margin, lo[1] - margin, lo[2] - margin),
                                vec3(hi[0] + margin, hi[1] + margin, hi[2] + margin)});
  return 1;
}

int32_t lf_cms_flood_held(const LFCmsFlood* flood, const uint32_t** out_cells, const double** out_volumes) {
  const bool ok = flood && !flood->busy() && flood->heldMeasured;
  if (out_cells) *out_cells = ok ? flood->heldCells.data() : nullptr;
  if (out_volumes) *out_volumes = ok ? flood->heldVolumes.data() : nullptr;
  return ok ? int32_t(flood->heldCells.size()) : -1;
}

uint32_t lf_cms_flood_exchange(const LFCmsFlood* flood, const uint32_t** out_cells,
                               const double** out_volumes) {
  const bool ok = flood && !flood->busy() && !flood->exchangeCells.empty();
  if (out_cells) *out_cells = ok ? flood->exchangeCells.data() : nullptr;
  if (out_volumes) *out_volumes = ok ? flood->exchangeVolumes.data() : nullptr;
  return ok ? uint32_t(flood->exchangeCells.size()) : 0;
}

LFCmsFloodStats lf_cms_flood_stats(const LFCmsFlood* flood) {
  return flood && !flood->busy() ? flood->stats : LFCmsFloodStats{};
}

LFCmsRecipe* lf_cms_recipe_load(const char* path, char* error, size_t error_capacity) {
  try {
    if (!path) throw std::invalid_argument("missing procedural path");
    return new LFCmsRecipe{cms::ProceduralRecipe::load(path)};
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return nullptr;
  }
}

void lf_cms_recipe_destroy(LFCmsRecipe* recipe) { delete recipe; }

// What BrickField::generate will report as planetRadius for these sources.
static double sourcesRadius(const cms::FieldSources& sources) {
  if (sources.terrain) return sources.terrain->radius;
  if (sources.procedural)
    if (const auto* g = std::get_if<cms::Generator>(&sources.procedural->operation)) return g->planetRadius;
  return 0;
}

static cms::FieldSources resolveSources(const LFCmsPlanet* planet, const LFCmsRecipe* recipe, float extent) {
  if (!std::isfinite(extent) || extent <= 0 || (planet && planet->asset.outerRadius() >= extent))
    throw std::invalid_argument("planet must fit inside the voxel extent");
  cms::FieldSources sources;
  if (planet) sources.terrain = planet->asset.source();
  if (recipe) sources.procedural = recipe->recipe.source(extent);
  sources.validate();
  return sources;
}

int32_t lf_cms_validate_sources(const LFCmsPlanet* planet, const LFCmsRecipe* recipe, float extent,
                                char* error, size_t error_capacity) {
  try {
    resolveSources(planet, recipe, extent);
    return 0;
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

int32_t lf_cms_generate_sources(LFCmsVolume* vol, const LFCmsPlanet* planet, const LFCmsRecipe* recipe,
                                float extent, int32_t max_depth, float eye_x, float eye_y, float eye_z,
                                float focal_px, float pixel_error, const char* edits,
                                char* error, size_t error_capacity) {
  try {
    if (!vol) throw std::invalid_argument("missing voxel volume");
    auto sources = resolveSources(planet, recipe, extent);
    auto opened = openEdits(edits, cms::sourceIdentity(sources, extent, max_depth));
    prepareGeneratedView(vol, eye_x, eye_y, eye_z, focal_px, pixel_error);
    vol->setTerrain(planet ? &planet->asset : nullptr);
    vol->planetRadius = sourcesRadius(sources);
    vol->newField();
    vol->schedule([=] {
      vol->field.generate(sources, extent, max_depth);
      if (opened.index) vol->field.attachFile(opened.file, opened.index);
      vol->rebuild();
    });
    if (!vol->terrainError.empty()) {
      writeError(error, error_capacity, vol->terrainError.c_str());
      return -1;
    }
    return 0;
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

int32_t lf_cms_check_edits(const char* path, LFCmsScene scene, const LFCmsPlanet* planet,
                           const LFCmsRecipe* recipe, float extent, int32_t max_depth,
                           char* error, size_t error_capacity) {
  try {
    if (!path || !*path) throw std::invalid_argument("missing edit path");
    const auto s = static_cast<cms::Scene>(scene);
    if (!planet && !recipe && s >= cms::Scene::Count) throw std::invalid_argument("invalid voxel scene");
    openEdits(path, planet || recipe ? cms::sourceIdentity(resolveSources(planet, recipe, extent), extent, max_depth)
                                     : cms::sceneIdentity(s, extent, max_depth));
    return 0;
  } catch (const std::exception& e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

int32_t lf_cms_has_edits(const LFCmsVolume* vol) {
  if (vol && vol->pending.valid()) vol->pending.wait();
  return vol && vol->field.hasEdits();
}

int32_t lf_cms_is_generated(const LFCmsVolume *vol) {
  return vol && vol->generated;
}

double lf_cms_planet_radius(const LFCmsVolume *vol) {
  return vol ? vol->planetRadius : 0;
}

// In a generated (adaptive LOD) volume, a large brush placed on a finely
// refined patch would otherwise store coarse edited bricks and force the
// surrounding surface down via 2:1 balance. Use the brush's unrotated half-size
// (so gravity-aligned rotated boxes don't lose a level to AABB inflation),
// ensure at least 32 cells across the brush (baseDepth + 2) for crisp rotated
// edges, and match the current cut's depth up to 128 cells across (baseDepth + 4).
static int brushTargetDepth(const LFCmsVolume &vol, const cms::Stroke &s) {
  if (!vol.field.generated()) return -1;
  const vec3 lo = s.aabbLo(), hi = s.aabbHi();
  const vec3 center = (lo + hi) * 0.5f;
  const vec3 aabbHalf = (hi - lo) * 0.5f;
  const float radius = s.isBox
    ? std::max({float(s.box.half.x), float(s.box.half.y), float(s.box.half.z), vol.field.cellSize()})
    : std::max(s.sphere.radius, vol.field.cellSize());
  const int baseDepth = int(std::round(std::log2(vol.field.extent() / radius)));
  const int minAutoDepth = std::min(baseDepth + 2, vol.field.brickDepth());
  const int maxAutoDepth = std::min(baseDepth + 4, vol.field.brickDepth());
  int cutDepth = minAutoDepth;
  const cms::BrickCut &cut = vol.gpuActive() ? vol.gpuMesher->cut() : vol.mesher.cut();
  if (cut.matches(vol.field)) {
    cutDepth = std::max(cutDepth, int(cut.levelOfCell(vol.field.cellIndexOf(center))));
    for (int axis = 0; axis < 3; ++axis) {
      for (float sign : {-1.0f, 1.0f}) {
        vec3 p = center;
        p[axis] += sign * aabbHalf[axis];
        cutDepth = std::max(cutDepth, int(cut.levelOfCell(vol.field.cellIndexOf(p))));
      }
    }
  }
  return std::clamp(cutDepth, minAutoDepth, maxAutoDepth);
}

static void applyStroke(LFCmsVolume* vol, const cms::Stroke& s) {
  if (!vol->terrainError.empty()) return;
  try {
    vol->field.applyStroke(s);
    if (!s.paintOnly) vol->editLog.push_back({s.aabbLo(), s.aabbHi()});
    vol->updateRegion(s.aabbLo(), s.aabbHi(), !s.paintOnly);
  } catch (const cms::PlanetAsset::ReadError& error) {
    vol->failTerrain(error);
  }
}

void lf_cms_apply_sphere(LFCmsVolume *vol,
                         float cx, float cy, float cz, float radius,
                         int32_t add, uint8_t material, int32_t paint_only) {
  if (vol) vol->finish();
  if (!vol || !vol->terrainError.empty() || vol->field.empty()) return;
  cms::Stroke s{};
  s.add = (add != 0);
  s.isBox = false;
  s.paintOnly = (paint_only != 0);
  s.material = material;
  s.sphere.center = vec3(cx, cy, cz);
  s.sphere.radius = radius;
  s.targetDepth = brushTargetDepth(*vol, s);
  applyStroke(vol, s);
}

void lf_cms_apply_box(LFCmsVolume *vol,
                      float cx, float cy, float cz,
                      float hx, float hy, float hz,
                      const float *rot3x3, int32_t add,
                      uint8_t material, int32_t paint_only) {
  if (vol) vol->finish();
  if (!vol || !vol->terrainError.empty() || vol->field.empty()) return;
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
  s.targetDepth = brushTargetDepth(*vol, s);
  applyStroke(vol, s);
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
  if (vol) vol->finish();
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
  applyStroke(vol, s);
}

int32_t lf_cms_set_solids(LFCmsVolume *vol, const LFCmsSolid *solids, uint32_t count) {
  if (!vol || (count && !solids)) return 0;
  std::vector<cms::Solids::Box> boxes(count);
  for (uint32_t i = 0; i < count; ++i) {
    for (int k = 0; k < 3; ++k) {
      boxes[i].centre[k] = solids[i].centre[k];
      boxes[i].axes[k] = vec3(solids[i].axes[k][0], solids[i].axes[k][1], solids[i].axes[k][2]);
      boxes[i].half[k] = solids[i].half[k];
    }
  }
  static const std::vector<cms::Solids::Box> none;
  const auto& had = vol->solids ? vol->solids->boxes() : none;
  if (boxes == had) return 0;
  // What is in one set and not the other. Matched by place, as sets of
  // thousands change by one part at a time.
  const auto key = [](const cms::Solids::Box& b) { return b.centre; };
  std::multimap<std::array<double, 3>, const cms::Solids::Box*> before;
  for (const auto& b : had) before.emplace(key(b), &b);
  const auto log = [&](const cms::Solids::Box& b) {
    const auto r = cms::Solids::bounds(b);
    vol->editLog.push_back({vec3(float(r[0]), float(r[1]), float(r[2])), vec3(float(r[3]), float(r[4]), float(r[5]))});
  };
  const size_t logged = vol->editLog.size();
  for (const auto& b : boxes) {
    const auto [first, last] = before.equal_range(key(b));
    const auto same = std::find_if(first, last, [&](const auto& e) { return *e.second == b; });
    if (same != last) before.erase(same);
    else log(b);
  }
  for (const auto& [at, b] : before) log(*b);
  const bool changed = vol->editLog.size() > logged; // or only their order
  vol->solids = boxes.empty() ? nullptr : std::make_shared<const cms::Solids>(std::move(boxes));
  return changed;
}

int32_t lf_cms_undo(LFCmsVolume *vol) try {
  if (vol) vol->finish();
  if (!vol || !vol->terrainError.empty() || vol->field.empty()) return 0;
  auto bounds = vol->field.undo();
  if (!bounds) return 0;
  vol->editLog.push_back(*bounds);
  vol->updateRegion(bounds->lo, bounds->hi, true);
  return 1;
} catch (const cms::PlanetAsset::ReadError& error) {
  vol->failTerrain(error);
  return 0;
}

int32_t lf_cms_raycast(const LFCmsVolume *vol,
                       float ox, float oy, float oz,
                       float dx, float dy, float dz,
                       float tmax, float out_hit[3]) try {
  if (vol && vol->pending.valid()) vol->pending.wait();
  if (!vol || !vol->terrainError.empty() || vol->field.empty()) return 0;
  auto hit = vol->field.raycast(vec3(ox, oy, oz), vec3(dx, dy, dz), tmax);
  if (!hit) return 0;
  if (out_hit) {
    out_hit[0] = hit->x;
    out_hit[1] = hit->y;
    out_hit[2] = hit->z;
  }
  return 1;
} catch (const cms::PlanetAsset::ReadError& error) {
  vol->failTerrain(error);
  return 0;
}

struct LFCmsCollisionMesh {
  cms::CollisionMesh mesh;
};

float lf_cms_collision_block_size(const LFCmsVolume* vol) {
  return vol ? vol->field.cellSize() * cms::CollisionMesh::kCells : 0;
}

void lf_cms_collision_block_at(const LFCmsVolume* vol, const float point[3], int32_t out[3]) {
  const float size = lf_cms_collision_block_size(vol);
  for (int k = 0; k < 3; ++k) out[k] = size > 0 ? int32_t(std::floor((point[k] + vol->field.extent()) / size)) : 0;
}

void lf_cms_collision_block_corner(const LFCmsVolume* vol, const int32_t block[3], float out[3]) {
  const float size = lf_cms_collision_block_size(vol);
  for (int k = 0; k < 3; ++k) out[k] = vol ? float(block[k]) * size - vol->field.extent() : 0;
}

int32_t lf_cms_collision_block(LFCmsVolume* vol, const int32_t block[3], int32_t wait, LFCmsCollisionMesh** out) try {
  *out = nullptr;
  if (!vol) return 0;
  if (vol->pending.valid()) {
    if (!wait && vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    vol->pending.wait();
  }
  if (!vol->terrainError.empty() || vol->field.empty()) return 0;
  float corner[3];
  lf_cms_collision_block_corner(vol, block, corner);
  auto mesh = cms::collisionMesh([&](const vec3& p) { return vol->field.sample(p); },
                                 vec3(corner[0], corner[1], corner[2]), vol->field.cellSize());
  if (!mesh.indices.empty()) *out = new LFCmsCollisionMesh{std::move(mesh)};
  return 1;
} catch (const cms::PlanetAsset::ReadError& error) {
  vol->failTerrain(error);
  return 0;
}

int32_t lf_cms_solid_at(const LFCmsVolume* vol, const float point[3]) try {
  if (!vol || (vol->pending.valid() && vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)) return 0;
  if (!vol->terrainError.empty() || vol->field.empty()) return 0;
  return vol->field.sample(vec3(point[0], point[1], point[2])) < 0;
} catch (const cms::PlanetAsset::ReadError& error) {
  vol->failTerrain(error);
  return 0;
}

uint8_t lf_cms_material_at(const LFCmsVolume* vol, const float point[3]) try {
  if (!vol || (vol->pending.valid() && vol->pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready)) return 0;
  if (!vol->terrainError.empty() || vol->field.empty()) return 0;
  return vol->field.cornerMaterial(vol->field.cellIndexOf(vec3(point[0], point[1], point[2])));
} catch (const cms::PlanetAsset::ReadError& error) {
  vol->failTerrain(error);
  return 0;
}

float lf_cms_vein_share(const LFCmsVein* vein, const double point[3]) {
  return vein ? float(cms::Vein(*vein).share(point[0], point[1], point[2])) : 0.0f;
}

void lf_cms_set_veins(LFCmsVolume* vol, const LFCmsVein* veins, uint32_t count) {
  if (!vol) return;
  vol->finish();
  std::vector<cms::Vein> now;
  for (uint32_t i = 0; i < count; ++i) now.emplace_back(veins[i]);
  const auto same = [](const cms::Vein& a, const cms::Vein& b) { return std::memcmp(&a.is, &b.is, sizeof a.is) == 0; };
  std::vector<cms::Vein> other;
  for (const cms::Vein& v : now)
    if (std::ranges::none_of(vol->veins, [&](const auto& w) { return same(v, w); })) other.push_back(v);
  for (const cms::Vein& v : vol->veins)
    if (std::ranges::none_of(now, [&](const auto& w) { return same(v, w); })) other.push_back(v);
  vol->veins = std::move(now);
  if (other.empty() || !vol->terrainError.empty() || vol->field.empty()) return;
  // The ground is as it was, so nothing is meshed again: only its colours are
  // worked out anew, and those of all the veins in one go.
  vol->schedule([vol, other = std::move(other)] {
    if (!vol->meshed) return;
    const vec3 margin(vol->field.cellSize() * 2.0f);
    for (const cms::Vein& v : other) {
      const vec3 middle(float(v.is.middle[0]), float(v.is.middle[1]), float(v.is.middle[2])), reach(float(v.reach));
      const auto [a, b] = vol->field.updateBounds(middle - reach - margin, middle + reach + margin);
      vol->forgetBrickChunks(a, b);
    }
  });
}

void lf_cms_collision_mesh_data(const LFCmsCollisionMesh* mesh, const float** xyz, uint32_t* vertex_count,
                                const uint32_t** indices, uint32_t* index_count) {
  *xyz = mesh->mesh.xyz.data();
  *vertex_count = uint32_t(mesh->mesh.xyz.size() / 3);
  *indices = mesh->mesh.indices.data();
  *index_count = uint32_t(mesh->mesh.indices.size());
}

void lf_cms_collision_mesh_destroy(LFCmsCollisionMesh* mesh) { delete mesh; }

int32_t lf_cms_set_gpu_context(LFCmsVolume *vol,
                               void *physical_device,
                               void *device,
                               void *queue,
                               uint32_t queue_family,
                               void *allocator) {
  return lf_cms_set_shared_gpu_context(vol, physical_device, device, queue, queue_family, nullptr,
                                       allocator);
}

int32_t lf_cms_set_shared_gpu_context(LFCmsVolume *vol, void *physical_device,
                                       void *device, void *queue, uint32_t queue_family,
                                       void *queue_mutex, void *allocator) {
  if (vol) vol->finish();
  if (!vol || !physical_device || !device || !queue || !allocator) return 0;
  // A replacement Vulkan device has no cached brick meshes. Rebuild from
  // the live field while the old device still exists to destroy its mesher.
  const bool rebuild = vol->gpuActive() && !vol->field.empty();
  try {
    cms::ComputeContext ctx{};
    ctx.physical = static_cast<VkPhysicalDevice>(physical_device);
    ctx.device = static_cast<VkDevice>(device);
    ctx.queue = static_cast<VkQueue>(queue);
    ctx.queueFamily = queue_family;
    ctx.queueMutex = static_cast<std::mutex*>(queue_mutex);
    ctx.allocator = static_cast<VmaAllocator>(allocator);
    vol->compute = ctx;
    vol->gpuMesher = std::make_unique<cms::GpuBrickMesher>(ctx);
    vol->gpuMesher->setUniformLevel(vol->mesher.uniformLevel());
    vol->gpuMesher->setLod(vol->adaptiveLod, vol->normalAngleDeg);
    // A settings change can invalidate the movement threshold while the
    // cut still has a camera. Preserve it to avoid a full-depth rebuild.
    vol->gpuMesher->setView(vol->mesher.cut().view());
    vol->gpuMesher->setDualContour(vol->mesher.dualContour());
    if (rebuild) vol->rebuildAll();
    return 1;
  } catch (const std::exception &e) {
    std::fprintf(stderr, "[cms] GPU mesher init failed (falling back to CPU): %s\n", e.what());
    vol->gpuMesher.reset();
    vol->compute.reset();
    vol->useGpu = false;
    if (rebuild) vol->rebuildAll();
    return 0;
  }
}

struct LFCmsDevice {
  /// Its own, or none when what `context` has is somebody else's.
  std::unique_ptr<cms::HeadlessDevice> own;
  cms::ComputeContext context;
  std::string name;
  std::mutex queue;
};

LFCmsDevice* lf_cms_device_create(const char* name, char* error, size_t capacity) {
  auto made = std::make_unique<LFCmsDevice>();
  made->own = std::make_unique<cms::HeadlessDevice>(cms::HeadlessDevice::Options{.name = name ? name : ""});
  if (!made->own->ok()) {
    writeError(error, capacity, "no Vulkan device with compute");
    return nullptr;
  }
  made->context = made->own->context();
  made->context.queueMutex = &made->queue;
  made->name = made->own->name();
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(made->context.physical, &props);
  if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
    writeError(error, capacity, (std::string("only a device in software: ") + props.deviceName).c_str());
    return nullptr;
  }
  return made.release();
}

LFCmsDevice* lf_cms_device_borrow(void* physical_device, void* device, void* queue, uint32_t queue_family, void* queue_mutex,
                                  void* allocator, const char* name) {
  if (!physical_device || !device || !queue || !allocator) return nullptr;
  auto made = std::make_unique<LFCmsDevice>();
  made->context.physical = static_cast<VkPhysicalDevice>(physical_device);
  made->context.device = static_cast<VkDevice>(device);
  made->context.queue = static_cast<VkQueue>(queue);
  made->context.queueFamily = queue_family;
  made->context.queueMutex = queue_mutex ? static_cast<std::mutex*>(queue_mutex) : &made->queue;
  made->context.allocator = static_cast<VmaAllocator>(allocator);
  made->name = name ? name : "";
  return made.release();
}

void lf_cms_device_destroy(LFCmsDevice* device) { delete device; }

const char* lf_cms_device_name(const LFCmsDevice* device) { return device ? device->name.c_str() : ""; }

void lf_cms_use_device(LFCmsVolume* vol, LFCmsDevice* device) {
  if (!vol || !device) return;
  vol->finish();
  vol->compute = device->context;
}

void lf_cms_set_meshed(LFCmsVolume* vol, int32_t enabled) {
  if (!vol) return;
  vol->finish();
  vol->meshed = enabled != 0;
}

void lf_cms_set_use_gpu(LFCmsVolume *vol, int32_t use_gpu) {
  if (!vol) return;
  vol->finish();
  const bool want = (use_gpu != 0);
  if (vol->useGpu == want) return;
  vol->useGpu = want;
  if (!vol->field.empty()) {
    vol->rebuildAll();
  }
}

void lf_cms_set_dual_contour(LFCmsVolume *vol, int32_t enabled) {
  if (!vol) return;
  vol->finish();
  const bool want = (enabled != 0);
  if (vol->mesher.dualContour() == want) return;
  vol->mesher.setDualContour(want);
  if (vol->gpuMesher) vol->gpuMesher->setDualContour(want);
  if (!vol->field.empty()) {
    vol->rebuildAll();
  }
}

void lf_cms_set_uniform_level(LFCmsVolume *vol, int32_t level) {
  if (!vol) return;
  vol->finish();
  vol->mesher.setUniformLevel(level);
  if (vol->gpuMesher) vol->gpuMesher->setUniformLevel(level);
  vol->rebuildAll();
}

void lf_cms_set_lod(LFCmsVolume *vol, int32_t uniform_level,
                    int32_t adaptive, float normal_angle_deg,
                    int32_t view_lod, float pixel_error) {
  if (!vol) return;
  vol->finish();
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
  if (vol) vol->sampleCamera(vec3(eye_x, eye_y, eye_z));
  if (!vol || vol->pending.valid() || !vol->terrainError.empty() || vol->field.empty() || !vol->viewLodEnabled ||
      vol->mesher.uniformLevel() >= 0) {
    return 0;
  }
  const cms::LodView v{vec3(eye_x, eye_y, eye_z), focal_px,
                       std::clamp(pixel_error, 0.5f, 64.0f)};
  const float step = 0.5f * vol->field.cellSize() * float(cms::kBrickCells);
  if (float(hlslpp::length(v.eye - vol->lastCutView.eye)) < step &&
      std::fabs(v.focalPx - vol->lastCutView.focalPx) < 1.0f &&
      std::fabs(v.pixelError - vol->lastCutView.pixelError) < 1e-3f) {
    vol->cutWaiting = false; // the view came back: no cut owed
    return 0;
  }
  // Behind a water step the cut would wait for it on this thread: ask the
  // next step to wait for the cut instead.
  if (vol->floodBusy()) {
    vol->cutWaiting = true;
    return 0;
  }
  // Only past the move threshold: an early-out every frame would bury the
  // refreshes that matter under thousands of empty zones.
  ZoneScopedN("CMS refresh view");
  vol->cutWaiting = false;
  vol->lastCutView = v;
  vol->mesher.setView(v);
  if (vol->gpuMesher) vol->gpuMesher->setView(v);
  // Read this cut's pages in parallel while it is planned, then queue the
  // view the camera is heading for, about two cuts ahead.
  const float ahead = std::clamp(2.0f * vol->lastJobSeconds, 0.25f, 2.0f);
  const cms::LodView next{v.eye + vol->velocity * ahead, v.focalPx, v.pixelError};
  const bool rebuild = std::exchange(vol->needsRebuild, false);
  vol->schedule([vol, v, next, rebuild] {
    const auto start = std::chrono::steady_clock::now();
    vol->prefetchView(v);
    if (rebuild) vol->rebuild();
    else if (vol->gpuActive()) vol->gpuMesher->refreshView(vol->field);
    else vol->mesher.refreshView(vol->field);
    vol->prefetchView(next);
    vol->lastJobSeconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
  });
  return vol->terrainError.empty() && !vol->asynchronous && !vol->nextDirty.empty();
}

void lf_cms_set_collect_contours(LFCmsVolume *vol, int32_t on) {
  if (!vol) return;
  vol->finish();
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
  if (!vol || (!vol->pending.valid() && vol->field.empty())) {
    if (out_lines) *out_lines = nullptr;
    if (out_count) *out_count = 0;
    return;
  }
  if (vol->pending.valid()) {
    if (out_lines) *out_lines = vol->debugLines.data();
    if (out_count) *out_count = u32(vol->debugLines.size());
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

int32_t lf_cms_save(LFCmsVolume *vol, const char *path,
                    char *error, size_t error_capacity) {
  if (vol) vol->waitFlood(); // saving can reattach the field's pages
  if (vol && vol->pending.valid()) vol->pending.wait();
  if (!vol || !path) {
    writeError(error, error_capacity, "invalid volume or path");
    return -1;
  }
  try {
    // Appends a generation to the file this volume reads, or writes a
    // complete one; either way the volume then reads the saved file.
    vol->field.commit(path);
    return 0;
  } catch (const std::exception &e) {
    writeError(error, error_capacity, e.what());
    return -1;
  }
}

int32_t lf_cms_load(LFCmsVolume *vol, const char *path,
                    char *error, size_t error_capacity) {
  if (vol) vol->finish();
  if (!vol || !path) {
    writeError(error, error_capacity, "invalid volume or path");
    return -1;
  }
  try {
    vol->field.loadFile(path);
    vol->newField();
    vol->terrainError.clear();
    vol->generated = vol->field.generated();
    vol->planetRadius = vol->field.planetRadius();
    if (vol->field.generated() && !vol->mesher.cut().view() && vol->mesher.uniformLevel() < 0) {
      // A fresh handle has no camera yet. Avoid a full-depth build on load.
      vol->viewLodEnabled = true;
      const float overviewError = vol->field.isPlanet() ? std::max(vol->pixelError, 24.f) : vol->pixelError;
      vol->lastCutView = {vec3(0, 0, 4 * vol->field.extent()), 480, overviewError};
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
  if (vol && vol->pending.valid()) vol->pending.wait();
  if (!vol || !vol->terrainError.empty()) {
    if (out_vertices) *out_vertices = nullptr;
    if (out_vertex_count) *out_vertex_count = 0;
    if (out_indices) *out_indices = nullptr;
    if (out_index_count) *out_index_count = 0;
    return;
  }
  vol->syncFlatVertices();
  if (out_vertices) *out_vertices = vol->vertices.data();
  if (out_vertex_count) *out_vertex_count = static_cast<uint32_t>(vol->vertices.size());
  if (out_indices) *out_indices = vol->flatIndices.data();
  if (out_index_count) *out_index_count = static_cast<uint32_t>(vol->flatIndices.size());
}

void lf_cms_chunk_ids(const LFCmsVolume *vol, const u32 **ids, u32 *count) {
  if (ids) *ids = vol ? vol->chunkIds.data() : nullptr;
  if (count) *count = vol ? u32(vol->chunkIds.size()) : 0;
}

void lf_cms_chunk_origin(const LFCmsVolume *vol, u32 id, float out[3]) {
  if (!out) return;
  const vec3 origin = vol && vol->chunks.contains(id) ? vol->chunks.at(id)->origin : vec3(0);
  for (int a = 0; a < 3; ++a) out[a] = origin[a];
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
  if (!vol || !vol->chunks.contains(chunk_id)) {
    if (out_vertices) *out_vertices = nullptr;
    if (out_vertex_count) *out_vertex_count = 0;
    if (out_indices) *out_indices = nullptr;
    if (out_index_count) *out_index_count = 0;
    return;
  }
  const LFCmsChunkMesh &ch = *vol->chunks.at(chunk_id);
  if (out_vertices) *out_vertices = ch.vertices.data();
  if (out_vertex_count) *out_vertex_count = static_cast<uint32_t>(ch.vertices.size());
  if (out_indices) *out_indices = ch.indices.data();
  if (out_index_count) *out_index_count = static_cast<uint32_t>(ch.indices.size());
}

void lf_cms_clear_dirty_chunks(LFCmsVolume *vol) {
  if (!vol) return;
  vol->dirtyList.clear();
}

void lf_cms_stats(const LFCmsVolume *vol, LFCmsStats *out_stats) {
  ZoneScopedN("CMS stats");
  if (vol && vol->pending.valid()) vol->pending.wait();
  if (!out_stats) return;
  std::memset(out_stats, 0, sizeof *out_stats);
  if (!vol || !vol->terrainError.empty() || vol->field.empty()) return;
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

void lf_cms_flood_set_pipes(LFCmsFlood *flood,
                            const LFCmsPipeNode *nodes, uint32_t node_count,
                            const LFCmsPipeEdge *edges, uint32_t edge_count) {
  if (!flood) return;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) flood->pipes = std::make_unique<cms::PipeNetwork>();
  std::vector<cms::PipeNetwork::Node> ns;
  ns.reserve(node_count);
  for (uint32_t i = 0; i < node_count; ++i) {
    cms::PipeNetwork::Node n{};
    n.id = nodes[i].id;
    n.kind = static_cast<cms::PipeNetwork::NodeKind>(nodes[i].kind);
    n.pos = vec3(nodes[i].pos[0], nodes[i].pos[1], nodes[i].pos[2]);
    n.nozzleDir = vec3(nodes[i].nozzle_dir[0], nodes[i].nozzle_dir[1], nodes[i].nozzle_dir[2]);
    n.tankArea = nodes[i].tank_area;
    n.tankBaseElev = nodes[i].tank_base_elev;
    n.tankTopElev = nodes[i].tank_top_elev;
    n.capQ = nodes[i].cap_quanta;
    n.nozzleDiameter = nodes[i].nozzle_diameter;
    ns.push_back(n);
  }
  std::vector<cms::PipeNetwork::Edge> es;
  es.reserve(edge_count);
  for (uint32_t i = 0; i < edge_count; ++i) {
    cms::PipeNetwork::Edge e{};
    e.id = edges[i].id;
    e.u = edges[i].u;
    e.v = edges[i].v;
    e.kind = static_cast<cms::PipeNetwork::EdgeKind>(edges[i].kind);
    e.length = edges[i].length;
    e.diameter = edges[i].diameter;
    e.roughness = edges[i].roughness;
    e.minorLossK = edges[i].minor_loss_k;
    e.openFraction = edges[i].open_fraction;
    e.checkValve = edges[i].check_valve != 0;
    e.pumpEnabled = edges[i].pump_enabled != 0;
    e.pumpMaxHead = edges[i].pump_max_head;
    e.pumpMaxFlow = edges[i].pump_max_flow;
    e.share = edges[i].share;
    es.push_back(e);
  }
  flood->pipes->setTopology(std::move(ns), std::move(es));
}

void lf_cms_flood_step_pipes(LFCmsFlood *flood, double dt) {
  if (!flood || !flood->hybrid) return;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return;
  const auto& hs = flood->hybrid->settings();
  cms::DensityFn dens = [vol = flood->vol](const vec3& p) -> float {
    return vol ? vol->field.sample(p) : float(p.y);
  };
  flood->pipes->setGravity(hs.gravity);
  flood->pipes->step(dt, *flood->hybrid, dens, hs.planet, hs.planetRadius);
}

uint32_t lf_cms_flood_turbines(const LFCmsFlood *flood, LFCmsTurbine *out, uint32_t max) {
  if (!flood) return 0;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return 0;
  uint32_t n = 0;
  for (const auto& e : flood->pipes->edges()) {
    if (e.kind != cms::PipeNetwork::EdgeKind::Turbine) continue;
    if (out && n < max) out[n] = {e.id, float(e.flowM3s), float(e.headM)};
    ++n;
  }
  return n;
}

uint32_t lf_cms_flood_pipe_flows(const LFCmsFlood *flood, LFCmsTurbine *out, uint32_t max) {
  if (!flood) return 0;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return 0;
  uint32_t n = 0;
  for (const auto& e : flood->pipes->edges()) {
    if (out && n < max) out[n] = {e.id, float(e.flowM3s), float(e.headM)};
    ++n;
  }
  return n;
}

void lf_cms_flood_empty_tank(LFCmsFlood *flood, uint32_t node) {
  if (!flood) return;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return;
  for (const auto& n : flood->pipes->nodes())
    if (n.kind == cms::PipeNetwork::NodeKind::Tank && n.id == node && n.storedQ)
      flood->spills.push_back({n.pos, flood->pipes->emptyTank(node)});
}

double lf_cms_flood_trade_tank(LFCmsFlood *flood, uint32_t node, double cubic_metres, float *fill) {
  if (fill) *fill = 0;
  if (!flood || !std::isfinite(cubic_metres)) return 0;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes || !flood->hybrid) return 0;
  const i64 traded = flood->pipes->tradeTank(node, i64(std::clamp(cubic_metres, -1e6, 1e6) / cms::PipeNetwork::kQuantum));
  flood->hybrid->swe().countIn(traded);
  if (fill)
    for (const auto& n : flood->pipes->nodes())
      if (n.kind == cms::PipeNetwork::NodeKind::Tank && n.id == node && n.capQ) *fill = float(double(n.storedQ) / double(n.capQ));
  return double(traded) * cms::PipeNetwork::kQuantum;
}

uint32_t lf_cms_flood_tanks(const LFCmsFlood *flood, LFCmsTank *out, uint32_t max) {
  if (!flood) return 0;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return 0;
  uint32_t n = 0;
  for (const auto& node : flood->pipes->nodes()) {
    if (node.kind != cms::PipeNetwork::NodeKind::Tank) continue;
    if (out && n < max)
      out[n] = {node.id, double(node.storedQ) * cms::PipeNetwork::kQuantum, double(node.capQ) * cms::PipeNetwork::kQuantum};
    ++n;
  }
  return n;
}

void lf_cms_flood_pipe_stats(const LFCmsFlood *flood, LFCmsPipeStats *out_stats) {
  if (!out_stats) return;
  std::memset(out_stats, 0, sizeof *out_stats);
  if (!flood) return;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return;
  const auto s = flood->pipes->stats();
  out_stats->node_count = s.nodeCount;
  out_stats->edge_count = s.edgeCount;
  out_stats->active_streams = s.activeStreams;
  out_stats->stored_quanta = s.storedQuanta;
  out_stats->total_flow_m3s = s.totalFlowM3s;
  out_stats->max_head_meters = s.maxHeadMeters;
}

uint32_t lf_cms_flood_pipe_stream_count(const LFCmsFlood *flood) {
  if (!flood) return 0;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return 0;
  return uint32_t(flood->pipes->streams().size());
}

uint32_t lf_cms_flood_pipe_stream_points(const LFCmsFlood *flood, uint32_t index,
                                         float *out_xyz, float *out_radii,
                                         uint32_t max_points) {
  if (!flood || !out_xyz || max_points == 0) return 0;
  std::lock_guard<std::mutex> lock(flood->pipesMutex);
  if (!flood->pipes) return 0;
  const auto& streams = flood->pipes->streams();
  if (index >= streams.size()) return 0;
  const auto& s = streams[index];
  const uint32_t n = uint32_t(std::min<size_t>(s.points.size(), max_points));
  for (uint32_t i = 0; i < n; ++i) {
    out_xyz[i * 3 + 0] = float(s.points[i].x);
    out_xyz[i * 3 + 1] = float(s.points[i].y);
    out_xyz[i * 3 + 2] = float(s.points[i].z);
    if (out_radii) out_radii[i] = i < s.radii.size() ? s.radii[i] : 0.08f;
  }
  return n;
}

}  // extern "C"
