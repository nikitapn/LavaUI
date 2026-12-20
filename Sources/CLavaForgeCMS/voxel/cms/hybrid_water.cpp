#include "voxel/cms/hybrid_water.hpp"
#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace cms {
namespace {

u32 nextRand(u32& s) {
  s ^= s << 13u;
  s ^= s >> 17u;
  s ^= s << 5u;
  return s;
}
float randSigned(u32& s) { return float(nextRand(s) & 0xFFFFu) / 32768.0f - 1.0f; }

// Pack a 3D MPM brick coord into 64 bits for Surface Nets neighbor lookup.
u64 packBrick3(i32 x, i32 y, i32 z) {
  constexpr i64 kBias = i64(1) << 20;
  return (u64(x + kBias) << 42) | (u64(y + kBias) << 21) | u64(z + kBias);
}

} // namespace

void HybridWater::initGpu(const ComputeContext* ctx) {
  if (!ctx || !ctx->device) return;
  gpuSwe_ = std::make_unique<GpuLayeredFlow>(*ctx);
  swe_->useGpu(gpuSwe_.get(), true);

  GpuMpmSplash::Settings ms;
  ms.maxParticles = set_.mpmMaxParticles;
  ms.maxBricks = set_.mpmMaxBricks;
  ms.maxSdfBricks = set_.mpmMaxSdfBricks;
  ms.dx = set_.mpmDx;
  ms.tick = float(set_.tick);
  ms.soundSpeed = 18.0f;
  ms.terminalSpeed = 20.0f;
  if (set_.planet) {
    ms.gravity = vec3(0.0f);
    ms.radialGravity = 9.81f;
  } else {
    ms.gravity = vec3(0.0f, -9.81f, 0.0f);
    ms.radialGravity = 0.0f;
  }
  mpm_ = std::make_unique<GpuMpmSplash>(*ctx, ms);
}

HybridWater::HybridWater(DensityFn density, Settings settings, const ComputeContext* ctx)
    : density_(std::move(density)), set_(settings) {
  LayeredFlow::Settings ls;
  ls.spacing = set_.spacing;
  ls.tick = set_.tick;
  ls.scanMinY = set_.scanMinY;
  ls.scanMaxY = set_.scanMaxY;
  ls.planet = set_.planet;
  ls.planetRadius = set_.planetRadius;
  ls.planetFaceTiles = set_.planetFaceTiles;
  ls.emitDrops = (ctx != nullptr && ctx->device != VK_NULL_HANDLE);
  swe_ = std::make_unique<LayeredFlow>(density_, ls);
  initGpu(ctx);
}

HybridWater::HybridWater(LayeredFlow::ColumnFn columns, DensityFn sdfForMpm, Settings settings,
                         const ComputeContext* ctx)
    : density_(std::move(sdfForMpm)), set_(settings) {
  LayeredFlow::Settings ls;
  ls.spacing = set_.spacing;
  ls.tick = set_.tick;
  ls.scanMinY = set_.scanMinY;
  ls.scanMaxY = set_.scanMaxY;
  ls.planet = set_.planet;
  ls.planetRadius = set_.planetRadius;
  ls.planetFaceTiles = set_.planetFaceTiles;
  ls.emitDrops = (ctx != nullptr && ctx->device != VK_NULL_HANDLE);
  swe_ = std::make_unique<LayeredFlow>(std::move(columns), ls);
  initGpu(ctx);
}

void HybridWater::ensureMpmSdfAround(const vec3& lo, const vec3& hi) {
  if (!mpm_ || !density_) return;
  // GpuMpmSplash::ensureSdf skips already-cached bricks and enforces bounded FIFO eviction.
  mpm_->ensureSdf(density_, lo, hi);
}

bool HybridWater::hasAnyWater() const {
  return swe_->hasAnyWater() || (mpm_ && mpm_->particleCount() > 0) || emitterPendingQ_ > 0;
}

double HybridWater::fillBox(const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  return swe_->fillBox(lo, hi);
}

double HybridWater::pourSphere(const vec3& center, float radius) {
  if (!(radius > 0.0f)) return 0.0;
  // Ensure 2.5D tiles exist under the pour so absorbed water lands immediately.
  const double pad = std::max(double(radius) + 4.0 * set_.spacing, 8.0);
  swe_->activateBox3D({double(center.x) - pad, double(center.y) - pad, double(center.z) - pad},
                      {double(center.x) + pad, double(center.y) + pad, double(center.z) + pad});

  if (mpm_) {
    const float sub = 0.5f * set_.mpmDx;
    const double estParticles = (4.0 / 3.0) * 3.14159265 * std::pow(double(radius) / double(sub), 3.0);
    // Small/medium pours go straight into MLS-MPM for lush 3D splashes; giant
    // pours beyond half the MPM cap fill bulk into 2.5D SWE so MPM stays fast.
    if (estParticles <= double(mpm_->freeSlots()) && estParticles <= double(set_.mpmMaxParticles) * 0.6) {
      vec3 down(0.0f, -1.0f, 0.0f);
      if (swe_->isPlanet()) {
        const float len = float(hlslpp::length(center));
        if (len > 1e-4f) down = -(center / len);
      }
      const vec3 fallEnd = center + down * 16.0f;
      const vec3 lo = hlslpp::min(center, fallEnd) - vec3(radius + 4.0f);
      const vec3 hi = hlslpp::max(center, fallEnd) + vec3(radius + 4.0f);
      ensureMpmSdfAround(lo, hi);
      noteSplash(lo, hi);
      const u64 beforeQ = mpm_->addedQuanta();
      const double vol = mpm_->spawnSphere(center, radius);
      mpmAddedQ_ += (mpm_->addedQuanta() - beforeQ);
      return vol;
    }
  }
  if (swe_->isPlanet()) {
    // Distribute the spherical pour across all columns within `radius` of `center`
    // (weighted by sphere chord height) so large planet pours form a smooth dome.
    std::vector<std::tuple<LayeredFlow::TileKey, i32, i32, u32, double>> deposits;
    const double r2Max = double(radius) * double(radius);
    swe_->forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
      for (i32 lz = 0; lz < LayeredFlow::kTileSide; ++lz) {
        for (i32 lx = 0; lx < LayeredFlow::kTileSide; ++lx) {
          vec3 datumPos, upDir;
          swe_->columnRay(v.key, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
          const vec3 rel = center - datumPos;
          const double along = double(hlslpp::dot(rel, upDir));
          const double d2 = double(hlslpp::dot(rel, rel)) - along * along;
          if (d2 >= r2Max) continue;
          const double halfChord = std::sqrt(r2Max - d2);
          const double bot = along - halfChord;
          const double top = along + halfChord;
          const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
          const double area = double((*v.area)[c]);
          for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
            const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
            if (!(L.flags & LayeredFlow::kLayerValid) || (L.flags & LayeredFlow::kLayerBoundary)) continue;
            const double lo = std::max(double(L.floorY), bot);
            const double hi = std::min(double(L.ceilY), top);
            if (hi <= lo) continue;
            deposits.emplace_back(v.key, lx, lz, k, (hi - lo) * area);
          }
        }
      }
    }, false);
    double added = 0.0;
    for (const auto& [tk, lx, lz, k, vol] : deposits) added += swe_->addVolume(tk, lx, lz, k, vol);
    return added;
  }
  // Bulk pour fallback into 2.5D SWE (exact sphere cross-section volume per column).
  const double h = set_.spacing;
  const i32 x0 = i32(std::floor((double(center.x) - radius) / h));
  const i32 x1 = i32(std::ceil((double(center.x) + radius) / h)) - 1;
  const i32 z0 = i32(std::floor((double(center.z) - radius) / h));
  const i32 z1 = i32(std::ceil((double(center.z) + radius) / h)) - 1;
  double added = 0.0;
  for (i32 gz = z0; gz <= z1; ++gz)
    for (i32 gx = x0; gx <= x1; ++gx) {
      const double cx = (double(gx) + 0.5) * h;
      const double cz = (double(gz) + 0.5) * h;
      const double r2 = double(radius) * double(radius) - (cx - center.x) * (cx - center.x) -
                        (cz - center.z) * (cz - center.z);
      if (r2 <= 0.0) continue;
      const double dy = std::sqrt(r2);
      added += swe_->fillBox({double(gx) * h, double(center.y) - dy, double(gz) * h},
                             {double(gx + 1) * h, double(center.y) + dy, double(gz + 1) * h});
    }
  return added;
}

void HybridWater::setDensity(DensityFn density, const std::array<double, 3>& lo,
                             const std::array<double, 3>& hi) {
  setDensity(std::move(density), {{lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]}});
}

