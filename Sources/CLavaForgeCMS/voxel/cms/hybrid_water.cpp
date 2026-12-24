#include "voxel/cms/hybrid_water.hpp"
#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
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
  device_ = ctx ? ctx->device : VK_NULL_HANDLE;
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
  mpm_ = std::make_unique<GpuMpmSplash>(*ctx, ms);
  setGravity(set_.gravity);
}

void HybridWater::setGravity(double g) {
  set_.gravity = g;
  swe_->setGravity(g);
  if (mpm_) mpm_->setGravity(set_.planet ? vec3(0.0f) : vec3(0.0f, -float(g), 0.0f), set_.planet ? float(g) : 0.0f);
}

HybridWater::HybridWater(DensityFn density, Settings settings, const ComputeContext* ctx)
    : density_(std::move(density)), set_(settings) {
  LayeredFlow::Settings ls;
  ls.spacing = set_.spacing;
  ls.tick = set_.tick;
  ls.gravity = set_.gravity;
  ls.scanMinY = set_.scanMinY;
  ls.scanMaxY = set_.scanMaxY;
  ls.planet = set_.planet;
  ls.planetRadius = set_.planetRadius;
  ls.planetFaceTiles = set_.planetFaceTiles;
  ls.filmLifetime = set_.filmLifetime;
  ls.localSteps = set_.localSteps;
  ls.emitDrops = (ctx != nullptr && ctx->device != VK_NULL_HANDLE);
  swe_ = std::make_unique<LayeredFlow>(density_, ls);
  joinSplashed();
  initGpu(ctx);
}

HybridWater::HybridWater(LayeredFlow::ColumnFn columns, DensityFn sdfForMpm, Settings settings,
                         const ComputeContext* ctx)
    : density_(std::move(sdfForMpm)), set_(settings) {
  LayeredFlow::Settings ls;
  ls.spacing = set_.spacing;
  ls.tick = set_.tick;
  ls.gravity = set_.gravity;
  ls.scanMinY = set_.scanMinY;
  ls.scanMaxY = set_.scanMaxY;
  ls.planet = set_.planet;
  ls.planetRadius = set_.planetRadius;
  ls.planetFaceTiles = set_.planetFaceTiles;
  ls.filmLifetime = set_.filmLifetime;
  ls.localSteps = set_.localSteps;
  ls.emitDrops = (ctx != nullptr && ctx->device != VK_NULL_HANDLE);
  swe_ = std::make_unique<LayeredFlow>(std::move(columns), ls);
  joinSplashed();
  initGpu(ctx);
}

void HybridWater::ensureMpmSdfAround(const vec3& lo, const vec3& hi) {
  if (!mpm_ || !splashed_) return;
  // GpuMpmSplash::ensureSdf skips already-cached bricks and enforces bounded FIFO eviction.
  mpm_->ensureSdf(splashed_, lo, hi);
}

// Splashes about to start at `p`: keep them on the splash solver's grid.
// It reaches about 2 km either side of its origin, which stays where it is
// while splashes start within half of that (a stream and its landing). On a
// planet it used to stay at the centre, 10 km from any surface: every
// particle sat off the grid, frozen, until they filled the pool.
void HybridWater::centreSplashOn(const vec3& p) {
  if (!mpm_) return;
  const float reach = float(GpuMpmSplash::kGridReachBricks) * float(GpuMpmSplash::kBrickSide) * set_.mpmDx;
  if (mpm_->gridNear(p, 0.5f * reach)) return;
  mpm_->moveGridOrigin(p);
  // The terrain cache went with the old origin: sample it again where
  // splashes still fly, if that is a compact region (pourSphere and
  // emitDropsToMpm sample around what they spawn next).
  if (float(splashLo_.x) <= float(splashHi_.x)) {
    const vec3 ext = splashHi_ - splashLo_;
    if (float(ext.x) <= 128.0f && float(ext.y) <= 128.0f && float(ext.z) <= 128.0f)
      ensureMpmSdfAround(splashLo_, splashHi_);
  }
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
      centreSplashOn(center);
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

double HybridWater::springRadius(double flow, double tick) {
  return std::sqrt(std::max(flow, 0.0) * tick / (0.05 * 3.14159265358979));
}

void HybridWater::setSprings(std::vector<Spring> springs) {
  std::erase_if(springs, [](const Spring& s) { return !(s.flow > 0.0); });
  for (auto& s : springs) s.flow = std::min(s.flow, kMaxSpringFlow);
  if (springs == springs_) return;
  springs_ = std::move(springs);
  springCarry_.assign(springs_.size(), 0.0);
  springLevels_.assign(springs_.size(), std::numeric_limits<double>::quiet_NaN());
  springPoints_.clear();
  for (const auto& s : springs_) swe_->springPoints(s.pos, springRadius(s.flow, set_.tick), springPoints_);
}

void HybridWater::setDrains(std::vector<Drain> drains) {
  drains_ = std::move(drains);
  drainedQ_.assign(drains_.size(), 0);
  drainPoints_.clear();
  for (const auto& d : drains_) drainPoints_.insert(drainPoints_.end(), d.begin(), d.end());
}

std::vector<double> HybridWater::takeDrained() {
  std::vector<double> out;
  for (u64& q : drainedQ_) out.push_back(double(std::exchange(q, 0)) * kQuantum);
  return out;
}

void HybridWater::runDrains() {
  if (drains_.empty()) return;
  swe_->syncTilesUnder(drainPoints_);
  for (size_t i = 0; i < drains_.size(); ++i) drainedQ_[i] += swe_->drainAt(drains_[i]);
}

void HybridWater::feedSprings() {
  if (springs_.empty()) return;
  swe_->syncTilesUnder(springPoints_);
  for (size_t i = 0; i < springs_.size(); ++i) {
    const double due = springs_[i].flow * set_.tick / kQuantum + springCarry_[i];
    const u64 q = u64(due);
    springCarry_[i] = due - double(q);
    swe_->addSpring(springs_[i].pos, springRadius(springs_[i].flow, set_.tick), q);
    double level = 0.0;
    u64 quanta = 0;
    bool lake = false;
    springLevels_[i] = swe_->queryWaterSurface3D(springs_[i].pos, level, quanta, lake)
                           ? level : std::numeric_limits<double>::quiet_NaN();
  }
}

void HybridWater::setSolids(std::shared_ptr<const Solids> solids) {
  if (solids && solids->empty()) solids = nullptr;
  if (solids == solids_) return;
  solids_ = std::move(solids);
  swe_->setSolids(solids_);
  joinSplashed();
  if (mpm_) {
    mpm_->setDensityFn(splashed_);
    mpm_->setThinWalls(solids_ != nullptr);
  }
}

void HybridWater::joinSplashed() {
  splashed_ = density_;
  if (!density_ || !solids_) return;
  // The splash grid's cells are half a metre: a wall has to look nearly two
  // of them thick, for the grid to slow anything at it and for particles to
  // sink into it before they are through (mpm_splash.comp's sampleSdf).
  splashed_ = [ground = density_, solids = solids_, thin = 0.9f * set_.mpmDx](const vec3& p) {
    const float d = ground(p);
    return std::min(d, solids->distance(p, std::max(d, 0.0f) + 0.01f, thin));
  };
}

void HybridWater::setDensity(DensityFn density, const std::array<double, 3>& lo,
                             const std::array<double, 3>& hi) {
  setDensity(std::move(density), {{lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]}});
}

