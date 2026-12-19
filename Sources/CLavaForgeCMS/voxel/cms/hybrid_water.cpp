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
      const u64 beforeQ = mpm_->addedQuanta();
      const double vol = mpm_->spawnSphere(center, radius);
      mpmAddedQ_ += (mpm_->addedQuanta() - beforeQ);
      return vol;
    }
  }
  if (swe_->isPlanet()) {
    LayeredFlow::TileKey tk{};
    i32 lx = 0, lz = 0;
    double elev = 0.0;
    if (swe_->locateWorld(center, tk, lx, lz, elev)) {
      const double vol = (4.0 / 3.0) * 3.14159265 * double(radius) * double(radius) * double(radius);
      return swe_->addVolume(tk, lx, lz, 0, vol);
    }
    return 0.0;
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
  vec3 spawnLo(1e9f), spawnHi(-1e9f);

  for (auto it = emitters_.begin(); it != emitters_.end();) {
    auto& em = it->second;
    if (em.waterQ < targetQ) {
      ++it;
      continue;
    }
    const float invW = 1.0f / float(em.waterQ);
    const vec3 basePos = em.posSum * invW;
    const vec3 baseVel = em.velSum * invW;

    while (em.waterQ >= targetQ) {
      const u32 chunk = u32(std::min<u64>(em.waterQ, targetQ * 2));
      if (mpm_ && toSpawn.size() < mpm_->freeSlots()) {
        // Slight sub-cell jitter spreads a portal spout into a natural stream.
        const vec3 jitter(randSigned(jitterSeq_) * 0.25f * set_.mpmDx,
                          randSigned(jitterSeq_) * 0.25f * set_.mpmDx,
                          randSigned(jitterSeq_) * 0.25f * set_.mpmDx);
        const vec3 p = basePos + jitter + baseVel * (0.25f * float(set_.tick));
        toSpawn.push_back({p, 1.0f, baseVel, 0.0f, chunk, 1u});
        spawnLo = hlslpp::min(spawnLo, p);
        spawnHi = hlslpp::max(spawnHi, p);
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
    // Ensure SDF & SWE tiles cover the jet's landing corridor (downward along local gravity).
    vec3 down(0.0f, -1.0f, 0.0f);
    if (swe_->isPlanet()) {
      const vec3 mid = (spawnLo + spawnHi) * 0.5f;
      const float len = float(hlslpp::length(mid));
      if (len > 1e-4f) down = -(mid / len);
    }
    const vec3 sLo = hlslpp::min(spawnLo, spawnLo + down * 16.0f) - vec3(6.0f);
    const vec3 sHi = hlslpp::max(spawnHi, spawnHi + down * 16.0f) + vec3(6.0f);
    ensureMpmSdfAround(sLo, sHi);
    swe_->activateBox3D({double(sLo.x) - 4.0, double(sLo.y) - 4.0, double(sLo.z) - 4.0},
                        {double(sHi.x) + 4.0, double(sHi.y) + 4.0, double(sHi.z) + 4.0});
    mpm_->spawnParticles(toSpawn);
  }
}

void HybridWater::updateMpmSurfaceProxy() {
  if (!mpm_ || mpm_->particleCount() == 0) return;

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
  const i32 gx0 = i32(std::floor(loXZ[0] / h));
  const i32 gz0 = i32(std::floor(loXZ[1] / h));
  const i32 gx1 = i32(std::ceil(hiXZ[0] / h));
  const i32 gz1 = i32(std::ceil(hiXZ[1] / h));
  const u32 nx = u32(std::clamp(gx1 - gx0, 1, 256));
  const u32 nz = u32(std::clamp(gz1 - gz0, 1, 256));

  // Download ONLY awake wet tiles once on this thread before parallel column sampling.
  swe_->syncWetTiles();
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
  VolumeSurface out;
  if (!hasAnyWater()) {
    meshCache_.clear();
    return out;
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

    for (u32 tid = 0; tid < tiles.size(); ++tid) {
      const auto& v = tiles[tid];
      if (!v.hasWater) {
        meshCache_.erase(tid);
        continue;
      }
      std::array<u64, 4> nGen{};
      for (u32 s = 0; s < 4; ++s)
        nGen[s] = v.near[s] != LayeredFlow::kNone ? tiles[v.near[s]].gen : 0u;

      auto& cached = meshCache_[tid];
      if (cached.gen != v.gen || cached.nearGen != nGen) {
        cached.gen = v.gen;
        cached.nearGen = nGen;
        cached.positions.clear();
        cached.normals.clear();
        cached.indices.clear();

        const float h = float(v.spacing);
        const float ox = float(v.tx * LayeredFlow::kTileSide) * h;
        const float oz = float(v.tz * LayeredFlow::kTileSide) * h;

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

              vec3 p00, p10, p11, p01, n;
              bool ccw = false;
              if (!planet) {
                const float x0 = ox + float(lx) * h, x1 = x0 + h;
                const float z0 = oz + float(lz) * h, z1 = z0 + h;
                p00 = vec3(x0, y00, z0);
                p10 = vec3(x1, y10, z0);
                p11 = vec3(x1, y11, z1);
                p01 = vec3(x0, y01, z1);
                n = hlslpp::normalize(vec3((hXm - hXp) / (2.0f * h), 1.0f, (hZm - hZp) / (2.0f * h)));
                ccw = false; // flat (0,3,2),(0,2,1) has +Y normal
              } else {
                p00 = swe_->worldPos(v.key, double(lx), double(lz), double(y00));
                p10 = swe_->worldPos(v.key, double(lx + 1), double(lz), double(y10));
                p11 = swe_->worldPos(v.key, double(lx + 1), double(lz + 1), double(y11));
                p01 = swe_->worldPos(v.key, double(lx), double(lz + 1), double(y01));
                vec3 datumPos, upDir;
                swe_->columnRay(v.key, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
                vec3 gN = hlslpp::cross(p10 - p00, p01 - p00);
                const float gDot = float(hlslpp::dot(gN, upDir));
                ccw = gDot >= 0.0f;
                if (!ccw) gN = -gN;
                const float gLen = float(hlslpp::length(gN));
                n = gLen > 1e-6f ? gN / gLen : upDir;
              }

              const u32 base = u32(cached.positions.size());
              cached.positions.push_back(p00);
              cached.positions.push_back(p10);
              cached.positions.push_back(p11);
              cached.positions.push_back(p01);
              for (int i = 0; i < 4; ++i) cached.normals.push_back(n);
              if (ccw) {
                cached.indices.insert(cached.indices.end(), {base + 0, base + 1, base + 2, base + 0, base + 2, base + 3});
              } else {
                cached.indices.insert(cached.indices.end(), {base + 0, base + 3, base + 2, base + 0, base + 2, base + 1});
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
                const u32 base = u32(cached.positions.size());
                cached.positions.insert(cached.positions.end(), {q0, q1, q2, q3});
                for (int i = 0; i < 4; ++i) cached.normals.push_back(n);
                cached.indices.insert(cached.indices.end(), {base + 0, base + 1, base + 2, base + 0, base + 2, base + 3});
              }
            }
          }
        }
      }

      if (!cached.positions.empty()) {
        const u32 base = u32(out.positions.size());
        out.positions.insert(out.positions.end(), cached.positions.begin(), cached.positions.end());
        out.normals.insert(out.normals.end(), cached.normals.begin(), cached.normals.end());
        out.indices.reserve(out.indices.size() + cached.indices.size());
        for (u32 idx : cached.indices) out.indices.push_back(base + idx);
      }
    }
  }

  // 2) Tier 3: Surface Nets on active MLS-MPM bricks' quadratic B-spline nodal mass field!
  if (mpm_ && mpm_->particleCount() > 0) {
    const auto bricks = mpm_->downloadGridMass();
    if (!bricks.empty()) {
      const float dx = set_.mpmDx;
      const vec3 org = mpm_->settings().gridOrigin;
      const float iso = 0.25f * dx * dx * dx;

      HashMap<u64, u32> bMap;
      bMap.reserve(bricks.size() * 2);
      for (u32 i = 0; i < bricks.size(); ++i)
        bMap.emplace(packBrick3(bricks[i].coord[0], bricks[i].coord[1], bricks[i].coord[2]), i);

      const auto sampleMass = [&](i32 gx, i32 gy, i32 gz) -> float {
        const i32 bx = gx >> 3, by = gy >> 3, bz = gz >> 3;
        const auto it = bMap.find(packBrick3(bx, by, bz));
        if (it == bMap.end()) return 0.0f;
        const u32 c = u32((gx & 7) + 8 * ((gy & 7) + 8 * (gz & 7)));
        return bricks[it->second].mass[c];
      };

      // Surface Nets: one dual vertex per crossing cube [g, g+1]^3, one quad per crossing edge.
      HashMap<u64, u32> vertId;
      vertId.reserve(bricks.size() * 64);

      for (const auto& br : bricks) {
        const i32 bx0 = br.coord[0] * 8, by0 = br.coord[1] * 8, bz0 = br.coord[2] * 8;
        for (i32 lz = 0; lz < 8; ++lz)
          for (i32 ly = 0; ly < 8; ++ly)
            for (i32 lx = 0; lx < 8; ++lx) {
              const i32 gx = bx0 + lx, gy = by0 + ly, gz = bz0 + lz;
              float v[8];
              u32 mask = 0;
              for (u32 k = 0; k < 8; ++k) {
                v[k] = sampleMass(gx + i32(k & 1), gy + i32((k >> 1) & 1), gz + i32((k >> 2) & 1));
                if (v[k] >= iso) mask |= 1u << k;
              }
              if (mask == 0 || mask == 255) continue;

              // Average edge crossings inside the cube.
              constexpr u8 edges[12][2] = {
                  {0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                  {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7},
              };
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
              const vec3 pos = org + (vec3(float(gx), float(gy), float(gz)) + sum / float(std::max(count, 1u))) * dx;
              // Normal points out of water (-grad mass).
              vec3 n((v[0] + v[2] + v[4] + v[6]) - (v[1] + v[3] + v[5] + v[7]),
                     (v[0] + v[1] + v[4] + v[5]) - (v[2] + v[3] + v[6] + v[7]),
                     (v[0] + v[1] + v[2] + v[3]) - (v[4] + v[5] + v[6] + v[7]));
              const float nlen = float(hlslpp::length(n));
              n = nlen > 1e-6f ? n / nlen : vec3(0.0f, 1.0f, 0.0f);

              const u32 id = u32(out.positions.size());
              out.positions.push_back(pos);
              out.normals.push_back(n);
              vertId.emplace(packBrick3(gx, gy, gz), id);
            }
      }

      // Emit one quad per crossing axis edge whose 4 surrounding cubes have vertices.
      for (const auto& [key, v0] : vertId) {
        const i32 gx = i32((key >> 42) - (i64(1) << 20));
        const i32 gy = i32(((key >> 21) & ((u64(1) << 21) - 1)) - (i64(1) << 20));
        const i32 gz = i32((key & ((u64(1) << 21) - 1)) - (i64(1) << 20));
        const bool in0 = sampleMass(gx, gy, gz) >= iso;

        auto emitQuad = [&](u32 a, u32 b, u32 c, u32 d, bool flip) {
          if (flip) {
            out.indices.insert(out.indices.end(), {a, c, b, a, d, c});
          } else {
            out.indices.insert(out.indices.end(), {a, b, c, a, c, d});
          }
        };
        auto findV = [&](i32 x, i32 y, i32 z) -> u32 {
          const auto it = vertId.find(packBrick3(x, y, z));
          return it == vertId.end() ? ~u32(0) : it->second;
        };

        // +X edge (gx, gy, gz) -> (gx+1, gy, gz) surrounded by (y, y-1) x (z, z-1).
        if (in0 != (sampleMass(gx + 1, gy, gz) >= iso)) {
          const u32 v1 = findV(gx, gy - 1, gz), v2 = findV(gx, gy - 1, gz - 1), v3 = findV(gx, gy, gz - 1);
          if (v1 != ~u32(0) && v2 != ~u32(0) && v3 != ~u32(0)) emitQuad(v0, v1, v2, v3, !in0);
        }
        // +Y edge
        if (in0 != (sampleMass(gx, gy + 1, gz) >= iso)) {
          const u32 v1 = findV(gx, gy, gz - 1), v2 = findV(gx - 1, gy, gz - 1), v3 = findV(gx - 1, gy, gz);
          if (v1 != ~u32(0) && v2 != ~u32(0) && v3 != ~u32(0)) emitQuad(v0, v1, v2, v3, !in0);
        }
        // +Z edge
        if (in0 != (sampleMass(gx, gy, gz + 1) >= iso)) {
          const u32 v1 = findV(gx - 1, gy, gz), v2 = findV(gx - 1, gy - 1, gz), v3 = findV(gx, gy - 1, gz);
          if (v1 != ~u32(0) && v2 != ~u32(0) && v3 != ~u32(0)) emitQuad(v0, v1, v2, v3, !in0);
        }
      }
    }
  }
  return out;
}

VolumeGrid HybridWater::buildGrid(const vec3& focus, u32 limit) const {
  VolumeGrid g;
  if (!swe_->hasAnyWater()) return g;

  const auto boxes = swe_->cachedWetBoxes();
  if (boxes.empty()) return g;
  double loX = 1e30, loY = 1e30, loZ = 1e30;
  double hiX = -1e30, hiY = -1e30, hiZ = -1e30;
  for (const auto& b : boxes) {
    loX = std::min(loX, double(b[0]));
    loY = std::min(loY, double(b[1]));
    loZ = std::min(loZ, double(b[2]));
    hiX = std::max(hiX, double(b[3]));
    hiY = std::max(hiY, double(b[4]));
    hiZ = std::max(hiZ, double(b[5]));
  }
  if (!(hiX > loX && hiY > loY && hiZ > loZ)) return g;

  const double h = set_.spacing;
  const auto clampAxis = [&](double lo, double hi, double f) -> std::pair<i64, u32> {
    i64 c0 = i64(std::floor(lo / h));
    i64 c1 = i64(std::ceil(hi / h));
    u32 n = u32(std::max<i64>(1, c1 - c0));
    if (n > limit) {
      c0 = i64(std::floor(f / h)) - i64(limit / 2);
      n = limit;
    }
    return {c0, n};
  };
  auto [ox, nx] = clampAxis(loX, hiX, double(focus.x));
  auto [oy, ny] = clampAxis(loY, hiY, double(focus.y));
  auto [oz, nz] = clampAxis(loZ, hiZ, double(focus.z));
  nx = (nx + 3u) & ~3u; // 4 cells per RGBA8 texel along x

  g.origin = {ox, oy, oz};
  g.cells = {nx, ny, nz};
  g.tiles = std::max(1u, u32(std::ceil(std::sqrt(double(nz)))));
  const u32 rows = (nz + g.tiles - 1u) / g.tiles;
  g.width = g.tiles * (nx >> 2);
  g.height = rows * ny;
  g.rgba.assign(size_t(g.width) * size_t(g.height) * 4, 0u);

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
    // Planet mode: iterate ONLY wet tile columns and stamp radial water spans directly
    // into the 3D optical grid (O(wetCols * depth/h) instead of a 256^3 world-box loop!).
    swe_->forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
      if (!v.hasWater) return;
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
            for (u32 s = 0; s <= steps; ++s) {
              const double elev = bot + ds * double(s);
              const vec3 p = datumPos + upDir * float(elev);
              const i64 ix = i64(std::floor(double(p.x) / h)) - ox;
              const i64 iy = i64(std::floor(double(p.y) / h)) - oy;
              const i64 iz = i64(std::floor(double(p.z) / h)) - oz;
              if (ix < 0 || ix >= i64(nx) || iy < 0 || iy >= i64(ny) || iz < 0 || iz >= i64(nz)) continue;
              const size_t tx = (size_t(iz) % g.tiles) * tileW + (size_t(ix) >> 2);
              const size_t ty = (size_t(iz) / g.tiles) * ny + size_t(iy);
              const u8 val = u8(std::clamp(std::lround(std::min(1.0, depth / h) * 255.0), 1l, 255l));
              u8& dst = g.rgba[(ty * g.width + tx) * 4 + (size_t(ix) & 3)];
              dst = std::max(dst, val);
            }
          }
        }
      }
    }, false);
  }
  return g;
}

std::vector<std::array<float, 6>> HybridWater::wetBoxes() const {
  // Uses cached tile bounds directly: zero GPU downloads!
  return swe_->cachedWetBoxes();
}

} // namespace cms