void HybridWater::setDensity(DensityFn density, const std::vector<std::array<double, 6>>& regions) {
  density_ = std::move(density);
  swe_->setDensity(density_, regions);
  if (mpm_) {
    mpm_->setDensityFn(density_);
    // Lazily invalidate overlapping SDF bricks (0 field.sample calls, 0 Vulkan work when dry!).
    for (const auto& r : regions) {
      mpm_->invalidateSdf(vec3(float(r[0]), float(r[1]), float(r[2])),
                          vec3(float(r[3]), float(r[4]), float(r[5])));
    }
    // Only resample immediately if splash particles are currently in flight.
    if (mpm_->particleCount() > 0 && !regions.empty()) {
      for (const auto& r : regions) {
        if ((r[3] - r[0]) > 1e12 || (r[4] - r[1]) > 1e12 || (r[5] - r[2]) > 1e12) continue;
        mpm_->ensureSdf(density_, vec3(float(r[0]), float(r[1]), float(r[2])),
                        vec3(float(r[3]), float(r[4]), float(r[5])));
      }
    }
  }
}

void HybridWater::setReservoir(LayeredFlow::ReservoirFn reservoir) {
  swe_->setReservoir(std::move(reservoir));
}

void HybridWater::setReservoir3D(LayeredFlow::Reservoir3DFn reservoir, LayeredFlow::TileFilter filter) {
  swe_->setReservoir3D(std::move(reservoir), std::move(filter));
}

void HybridWater::activateBox(double loX, double loZ, double hiX, double hiZ) {
  swe_->activateBox(loX, loZ, hiX, hiZ);
}

void HybridWater::activateBox3D(const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  swe_->activateBox3D(lo, hi);
}

void HybridWater::emitDropsToMpm() {
  auto drops = swe_->takeDropEvents();
  if (drops.empty()) return;

  for (const auto& d : drops) {
    if (!d.waterQ) continue;
    auto& em = emitters_[d.sourcePortal];
    const float w = float(d.waterQ);
    em.posSum += d.pos * w;
    em.velSum += d.vel * w;
    em.waterQ += d.waterQ;
    emitterPendingQ_ += d.waterQ;
  }

  const float sub = 0.5f * set_.mpmDx;
  const u64 targetQ = std::max<u64>(1, u64(std::llround(double(sub) * double(sub) * double(sub) / kQuantum)));
  std::vector<GpuMpmSplash::Particle> toSpawn;
  // Track per-emitter landing corridors (never merge distant planet waterfalls into one giant AABB!).
  std::vector<std::pair<vec3, vec3>> emitterBoxes;

  for (auto it = emitters_.begin(); it != emitters_.end();) {
    auto& em = it->second;
    if (em.waterQ < targetQ) {
      ++it;
      continue;
    }
    const float invW = 1.0f / float(em.waterQ);
    const vec3 basePos = em.posSum * invW;
    const vec3 baseVel = em.velSum * invW;
    bool spawnedAny = false;

    while (em.waterQ >= targetQ) {
      const u32 chunk = u32(std::min<u64>(em.waterQ, targetQ * 2));
      if (mpm_ && toSpawn.size() < mpm_->freeSlots()) {
        // Slight sub-cell jitter spreads a portal spout into a natural stream.
        const vec3 jitter(randSigned(jitterSeq_) * 0.25f * set_.mpmDx,
                          randSigned(jitterSeq_) * 0.25f * set_.mpmDx,
                          randSigned(jitterSeq_) * 0.25f * set_.mpmDx);
        const vec3 p = basePos + jitter + baseVel * (0.25f * float(set_.tick));
        toSpawn.push_back({p, 1.0f, baseVel, 0.0f, chunk, 1u});
        spawnedAny = true;
      } else {
        // MPM particle budget full: fall back to direct SWE landing deposit (exact conservation!).
        vec3 down(0.0f, -1.0f, 0.0f);
        if (swe_->isPlanet()) {
          const float len = float(hlslpp::length(basePos));
          if (len > 1e-4f) down = -(basePos / len);
        }
        const vec3 land = basePos + baseVel * 0.25f + down * 2.0f;
        swe_->depositFromMpm3D(land, baseVel, chunk);
      }
      em.waterQ -= chunk;
      emitterPendingQ_ -= chunk;
    }
    if (spawnedAny) {
      vec3 down(0.0f, -1.0f, 0.0f);
      if (swe_->isPlanet()) {
        const float len = float(hlslpp::length(basePos));
        if (len > 1e-4f) down = -(basePos / len);
      }
      const vec3 sLo = hlslpp::min(basePos, basePos + down * 16.0f) - vec3(6.0f);
      const vec3 sHi = hlslpp::max(basePos, basePos + down * 16.0f) + vec3(6.0f);
      // Merge only with an existing box if nearby (< 32 m apart).
      bool merged = false;
      for (auto& [bLo, bHi] : emitterBoxes) {
        const vec3 nLo = hlslpp::min(bLo, sLo), nHi = hlslpp::max(bHi, sHi);
        const vec3 ext = nHi - nLo;
        if (float(ext.x) <= 48.0f && float(ext.y) <= 48.0f && float(ext.z) <= 48.0f) {
          bLo = nLo;
          bHi = nHi;
          merged = true;
          break;
        }
      }
      if (!merged) emitterBoxes.emplace_back(sLo, sHi);
    }
    if (em.waterQ == 0) {
      it = emitters_.erase(it);
    } else {
      // Keep weighted sums consistent with remaining quanta.
      em.posSum = basePos * float(em.waterQ);
      em.velSum = baseVel * float(em.waterQ);
      ++it;
    }
  }

  if (!toSpawn.empty() && mpm_) {
    for (const auto& [sLo, sHi] : emitterBoxes) {
      ensureMpmSdfAround(sLo, sHi);
      swe_->activateBox3D({double(sLo.x) - 4.0, double(sLo.y) - 4.0, double(sLo.z) - 4.0},
                          {double(sHi.x) + 4.0, double(sHi.y) + 4.0, double(sHi.z) + 4.0});
      noteSplash(sLo, sHi);
    }
    mpm_->spawnParticles(toSpawn);
  }
}

void HybridWater::noteSplash(const vec3& lo, const vec3& hi) {
  splashLo_ = hlslpp::min(splashLo_, lo);
  splashHi_ = hlslpp::max(splashHi_, hi);
}