void HybridWater::setDensity(DensityFn density, const std::vector<std::array<double, 6>>& regions) {
  density_ = std::move(density);
  joinSplashed();
  swe_->setDensity(density_, regions);
  if (mpm_) {
    mpm_->setDensityFn(splashed_);
    // Lazily invalidate overlapping SDF bricks (0 field.sample calls, 0 Vulkan work when dry!).
    for (const auto& r : regions) {
      mpm_->invalidateSdf(vec3(float(r[0]), float(r[1]), float(r[2])),
                          vec3(float(r[3]), float(r[4]), float(r[5])));
    }
    // Only resample immediately if splash particles are currently in flight.
    if (mpm_->particleCount() > 0 && !regions.empty()) {
      for (const auto& r : regions) {
        if ((r[3] - r[0]) > 1e12 || (r[4] - r[1]) > 1e12 || (r[5] - r[2]) > 1e12) continue;
        mpm_->ensureSdf(splashed_, vec3(float(r[0]), float(r[1]), float(r[2])),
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
  std::vector<vec3> spouts; // where particles start this tick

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

    // A heavy stream in particles of the usual size is tens of thousands in
    // flight (90 m^3/s off a cave's lip: 60k). Past kSpoutParticles a tick,
    // a spout's particles carry more each, up to kMaxWeight times the usual,
    // so their count stops growing with the flow. Mass and volume both come
    // from a particle's water (mpm_splash.comp's vol0), so the stream keeps
    // its density, sampled more coarsely, and its streaks grow wider.
    constexpr u64 kSpoutParticles = 2;
    constexpr u64 kMaxWeight = 8;
    const u64 perParticle =
        std::clamp<u64>((em.waterQ + kSpoutParticles - 1) / kSpoutParticles, targetQ * 2, targetQ * 2 * kMaxWeight);

    while (em.waterQ >= targetQ) {
      const u32 chunk = u32(std::min<u64>(em.waterQ, perParticle));
      if (mpm_ && toSpawn.empty()) centreSplashOn(basePos);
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
      spouts.push_back(basePos);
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
    // Terrain only around the spouts: where the particles go after that,
    // advance samples (GpuMpmSplash::ensureSdfWhereParticles).
    for (const vec3& p : spouts) ensureMpmSdfAround(p - vec3(2.0f), p + vec3(2.0f));
    for (const auto& [sLo, sHi] : emitterBoxes) {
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
    // A window of the 2.5D water around the splash, in the optical map's
    // projection (gnomonic around the splash's direction), written on the
    // GPU from the resident tiles. Without it particles saw no water at all:
    // a fall sank through a pool to its floor, the only place they were
    // absorbed (the terrain SDF test in G2P, still the fallback past the
    // window), and the splash surface meshed them inside the pool.
    if (gpuSwe_ && float(splashLo_.x) <= float(splashHi_.x)) {
      const vec3 mid = 0.5f * (splashLo_ + splashHi_);
      const float len = float(hlslpp::length(mid));
      if (len > 1e-3f) {
        GpuLayeredFlow::PlanetFrame frame;
        frame.centre = mid / len;
        const vec3 ref = std::abs(float(frame.centre.y)) < 0.9f ? vec3(0.0f, 1.0f, 0.0f) : vec3(1.0f, 0.0f, 0.0f);
        frame.t1 = hlslpp::normalize(hlslpp::cross(ref, frame.centre));
        frame.t2 = hlslpp::cross(frame.centre, frame.t1);
        frame.cell = float(set_.spacing);
        constexpr i32 kHalf = 128;
        const VkBuffer target = mpm_->surfaceMapTarget(float(-kHalf) * frame.cell, float(-kHalf) * frame.cell,
                                                       frame.cell, 2 * kHalf, 2 * kHalf, absorbT);
        mpm_->setSurfaceFrame(frame.centre, frame.t1, frame.t2, float(set_.planetRadius));
        if (gpuSwe_->fillSurfaceMap(*swe_, target, -kHalf, -kHalf, 2 * kHalf, 2 * kHalf, &frame)) return;
      }
    }
    mpm_->clearSurfaceMap(absorbT);
    return;
  }

  // Build a compact 2.5D surface proxy covering the active SWE domain (capped at 256x256
  // columns = 1 MiB) so MPM particles feel the 2.5D water surface & terrain floor.
  std::array<double, 2> loXZ{}, hiXZ{};
  const bool wet = swe_->tileBounds(loXZ, hiXZ);
  const double h = set_.spacing;
  if (float(splashLo_.x) <= float(splashHi_.x)) {
    // And the splash's own surroundings, wet or not. With the wet tiles alone
    // the first pour on dry ground had no floor to settle on, and one beside
    // a flood none either: it stayed particles for good.
    const double pad = 8.0 * h;
    loXZ = {std::min(loXZ[0], double(splashLo_.x) - pad), std::min(loXZ[1], double(splashLo_.z) - pad)};
    hiXZ = {std::max(hiXZ[0], double(splashHi_.x) + pad), std::max(hiXZ[1], double(splashHi_.z) + pad)};
  } else if (!wet) {
    mpm_->clearSurfaceMap(0.0f);
    return;
  }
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
  if (absorbed.empty()) return;
  std::vector<vec3> landed;
  landed.reserve(absorbed.size());
  for (auto& ev : absorbed) landed.push_back(ev.pos = swe_->besideSolids(ev.pos));
  swe_->syncTilesUnder(landed);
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
    feedSprings();
    swe_->advance(1);
    runDrains();
    emitDropsToMpm();
    sweMsSum += std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - tSwe0).count();
    totalSubsteps += swe_->stats().substeps;

    if (mpm_ && mpm_->particleCount() > 0) {
      const auto tMpm0 = std::chrono::steady_clock::now();
      updateMpmSurfaceProxy();
      mpm_->advance(1);
      if (splashed_) mpm_->ensureSdfWhereParticles(splashed_);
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
  // Without particles it does not run, and still counts its last run's bricks.
  stats_.mpmBricks = mpm_ && mpm_->particleCount() > 0 ? mpm_->stats().activeBricks : 0;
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

VolumeSurface HybridWater::buildSurface(const vec3* eye) const {
  std::vector<SurfaceVertex> vertices;
  std::vector<u32> indices;
  buildSurfaceInto(vertices, indices, eye);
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

void HybridWater::buildSurfaceInto(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices,
                                   const vec3* eye) const {
  vertices.clear();
  indices.clear();
  if (!hasAnyWater()) {
    meshCache_.clear();
    return;
  }
  constexpr float kVisDepth = 0.01f;

  // 1) Tier 2: Smooth 2.5D Multi-Layer heightfield quads, their shores and the lips of falls.
  // Download ONLY awake wet tiles (never dry or sleeping tiles!), and cache each tile's mesh.
  if (swe_->hasAnyWater()) {
    swe_->syncWetTiles();
    std::vector<LayeredFlow::MeshTileView> tiles;
    swe_->forEachTile([&](u32, const LayeredFlow::MeshTileView& v) { tiles.push_back(v); }, false);

    const bool planet = swe_->isPlanet();
    // The rules, their names and the order things are summed in are
    // layered_mesh.comp's, where they are explained.
    constexpr i32 kSide = LayeredFlow::kTileSide;
    constexpr float kNone = -1e30f, kSteepest = 3.0f;
    struct Sheet {
      float surf = kNone, bed = 0, roof = 0;
      bool drawn = false;
      bool wet() const { return surf != kNone; }
    };
    const auto resolve = [&](u32& tid, i32& lx, i32& lz) -> bool {
      if (lx < 0 || lx >= kSide) tid = tiles[tid].near[lx < 0 ? 1 : 0], lx = lx < 0 ? kSide - 1 : 0;
      if (tid == LayeredFlow::kNone) return false;
      if (lz < 0 || lz >= kSide) tid = tiles[tid].near[lz < 0 ? 3 : 2], lz = lz < 0 ? kSide - 1 : 0;
      return tid != LayeredFlow::kNone;
    };
    const auto sheetOf = [&](u32 tid, u32 c, u32 k) -> Sheet {
      const auto& L = (*tiles[tid].layers)[c * LayeredFlow::kMaxLayers + k];
      if (!(L.flags & LayeredFlow::kLayerValid)) return {};
      const float d = float(double(L.waterQ) * kQuantum / double((*tiles[tid].area)[c]));
      if (d < kVisDepth) return {};
      const float s = std::min(L.floorY + d, L.ceilY);
      return {s, L.floorY, L.ceilY,
              !(L.flags & LayeredFlow::kLayerBoundary) && !((L.flags & LayeredFlow::kLayerRoofed) && s >= L.ceilY - 0.02f)};
    };
    const auto joined = [](const Sheet& a, const Sheet& b, float reach) {
      const float bed = std::max(a.bed, b.bed);
      return bed <= std::min(a.surf, b.surf) + reach && bed < std::min(a.roof, b.roof) - 0.02f;
    };
    const auto sampleSheet = [&](u32 tid, i32 lx, i32 lz, const Sheet& ref) -> Sheet {
      if (!ref.wet()) return {};
      const float reach = kSteepest * float(tiles[tid].spacing);
      if (!resolve(tid, lx, lz)) return {};
      if (!tiles[tid].hasWater && !tiles[tid].hasBoundary) return {};
      Sheet best;
      float bestDist = 1e30f;
      for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
        const Sheet s = sheetOf(tid, u32(lz * kSide + lx), k);
        if (!s.wet() || !joined(ref, s, reach)) continue;
        const float dist = std::abs(s.surf - ref.surf);
        if (dist < bestDist) bestDist = dist, best = s;
      }
      return best;
    };

    // How far from a column's middle a structure ends its surface, or -1:
    // layered_mesh.comp's wallAt.
    const bool walls = swe_->hasSolids();
    const auto wallAt = [&](u32 tid, i32 lx, i32 lz, u32 axis, i32 side, float y) -> float {
      if (!walls) return -1.0f;
      if (side < 0) --(axis == 0 ? lx : lz);
      constexpr i32 n = LayeredFlow::kTileSide;
      if (lx < 0 || lx >= n) tid = tiles[tid].near[lx < 0 ? 1 : 0], lx = lx < 0 ? n - 1 : 0;
      if (tid == LayeredFlow::kNone) return -1.0f;
      if (lz < 0 || lz >= n) tid = tiles[tid].near[lz < 0 ? 3 : 2], lz = lz < 0 ? n - 1 : 0;
      if (tid == LayeredFlow::kNone) return -1.0f;
      const auto* ps = &(*tiles[tid].portals)[(axis * LayeredFlow::kTileCols + u32(lz * n + lx)) * LayeredFlow::kMaxPortals];
      for (u32 p = 0; p < LayeredFlow::kMaxPortals && ps[p].flags; ++p)
        if (ps[p].flags & LayeredFlow::kPortalWall)
          return y > ps[p].sillY - 0.02f && y < ps[p].lintelY + 0.02f ? (side > 0 ? ps[p].aperture : 1.0f - ps[p].aperture)
                                                                     : -1.0f;
      return -1.0f;
    };
    const auto beside = [&](u32 tid, i32 lx, i32 lz, u32 axis, i32 side, const Sheet& ref) -> Sheet {
      if (!ref.wet() || wallAt(tid, lx, lz, axis, side, ref.surf) >= 0.0f) return {};
      return sampleSheet(tid, lx + (axis == 0 ? side : 0), lz + (axis == 1 ? side : 0), ref);
    };

    enum Dry { kGone, kFall, kBank, kBed };
    const auto dryAt = [&](u32 tid, i32 lx, i32 lz, const Sheet& ref, float& bed) -> Dry {
      bed = 0;
      const float reach = kSteepest * float(tiles[tid].spacing);
      if (!resolve(tid, lx, lz)) return kGone;
      Dry kind = kBank;
      bool bank = false;
      for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
        const auto& L = (*tiles[tid].layers)[u32(lz * kSide + lx) * LayeredFlow::kMaxLayers + k];
        if (!(L.flags & LayeredFlow::kLayerValid)) break;
        if (std::max(L.floorY, ref.bed) >= std::min(L.ceilY, ref.roof) - 0.02f) continue;
        if (L.floorY >= ref.surf) {
          bank = true;
        } else if (ref.bed <= L.floorY + reach) {
          if (kind != kBed || L.floorY > bed) bed = L.floorY;
          kind = kBed;
        } else if (kind == kBank) {
          kind = kFall;
        }
      }
      return kind == kFall && bank ? kBank : kind;
    };
    struct Around : Sheet { // a dry column has its bed and what it is
      Dry kind = kGone;
      Around() = default;
      Around(const Sheet& s) : Sheet(s) {}
    };
    using Corner = std::array<Around, 4>; // -u-v, +u-v, -u+v, +u+v
    const auto cornerSheets = [&](u32 tid, i32 lx, i32 lz, i32 tu, i32 tv, const Sheet& own, Sheet eu, Sheet ev) -> Corner {
      const i32 su = 2 * tu - 1, sv = 2 * tv - 1;
      Sheet far = eu.wet() ? beside(tid, lx + su, lz, 1, sv, eu) : beside(tid, lx, lz + sv, 0, su, ev);
      if (!far.wet() && eu.wet()) far = beside(tid, lx, lz + sv, 0, su, ev);
      if (!eu.wet()) eu = beside(tid, lx + su, lz + sv, 1, -sv, far);
      if (!ev.wet()) ev = beside(tid, lx + su, lz + sv, 0, -su, far);
      Corner q;
      q[(1 - tv) * 2 + 1 - tu] = own;
      q[(1 - tv) * 2 + tu] = eu;
      q[tv * 2 + 1 - tu] = ev;
      q[tv * 2 + tu] = far;
      const Corner wet = q;
      for (i32 j = 0; j < 4; ++j) {
        if (wet[j].wet()) continue;
        i32 from = -1;
        bool behind = false;
        for (i32 e = 0; e < 2 && from < 0; ++e) {
          const i32 a = j ^ (1 << e);
          if (!wet[a].wet()) continue;
          const i32 side = 2 * ((j >> e) & 1) - 1;
          if (wallAt(tid, lx + tu - 1 + (a & 1), lz + tv - 1 + (a >> 1), u32(e), side, wet[a].surf) >= 0) behind = true;
          else from = a;
        }
        if (from < 0 && !behind) { // only the one across the corner is wet
          const i32 a = j ^ 3;
          const i32 ax = lx + tu - 1 + (a & 1), az = lz + tv - 1 + (a >> 1);
          if (wallAt(tid, ax, az, 0, 1 - 2 * (a & 1), wet[a].surf) < 0 && wallAt(tid, ax, az, 1, 1 - 2 * (a >> 1), wet[a].surf) < 0)
            from = a;
        }
        if (from >= 0) q[j].kind = dryAt(tid, lx + tu - 1 + (j & 1), lz + tv - 1 + (j >> 1), wet[from], q[j].bed);
      }
      return q;
    };
    const auto cornerHeight = [](const Corner& q) {
      float sum = 0, count = 0;
      for (const Around& s : q) {
        if (s.wet()) sum += s.surf, count += 1;
        else if (s.kind == kBed) sum += s.bed, count += 1;
      }
      return sum / count;
    };

    const auto skirtMask = [&](i32 tu, i32 tv, const Corner& q) -> u32 {
      const u32 me = u32((1 - tv) * 2 + 1 - tu);
      for (u32 i = 0; i < me; ++i)
        if (q[i].drawn) return 0;
      u32 mask = 0;
      for (u32 j = 0; j < 4; ++j)
        if (!q[j].wet() && q[j].kind >= kBank) mask |= 1u << j;
      return mask;
    };
    const auto shoreHeight = [](const Around& dry, float level) { return dry.kind == kBed ? dry.bed - 0.05f : level; };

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
      // by height to the millimetre. Corners moved to a structure, shores
      // and lips keep vertices of their own: their positions are not the
      // corner's, or their normals. Normals are summed and normalised once the tile is done, so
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
          for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
            const Sheet own = sheetOf(tid, c, k);
            if (!own.wet() || ((*v.layers)[c * LayeredFlow::kMaxLayers + k].flags & LayeredFlow::kLayerBoundary)) continue;
            Sheet near[4]; // -u, +u, -v, +v
            float pad[4];  // to a structure, in columns
            bool lip[4];
            for (u32 i = 0; i < 4; ++i) {
              const u32 axis = i >> 1;
              const i32 side = i32(i & 1) * 2 - 1;
              near[i] = beside(tid, lx, lz, axis, side, own);
              const float wall = wallAt(tid, lx, lz, axis, side, own.surf);
              pad[i] = wall >= 0 ? wall - 0.5f : 0.0f;
              float bed;
              lip[i] = !near[i].wet() && wall < 0 &&
                       dryAt(tid, lx + (axis == 0 ? side : 0), lz + (axis == 1 ? side : 0), own, bed) == kFall;
            }
            if (!own.drawn && !lip[0] && !lip[1] && !lip[2] && !lip[3]) continue;

            // Around the quad: (0,0), (1,0), (1,1), (0,1).
            static constexpr i32 kCorner[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            const vec3 upDir = planet ? cornerUp[lz * 17 + lx] : vec3(0, 1, 0);
            const auto at = [&](double u, double w, float y) { return swe_->worldPos(v.key, u, w, double(y)); };
            const auto quad = [&](const std::array<u32, 4>& id, bool ccw, bool turn) {
              const u32 o = turn ? 1 : 0, a = id[o], b = id[o + 1], c = id[o + 2], d = id[(o + 3) & 3];
              if (ccw) cached.indices.insert(cached.indices.end(), {a, b, c, a, c, d});
              else cached.indices.insert(cached.indices.end(), {a, d, c, a, c, b});
            };
            const auto cutAcross = [](float y0, float y1, float y2, float y3) {
              return std::abs(y1 - y3) < std::abs(y0 - y2) - 1e-3f;
            };
            Corner q4[4];
            float y[4];
            vec3 p[4];
            for (u32 i = 0; i < 4; ++i) {
              const i32 cu = kCorner[i][0], cv = kCorner[i][1];
              q4[i] = cornerSheets(tid, lx, lz, cu, cv, own, near[cu], near[2 + cv]);
              y[i] = cornerHeight(q4[i]);
              const float pu = float(2 * cu - 1) * pad[cu], pv = float(2 * cv - 1) * pad[2 + cv];
              const u32 ci = u32((lz + cv) * 17 + lx + cu);
              if (planet && pu == 0 && pv == 0) p[i] = cornerDatum[ci] + cornerUp[ci] * y[i];
              else p[i] = at(double(lx + cu) + double(pu), double(lz + cv) + double(pv), y[i]);
            }
            if (own.drawn) {
              vec3 n = hlslpp::cross(p[1] - p[0], p[3] - p[0]);
              const bool ccw = float(hlslpp::dot(n, upDir)) >= 0.0f;
              if (!planet) {
                const auto orOwn = [&](const Sheet& e) { return e.wet() ? e.surf : own.surf; };
                n = hlslpp::normalize(vec3((orOwn(near[0]) - orOwn(near[1])) / (2.0f * h), 1.0f,
                                           (orOwn(near[2]) - orOwn(near[3])) / (2.0f * h)));
              } else {
                if (!ccw) n = -n;
                const float len = float(hlslpp::length(n));
                n = len > 1e-6f ? n / len : upDir;
              }
              std::array<u32, 4> id;
              for (u32 i = 0; i < 4; ++i) {
                const i32 cu = kCorner[i][0], cv = kCorner[i][1];
                id[i] = pad[cu] != 0 || pad[2 + cv] != 0 ? newVertex(p[i], n)
                                                         : cornerVertex(u32((lz + cv) * 17 + lx + cu), y[i], p[i], n);
              }
              quad(id, ccw, cutAcross(y[0], y[1], y[2], y[3]));

              // The shores around its corners.
              for (u32 i = 0; i < 4; ++i) {
                const i32 tu = kCorner[i][0], tv = kCorner[i][1];
                const Corner& q = q4[i];
                const u32 mask = skirtMask(tu, tv, q);
                const u32 me = u32((1 - tv) * 2 + 1 - tu);
                for (u32 j = 0; j < 4; ++j) {
                  if (!((mask >> j) & 1u)) continue;
                  const float hN = shoreHeight(q[j], y[i]);
                  const double ou = double(j & 1) - 0.5, ov = double(j >> 1) - 0.5;
                  float hE[2];
                  for (u32 e = 0; e < 2; ++e) {
                    const u32 a = j ^ (1u << e);
                    if (q[a].wet()) {
                      const i32 ax = lx + tu - 1 + i32(a & 1), az = lz + tv - 1 + i32(a >> 1);
                      i32 fu = 1 - i32(a & 1), fv = 1 - i32(a >> 1);
                      if (e == 0) fv = 1 - fv;
                      else fu = 1 - fu;
                      hE[e] = 0.5f * (y[i] + cornerHeight(cornerSheets(tid, ax, az, fu, fv, q[a],
                                                                      beside(tid, ax, az, 0, 2 * fu - 1, q[a]),
                                                                      beside(tid, ax, az, 1, 2 * fv - 1, q[a]))));
                    } else {
                      hE[e] = 0.5f * (hN + (q[a].kind >= kBank ? shoreHeight(q[a], y[i]) : hN));
                    }
                  }
                  const double su = j == (me ^ 2) ? double(float(2 * tu - 1) * pad[tu]) : 0.0;
                  const double sv = j == (me ^ 1) ? double(float(2 * tv - 1) * pad[2 + tv]) : 0.0;
                  const double cu = double(lx + tu), cv = double(lz + tv);
                  const vec3 w[4] = {at(cu + su, cv + sv, y[i]), at(cu + su, cv + ov, hE[0]), at(cu + ou, cv + ov, hN),
                                     at(cu + ou, cv + sv, hE[1])};
                  vec3 nn = hlslpp::cross(w[2] - w[0], w[3] - w[1]);
                  const bool wound = float(hlslpp::dot(nn, upDir)) >= 0.0f;
                  if (!wound) nn = -nn;
                  const float len = float(hlslpp::length(nn));
                  nn = len > 1e-9f ? nn / len : upDir;
                  quad({newVertex(w[0], nn), newVertex(w[1], nn), newVertex(w[2], nn), newVertex(w[3], nn)}, wound,
                       cutAcross(y[i], hE[0], hN, hE[1]));
                }
              }
            }

            // The lips, where it hangs over open air.
            static constexpr u32 kEdge[4][2] = {{0, 3}, {1, 2}, {0, 1}, {3, 2}};
            for (u32 i = 0; i < 4; ++i) {
              if (!lip[i]) continue;
              const u32 a = kEdge[i][0], b = kEdge[i][1];
              const float ya = std::max(own.drawn ? y[a] : own.surf, own.bed), yb = std::max(own.drawn ? y[b] : own.surf, own.bed);
              const double ua = double(lx + kCorner[a][0]), va = double(lz + kCorner[a][1]);
              const double ub = double(lx + kCorner[b][0]), vb = double(lz + kCorner[b][1]);
              const vec3 w[4] = {at(ua, va, own.bed), at(ub, vb, own.bed), at(ub, vb, yb), at(ua, va, ya)};
              vec3 nn = hlslpp::cross(w[1] - w[0], w[2] + w[3] - w[0] - w[1]);
              const bool flip =
                  float(hlslpp::dot(nn, (w[0] + w[1]) * 0.5f - at(double(lx) + 0.5, double(lz) + 0.5, own.bed))) < 0.0f;
              if (flip) nn = -nn;
              const float len = float(hlslpp::length(nn));
              nn = len > 1e-9f ? nn / len : upDir;
              quad({newVertex(w[0], nn), newVertex(w[1], nn), newVertex(w[2], nn), newVertex(w[3], nn)}, !flip, false);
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
  if (eye) appendStreaks(vertices, indices, *eye);
}

// mpm_surface.comp's streakOf and streaks: each falling particle as a streak
// facing the eye. See there for why and how it is sized.
void HybridWater::appendStreaks(std::vector<SurfaceVertex>& vertices, std::vector<u32>& indices,
                                const vec3& eye) const {
  if (!mpm_ || mpm_->particleCount() == 0) return;
  const float dx = set_.mpmDx;
  for (const auto& p : mpm_->downloadParticles()) {
    if (!(p.flags & 1u) || p.submergeAge > 0.0f) continue;
    const float speed = float(hlslpp::length(p.vel));
    if (!(speed >= GpuMpmSplash::kStreakMinSpeed)) continue;
    const vec3 a = p.vel / speed;
    const float len = std::min(speed * GpuMpmSplash::kStreakTime, GpuMpmSplash::kStreakMaxLength);
    const vec3 toEye = eye - p.pos;
    vec3 side = hlslpp::cross(a, toEye);
    const float sl = float(hlslpp::length(side));
    if (!(sl > 1e-3f * float(hlslpp::length(toEye)))) continue; // seen end-on
    side = side / sl;
    const vec3 n = hlslpp::cross(side, a);
    const float vol = float(double(p.waterQ) * kQuantum);
    const float w = std::clamp(std::sqrt(4.0f * vol / (3.14159265f * len)), 0.02f, dx);
    const float wt = 0.35f * w;
    const vec3 head = p.pos, tail = p.pos - a * len;
    const u32 v = u32(vertices.size());
    const auto put = [&](const vec3& q, float across) {
      vertices.push_back(SurfaceVertex{{float(q.x), float(q.y), float(q.z)},
                                       {float(n.x), float(n.y), float(n.z)},
                                       {0.0f, across}});
    };
    put(head - side * (0.5f * w), 1.0f);
    put(head + side * (0.5f * w), 2.0f);
    put(tail + side * (0.5f * wt), 2.0f);
    put(tail - side * (0.5f * wt), 1.0f);
    indices.insert(indices.end(), {v, v + 2, v + 1, v, v + 3, v + 2});
  }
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
    splash = [this, focus](VkCommandBuffer cmd, VkBuffer draw, VkDeviceSize bytes, u32 vertexBudget,
                           u32 indexBudget, u32 indexWord) {
      mpm_->recordSurface(cmd, draw, bytes, vertexBudget, indexBudget, indexWord, &focus);
    };
  }
  return gpuSwe_->draw(*swe_, layout, splash, graphicsFamily, focus, set_.meshLodNear);
}

namespace {

// The optical map's projection (HybridWater::gridLayout). Flat: map metres
// are x and z. Planet: a gnomonic projection onto the plane tangent at
// `centre`, scaled to metres at the datum. Gnomonic maps great circles to
// straight lines, so a cube-face column is a convex quad in the map and the
// box of its corners holds every cell it can own.
struct MapProjection {
  bool planet = false;
  double radius = 0.0;
  double c[3] = {0.0, 1.0, 0.0}, t1[3] = {1.0, 0.0, 0.0}, t2[3] = {0.0, 0.0, 1.0};

  static MapProjection around(double x, double y, double z, double radius) {
    MapProjection p;
    p.planet = true;
    p.radius = radius;
    const double len = std::sqrt(x * x + y * y + z * z);
    p.c[0] = x / len, p.c[1] = y / len, p.c[2] = z / len;
    // Any tangent pair: the renderer reads it from the header.
    const double ref[3] = {std::abs(p.c[1]) < 0.9 ? 0.0 : 1.0, std::abs(p.c[1]) < 0.9 ? 1.0 : 0.0, 0.0};
    double a[3] = {ref[1] * p.c[2] - ref[2] * p.c[1], ref[2] * p.c[0] - ref[0] * p.c[2],
                   ref[0] * p.c[1] - ref[1] * p.c[0]};
    const double al = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    for (double& v : a) v /= al;
    p.t1[0] = a[0], p.t1[1] = a[1], p.t1[2] = a[2];
    p.t2[0] = p.c[1] * a[2] - p.c[2] * a[1];
    p.t2[1] = p.c[2] * a[0] - p.c[0] * a[2];
    p.t2[2] = p.c[0] * a[1] - p.c[1] * a[0];
    return p;
  }

  // Map metres of a point; false past 60 degrees from the centre, where the
  // projection stretches a column over too many cells.
  bool project(double x, double y, double z, double& u, double& v) const {
    if (!planet) {
      u = x, v = z;
      return true;
    }
    const double w = c[0] * x + c[1] * y + c[2] * z;
    if (!(w > 0.5 * std::sqrt(x * x + y * y + z * z))) return false;
    u = radius * (t1[0] * x + t1[1] * y + t1[2] * z) / w;
    v = radius * (t2[0] * x + t2[1] * y + t2[2] * z) / w;
    return true;
  }
};

i64 floorDiv(i64 a, i64 b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

// The map's per-cell values for one column: the floor and surface of its top
// two water layers, highest first, -FLT_MAX where there is none. Boundary
// layers are the lakes', which draw themselves (the mesh skips them too).
template <class Layers>
void columnMapValues(const Layers& layers, u32 c, double area, double lift, float out[4]) {
  out[0] = out[1] = out[2] = out[3] = -std::numeric_limits<float>::max();
  constexpr float none = -std::numeric_limits<float>::max();
  float best[2] = {none, none}, ground = none;
  for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
    const auto& L = layers[c * LayeredFlow::kMaxLayers + k];
    if (!(L.flags & LayeredFlow::kLayerValid)) break;
    if (L.flags & LayeredFlow::kLayerBoundary) continue;
    const double depth = double(L.waterQ) * LayeredFlow::kQuantum / area;
    if (depth <= 0.005) {
      if (L.ceilY >= LayeredFlow::kSkyCeil) ground = float(double(L.floorY) + lift);
      continue;
    }
    const float floor = float(double(L.floorY) + lift);
    const float surf = float(std::min(double(L.floorY) + depth, double(L.ceilY)) + lift);
    if (floor > best[0]) {
      best[1] = best[0], out[2] = out[0], out[3] = out[1];
      best[0] = floor, out[0] = floor, out[1] = surf;
    } else if (floor > best[1]) {
      best[1] = floor, out[2] = floor, out[3] = surf;
    }
  }
  // Dry ground under the open sky (layered_mesh.comp's kDryGround).
  if (ground == none) return;
  if (best[0] == none) out[0] = 3e38f, out[1] = ground;
  else if (best[1] == none) out[2] = 3e38f, out[3] = ground;
}

} // namespace

VolumeGrid HybridWater::gridLayout(const vec3& focus, u32 limit) const {
  // The map is how the renderer tints what lies behind the water (its
  // floodPath): water outside it draws clear. A 3D box of cells had to span
  // the flood's whole elevation range, so a flood over large relief got
  // cells metres tall and read blocky and dark. Per column, the floor and
  // surface of its water give the depth over any ground exactly, at a cost
  // that does not grow with relief. Cells double up to eight columns before
  // the map is cropped around the eye.
  VolumeGrid g;
  if (!swe_->hasAnyWater()) return g;
  const auto boxes = swe_->cachedWetBoxes();
  if (boxes.empty()) return g;
  const bool planet = swe_->isPlanet();
  const u32 maxAxis = 8 * limit;
  const u64 maxCells = 16ull * limit * limit; // 16 MiB at the default 256

  double loU = 1e30, loV = 1e30, hiU = -1e30, hiV = -1e30;
  const auto extent = [&](const MapProjection& pr) {
    loU = loV = 1e30, hiU = hiV = -1e30;
    bool all = true;
    for (const auto& b : boxes) {
      for (u32 corner = 0; corner < 8; ++corner) {
        double u, v;
        if (!pr.project(b[(corner & 1) ? 3 : 0], b[(corner & 2) ? 4 : 1], b[(corner & 4) ? 5 : 2], u, v)) {
          all = false;
          continue;
        }
        loU = std::min(loU, u), hiU = std::max(hiU, u);
        loV = std::min(loV, v), hiV = std::max(hiV, v);
      }
    }
    return all && hiU >= loU && hiV >= loV;
  };
  const auto fits = [&](double cell) {
    const u64 cx = u64(std::ceil((hiU - loU) / cell)) + 1, cz = u64(std::ceil((hiV - loV) / cell)) + 1;
    return cx <= maxAxis && cz <= maxAxis && cx * cz <= maxCells;
  };
  const double maxCell = 8.0 * set_.spacing;

  MapProjection pr;
  if (planet) {
    // Centred on the water when all of it fits, else under the eye.
    double sx = 0.0, sy = 0.0, sz = 0.0;
    for (const auto& b : boxes) {
      const double cx = 0.5 * (b[0] + b[3]), cy = 0.5 * (b[1] + b[4]), cz = 0.5 * (b[2] + b[5]);
      const double l = std::sqrt(cx * cx + cy * cy + cz * cz);
      if (l > 0.0) sx += cx / l, sy += cy / l, sz += cz / l;
    }
    const double fl = std::sqrt(double(focus.x) * focus.x + double(focus.y) * focus.y + double(focus.z) * focus.z);
    const bool water = sx * sx + sy * sy + sz * sz > 1e-12;
    if (!water && !(fl > 0.0)) return g;
    pr = water ? MapProjection::around(sx, sy, sz, swe_->settings().planetRadius)
               : MapProjection::around(focus.x, focus.y, focus.z, swe_->settings().planetRadius);
    if (!extent(pr) || !fits(maxCell)) {
      if (fl > 0.0) pr = MapProjection::around(focus.x, focus.y, focus.z, swe_->settings().planetRadius);
      if (!extent(pr)) return g; // nothing within 60 degrees of the eye
    }
  } else if (!extent(pr)) {
    return g;
  }
  double fu = 0.0, fv = 0.0;
  if (!pr.project(focus.x, focus.y, focus.z, fu, fv)) fu = 0.5 * (loU + hiU), fv = 0.5 * (loV + hiV);

  double h = set_.spacing;
  u32 shift = 0;
  while (!fits(h) && shift < 3) h *= 2.0, ++shift;

  const auto clampAxis = [&](double lo, double hi, double centre) -> std::pair<i64, u32> {
    i64 c0 = i64(std::floor(lo / h));
    const i64 c1 = i64(std::floor(hi / h)) + 1;
    u32 n = u32(std::max<i64>(4, c1 - c0));
    if (n > maxAxis) {
      c0 = i64(std::floor(centre / h)) - i64(maxAxis / 2);
      n = maxAxis;
    }
    return {c0, n};
  };
  auto [ox, nx] = clampAxis(loU, hiU, fu);
  auto [oz, nz] = clampAxis(loV, hiV, fv);
  // A cropped axis can leave the other too long for the budget.
  if (u64(nx) * nz > maxCells) {
    const u32 cap = u32(maxCells / nx);
    oz = i64(std::floor(fv / h)) - i64(cap / 2);
    nz = cap;
  }

  g.map = true;
  g.origin = {ox, 0, oz};
  g.cells = {nx, 0, nz};
  g.cell = h;
  g.shift = shift;
  g.tiles = 0;
  g.width = 4 * nx;
  g.height = nz + 1;
  g.header[0] = planet ? 2.0f : 1.0f;
  for (int i = 0; i < 3; ++i) {
    g.header[1 + i] = float(pr.c[i]);
    g.header[4 + i] = float(pr.t1[i] * pr.radius);
    g.header[7 + i] = float(pr.t2[i] * pr.radius);
  }
  return g;
}

VolumeGrid HybridWater::buildGrid(const vec3& focus, u32 limit) const {
  // The GPU's fill (layered_mesh.comp's mapTile) on the CPU: each column
  // writes the cells whose centres its footprint holds, so every cell has
  // one writer, coarse cells and coarse tiles alike.
  VolumeGrid g = gridLayout(focus, limit);
  if (!g.width) return g;
  g.rgba.resize(size_t(g.width) * size_t(g.height) * 4);
  float* cells = reinterpret_cast<float*>(g.rgba.data());
  std::fill(cells, cells + size_t(g.width) * g.height, -std::numeric_limits<float>::max());
  std::fill(cells, cells + g.width, 0.0f);
  std::memcpy(cells, g.header.data(), sizeof(g.header));
  float* data = cells + g.width;
  const i64 ox = g.origin[0], oz = g.origin[2];
  const i64 nx = g.cells[0], nz = g.cells[2];
  const u32 shift = g.shift;
  const double h = g.cell;
  const bool planet = swe_->isPlanet();
  const double radius = swe_->settings().planetRadius;
  MapProjection pr;
  if (planet) {
    pr.planet = true;
    pr.radius = radius;
    for (int i = 0; i < 3; ++i) {
      pr.c[i] = g.header[1 + i];
      pr.t1[i] = g.header[4 + i] / radius;
      pr.t2[i] = g.header[7 + i] / radius;
    }
  }
  const i32 faceCells = i32(swe_->settings().planetFaceTiles * u32(LayeredFlow::kTileSide));

  swe_->syncWetTiles();
  std::vector<LayeredFlow::MeshTileView> wet;
  swe_->forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
    if (v.hasWater) wet.push_back(v);
  }, false);

  parallelFor(wet.size(), [&](size_t ti) {
    const auto& v = wet[ti];
    for (i32 lz = 0; lz < LayeredFlow::kTileSide; ++lz) {
      for (i32 lx = 0; lx < LayeredFlow::kTileSide; ++lx) {
        const u32 c = u32(lz * LayeredFlow::kTileSide + lx);
        float values[4];
        columnMapValues(*v.layers, c, double((*v.area)[c]), planet ? radius : 0.0, values);
        const auto put = [&](i64 ix, i64 iz) {
          std::memcpy(data + size_t(iz) * size_t(4 * nx) + size_t(4 * ix), values, sizeof(values));
        };
        if (!planet) {
          // In half columns: the footprint [a, b) and cell centres, exactly.
          const i64 gx = i64(v.key.tx) * LayeredFlow::kTileSide + lx;
          const i64 gz = i64(v.key.tz) * LayeredFlow::kTileSide + lz;
          const i64 half = i64(1) << shift, step = i64(2) << shift;
          const i64 ax = (2 * gx) << v.key.level, bx = (2 * gx + 2) << v.key.level;
          const i64 az = (2 * gz) << v.key.level, bz = (2 * gz + 2) << v.key.level;
          const i64 x0 = std::max<i64>(0, floorDiv(ax - half + step - 1, step) - ox);
          const i64 x1 = std::min<i64>(nx, floorDiv(bx - half + step - 1, step) - ox);
          const i64 z0 = std::max<i64>(0, floorDiv(az - half + step - 1, step) - oz);
          const i64 z1 = std::min<i64>(nz, floorDiv(bz - half + step - 1, step) - oz);
          for (i64 iz = z0; iz < z1; ++iz)
            for (i64 ix = x0; ix < x1; ++ix) put(ix, iz);
          continue;
        }
        // Planet: the cells around the column's corners, each kept if the
        // cube-face cell its centre lies in is this column.
        double lo[2] = {1e30, 1e30}, hi[2] = {-1e30, -1e30};
        bool behind = false;
        for (u32 corner = 0; corner < 4; ++corner) {
          vec3 datum, up;
          swe_->columnRay(v.key, double(lx + i32(corner & 1)), double(lz + i32(corner >> 1)), datum, up);
          double u, w;
          if (!pr.project(up.x, up.y, up.z, u, w)) {
            behind = true;
            break;
          }
          lo[0] = std::min(lo[0], u), hi[0] = std::max(hi[0], u);
          lo[1] = std::min(lo[1], w), hi[1] = std::max(hi[1], w);
        }
        if (behind) continue;
        const i64 x0 = std::max<i64>(0, i64(std::floor(lo[0] / h - 0.5)) - ox);
        const i64 x1 = std::min<i64>(nx, i64(std::floor(hi[0] / h - 0.5)) + 2 - ox);
        const i64 z0 = std::max<i64>(0, i64(std::floor(lo[1] / h - 0.5)) - oz);
        const i64 z1 = std::min<i64>(nz, i64(std::floor(hi[1] / h - 0.5)) + 2 - oz);
        if (x1 - x0 > 32 || z1 - z0 > 32) continue; // a column across the horizon
        const i32 gx = v.key.tx * LayeredFlow::kTileSide + lx, gz = v.key.tz * LayeredFlow::kTileSide + lz;
        for (i64 iz = z0; iz < z1; ++iz) {
          for (i64 ix = x0; ix < x1; ++ix) {
            const double a = (double(ox + ix) + 0.5) * h / radius, b = (double(oz + iz) + 0.5) * h / radius;
            const double d[3] = {pr.c[0] + a * pr.t1[0] + b * pr.t2[0], pr.c[1] + a * pr.t1[1] + b * pr.t2[1],
                                 pr.c[2] + a * pr.t1[2] + b * pr.t2[2]};
            u32 axis = 0;
            if (std::abs(d[1]) > std::abs(d[axis])) axis = 1;
            if (std::abs(d[2]) > std::abs(d[axis])) axis = 2;
            const i32 face = i32(axis * 2u + (d[axis] < 0.0 ? 1u : 0u));
            if (face != v.key.face) continue;
            const double m = std::abs(d[axis]);
            const double fu = std::clamp(d[(axis + 1) % 3] / m, -1.0, 1.0);
            const double fv = std::clamp(d[(axis + 2) % 3] / m, -1.0, 1.0);
            const i32 cx = std::clamp(i32(std::floor((fu + 1.0) * 0.5 * double(faceCells))), 0, faceCells - 1);
            const i32 cz = std::clamp(i32(std::floor((fv + 1.0) * 0.5 * double(faceCells))), 0, faceCells - 1);
            if (cx == gx && cz == gz) put(ix, iz);
          }
        }
      }
    }
  });
  return g;
}

std::vector<std::array<float, 6>> HybridWater::wetBoxes() const {
  // Uses cached tile bounds directly: zero GPU downloads!
  return swe_->cachedWetBoxes();
}

void HybridWater::evict() {
  // The splash solver is bounded and keeps its storage; with particles in
  // flight the flood is not still, and the caller does not page it out.
  swe_->evict();
  if (gpuSwe_) gpuSwe_->releaseStorage();
  meshCache_.clear();
  meshCache_.shrink_to_fit();
  splashLo_ = vec3(1e30f);
  splashHi_ = vec3(-1e30f);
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
  w.put(snap.dispersedQ);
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
  snap.dispersedQ = r.get<u64>();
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

  if (mpm_) mpm_->clearParticles();
  respawn(std::move(parts));
}

void HybridWater::respawn(std::vector<GpuMpmSplash::Particle> parts) {
  if (parts.empty()) return;
  if (!mpm_) {
    // CPU-only fallback: deposit restored MPM particles into 2.5D SWE (exact conservation!).
    for (const auto& p : parts) swe_->depositFromMpm3D(p.pos, p.vel, p.waterQ);
    return;
  }
  vec3 lo(1e9f), hi(-1e9f);
  for (const auto& p : parts) {
    lo = hlslpp::min(lo, p.pos);
    hi = hlslpp::max(hi, p.pos);
  }
  centreSplashOn(0.5f * (lo + hi));
  noteSplash(lo, hi);
  // spawnParticles keeps only what fits under the cap. A save made with a
  // larger cap would otherwise lose the rest: land it in the 2.5D water.
  const size_t fits = std::min<size_t>(parts.size(), mpm_->freeSlots());
  for (size_t i = fits; i < parts.size(); ++i) swe_->depositFromMpm3D(parts[i].pos, parts[i].vel, parts[i].waterQ);
  parts.resize(fits);
  if (parts.empty()) return;
  if (splashed_) mpm_->ensureSdfAround(splashed_, parts);
  mpm_->spawnParticles(parts);
}

void HybridWater::moveTo(const ComputeContext* ctx) {
  std::vector<GpuMpmSplash::Particle> parts;
  if (mpm_ && mpm_->particleCount() > 0) parts = mpm_->downloadParticles();
  swe_->useGpu(nullptr); // reads the tiles back from the device being left
  mpm_.reset();
  gpuSwe_.reset();
  initGpu(ctx);
  if (mpm_) {
    mpm_->setDensityFn(splashed_);
    mpm_->setThinWalls(solids_ != nullptr);
  }
  respawn(std::move(parts));
}

} // namespace cms