void HybridWater::updateMpmSurfaceProxy() {
  if (!mpm_ || mpm_->particleCount() == 0) {
    splashLo_ = vec3(1e30f);
    splashHi_ = vec3(-1e30f);
    return;
  }

  // Tighten absorbTime automatically when particle pool exceeds 75% capacity.
  const float fill = float(mpm_->particleCount()) / float(std::max(set_.mpmMaxParticles, 1u));
  const float absorbT = fill > 0.75f ? std::min(set_.absorbTime, 0.05f) : set_.absorbTime;

  if (swe_->isPlanet()) {
    // Radial planet mode: MPM shader absorbs calm particles resting on terrain SDF directly.
    mpm_->clearSurfaceMap(absorbT);
    return;
  }

  // Build a compact 2.5D surface proxy covering the active SWE domain (capped at 256x256
  // columns = 1 MiB) so MPM particles feel the 2.5D water surface & terrain floor.
  std::array<double, 2> loXZ{}, hiXZ{};
  if (!swe_->tileBounds(loXZ, hiXZ)) {
    mpm_->clearSurfaceMap(0.0f);
    return;
  }
  const double h = set_.spacing;
  i32 gx0 = i32(std::floor(loXZ[0] / h));
  i32 gz0 = i32(std::floor(loXZ[1] / h));
  i32 gx1 = i32(std::ceil(hiXZ[0] / h));
  i32 gz1 = i32(std::ceil(hiXZ[1] / h));
  constexpr i32 kWindow = 256;
  if (float(splashLo_.x) <= float(splashHi_.x)) {
    // Centre the window on the splash. Anchored at the flood's low corner, it
    // left any particle more than 256 columns from that corner with no water
    // surface to splash on or be absorbed into.
    const i32 wx0 = i32(std::floor(0.5 * double(splashLo_.x + splashHi_.x) / h)) - kWindow / 2;
    const i32 wz0 = i32(std::floor(0.5 * double(splashLo_.z + splashHi_.z) / h)) - kWindow / 2;
    gx0 = std::max(gx0, wx0);
    gz0 = std::max(gz0, wz0);
    gx1 = std::min(gx1, wx0 + kWindow);
    gz1 = std::min(gz1, wz0 + kWindow);
    if (gx1 <= gx0 || gz1 <= gz0) {
      // The splash is clear of the flood: particles settle on the terrain.
      mpm_->clearSurfaceMap(absorbT);
      return;
    }
  }
  const u32 nx = u32(std::clamp(gx1 - gx0, 1, kWindow));
  const u32 nz = u32(std::clamp(gz1 - gz0, 1, kWindow));

  // On the GPU the map is written from the resident tiles, so a splash
  // downloads nothing.
  if (gpuSwe_) {
    const VkBuffer target = mpm_->surfaceMapTarget(float(gx0) * float(h), float(gz0) * float(h), float(h), nx, nz, absorbT);
    if (gpuSwe_->fillSurfaceMap(*swe_, target, gx0, gz0, nx, nz)) return;
  }
  // Download, on this thread before the parallel sampling, only the wet tiles
  // under the window: buildDraw meshes the rest on the GPU.
  swe_->syncWetTilesInRect(double(gx0) * h, double(gz0) * h, double(gx0 + i32(nx)) * h, double(gz0 + i32(nz)) * h);
  std::vector<float> surf(size_t(nx) * size_t(nz) * 4, -1e9f);
  parallelFor(nz, [&](size_t iz) {
    for (u32 ix = 0; ix < nx; ++ix) {
      const double cx = (double(gx0 + i32(ix)) + 0.5) * h;
      const double cz = (double(gz0 + i32(iz)) + 0.5) * h;
      LayeredFlow::ColumnSample cols[LayeredFlow::kMaxLayers];
      const u32 n = swe_->sampleColumnFast(cx, cz, cols);
      if (!n) continue;
      // Pick the highest open-sky layer (or lowest open layer if all roofed).
      const LayeredFlow::ColumnSample* best = &cols[0];
      for (u32 k = 0; k < n; ++k) {
        if (!cols[k].roofed) best = &cols[k];
      }
      float* dst = &surf[(iz * nx + ix) * 4];
      dst[0] = best->floorY;
      dst[1] = std::min(best->floorY + best->depth, best->ceilY);
      dst[2] = best->vx;
      dst[3] = best->vz;
    }
  });

  mpm_->setSurfaceMap(float(gx0) * float(h), float(gz0) * float(h), float(h), nx, nz, surf.data(), absorbT);
}

void HybridWater::absorbMpmToSwe() {
  if (!mpm_) return;
  auto absorbed = mpm_->takeAbsorbed();
  for (const auto& ev : absorbed) {
    swe_->depositFromMpm3D(ev.pos, ev.vel, ev.waterQ);
  }
}

void HybridWater::advance(u32 ticks) {
  if (!ticks) return;
  const auto totalStart = std::chrono::steady_clock::now();
  float sweMsSum = 0.0f, mpmMsSum = 0.0f;
  u32 totalSubsteps = 0;

  for (u32 t = 0; t < ticks; ++t) {
    const auto tSwe0 = std::chrono::steady_clock::now();
    swe_->advance(1);
    emitDropsToMpm();
    sweMsSum += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tSwe0).count();
    totalSubsteps += swe_->stats().substeps;

    if (mpm_ && mpm_->particleCount() > 0) {
      const auto tMpm0 = std::chrono::steady_clock::now();
      updateMpmSurfaceProxy();
      mpm_->advance(1);
      absorbMpmToSwe();
      mpmMsSum += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tMpm0).count();
    }
  }

  const auto& ss = swe_->stats();
  stats_.sweTiles = ss.tiles;
  stats_.activeSweTiles = ss.activeTiles;
  stats_.sleepingSweTiles = ss.sleepingTiles;
  stats_.wetColumns = ss.wetColumns;
  stats_.mpmParticles = mpm_ ? mpm_->stats().activeParticles : 0;
  stats_.mpmBricks = mpm_ ? mpm_->stats().activeBricks : 0;
  stats_.substeps = totalSubsteps;
  stats_.maxSpeed = std::max(ss.maxSpeed, mpm_ ? double(mpm_->stats().maxSpeed) : 0.0);
  stats_.sweMs = sweMsSum / float(ticks);
  stats_.mpmMs = mpmMsSum / float(ticks);
  stats_.totalMs =
      std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - totalStart).count() / float(ticks);
  stats_.deviceBytes = (gpuSwe_ ? gpuSwe_->deviceBytes() : 0) + (mpm_ ? mpm_->deviceBytes() : 0);
}

u64 HybridWater::storedQuanta() const {
  return swe_->storedQuanta() + mpmStoredQuanta() + emitterPendingQ_;
}

VolumeSurface HybridWater::buildSurface() const {
  std::vector<SurfaceVertex> vertices;
  std::vector<u32> indices;
  buildSurfaceInto(vertices, indices);
  VolumeSurface out;
  out.positions.resize(vertices.size());
  out.normals.resize(vertices.size());
  for (size_t i = 0; i < vertices.size(); ++i) {
    const auto& v = vertices[i];
    out.positions[i] = vec3(v.position[0], v.position[1], v.position[2]);
    out.normals[i] = vec3(v.normal[0], v.normal[1], v.normal[2]);
  }
  out.indices = std::move(indices);
  return out;
}

void HybridWater::buildSurfaceInto(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices) const {
  vertices.clear();
  indices.clear();
  if (!hasAnyWater()) {
    meshCache_.clear();
    return;
  }
  constexpr float kVisDepth = 0.01f;

  // 1) Tier 2: Smooth 2.5D Multi-Layer heightfield quads + vertical DROP exit curtains.
  // Download ONLY awake wet tiles (never dry or sleeping tiles!), and cache each tile's mesh.
  if (swe_->hasAnyWater()) {
    swe_->syncWetTiles();
    std::vector<LayeredFlow::MeshTileView> tiles;
    swe_->forEachTile([&](u32, const LayeredFlow::MeshTileView& v) { tiles.push_back(v); }, false);

    const bool planet = swe_->isPlanet();
    const auto sampleSurf = [&](u32 tid, i32 lx, i32 lz, float refY, float fallback) -> float {
      if (lx < 0) {
        tid = tiles[tid].near[1];
        lx = LayeredFlow::kTileSide - 1;
      } else if (lx >= LayeredFlow::kTileSide) {
        tid = tiles[tid].near[0];
        lx = 0;
      }
      if (tid == LayeredFlow::kNone) return fallback;
      if (lz < 0) {
        tid = tiles[tid].near[3];
        lz = LayeredFlow::kTileSide - 1;
      } else if (lz >= LayeredFlow::kTileSide) {
        tid = tiles[tid].near[2];
        lz = 0;
      }
      if (tid == LayeredFlow::kNone) return fallback;
      const auto& v = tiles[tid];
      if (!v.hasWater && !v.hasBoundary) return fallback;
      const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
      const double area = double((*v.area)[c]);
      float best = fallback;
      float bestDist = 2.0f;
      for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
        const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
        if (!(L.flags & LayeredFlow::kLayerValid)) continue;
        const float d = float(double(L.waterQ) * kQuantum / area);
        if (d < kVisDepth) continue;
        const float s = std::min(L.floorY + d, L.ceilY);
        const float dist = std::abs(s - refY);
        if (dist < bestDist) {
          bestDist = dist;
          best = s;
        }
      }
      return best;
    };

    const auto isRockWall = [&](u32 tid, i32 lx, i32 lz, float refSurf) -> bool {
      if (lx < 0) {
        tid = tiles[tid].near[1];
        lx = LayeredFlow::kTileSide - 1;
      } else if (lx >= LayeredFlow::kTileSide) {
        tid = tiles[tid].near[0];
        lx = 0;
      }
      if (tid == LayeredFlow::kNone) return false;
      if (lz < 0) {
        tid = tiles[tid].near[3];
        lz = LayeredFlow::kTileSide - 1;
      } else if (lz >= LayeredFlow::kTileSide) {
        tid = tiles[tid].near[2];
        lz = 0;
      }
      if (tid == LayeredFlow::kNone) return false;
      const auto& v = tiles[tid];
      const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
      for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
        const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
        if (!(L.flags & LayeredFlow::kLayerValid)) continue;
        if (L.floorY < refSurf + 0.05f && L.ceilY > refSurf - 0.25f) return false;
      }
      return true;
    };

    if (meshCache_.size() < tiles.size()) meshCache_.resize(tiles.size());

    struct DirtyJob {
      u32 tid;
      CachedTileMesh* dst;
    };
    std::vector<DirtyJob> dirtyJobs;
    std::vector<const CachedTileMesh*> activeMeshes;
    activeMeshes.reserve(tiles.size());

    for (u32 tid = 0; tid < tiles.size(); ++tid) {
      const auto& v = tiles[tid];
      auto& cached = meshCache_[tid];
      if (!v.hasWater) {
        if (!cached.vertices.empty()) {
          cached.gen = 0;
          cached.vertices.clear();
          cached.indices.clear();
        }
        continue;
      }
      std::array<u64, 4> nGen{};
      for (u32 s = 0; s < 4; ++s)
        nGen[s] = v.near[s] != LayeredFlow::kNone ? tiles[v.near[s]].gen : 0u;

      if (cached.gen != v.gen || cached.nearGen != nGen) {
        cached.gen = v.gen;
        cached.nearGen = nGen;
        dirtyJobs.push_back({tid, &cached});
      }
      activeMeshes.push_back(&cached);
    }

    // Mesh all dirty wet tiles in parallel across CPU cores.
    parallelFor(dirtyJobs.size(), [&](size_t j) {
      const u32 tid = dirtyJobs[j].tid;
      auto& cached = *dirtyJobs[j].dst;
      const auto& v = tiles[tid];
      cached.vertices.clear();
      cached.indices.clear();

      // Quads share their corner vertices: a wet column used to get 4 of its
      // own, so a flood carried 4x the vertices through meshing, the copy and
      // the upload. Each of the 17x17 corners keeps a short chain, one vertex
      // per water sheet through it (layered columns stack several), matched
      // by height to the millimetre. Corners pushed into a rock wall, and drop
      // curtains, keep vertices of their own: their positions are not the
      // corner's. Normals are summed and normalised once the tile is done, so
      // shared corners shade smoothly.
      constexpr u32 kNoVertex = ~u32(0);
      constexpr u32 kCorners = 17 * 17;
      std::array<u32, kCorners> chainHead;
      chainHead.fill(kNoVertex);
      std::vector<u32> chainNext;
      std::vector<i32> heightKey;
      std::vector<vec3> normalSum;
      const auto newVertex = [&](const vec3& p, const vec3& n) -> u32 {
        const u32 id = u32(cached.vertices.size());
        cached.vertices.push_back(SurfaceVertex{{float(p.x), float(p.y), float(p.z)}, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f}});
        normalSum.push_back(n);
        chainNext.push_back(kNoVertex);
        heightKey.push_back(0);
        return id;
      };
      const auto cornerVertex = [&](u32 corner, float y, const vec3& p, const vec3& n) -> u32 {
        const i32 key = i32(std::lround(double(y) * 1024.0));
        for (u32 id = chainHead[corner]; id != kNoVertex; id = chainNext[id]) {
          if (heightKey[id] == key) {
            normalSum[id] += n;
            return id;
          }
        }
        const u32 id = newVertex(p, n);
        heightKey[id] = key;
        chainNext[id] = chainHead[corner];
        chainHead[corner] = id;
        return id;
      };

      const float h = float(v.spacing);
      const float ox = float(v.tx * LayeredFlow::kTileSide) * h;
      const float oz = float(v.tz * LayeredFlow::kTileSide) * h;

      // Precompute 17x17 corner rays once per tile on planets (4x fewer cube projections).
      std::array<vec3, 17 * 17> cornerDatum{}, cornerUp{};
      if (planet) {
        for (i32 cz = 0; cz <= LayeredFlow::kTileSide; ++cz)
          for (i32 cx = 0; cx <= LayeredFlow::kTileSide; ++cx)
            swe_->columnRay(v.key, double(cx), double(cz), cornerDatum[cz * 17 + cx], cornerUp[cz * 17 + cx]);
      }

      for (i32 lz = 0; lz < LayeredFlow::kTileSide; ++lz) {
        for (i32 lx = 0; lx < LayeredFlow::kTileSide; ++lx) {
          const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
          const double area = double((*v.area)[c]);
          for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
            const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
            if (!(L.flags & LayeredFlow::kLayerValid) || (L.flags & LayeredFlow::kLayerBoundary)) continue;
            const float d = float(double(L.waterQ) * kQuantum / area);
            if (d < kVisDepth) continue;
            const float surf = std::min(L.floorY + d, L.ceilY);
            // Skip completely roofed full interior cells (water touches solid ceiling).
            if ((L.flags & LayeredFlow::kLayerRoofed) && surf >= L.ceilY - 0.02f) continue;

            const float hC = surf;
            const float hXm = sampleSurf(tid, lx - 1, lz, hC, hC);
            const float hXp = sampleSurf(tid, lx + 1, lz, hC, hC);
            const float hZm = sampleSurf(tid, lx, lz - 1, hC, hC);
            const float hZp = sampleSurf(tid, lx, lz + 1, hC, hC);

            const float y00 = 0.25f * (hC + hXm + hZm + sampleSurf(tid, lx - 1, lz - 1, hC, hC));
            const float y10 = 0.25f * (hC + hXp + hZm + sampleSurf(tid, lx + 1, lz - 1, hC, hC));
            const float y01 = 0.25f * (hC + hXm + hZp + sampleSurf(tid, lx - 1, lz + 1, hC, hC));
            const float y11 = 0.25f * (hC + hXp + hZp + sampleSurf(tid, lx + 1, lz + 1, hC, hC));

            // Extrapolate water quad slightly (0.35 cells) into adjacent solid rock walls
            // so the terrain depth buffer clips crisp, gap-free shorelines.
            const float padXm = isRockWall(tid, lx - 1, lz, hC) ? 0.35f : 0.0f;
            const float padXp = isRockWall(tid, lx + 1, lz, hC) ? 0.35f : 0.0f;
            const float padZm = isRockWall(tid, lx, lz - 1, hC) ? 0.35f : 0.0f;
            const float padZp = isRockWall(tid, lx, lz + 1, hC) ? 0.35f : 0.0f;

            vec3 p00, p10, p11, p01, n;
            bool ccw = false;
            if (!planet) {
              const float x0 = ox + (float(lx) - padXm) * h, x1 = ox + (float(lx + 1) + padXp) * h;
              const float z0 = oz + (float(lz) - padZm) * h, z1 = oz + (float(lz + 1) + padZp) * h;
              p00 = vec3(x0, y00, z0);
              p10 = vec3(x1, y10, z0);
              p11 = vec3(x1, y11, z1);
              p01 = vec3(x0, y01, z1);
              n = hlslpp::normalize(vec3((hXm - hXp) / (2.0f * h), 1.0f, (hZm - hZp) / (2.0f * h)));
              ccw = false; // flat (0,3,2),(0,2,1) has +Y normal
            } else {
              if (padXm == 0.0f && padXp == 0.0f && padZm == 0.0f && padZp == 0.0f) {
                const u32 i00 = u32(lz * 17 + lx);
                const u32 i10 = u32(lz * 17 + lx + 1);
                const u32 i11 = u32((lz + 1) * 17 + lx + 1);
                const u32 i01 = u32((lz + 1) * 17 + lx);
                p00 = cornerDatum[i00] + cornerUp[i00] * y00;
                p10 = cornerDatum[i10] + cornerUp[i10] * y10;
                p11 = cornerDatum[i11] + cornerUp[i11] * y11;
                p01 = cornerDatum[i01] + cornerUp[i01] * y01;
              } else {
                const double ux0 = double(lx) - double(padXm), ux1 = double(lx + 1) + double(padXp);
                const double uz0 = double(lz) - double(padZm), uz1 = double(lz + 1) + double(padZp);
                p00 = swe_->worldPos(v.key, ux0, uz0, double(y00));
                p10 = swe_->worldPos(v.key, ux1, uz0, double(y10));
                p11 = swe_->worldPos(v.key, ux1, uz1, double(y11));
                p01 = swe_->worldPos(v.key, ux0, uz1, double(y01));
              }
              const vec3& upDir = cornerUp[lz * 17 + lx];
              vec3 gN = hlslpp::cross(p10 - p00, p01 - p00);
              const float gDot = float(hlslpp::dot(gN, upDir));
              ccw = gDot >= 0.0f;
              if (!ccw) gN = -gN;
              const float gLen = float(hlslpp::length(gN));
              n = gLen > 1e-6f ? gN / gLen : upDir;
            }

            const u32 c00 = u32(lz * 17 + lx), c10 = u32(lz * 17 + lx + 1);
            const u32 c11 = u32((lz + 1) * 17 + lx + 1), c01 = u32((lz + 1) * 17 + lx);
            const u32 v00 = (padXm > 0.0f || padZm > 0.0f) ? newVertex(p00, n) : cornerVertex(c00, y00, p00, n);
            const u32 v10 = (padXp > 0.0f || padZm > 0.0f) ? newVertex(p10, n) : cornerVertex(c10, y10, p10, n);
            const u32 v11 = (padXp > 0.0f || padZp > 0.0f) ? newVertex(p11, n) : cornerVertex(c11, y11, p11, n);
            const u32 v01 = (padXm > 0.0f || padZp > 0.0f) ? newVertex(p01, n) : cornerVertex(c01, y01, p01, n);
            if (ccw) {
              cached.indices.insert(cached.indices.end(), {v00, v10, v11, v00, v11, v01});
            } else {
              cached.indices.insert(cached.indices.end(), {v00, v01, v11, v00, v11, v10});
            }
          }

          // Emit vertical exit-curtain quads at active DROP portals (e.g. wall tunnel mouth).
          for (u32 axis = 0; axis < 2; ++axis) {
            const auto* ps = &(*v.portals)[(axis * LayeredFlow::kTileCols + c) * LayeredFlow::kMaxPortals];
            for (u32 p = 0; p < LayeredFlow::kMaxPortals; ++p) {
              const auto& P = ps[p];
              if (!(P.flags & LayeredFlow::kPortalValid) || std::abs(P.fluxQ) < 1e-3f) continue;
              const bool dropB = (P.flags & LayeredFlow::kPortalDropB) != 0 && P.fluxQ > 0.0f;
              const bool dropA = (P.flags & LayeredFlow::kPortalDropA) != 0 && P.fluxQ < 0.0f;
              if (!dropA && !dropB) continue;
              const float y0 = P.sillY;
              const float y1 = std::min(P.lintelY, y0 + std::min(P.lintelY - P.sillY, 2.0f));
              if (y1 <= y0 + 0.05f) continue;

              vec3 q0, q1, q2, q3;
              if (axis == 0) {
                q0 = swe_->worldPos(v.key, double(lx + 1), double(lz), double(y0));
                q1 = swe_->worldPos(v.key, double(lx + 1), double(lz + 1), double(y0));
                q2 = swe_->worldPos(v.key, double(lx + 1), double(lz + 1), double(y1));
                q3 = swe_->worldPos(v.key, double(lx + 1), double(lz), double(y1));
              } else {
                q0 = swe_->worldPos(v.key, double(lx), double(lz + 1), double(y0));
                q1 = swe_->worldPos(v.key, double(lx + 1), double(lz + 1), double(y0));
                q2 = swe_->worldPos(v.key, double(lx + 1), double(lz + 1), double(y1));
                q3 = swe_->worldPos(v.key, double(lx), double(lz + 1), double(y1));
              }
              vec3 n = hlslpp::cross(q1 - q0, q2 - q0);
              const float nLen = float(hlslpp::length(n));
              n = nLen > 1e-6f ? n / nLen : vec3(0.0f, 1.0f, 0.0f);
              if (dropA) n = -n;
              const u32 a = newVertex(q0, n), b = newVertex(q1, n), c = newVertex(q2, n), d = newVertex(q3, n);
              cached.indices.insert(cached.indices.end(), {a, b, c, a, c, d});
            }
          }
        }
      }
      for (size_t i = 0; i < cached.vertices.size(); ++i) {
        const vec3 ns = normalSum[i];
        const float len = float(hlslpp::length(ns));
        const vec3 nn = len > 1e-6f ? ns / len : vec3(0.0f, 1.0f, 0.0f);
        cached.vertices[i].normal[0] = float(nn.x);
        cached.vertices[i].normal[1] = float(nn.y);
        cached.vertices[i].normal[2] = float(nn.z);
      }
    });

    // Prefix-sum merge all active tile meshes in parallel (zero reallocations).
    std::vector<size_t> vOff(activeMeshes.size() + 1, 0), iOff(activeMeshes.size() + 1, 0);
    for (size_t i = 0; i < activeMeshes.size(); ++i) {
      vOff[i + 1] = vOff[i] + activeMeshes[i]->vertices.size();
      iOff[i + 1] = iOff[i] + activeMeshes[i]->indices.size();
    }
    vertices.resize(vOff.back());
    indices.resize(iOff.back());
    parallelFor(activeMeshes.size(), [&](size_t i) {
      const auto& cm = *activeMeshes[i];
      if (cm.vertices.empty()) return;
      const size_t vb = vOff[i];
      const size_t ib = iOff[i];
      std::copy(cm.vertices.begin(), cm.vertices.end(), vertices.begin() + vb);
      const u32 base = u32(vb);
      for (size_t k = 0; k < cm.indices.size(); ++k) indices[ib + k] = base + cm.indices[k];
    });
  }

  appendMpmSurface(vertices, indices);
}

void HybridWater::appendMpmSurface(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices) const {
  // 2) Tier 3: Surface Nets on active MLS-MPM bricks' quadratic B-spline nodal mass field!
  // Uses a dense 9^3 padded mass array and dense 8^3 per-brick vertex index array so
  // brick lookup happens once per brick (~15 lookups) instead of per-cell (~4M lookups).
  if (mpm_ && mpm_->particleCount() > 0) {
    const auto bricks = mpm_->downloadGridMass();
    if (!bricks.empty()) {
      const float dx = set_.mpmDx;
      const vec3 org = mpm_->settings().gridOrigin;
      const float iso = 0.25f * dx * dx * dx;
      const u32 nb = u32(bricks.size());

      HashMap<u64, u32> bMap;
      bMap.reserve(nb * 2);
      for (u32 i = 0; i < nb; ++i)
        bMap.emplace(packBrick3(bricks[i].coord[0], bricks[i].coord[1], bricks[i].coord[2]), i);

      auto findBrickIdx = [&](i32 bx, i32 by, i32 bz) -> u32 {
        const auto it = bMap.find(packBrick3(bx, by, bz));
        return it == bMap.end() ? ~u32(0) : it->second;
      };

      struct BrickVerts {
        std::vector<vec3> pos;
        std::vector<vec3> norm;
        std::array<u32, 512> localId;
        std::array<float, 9 * 9 * 9> padded;
      };
      std::vector<BrickVerts> bv(nb);

      // Parallel per-brick dual vertex extraction using dense 9^3 padded mass arrays.
      parallelFor(nb, [&](size_t bi) {
        const auto& br = bricks[bi];
        auto& dst = bv[bi];
        dst.localId.fill(~u32(0));
        dst.padded.fill(0.0f);

        // Fetch the 8 bricks covering [0..8]^3 (self + 7 +X/+Y/+Z neighbors) once!
        u32 posNb[8];
        for (u32 k = 0; k < 8; ++k) {
          posNb[k] = (k == 0) ? u32(bi)
                              : findBrickIdx(br.coord[0] + i32(k & 1), br.coord[1] + i32((k >> 1) & 1),
                                             br.coord[2] + i32((k >> 2) & 1));
        }
        for (i32 lz = 0; lz < 9; ++lz) {
          const u32 oz = lz == 8 ? 4u : 0u;
          const u32 sz = u32(lz & 7);
          for (i32 ly = 0; ly < 9; ++ly) {
            const u32 oy = ly == 8 ? 2u : 0u;
            const u32 sy = u32(ly & 7);
            for (i32 lx = 0; lx < 9; ++lx) {
              const u32 nbIdx = posNb[oz | oy | (lx == 8 ? 1u : 0u)];
              if (nbIdx != ~u32(0))
                dst.padded[(lz * 9 + ly) * 9 + lx] = bricks[nbIdx].mass[(sz * 8 + sy) * 8 + u32(lx & 7)];
            }
          }
        }

        const i32 bx0 = br.coord[0] * 8, by0 = br.coord[1] * 8, bz0 = br.coord[2] * 8;
        constexpr u8 edges[12][2] = {
            {0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
            {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
        };
        for (i32 lz = 0; lz < 8; ++lz)
          for (i32 ly = 0; ly < 8; ++ly)
            for (i32 lx = 0; lx < 8; ++lx) {
              const u32 pBase = u32((lz * 9 + ly) * 9 + lx);
              float v[8] = {
                  dst.padded[pBase + 0],          dst.padded[pBase + 1],
                  dst.padded[pBase + 9],          dst.padded[pBase + 10],
                  dst.padded[pBase + 81],         dst.padded[pBase + 82],
                  dst.padded[pBase + 90],         dst.padded[pBase + 91],
              };
              u32 mask = 0;
              for (u32 k = 0; k < 8; ++k)
                if (v[k] >= iso) mask |= 1u << k;
              if (mask == 0 || mask == 255) continue;

              vec3 sum(0.0f);
              u32 count = 0;
              for (const auto& e : edges) {
                const bool s0 = v[e[0]] >= iso, s1 = v[e[1]] >= iso;
                if (s0 == s1) continue;
                const float t = (iso - v[e[0]]) / (v[e[1]] - v[e[0]]);
                const vec3 p0(float(e[0] & 1), float((e[0] >> 1) & 1), float((e[0] >> 2) & 1));
                const vec3 p1(float(e[1] & 1), float((e[1] >> 1) & 1), float((e[1] >> 2) & 1));
                sum += p0 + (p1 - p0) * std::clamp(t, 0.0f, 1.0f);
                ++count;
              }
              const vec3 pos = org + (vec3(float(bx0 + lx), float(by0 + ly), float(bz0 + lz)) +
                                      sum / float(std::max(count, 1u))) *
                                         dx;
              vec3 n((v[0] + v[2] + v[4] + v[6]) - (v[1] + v[3] + v[5] + v[7]),
                     (v[0] + v[1] + v[4] + v[5]) - (v[2] + v[3] + v[6] + v[7]),
                     (v[0] + v[1] + v[2] + v[3]) - (v[4] + v[5] + v[6] + v[7]));
              const float nlen = float(hlslpp::length(n));
              n = nlen > 1e-6f ? n / nlen : vec3(0.0f, 1.0f, 0.0f);

              dst.localId[(lz * 8 + ly) * 8 + lx] = u32(dst.pos.size());
              dst.pos.push_back(pos);
              dst.norm.push_back(n);
            }
      });

      // Prefix-sum global vertex offsets and append vertices once.
      const u32 mpmVertBase = u32(vertices.size());
      std::vector<u32> vBase(nb + 1, mpmVertBase);
      for (u32 bi = 0; bi < nb; ++bi) vBase[bi + 1] = vBase[bi] + u32(bv[bi].pos.size());
      vertices.resize(vBase.back());
      parallelFor(nb, [&](size_t bi) {
        const auto& src = bv[bi];
        for (size_t k = 0; k < src.pos.size(); ++k) {
          const vec3& p = src.pos[k];
          const vec3& n = src.norm[k];
          vertices[vBase[bi] + k] =
              SurfaceVertex{{float(p.x), float(p.y), float(p.z)}, {float(n.x), float(n.y), float(n.z)}, {0.0f, 0.0f}};
        }
      });

      // Emit quads in parallel per brick using dense -X/-Y/-Z neighbor brick pointers.
      std::vector<std::vector<u32>> brickIdx(nb);
      parallelFor(nb, [&](size_t bi) {
        if (bv[bi].pos.empty()) return;
        const auto& br = bricks[bi];
        const auto& pad = bv[bi].padded;
        u32 negNb[8];
        for (u32 k = 0; k < 8; ++k) {
          negNb[k] = (k == 0) ? u32(bi)
                              : findBrickIdx(br.coord[0] - i32(k & 1), br.coord[1] - i32((k >> 1) & 1),
                                             br.coord[2] - i32((k >> 2) & 1));
        }
        auto getVert = [&](i32 lx, i32 ly, i32 lz) -> u32 {
          const u32 k = (lx < 0 ? 1u : 0u) | (ly < 0 ? 2u : 0u) | (lz < 0 ? 4u : 0u);
          const u32 nbIdx = negNb[k];
          if (nbIdx == ~u32(0)) return ~u32(0);
          const u32 lid = bv[nbIdx].localId[((lz & 7) * 8 + (ly & 7)) * 8 + (lx & 7)];
          return lid == ~u32(0) ? ~u32(0) : (vBase[nbIdx] + lid);
        };
        auto& idxOut = brickIdx[bi];
        auto emitQuad = [&](u32 a, u32 b, u32 c, u32 d, bool flip) {
          if (flip) idxOut.insert(idxOut.end(), {a, c, b, a, d, c});
          else idxOut.insert(idxOut.end(), {a, b, c, a, c, d});
        };

        for (i32 lz = 0; lz < 8; ++lz)
          for (i32 ly = 0; ly < 8; ++ly)
            for (i32 lx = 0; lx < 8; ++lx) {
              const u32 lid = bv[bi].localId[(lz * 8 + ly) * 8 + lx];
              if (lid == ~u32(0)) continue;
              const u32 v0 = vBase[bi] + lid;
              const u32 pBase = u32((lz * 9 + ly) * 9 + lx);
              const bool in0 = pad[pBase] >= iso;

              if (in0 != (pad[pBase + 1] >= iso)) {
                const u32 v1 = getVert(lx, ly - 1, lz), v2 = getVert(lx, ly - 1, lz - 1), v3 = getVert(lx, ly, lz - 1);
                if (v1 != ~u32(0) && v2 != ~u32(0) && v3 != ~u32(0)) emitQuad(v0, v1, v2, v3, !in0);
              }
              if (in0 != (pad[pBase + 9] >= iso)) {
                const u32 v1 = getVert(lx, ly, lz - 1), v2 = getVert(lx - 1, ly, lz - 1), v3 = getVert(lx - 1, ly, lz);
                if (v1 != ~u32(0) && v2 != ~u32(0) && v3 != ~u32(0)) emitQuad(v0, v1, v2, v3, !in0);
              }
              if (in0 != (pad[pBase + 81] >= iso)) {
                const u32 v1 = getVert(lx - 1, ly, lz), v2 = getVert(lx - 1, ly - 1, lz), v3 = getVert(lx, ly - 1, lz);
                if (v1 != ~u32(0) && v2 != ~u32(0) && v3 != ~u32(0)) emitQuad(v0, v1, v2, v3, !in0);
              }
            }
      });

      size_t totalNew = 0;
      for (const auto& v : brickIdx) totalNew += v.size();
      indices.reserve(indices.size() + totalNew);
      for (const auto& v : brickIdx) indices.insert(indices.end(), v.begin(), v.end());
    }
  }
}

std::unique_ptr<GpuFloodDraw> HybridWater::buildDraw(const vec3& focus, u32 graphicsFamily, u32 gridLimit) const {
  if (!gpuSwe_ || !swe_->hasAnyWater()) return {};
  const VolumeGrid layout = gridLayout(focus, gridLimit);
  if (!layout.width) return {};
  // The splash surface is meshed on the device too, from the bricks the
  // last advance left there: nothing is downloaded either way.
  GpuLayeredFlow::DrawRecorder splash;
  if (mpm_ && mpm_->hasSurfaceBricks()) {
    splash = [this](VkCommandBuffer cmd, VkBuffer draw, VkDeviceSize bytes, u32 vertexBudget, u32 indexBudget,
                    u32 indexWord) { mpm_->recordSurface(cmd, draw, bytes, vertexBudget, indexBudget, indexWord); };
  }
  return gpuSwe_->draw(*swe_, layout, splash, graphicsFamily, focus, set_.meshLodNear);
}

VolumeGrid HybridWater::gridLayout(const vec3& focus, u32 limit) const {
  // The grid is how the renderer tints what lies behind the water (its
  // floodPath): water outside it draws clear. A 256-cell box of columns
  // covered only 256 m around the eye, and centred a tall box on the eye's
  // height, so a wide flood, or one seen from high up, turned transparent
  // with distance. Coarser cells cover the whole flood instead, up to eight
  // columns a cell; only past that is the box cropped around the eye.
  VolumeGrid g;
  if (!swe_->hasAnyWater()) return g;
  const auto boxes = swe_->cachedWetBoxes();
  if (boxes.empty()) return g;
  double loX = 1e30, loZ = 1e30, hiX = -1e30, hiZ = -1e30;
  for (const auto& b : boxes) {
    loX = std::min(loX, double(b[0]));
    loZ = std::min(loZ, double(b[2]));
    hiX = std::max(hiX, double(b[3]));
    hiZ = std::max(hiZ, double(b[5]));
  }
  if (!(hiX > loX && hiZ > loZ)) return g;

  // `limit` cubed cells at most, as before, but floods are wide and thin:
  // a horizontal axis may run to 4 * limit cells, and the texture's sides
  // stay within 16384 texels.
  double loYAll = 1e30, hiYAll = -1e30;
  for (const auto& b : boxes) {
    loYAll = std::min(loYAll, double(b[1]));
    hiYAll = std::max(hiYAll, double(b[4]));
  }
  const u64 cellBudget = u64(limit) * limit * limit;
  const u32 axisLimit = 4 * limit;
  const auto fits = [&](double cell) {
    const u64 cx = u64(std::ceil((hiX - loX) / cell)) + 1, cz = u64(std::ceil((hiZ - loZ) / cell)) + 1;
    const u64 cy = std::min<u64>(u64(std::ceil((hiYAll - loYAll) / cell)) + 1, limit);
    const u64 tiles = u64(std::ceil(std::sqrt(double(cz))));
    return cx <= axisLimit && cz <= axisLimit && cx * cy * cz <= cellBudget && tiles * ((cx + 3) / 4) <= 16384 &&
           ((cz + tiles - 1) / tiles) * cy <= 16384;
  };
  double h = set_.spacing;
  while (!fits(h) && h < 8.0 * set_.spacing) h *= 2.0;

  const auto clampAxis = [&](double lo, double hi, double centre, u32 cap) -> std::pair<i64, u32> {
    i64 c0 = i64(std::floor(lo / h));
    const i64 c1 = i64(std::ceil(hi / h));
    u32 n = u32(std::max<i64>(1, c1 - c0));
    if (n > cap) {
      c0 = i64(std::floor(centre / h)) - i64(cap / 2);
      n = cap;
    }
    return {c0, n};
  };
  auto [ox, nx] = clampAxis(loX, hiX, double(focus.x), axisLimit);
  auto [oz, nz] = clampAxis(loZ, hiZ, double(focus.z), axisLimit);

  // Vertically, only the water under that footprint counts. If it is still
  // taller than the box, centre on the water nearest the eye.
  const double fx0 = double(ox) * h, fx1 = double(ox + i64(nx)) * h;
  const double fz0 = double(oz) * h, fz1 = double(oz + i64(nz)) * h;
  double loY = 1e30, hiY = -1e30, nearY = 0.0, nearD = 1e300;
  for (const auto& b : boxes) {
    if (double(b[3]) <= fx0 || double(b[0]) >= fx1 || double(b[5]) <= fz0 || double(b[2]) >= fz1) continue;
    loY = std::min(loY, double(b[1]));
    hiY = std::max(hiY, double(b[4]));
    const double cx = 0.5 * double(b[0] + b[3]) - double(focus.x), cz = 0.5 * double(b[2] + b[5]) - double(focus.z);
    const double d2 = cx * cx + cz * cz;
    if (d2 < nearD) {
      nearD = d2;
      nearY = 0.5 * double(b[1] + b[4]);
    }
  }
  if (!(hiY > loY)) return g;
  auto [oy, ny] = clampAxis(loY, hiY, nearY, limit);
  // A cropped footprint can still be too many cells for a tall box.
  while (u64(nx) * ny * nz > cellBudget && ny > 1) ny = std::max<u32>(1, ny / 2), oy = i64(std::floor(nearY / h)) - i64(ny / 2);
  nx = (nx + 3u) & ~3u; // 4 cells per RGBA8 texel along x

  g.origin = {ox, oy, oz};
  g.cells = {nx, ny, nz};
  g.cell = h;
  g.tiles = std::max(1u, u32(std::ceil(std::sqrt(double(nz)))));
  const u32 rows = (nz + g.tiles - 1u) / g.tiles;
  g.width = g.tiles * (nx >> 2);
  g.height = rows * ny;
  return g;
}

VolumeGrid HybridWater::buildGrid(const vec3& focus, u32 limit) const {
  VolumeGrid g = gridLayout(focus, limit);
  if (!g.width) return g;
  g.rgba.assign(size_t(g.width) * size_t(g.height) * 4, 0u);
  const double h = g.cell > 0.0 ? g.cell : set_.spacing;
  const i64 ox = g.origin[0], oy = g.origin[1], oz = g.origin[2];
  const u32 nx = g.cells[0], ny = g.cells[1], nz = g.cells[2];
  const u32 tileW = nx >> 2;
  swe_->syncWetTiles();
  if (!swe_->isPlanet()) {
    parallelFor(nz, [&](size_t z) {
      for (u32 x = 0; x < nx; ++x) {
        const double cx = (double(ox + i64(x)) + 0.5) * h;
        const double cz = (double(oz + i64(z)) + 0.5) * h;
        LayeredFlow::ColumnSample cols[LayeredFlow::kMaxLayers];
        const u32 n = swe_->sampleColumnFast(cx, cz, cols);
        if (!n) continue;
        for (u32 k = 0; k < n; ++k) {
          if (cols[k].depth <= 0.005f) continue;
          const float bot = cols[k].floorY;
          const float top = std::min(bot + cols[k].depth, cols[k].ceilY);
          const i64 y0 = std::max<i64>(0, i64(std::floor(double(bot) / h)) - oy);
          const i64 y1 = std::min<i64>(i64(ny) - 1, i64(std::floor(double(top) / h)) - oy);
          for (i64 y = y0; y <= y1; ++y) {
            const float cellBot = float(double(oy + y) * h);
            const float cellTop = cellBot + float(h);
            const float frac = std::clamp((std::min(top, cellTop) - std::max(bot, cellBot)) / float(h), 0.0f, 1.0f);
            const u8 val = u8(std::lround(frac * 255.0f));
            const size_t tx = (z % g.tiles) * tileW + (x >> 2);
            const size_t ty = (z / g.tiles) * ny + size_t(y);
            u8& dst = g.rgba[(ty * g.width + tx) * 4 + (x & 3)];
            dst = std::max(dst, val);
          }
        }
      }
    });
  } else {
    // Planet mode: cull wet tiles outside the camera-centered optical grid box and
    // stamp radial water spans in parallel across CPU cores.
    const double gLoX = double(ox) * h, gHiX = double(ox + i64(nx)) * h;
    const double gLoY = double(oy) * h, gHiY = double(oy + i64(ny)) * h;
    const double gLoZ = double(oz) * h, gHiZ = double(oz + i64(nz)) * h;

    std::vector<LayeredFlow::MeshTileView> visTiles;
    swe_->forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
      if (!v.hasWater) return;
      const double midElev = 0.5 * (double(v.minFloorY) + double(v.maxCeilY));
      const vec3 cPos = swe_->worldPos(v.key, 8.0, 8.0, midElev);
      const double halfH = 0.5 * std::max(double(v.maxCeilY) - double(v.minFloorY), 0.0);
      const double rad = double(LayeredFlow::kTileSide) * v.spacing + halfH + 32.0;
      if (double(cPos.x) + rad < gLoX || double(cPos.x) - rad > gHiX ||
          double(cPos.y) + rad < gLoY || double(cPos.y) - rad > gHiY ||
          double(cPos.z) + rad < gLoZ || double(cPos.z) - rad > gHiZ)
        return;
      visTiles.push_back(v);
    }, false);

    parallelFor(visTiles.size(), [&](size_t ti) {
      const auto& v = visTiles[ti];
      const double step = 0.5 * h;
      for (i32 lz = 0; lz < LayeredFlow::kTileSide; ++lz) {
        for (i32 lx = 0; lx < LayeredFlow::kTileSide; ++lx) {
          const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
          const double area = double((*v.area)[c]);
          bool colHasWater = false;
          for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
            const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
            if ((L.flags & LayeredFlow::kLayerValid) && !(L.flags & LayeredFlow::kLayerBoundary) && L.waterQ > 0) {
              colHasWater = true;
              break;
            }
          }
          if (!colHasWater) continue;
          vec3 datumPos, upDir;
          swe_->columnRay(v.key, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
          for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
            const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
            if (!(L.flags & LayeredFlow::kLayerValid) || (L.flags & LayeredFlow::kLayerBoundary) || L.waterQ == 0)
              continue;
            const double depth = double(L.waterQ) * kQuantum / area;
            if (depth <= 0.005) continue;
            const double bot = double(L.floorY);
            const double top = std::min(bot + depth, double(L.ceilY));
            const u32 steps = std::max(1u, u32(std::ceil((top - bot) / step)));
            const double ds = (top - bot) / double(steps);
            const u8 val = u8(std::clamp(std::lround(std::min(1.0, depth / h) * 255.0), 1l, 255l));
            for (u32 s = 0; s <= steps; ++s) {
              const double elev = bot + ds * double(s);
              const vec3 p = datumPos + upDir * float(elev);
              const i64 ix = i64(std::floor(double(p.x) / h)) - ox;
              const i64 iy = i64(std::floor(double(p.y) / h)) - oy;
              const i64 iz = i64(std::floor(double(p.z) / h)) - oz;
              if (ix < 0 || ix >= i64(nx) || iy < 0 || iy >= i64(ny) || iz < 0 || iz >= i64(nz)) continue;
              const size_t tx = (size_t(iz) % g.tiles) * tileW + (size_t(ix) >> 2);
              const size_t ty = (size_t(iz) / g.tiles) * ny + size_t(iy);
              u8& dst = g.rgba[(ty * g.width + tx) * 4 + (size_t(ix) & 3)];
              u8 cur = __atomic_load_n(&dst, __ATOMIC_RELAXED);
              while (cur < val && !__atomic_compare_exchange_n(&dst, &cur, val, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
            }
          }
        }
      }
    });
  }
  return g;
}

std::vector<std::array<float, 6>> HybridWater::wetBoxes() const {
  // Uses cached tile bounds directly: zero GPU downloads!
  return swe_->cachedWetBoxes();
}

void HybridWater::capture(WaterPages& archive) const {
  const auto snap = swe_->exportSnapshot();

  page::Writer w;
  w.put(u32(1)); // hybrid v2 checkpoint format version
  w.put(snap.spacing);
  w.put(u8(snap.planet ? 1 : 0));
  w.put(snap.planetRadius);
  w.put(snap.planetFaceTiles);
  w.put(snap.addedQ);
  w.put(snap.pendingQ);
  w.put(snap.droppedQ);
  w.put(snap.exchangedQ);
  w.put(mpmAddedQ_);
  w.put(emitterPendingQ_);

  w.put(u32(snap.exchangeQ.size()));
  for (const auto& [cell, q] : snap.exchangeQ) {
    w.put(cell);
    w.put(q);
  }
  w.put(u32(emitters_.size()));
  for (const auto& [portalId, em] : emitters_) {
    w.put(portalId);
    w.put(float(em.posSum.x));
    w.put(float(em.posSum.y));
    w.put(float(em.posSum.z));
    w.put(float(em.velSum.x));
    w.put(float(em.velSum.y));
    w.put(float(em.velSum.z));
    w.put(em.waterQ);
  }
  std::vector<GpuMpmSplash::Particle> parts;
  if (mpm_ && mpm_->particleCount() > 0) parts = mpm_->downloadParticles();
  w.put(u32(parts.size()));
  for (const auto& p : parts) {
    w.put(float(p.pos.x));
    w.put(float(p.pos.y));
    w.put(float(p.pos.z));
    w.put(p.J);
    w.put(float(p.vel.x));
    w.put(float(p.vel.y));
    w.put(float(p.vel.z));
    w.put(p.submergeAge);
    w.put(p.waterQ);
    w.put(p.flags);
  }
  w.put(u32(snap.tiles.size()));
  archive.add(WaterPages::kHybridMeta, {0, 0, 0}, w);

  for (const auto& ts : snap.tiles) {
    page::Writer tw;
    tw.put(ts.key.face);
    tw.put(ts.key.tx);
    tw.put(ts.key.tz);
    tw.put(ts.key.level);
    tw.put(u32(ts.water.size()));
    for (const auto& [c, k, wq] : ts.water) {
      tw.put(c);
      tw.put(k);
      tw.put(wq);
    }
    tw.put(u32(ts.fluxes.size()));
    for (const auto& [ax, c, p, fl] : ts.fluxes) {
      tw.put(ax);
      tw.put(c);
      tw.put(p);
      tw.put(fl);
    }
    archive.add(WaterPages::kHybridTile, {ts.key.face | (i32(ts.key.level) << 8), ts.key.tx, ts.key.tz}, tw);
  }
}

void HybridWater::restore(const WaterPages& archive) {
  const WaterPages::Page* header = nullptr;
  for (const auto& p : archive.pages)
    if (p.kind == WaterPages::kHybridMeta) {
      header = &p;
      break;
    }
  if (!header) throw std::runtime_error("HybridWater::restore: missing hybrid metadata page");

  const auto hBytes = header->decode();
  page::Reader r{hBytes.data(), hBytes.data() + hBytes.size()};
  const u32 version = r.get<u32>();
  if (version != 1u) throw std::runtime_error("HybridWater::restore: unsupported version");

  LayeredFlow::Snapshot snap;
  snap.spacing = r.get<double>();
  snap.planet = r.get<u8>() != 0;
  snap.planetRadius = r.get<double>();
  snap.planetFaceTiles = r.get<u32>();
  snap.addedQ = r.get<u64>();
  snap.pendingQ = r.get<u64>();
  snap.droppedQ = r.get<u64>();
  snap.exchangedQ = r.get<i64>();
  mpmAddedQ_ = r.get<u64>();
  emitterPendingQ_ = r.get<u64>();

  const u32 exCount = r.get<u32>();
  snap.exchangeQ.reserve(exCount);
  for (u32 i = 0; i < exCount; ++i) {
    const u32 cell = r.get<u32>();
    const i64 q = r.get<i64>();
    snap.exchangeQ.emplace_back(cell, q);
  }

  emitters_.clear();
  const u32 emCount = r.get<u32>();
  for (u32 i = 0; i < emCount; ++i) {
    const u32 pid = r.get<u32>();
    const float px = r.get<float>(), py = r.get<float>(), pz = r.get<float>();
    const float vx = r.get<float>(), vy = r.get<float>(), vz = r.get<float>();
    const u64 wq = r.get<u64>();
    emitters_.emplace(pid, Emitter{vec3(px, py, pz), vec3(vx, vy, vz), wq});
  }

  std::vector<GpuMpmSplash::Particle> parts;
  const u32 pCount = r.get<u32>();
  parts.reserve(pCount);
  for (u32 i = 0; i < pCount; ++i) {
    GpuMpmSplash::Particle p{};
    const float px = r.get<float>(), py = r.get<float>(), pz = r.get<float>();
    p.pos = vec3(px, py, pz);
    p.J = r.get<float>();
    const float vx = r.get<float>(), vy = r.get<float>(), vz = r.get<float>();
    p.vel = vec3(vx, vy, vz);
    p.submergeAge = r.get<float>();
    p.waterQ = r.get<u32>();
    p.flags = r.get<u32>();
    parts.push_back(p);
  }
  const u32 tileCount = r.get<u32>();
  snap.tiles.reserve(tileCount);

  for (const auto& pg : archive.pages) {
    if (pg.kind != WaterPages::kHybridTile) continue;
    const auto tBytes = pg.decode();
    page::Reader tr{tBytes.data(), tBytes.data() + tBytes.size()};
    LayeredFlow::TileSnapshot ts;
    ts.key.face = tr.get<i32>();
    ts.key.tx = tr.get<i32>();
    ts.key.tz = tr.get<i32>();
    ts.key.level = tr.get<u8>();
    const u32 wCount = tr.get<u32>();
    ts.water.reserve(wCount);
    for (u32 i = 0; i < wCount; ++i) {
      const u16 c = tr.get<u16>();
      const u8 k = tr.get<u8>();
      const u64 wq = tr.get<u64>();
      ts.water.emplace_back(c, k, wq);
    }
    const u32 fCount = tr.get<u32>();
    ts.fluxes.reserve(fCount);
    for (u32 i = 0; i < fCount; ++i) {
      const u8 ax = tr.get<u8>();
      const u16 c = tr.get<u16>();
      const u8 p = tr.get<u8>();
      const float fl = tr.get<float>();
      ts.fluxes.emplace_back(ax, c, p, fl);
    }
    snap.tiles.push_back(std::move(ts));
  }

  meshCache_.clear();
  swe_->importSnapshot(snap);

  if (mpm_) {
    mpm_->clearParticles();
    if (!parts.empty()) {
      vec3 lo(1e9f), hi(-1e9f);
      for (const auto& p : parts) {
        lo = hlslpp::min(lo, p.pos);
        hi = hlslpp::max(hi, p.pos);
      }
      // Refresh SDF around restored splash particles if within a compact bounding box.
      const vec3 ext = hi - lo;
      if (float(ext.x) <= 128.0f && float(ext.y) <= 128.0f && float(ext.z) <= 128.0f) {
        ensureMpmSdfAround(lo - vec3(6.0f), hi + vec3(6.0f));
      } else {
        for (const auto& p : parts) ensureMpmSdfAround(p.pos - vec3(4.0f), p.pos + vec3(4.0f));
      }
      noteSplash(lo, hi);
      // spawnParticles keeps only what fits under the cap. A save made with a
      // larger cap would otherwise lose the rest: land it in the 2.5D water.
      const size_t fits = std::min<size_t>(parts.size(), mpm_->freeSlots());
      for (size_t i = fits; i < parts.size(); ++i) swe_->depositFromMpm3D(parts[i].pos, parts[i].vel, parts[i].waterQ);
      parts.resize(fits);
      if (!parts.empty()) mpm_->spawnParticles(parts);
    }
  } else if (!parts.empty()) {
    // CPU-only fallback: deposit restored MPM particles into 2.5D SWE (exact conservation!).
    for (const auto& p : parts) swe_->depositFromMpm3D(p.pos, p.vel, p.waterQ);
  }
}

} // namespace cms
