#include "voxel/cms/layered_flow.hpp"
#include "voxel/cms/gpu_layered_flow.hpp"
#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace cms {
namespace {

constexpr i64 kCoordBias = i64(1) << 20;

// Cube-sphere solid-angle footprint for a single cell (face, ix, iz) on a grid
// of `n` cells per face edge, matching water_lattice.hpp's exact formula.
double cubeSphereCellArea(u32 n, i32 ix, i32 iz, double radius) {
  const auto integral = [](double u, double v) {
    return std::atan2(u * v, std::sqrt(1.0 + u * u + v * v));
  };
  const double step = 2.0 / double(n);
  const double l = -1.0 + double(ix) * step;
  const double r = l + step;
  const double b = -1.0 + double(iz) * step;
  const double a = b + step;
  const double omega = integral(r, a) - integral(l, a) - integral(r, b) + integral(l, b);
  return omega * radius * radius;
}

} // namespace

double LayeredFlow::effectiveAlpha(double openH, double alpha, double gravity, double maxWaveSpeed) {
  const double a = std::max(alpha, 1e-4);
  if (!(maxWaveSpeed > 0.0) || !(openH > 0.0)) return a;
  // Keep c_p = sqrt(g * openH / alpha_eff) <= 0.85 * maxWaveSpeed so tall flooded
  // caves (>25 m) stay strictly within kMaxSubsteps CFL without blowing up.
  const double cLimit = 0.85 * maxWaveSpeed;
  const double aFloor = (gravity * openH) / (cLimit * cLimit);
  return std::max(a, aFloor);
}

double LayeredFlow::computeHead(float floorY, float ceilY, double depth, double alpha, double delta,
                                double gravity, double maxWaveSpeed) {
  if (ceilY >= kSkyCeil * 0.5f) return double(floorY) + depth;
  const double openH = std::max(0.0, double(ceilY) - double(floorY));
  if (depth <= openH) return double(floorY) + depth;
  const double aEff = effectiveAlpha(openH, alpha, gravity, maxWaveSpeed);
  const double invA = 1.0 / aEff;
  const double d = std::max(delta, 1e-4);
  const double over = depth - openH;
  if (over < d) {
    // Smooth C^1 quadratic ramp of slope from 1 at ceilY to 1/aEff at ceilY + delta.
    const double t = over / d;
    return double(ceilY) + d * (t + 0.5 * (invA - 1.0) * t * t);
  }
  return double(ceilY) + d * 0.5 * (1.0 + invA) + (over - d) * invA;
}

LayeredFlow::LayeredFlow(DensityFn density, Settings settings)
    : density_(std::move(density)), set_(settings) {
  if (!density_ || !(set_.spacing > 0.0) || !(set_.tick > 0.0) || !(set_.cfl > 0.0))
    throw std::invalid_argument("LayeredFlow: invalid settings");
}

LayeredFlow::LayeredFlow(ColumnFn columns, Settings settings)
    : columnFn_(std::move(columns)), set_(settings) {
  if (!columnFn_ || !(set_.spacing > 0.0) || !(set_.tick > 0.0) || !(set_.cfl > 0.0))
    throw std::invalid_argument("LayeredFlow: invalid settings");
}

u64 LayeredFlow::packKey(const TileKey& k) {
  // 3 bits face, 3 bits level, 29 bits tx, 29 bits tz.
  const u64 f = u64(k.face & 7);
  const u64 l = u64(k.level & 7);
  const u64 x = u64(i64(k.tx) + kCoordBias) & ((u64(1) << 29) - 1);
  const u64 z = u64(i64(k.tz) + kCoordBias) & ((u64(1) << 29) - 1);
  return (f << 61) | (l << 58) | (x << 29) | z;
}

u32 LayeredFlow::findTile(const TileKey& k) const {
  const auto it = tileIndex_.find(packKey(k));
  return it == tileIndex_.end() ? kNone : it->second;
}

u32 LayeredFlow::ensureTile(const TileKey& k, bool extractNow) {
  if (const u32 id = findTile(k); id != kNone) return id;
  const u32 id = u32(tiles_.size());
  auto& t = tiles_.emplace_back();
  t.key = k;
  t.spacing = set_.spacing * double(1u << k.level);
  if (set_.planet && set_.planetRadius > 0.0 && set_.planetFaceTiles > 0) {
    const u32 cellsPerEdge = set_.planetFaceTiles * u32(kTileSide);
    double sumArea = 0.0;
    for (i32 lz = 0; lz < kTileSide; ++lz)
      for (i32 lx = 0; lx < kTileSide; ++lx) {
        const double a = cubeSphereCellArea(cellsPerEdge, k.tx * kTileSide + lx, k.tz * kTileSide + lz,
                                            set_.planetRadius);
        t.area[colIdx(lx, lz)] = float(a);
        sumArea += a;
      }
    t.colArea = sumArea / double(kTileCols);
  } else {
    t.colArea = t.spacing * t.spacing;
    t.area.fill(float(t.colArea));
  }
  tileIndex_.emplace(packKey(k), id);
  linkNeighbors(id);
  if (extractNow) {
    extractColumns(t);
    rebuildBoundary(id);
    rebuildPortals(id);
    // Also rebuild neighbor portals on -X and -Z edges pointing into this new tile.
    if (t.near[1] != kNone) rebuildPortals(t.near[1]);
    if (t.near[3] != kNone) rebuildPortals(t.near[3]);
  }
  return id;
}

void LayeredFlow::linkNeighbors(u32 id) {
  auto& t = tiles_[id];
  constexpr i32 dx[4] = {1, -1, 0, 0};
  constexpr i32 dz[4] = {0, 0, 1, -1};
  constexpr u32 opp[4] = {1, 0, 3, 2};
  for (u32 s = 0; s < 4; ++s) {
    TileKey nk = t.key;
    nk.tx += dx[s];
    nk.tz += dz[s];
    if (set_.planet && set_.planetFaceTiles > 0) {
      // Flat within a cube face for now; cross-face seam routing lands in H4.
      if (nk.tx < 0 || nk.tz < 0 || nk.tx >= i32(set_.planetFaceTiles) || nk.tz >= i32(set_.planetFaceTiles))
        continue;
    }
    const u32 nb = findTile(nk);
    if (nb == kNone) continue;
    t.near[s] = nb;
    tiles_[nb].near[opp[s]] = id;
    tiles_[nb].dirtyGeo = true;
  }
}

void LayeredFlow::extractColumns(Tile& t) {
  const double h = t.spacing;
  const double ox = double(t.key.tx * kTileSide) * h;
  const double oz = double(t.key.tz * kTileSide) * h;

  t.hasRoofed = false;
  for (i32 lz = 0; lz < kTileSide; ++lz) {
    for (i32 lx = 0; lx < kTileSide; ++lx) {
      const u32 c = colIdx(lx, lz);
      Interval ivs[kMaxLayers];
      u32 count = 0;

      if (columnFn_) {
        count = std::min(columnFn_(t.key, lx, lz, ivs), kMaxLayers);
      } else {
        // Adaptive raymarch upward from scanMinY to scanMaxY through DensityFn
        // (negative = rock, positive = open air).
        const float cx = float(ox + (double(lx) + 0.5) * h);
        const float cz = float(oz + (double(lz) + 0.5) * h);
        const double step = std::max(set_.scanStep, 0.05);
        double y = set_.scanMinY;
        float prevD = density_(vec3(cx, float(y), cz));
        bool inOpen = prevD > 0.0f;
        float curFloor = float(y);

        while (y < set_.scanMaxY) {
          // Safe adaptive step using Lipschitz-1 bound when far from surface.
          const double jump = std::max(step, std::min(double(std::abs(prevD)) * 0.85, 8.0 * step));
          const double ny = std::min(y + jump, set_.scanMaxY);
          const float curD = density_(vec3(cx, float(ny), cz));

          if (!inOpen && curD > 0.0f) {
            // Rock -> air crossing: refine floor linearly.
            const float frac = prevD < curD ? (-prevD) / (curD - prevD) : 0.5f;
            curFloor = float(y + (ny - y) * double(std::clamp(frac, 0.0f, 1.0f)));
            inOpen = true;
          } else if (inOpen && curD <= 0.0f) {
            // Air -> rock crossing: refine ceiling linearly.
            const float frac = prevD > curD ? prevD / (prevD - curD) : 0.5f;
            const float curCeil = float(y + (ny - y) * double(std::clamp(frac, 0.0f, 1.0f)));
            if (curCeil - curFloor >= float(set_.minOpening) && count < kMaxLayers)
              ivs[count++] = {curFloor, curCeil};
            inOpen = false;
          }
          y = ny;
          prevD = curD;
        }
        if (inOpen && count < kMaxLayers) {
          // Still open at scanMaxY -> open sky!
          ivs[count++] = {curFloor, kSkyCeil};
        }
      }

      for (u32 k = 0; k < kMaxLayers; ++k) {
        Layer& L = t.layers[c * kMaxLayers + k];
        L = Layer{};
        if (k < count) {
          L.floorY = ivs[k].floorY;
          L.ceilY = ivs[k].ceilY;
          L.head = L.floorY;
          L.prevHead = L.floorY;
          const bool sky = L.ceilY >= kSkyCeil * 0.5f;
          L.flags = kLayerValid | (sky ? kLayerOpenSky : kLayerRoofed);
          t.hasRoofed |= !sky;
        }
      }
    }
  }
  t.dirtyGeo = true;
  t.dirtyState = true;
}

void LayeredFlow::rebuildBoundary(u32 id) {
  auto& t = tiles_[id];
  const bool hadBoundary = t.hasBoundary;
  t.hasBoundary = false;
  bool changed = false;
  const double h = t.spacing;
  const double ox = double(t.key.tx * kTileSide) * h;
  const double oz = double(t.key.tz * kTileSide) * h;

  u64 massQ = 0;
  u32 wetCols = 0;
  for (i32 lz = 0; lz < kTileSide; ++lz) {
    for (i32 lx = 0; lx < kTileSide; ++lx) {
      const u32 c = colIdx(lx, lz);
      const double cx = ox + (double(lx) + 0.5) * h;
      const double cz = oz + (double(lz) + 0.5) * h;
      const auto st = reservoir_ ? reservoir_(cx, cz) : std::optional<Standing>{};
      bool colWet = false;

      for (u32 k = 0; k < kMaxLayers; ++k) {
        Layer& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid)) continue;
        const bool wasBoundary = (L.flags & kLayerBoundary) != 0;
        const bool wantBoundary = st && (L.flags & kLayerOpenSky) &&
                                  double(L.floorY) >= st->floor && double(L.floorY) < st->level;

        if (wantBoundary) {
          // Hand any pre-existing solver water in this layer over to the reservoir
          // so the exact global ledger stays balanced.
          if (!wasBoundary && L.waterQ > 0) {
            exchangeQ_[st->key] -= i64(L.waterQ);
            exchangedQ_ -= i64(L.waterQ);
            changed = true;
          }
          const u64 newTarget = u64(std::llround(std::max(0.0, st->level - double(L.floorY)) *
                                                 double(t.area[c]) / kQuantum));
          if (!wasBoundary || L.reservoirKey != st->key || L.boundaryTargetQ != newTarget ||
              L.boundaryHead != float(st->level)) {
            changed = true;
          }
          L.flags |= kLayerBoundary;
          L.reservoirKey = st->key;
          L.boundaryHead = float(st->level);
          L.boundaryTargetQ = newTarget;
          L.boundaryDeltaQ = 0;
          L.waterQ = newTarget;
          L.head = L.boundaryHead;
          L.prevHead = L.head;
          t.hasBoundary = true;
        } else {
          if (wasBoundary) {
            // Reservoir water belongs to the reservoir, not the solver: clear it
            // when a layer stops being a boundary so no phantom water is created.
            L.flags &= ~kLayerBoundary;
            L.waterQ = 0;
            L.boundaryTargetQ = 0;
            L.boundaryDeltaQ = 0;
            L.head = L.floorY;
            L.prevHead = L.floorY;
            changed = true;
          }
          if (L.waterQ > 0) {
            massQ += L.waterQ;
            colWet = true;
          }
        }
      }
      if (colWet) ++wetCols;
    }
  }
  t.hasWater = massQ > 0;
  t.cachedMassQ = massQ;
  t.cachedWetCols = wetCols;
  if (changed || hadBoundary != t.hasBoundary) {
    t.awake = true;
    t.calmTicks = 0;
    t.dirtyGeo = true;
    t.dirtyState = true;
  }
}

void LayeredFlow::rebuildPortals(u32 id) {
  auto& t = tiles_[id];
  const double h = t.spacing;
  const double ox = double(t.key.tx * kTileSide) * h;
  const double oz = double(t.key.tz * kTileSide) * h;

  for (u32 axis = 0; axis < 2; ++axis) {
    for (i32 lz = 0; lz < kTileSide; ++lz) {
      for (i32 lx = 0; lx < kTileSide; ++lx) {
        const u32 cA = colIdx(lx, lz);
        u32 nbTile = id;
        i32 nx = lx + (axis == 0 ? 1 : 0);
        i32 nz = lz + (axis == 1 ? 1 : 0);
        if (nx >= kTileSide) {
          nbTile = t.near[0];
          nx = 0;
        } else if (nz >= kTileSide) {
          nbTile = t.near[2];
          nz = 0;
        }

        Portal* out = &t.portals[(axis * kTileCols + cA) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) out[p] = Portal{};
        if (nbTile == kNone) continue;

        const auto& tB = tiles_[nbTile];
        const u32 cB = colIdx(nx, nz);

        // Merge-walk the two sorted vertical interval lists (O(K)).
        u32 pCount = 0;
        u32 ia = 0, ib = 0;
        while (ia < kMaxLayers && ib < kMaxLayers && pCount < kMaxPortals) {
          const Layer& LA = t.layers[cA * kMaxLayers + ia];
          const Layer& LB = tB.layers[cB * kMaxLayers + ib];
          if (!(LA.flags & kLayerValid)) break;
          if (!(LB.flags & kLayerValid)) break;

          const float sill = std::max(LA.floorY, LB.floorY);
          const float lintel = std::min(LA.ceilY, LB.ceilY);
          if (lintel - sill >= float(set_.minOpening)) {
            float aperture = 1.0f;
            if (density_) {
              // Sample shared face between A and B to catch thin walls/doors.
              const double fx = ox + (double(lx) + (axis == 0 ? 1.0 : 0.5)) * h;
              const double fz = oz + (double(lz) + (axis == 1 ? 1.0 : 0.5)) * h;
              const float topSample = lintel < kSkyCeil * 0.5f ? lintel : sill + float(2.0 * h);
              const float span = std::max(topSample - sill, float(set_.minOpening));
              u32 openHits = 0;
              constexpr double off[2] = {-0.25, 0.25};
              constexpr float yf[2] = {0.25f, 0.75f};
              for (float fy : yf) {
                for (double fo : off) {
                  const double sx = fx + (axis == 1 ? fo * h : 0.0);
                  const double sz = fz + (axis == 0 ? fo * h : 0.0);
                  const float sy = sill + fy * span;
                  if (density_(vec3(float(sx), sy, float(sz))) > 0.0f) ++openHits;
                }
              }
              aperture = float(openHits) * 0.25f;
            }
            if (aperture > 0.0f) {
              Portal& P = out[pCount++];
              P.layerA = u8(ia);
              P.layerB = u8(ib);
              P.flags = kPortalValid;
              P.sillY = sill;
              P.lintelY = lintel;
              P.aperture = aperture;
              P.fluxQ = 0.0f;
            }
          }

          if (LA.ceilY < LB.ceilY) ++ia;
          else ++ib;
        }
      }
    }
  }
  t.dirtyGeo = true;
  t.dirtyFlux = true;
}

void LayeredFlow::activateBox(double loX, double loZ, double hiX, double hiZ) {
  if (gpu_) syncToCpu();
  const double span = double(kTileSide) * set_.spacing;
  const i32 tx0 = i32(std::floor(loX / span));
  const i32 tz0 = i32(std::floor(loZ / span));
  const i32 tx1 = i32(std::floor(hiX / span));
  const i32 tz1 = i32(std::floor(hiZ / span));
  std::vector<u32> created;
  for (i32 tz = tz0; tz <= tz1; ++tz)
    for (i32 tx = tx0; tx <= tx1; ++tx) {
      const TileKey k{0, tx, tz, 0};
      if (findTile(k) == kNone) created.push_back(ensureTile(k, false));
    }
  if (created.empty()) return;
  parallelFor(created.size(), [&](size_t i) {
    extractColumns(tiles_[created[i]]);
    rebuildBoundary(created[i]);
  });
  // Rebuild portals for created tiles and their -X/-Z neighbors.
  std::vector<u32> portalTiles = created;
  for (u32 id : created) {
    if (tiles_[id].near[1] != kNone) portalTiles.push_back(tiles_[id].near[1]);
    if (tiles_[id].near[3] != kNone) portalTiles.push_back(tiles_[id].near[3]);
  }
  std::sort(portalTiles.begin(), portalTiles.end());
  portalTiles.erase(std::unique(portalTiles.begin(), portalTiles.end()), portalTiles.end());
  parallelFor(portalTiles.size(), [&](size_t i) { rebuildPortals(portalTiles[i]); });
}

double LayeredFlow::fillBox(const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  if (gpu_) syncToCpu();
  activateBox(lo[0], lo[2], hi[0], hi[2]);
  const double h = set_.spacing;
  const i32 x0 = i32(std::floor(lo[0] / h));
  const i32 z0 = i32(std::floor(lo[2] / h));
  const i32 x1 = i32(std::ceil(hi[0] / h)) - 1;
  const i32 z1 = i32(std::ceil(hi[2] / h)) - 1;
  u64 totalQ = 0;

  for (i32 gz = z0; gz <= z1; ++gz) {
    for (i32 gx = x0; gx <= x1; ++gx) {
      const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
      const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
      const i32 lx = gx - tx * kTileSide;
      const i32 lz = gz - tz * kTileSide;
      const u32 tid = ensureTile({0, tx, tz, 0}, true);
      auto& t = tiles_[tid];
      const u32 c = colIdx(lx, lz);
      const double area = double(t.area[c]);

      for (u32 k = 0; k < kMaxLayers; ++k) {
        Layer& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid) || (L.flags & kLayerBoundary)) continue;
        // Fill the portion of [lo[1], hi[1]] that overlaps [floorY, ceilY].
        const double bot = std::max(double(L.floorY), lo[1]);
        const double top = std::min(double(L.ceilY), hi[1]);
        if (top <= bot) continue;
        const double curDepth = double(L.waterQ) * kQuantum / area;
        const double targetDepth = std::max(curDepth, top - double(L.floorY));
        const double addDepth = targetDepth - curDepth;
        if (addDepth <= 0.0) continue;
        const u64 addQ = u64(std::llround(addDepth * area / kQuantum));
        if (!addQ) continue;
        const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
        L.waterQ += addQ;
        L.head = float(computeHead(L.floorY, L.ceilY, double(L.waterQ) * kQuantum / area,
                                   set_.preissmannAlpha, set_.preissmannDelta, set_.gravity, maxWave));
        L.prevHead = L.head;
        totalQ += addQ;
        t.hasWater = true;
        t.awake = true;
        t.calmTicks = 0;
        t.dirtyState = true;
        t.dirtyFlux = true;
      }
    }
  }
  addedQ_ += totalQ;
  return double(totalQ) * kQuantum;
}

double LayeredFlow::addVolume(const TileKey& key, i32 lx, i32 lz, u32 layerIdx, double cubicMetres) {
  if (cubicMetres <= 0.0 || lx < 0 || lx >= kTileSide || lz < 0 || lz >= kTileSide || layerIdx >= kMaxLayers)
    return 0.0;
  if (gpu_) syncToCpu();
  const u32 tid = ensureTile(key, true);
  auto& t = tiles_[tid];
  const u32 c = colIdx(lx, lz);
  Layer& L = t.layers[c * kMaxLayers + layerIdx];
  if (!(L.flags & kLayerValid) || (L.flags & kLayerBoundary)) return 0.0;
  const u64 addQ = u64(std::llround(cubicMetres / kQuantum));
  const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
  L.waterQ += addQ;
  const double d = double(L.waterQ) * kQuantum / double(t.area[c]);
  L.head = float(computeHead(L.floorY, L.ceilY, d, set_.preissmannAlpha, set_.preissmannDelta,
                             set_.gravity, maxWave));
  L.prevHead = L.head;
  t.hasWater = true;
  t.awake = true;
  t.calmTicks = 0;
  t.dirtyState = true;
  t.dirtyFlux = true;
  addedQ_ += addQ;
  return double(addQ) * kQuantum;
}

void LayeredFlow::setDensity(DensityFn density, const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  if (gpu_) syncToCpu();
  density_ = std::move(density);
  const double span = double(kTileSide) * set_.spacing;
  const i32 tx0 = i32(std::floor(lo[0] / span)) - 1;
  const i32 tz0 = i32(std::floor(lo[2] / span)) - 1;
  const i32 tx1 = i32(std::floor(hi[0] / span)) + 1;
  const i32 tz1 = i32(std::floor(hi[2] / span)) + 1;

  std::vector<u32> affected;
  for (i32 tz = tz0; tz <= tz1; ++tz)
    for (i32 tx = tx0; tx <= tx1; ++tx)
      if (const u32 id = findTile({0, tx, tz, 0}); id != kNone) affected.push_back(id);

  for (u32 id : affected) {
    auto& t = tiles_[id];
    // Snapshot existing water before re-extracting geometry.
    struct Saved {
      float floorY, ceilY;
      u64 waterQ;
      bool valid, boundary;
    };
    std::array<Saved, kTileCols * kMaxLayers> old{};
    for (u32 i = 0; i < kTileCols * kMaxLayers; ++i) {
      const auto& L = t.layers[i];
      old[i] = {L.floorY, L.ceilY, L.waterQ, (L.flags & kLayerValid) != 0, (L.flags & kLayerBoundary) != 0};
    }

    extractColumns(t);
    rebuildBoundary(id);

    // Conservatively remap old non-boundary water onto overlapping new intervals.
    for (u32 c = 0; c < kTileCols; ++c) {
      for (u32 ok = 0; ok < kMaxLayers; ++ok) {
        const auto& s = old[c * kMaxLayers + ok];
        if (!s.valid || s.boundary || s.waterQ == 0) continue;

        u32 bestK = kMaxLayers;
        float bestOverlap = -1.0f;
        for (u32 nk = 0; nk < kMaxLayers; ++nk) {
          const auto& L = t.layers[c * kMaxLayers + nk];
          if (!(L.flags & kLayerValid) || (L.flags & kLayerBoundary)) continue;
          const float ov = std::min(s.ceilY, L.ceilY) - std::max(s.floorY, L.floorY);
          if (ov > bestOverlap) {
            bestOverlap = ov;
            bestK = nk;
          }
        }
        if (bestK < kMaxLayers) {
          t.layers[c * kMaxLayers + bestK].waterQ += s.waterQ;
        } else {
          // Column closed by rock: displace into nearest open column in tile, else pending_.
          const i32 lx = i32(c % kTileSide), lz = i32(c / kTileSide);
          bool placed = false;
          for (i32 r = 1; r <= 4 && !placed; ++r) {
            for (i32 dz = -r; dz <= r && !placed; ++dz)
              for (i32 dx = -r; dx <= r && !placed; ++dx) {
                if (std::max(std::abs(dx), std::abs(dz)) != r) continue;
                const i32 nx = lx + dx, nz = lz + dz;
                if (nx < 0 || nx >= kTileSide || nz < 0 || nz >= kTileSide) continue;
                const u32 nc = colIdx(nx, nz);
                for (u32 nk = 0; nk < kMaxLayers; ++nk) {
                  auto& L = t.layers[nc * kMaxLayers + nk];
                  if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary)) {
                    L.waterQ += s.waterQ;
                    placed = true;
                    break;
                  }
                }
              }
          }
          if (!placed) pendingQ_ += s.waterQ;
        }
      }
    }

    t.hasWater = false;
    for (u32 c = 0; c < kTileCols; ++c)
      for (u32 k = 0; k < kMaxLayers; ++k) {
        auto& L = t.layers[c * kMaxLayers + k];
        if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary) && L.waterQ > 0) t.hasWater = true;
      }
    t.awake = true;
    t.calmTicks = 0;
    t.dirtyGeo = true;
    t.dirtyState = true;
    updateHeads(t);
  }

  for (u32 id : affected) {
    rebuildPortals(id);
    if (tiles_[id].near[1] != kNone) rebuildPortals(tiles_[id].near[1]);
    if (tiles_[id].near[3] != kNone) rebuildPortals(tiles_[id].near[3]);
  }
}

void LayeredFlow::setReservoir(ReservoirFn reservoir) {
  if (gpu_) syncToCpu();
  reservoir_ = std::move(reservoir);
  for (u32 id = 0; id < tiles_.size(); ++id) {
    rebuildBoundary(id);
  }
}

void LayeredFlow::useGpu(GpuLayeredFlow* gpu, bool resident) {
  if (gpu_ && gpu_ != gpu) syncToCpu();
  gpu_ = gpu;
  resident_ = gpu && resident;
  summarized_ = false;
  for (auto& t : tiles_) {
    t.dirtyGeo = true;
    t.dirtyState = true;
    t.dirtyFlux = true;
  }
}

void LayeredFlow::syncToCpu() const {
  if (!gpu_ || !summarized_) return;
  std::vector<u32> ids;
  for (u32 id = 0; id < tiles_.size(); ++id)
    if (tiles_[id].deviceOnly) ids.push_back(id);
  if (!ids.empty()) gpu_->download(*this, ids);
  summarized_ = false;
}

void LayeredFlow::ensureHalos() {
  // Ensure every awake wet/boundary tile has its 4 cardinal neighbors allocated,
  // and wake any sleeping neighbor touching water on a shared tile border.
  const u32 initial = u32(tiles_.size());
  std::vector<u32> created;
  constexpr i32 dx[4] = {1, -1, 0, 0};
  constexpr i32 dz[4] = {0, 0, 1, -1};

  for (u32 id = 0; id < initial; ++id) {
    const auto& t = tiles_[id];
    if (!t.awake || (!t.hasWater && !t.hasBoundary)) continue;
    for (u32 s = 0; s < 4; ++s) {
      if (t.near[s] != kNone) {
        auto& nb = tiles_[t.near[s]];
        if (!nb.awake) {
          nb.awake = true;
          nb.calmTicks = 0;
        }
        continue;
      }
      TileKey nk = t.key;
      nk.tx += dx[s];
      nk.tz += dz[s];
      if (set_.planet && set_.planetFaceTiles > 0) {
        if (nk.tx < 0 || nk.tz < 0 || nk.tx >= i32(set_.planetFaceTiles) || nk.tz >= i32(set_.planetFaceTiles))
          continue;
      }
      created.push_back(ensureTile(nk, false));
    }
  }
  if (created.empty()) return;
  parallelFor(created.size(), [&](size_t i) {
    extractColumns(tiles_[created[i]]);
    rebuildBoundary(created[i]);
  });
  std::vector<u32> portalTiles = created;
  for (u32 id : created) {
    tiles_[id].awake = true;
    tiles_[id].calmTicks = 0;
    if (tiles_[id].near[1] != kNone) portalTiles.push_back(tiles_[id].near[1]);
    if (tiles_[id].near[3] != kNone) portalTiles.push_back(tiles_[id].near[3]);
  }
  std::sort(portalTiles.begin(), portalTiles.end());
  portalTiles.erase(std::unique(portalTiles.begin(), portalTiles.end()), portalTiles.end());
  parallelFor(portalTiles.size(), [&](size_t i) { rebuildPortals(portalTiles[i]); });
}

void LayeredFlow::updateHeads(Tile& t) {
  const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
  for (u32 c = 0; c < kTileCols; ++c) {
    const double area = double(t.area[c]);
    for (u32 k = 0; k < kMaxLayers; ++k) {
      Layer& L = t.layers[c * kMaxLayers + k];
      if (!(L.flags & kLayerValid)) continue;
      L.prevHead = L.head;
      if (L.flags & kLayerBoundary) {
        L.head = L.boundaryHead;
        continue;
      }
      const double d = double(L.waterQ) * kQuantum / area;
      L.head = float(computeHead(L.floorY, L.ceilY, d, set_.preissmannAlpha, set_.preissmannDelta,
                                 set_.gravity, maxWave));
    }
  }
}

void LayeredFlow::updateFluxes(u32 id, double dt) {
  auto& t = tiles_[id];
  const double h = t.spacing;
  const double g = set_.gravity;
  const double drag = set_.drag;
  const double manning2 = set_.manning * set_.manning;
  const double dropTh = set_.dropThreshold;
  const double cd = set_.orificeCd;
  const double vmax = set_.speedLimit;

  for (u32 axis = 0; axis < 2; ++axis) {
    for (i32 lz = 0; lz < kTileSide; ++lz) {
      for (i32 lx = 0; lx < kTileSide; ++lx) {
        const u32 cA = colIdx(lx, lz);
        u32 nbTile = id;
        i32 nx = lx + (axis == 0 ? 1 : 0);
        i32 nz = lz + (axis == 1 ? 1 : 0);
        if (nx >= kTileSide) {
          nbTile = t.near[0];
          nx = 0;
        } else if (nz >= kTileSide) {
          nbTile = t.near[2];
          nz = 0;
        }
        if (nbTile == kNone) continue;
        const auto& tB = tiles_[nbTile];
        Portal* ps = &t.portals[(axis * kTileCols + cA) * kMaxPortals];
        if (!tB.awake) {
          for (u32 p = 0; p < kMaxPortals; ++p) ps[p].fluxQ = 0.0f;
          continue;
        }
        const u32 cB = colIdx(nx, nz);
        for (u32 p = 0; p < kMaxPortals; ++p) {
          Portal& P = ps[p];
          if (!(P.flags & kPortalValid)) break;
          const Layer& LA = t.layers[cA * kMaxLayers + P.layerA];
          const Layer& LB = tB.layers[cB * kMaxLayers + P.layerB];

          // Boundary-to-boundary faces stay at rest.
          if ((LA.flags & kLayerBoundary) && (LB.flags & kLayerBoundary)) {
            P.fluxQ = 0.0f;
            continue;
          }

          const double sill = double(P.sillY);
          const double openH = double(P.lintelY) - sill;
          const bool dropB = double(LB.floorY) < sill - dropTh && double(LB.head) < sill - 0.5 * dropTh;
          const bool dropA = double(LA.floorY) < sill - dropTh && double(LA.head) < sill - 0.5 * dropTh;
          P.flags = u8(kPortalValid | (dropA ? kPortalDropA : 0) | (dropB ? kPortalDropB : 0));

          const double hA = dropA ? sill : std::max(double(LA.head), sill);
          const double hB = dropB ? sill : std::max(double(LB.head), sill);
          const double upHead = std::max(hA, hB);
          const double hEff = std::clamp(upHead - sill, 0.0, openH);

          if (hEff <= 1e-6) {
            P.fluxQ = 0.0f;
            continue;
          }

          const double Ap = h * hEff * double(P.aperture);
          const double dH = hA - hB;
          double qStar = double(P.fluxQ) + dt * g * Ap * (dH / h);
          const double vEst = std::abs(qStar) / std::max(Ap, 1e-6);
          const double quadDrag = manning2 * g * vEst / std::pow(std::max(hEff, 0.05), 4.0 / 3.0);
          double qNew = qStar / (1.0 + dt * (drag + quadDrag));

          // Torricelli / orifice speed cap prevents unphysical acceleration on cliffs.
          const double vCap = std::min(vmax, cd * std::sqrt(2.0 * g * std::max(std::abs(dH), hEff)));
          const double qCap = Ap * vCap;
          qNew = std::clamp(qNew, -qCap, qCap);
          P.fluxQ = float(qNew);
        }
      }
    }
  }
}

void LayeredFlow::updateOutScales(u32 id, double dt) {
  auto& t = tiles_[id];
  const double invQ = 1.0 / kQuantum;

  for (i32 lz = 0; lz < kTileSide; ++lz) {
    for (i32 lx = 0; lx < kTileSide; ++lx) {
      const u32 c = colIdx(lx, lz);
      double totalOut[kMaxLayers] = {};

      // +X and +Z outgoing portals owned by this column.
      for (u32 axis = 0; axis < 2; ++axis) {
        u32 nbTile = id;
        if (axis == 0 && lx + 1 >= kTileSide) nbTile = t.near[0];
        else if (axis == 1 && lz + 1 >= kTileSide) nbTile = t.near[2];
        if (nbTile == kNone || !tiles_[nbTile].awake) continue;
        const Portal* ps = &t.portals[(axis * kTileCols + c) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) {
          if (!(ps[p].flags & kPortalValid)) break;
          if (ps[p].fluxQ > 0.0f) totalOut[ps[p].layerA] += double(ps[p].fluxQ) * dt * invQ;
        }
      }
      // -X and -Z outgoing portals owned by the low neighbor column.
      for (u32 axis = 0; axis < 2; ++axis) {
        u32 nbTile = id;
        i32 px = lx - (axis == 0 ? 1 : 0);
        i32 pz = lz - (axis == 1 ? 1 : 0);
        if (px < 0) {
          nbTile = t.near[1];
          px = kTileSide - 1;
        } else if (pz < 0) {
          nbTile = t.near[3];
          pz = kTileSide - 1;
        }
        if (nbTile == kNone || !tiles_[nbTile].awake) continue;
        const auto& tLo = tiles_[nbTile];
        const Portal* ps = &tLo.portals[(axis * kTileCols + colIdx(px, pz)) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) {
          if (!(ps[p].flags & kPortalValid)) break;
          if (ps[p].fluxQ < 0.0f) totalOut[ps[p].layerB] += double(-ps[p].fluxQ) * dt * invQ;
        }
      }

      for (u32 k = 0; k < kMaxLayers; ++k) {
        Layer& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid)) continue;
        if (L.flags & kLayerBoundary) {
          L.outScale = 1.0f;
          continue;
        }
        const double avail = double(L.waterQ);
        const double margin = avail > 1e7 ? (1.0 - 1e-5) : (1.0 - 1e-6);
        L.outScale = totalOut[k] > avail ? float((avail / totalOut[k]) * margin) : 1.0f;
      }
    }
  }
}

void LayeredFlow::advectVolumes(u32 id, double dt) {
  auto& t = tiles_[id];
  const double invQ = 1.0 / kQuantum;
  const double h = t.spacing;
  const double ox = double(t.key.tx * kTileSide) * h;
  const double oz = double(t.key.tz * kTileSide) * h;

  for (i32 lz = 0; lz < kTileSide; ++lz) {
    for (i32 lx = 0; lx < kTileSide; ++lx) {
      const u32 c = colIdx(lx, lz);
      u64 addQ[kMaxLayers] = {};
      u64 subQ[kMaxLayers] = {};

      // +X and +Z portals owned by this column (this column is side A).
      for (u32 axis = 0; axis < 2; ++axis) {
        u32 nbTile = id;
        i32 nx = lx + (axis == 0 ? 1 : 0);
        i32 nz = lz + (axis == 1 ? 1 : 0);
        if (nx >= kTileSide) {
          nbTile = t.near[0];
          nx = 0;
        } else if (nz >= kTileSide) {
          nbTile = t.near[2];
          nz = 0;
        }
        if (nbTile == kNone || !tiles_[nbTile].awake) continue;
        const auto& tB = tiles_[nbTile];
        const u32 cB = colIdx(nx, nz);

        const Portal* ps = &t.portals[(axis * kTileCols + c) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) {
          const Portal& P = ps[p];
          if (!(P.flags & kPortalValid) || P.fluxQ == 0.0f) continue;
          const double units = std::abs(double(P.fluxQ)) * dt * invQ;
          if (P.fluxQ > 0.0f) {
            const u64 paid = u64(std::floor(units * double(t.layers[c * kMaxLayers + P.layerA].outScale)));
            subQ[P.layerA] += paid;
            if (set_.emitDrops && (P.flags & kPortalDropB) && paid > 0) {
              droppedQ_ += paid;
              const float openH = std::min(P.lintelY - P.sillY, 4.0f);
              const float v = float(double(P.fluxQ) / std::max(h * double(std::max(openH, 0.2f)), 0.1));
              drops_.push_back({
                  vec3(float(ox + (lx + (axis == 0 ? 1.0 : 0.5)) * h), P.sillY + 0.5f * std::min(openH, 1.0f),
                       float(oz + (lz + (axis == 1 ? 1.0 : 0.5)) * h)),
                  vec3(axis == 0 ? v : 0.0f, 0.0f, axis == 1 ? v : 0.0f),
                  u32(std::min<u64>(paid, ~u32(0))),
                  (id * 2u * kTileCols + axis * kTileCols + c) * kMaxPortals + p,
              });
            }
          } else {
            const u64 paid = u64(std::floor(units * double(tB.layers[cB * kMaxLayers + P.layerB].outScale)));
            if (!(set_.emitDrops && (P.flags & kPortalDropA))) addQ[P.layerA] += paid;
          }
        }
      }

      // -X and -Z portals owned by the low neighbor column (this column is side B).
      for (u32 axis = 0; axis < 2; ++axis) {
        u32 nbTile = id;
        i32 px = lx - (axis == 0 ? 1 : 0);
        i32 pz = lz - (axis == 1 ? 1 : 0);
        if (px < 0) {
          nbTile = t.near[1];
          px = kTileSide - 1;
        } else if (pz < 0) {
          nbTile = t.near[3];
          pz = kTileSide - 1;
        }
        if (nbTile == kNone || !tiles_[nbTile].awake) continue;
        const auto& tA = tiles_[nbTile];
        const u32 cA = colIdx(px, pz);

        const Portal* ps = &tA.portals[(axis * kTileCols + cA) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) {
          const Portal& P = ps[p];
          if (!(P.flags & kPortalValid) || P.fluxQ == 0.0f) continue;
          const double units = std::abs(double(P.fluxQ)) * dt * invQ;
          if (P.fluxQ > 0.0f) {
            const u64 paid = u64(std::floor(units * double(tA.layers[cA * kMaxLayers + P.layerA].outScale)));
            if (!(set_.emitDrops && (P.flags & kPortalDropB))) addQ[P.layerB] += paid;
          } else {
            const u64 paid = u64(std::floor(units * double(t.layers[c * kMaxLayers + P.layerB].outScale)));
            subQ[P.layerB] += paid;
            if (set_.emitDrops && (P.flags & kPortalDropA) && paid > 0) {
              droppedQ_ += paid;
              const float openH = std::min(P.lintelY - P.sillY, 4.0f);
              const float v = float(double(P.fluxQ) / std::max(h * double(std::max(openH, 0.2f)), 0.1));
              drops_.push_back({
                  vec3(float(ox + (lx + (axis == 0 ? 0.0 : 0.5)) * h), P.sillY + 0.5f * std::min(openH, 1.0f),
                       float(oz + (lz + (axis == 1 ? 0.0 : 0.5)) * h)),
                  vec3(axis == 0 ? v : 0.0f, 0.0f, axis == 1 ? v : 0.0f),
                  u32(std::min<u64>(paid, ~u32(0))),
                  (nbTile * 2u * kTileCols + axis * kTileCols + cA) * kMaxPortals + p,
              });
            }
          }
        }
      }

      for (u32 k = 0; k < kMaxLayers; ++k) {
        Layer& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid)) continue;
        if (L.flags & kLayerBoundary) {
          // Boundary layers have fixed head and unlimited supply (outScale = 1):
          // record exact signed net outflow without clamping at zero.
          L.boundaryDeltaQ += i64(subQ[k]) - i64(addQ[k]);
          L.waterQ = L.boundaryTargetQ;
        } else {
          const u64 total = L.waterQ + addQ[k];
          L.waterQ = total > subQ[k] ? total - subQ[k] : 0;
        }
      }
    }
  }
}

void LayeredFlow::exchangeBoundaries(u32 id) {
  auto& t = tiles_[id];
  if (!t.hasBoundary) return;
  for (u32 c = 0; c < kTileCols; ++c) {
    for (u32 k = 0; k < kMaxLayers; ++k) {
      Layer& L = t.layers[c * kMaxLayers + k];
      if (!(L.flags & kLayerBoundary)) continue;
      // Positive trade: reservoir gave water to the solver.
      if (L.boundaryDeltaQ != 0) {
        exchangeQ_[L.reservoirKey] += L.boundaryDeltaQ;
        exchangedQ_ += L.boundaryDeltaQ;
        L.boundaryDeltaQ = 0;
      }
    }
  }
}

void LayeredFlow::stepCpu(double dt) {
  std::vector<u32> awake;
  awake.reserve(tiles_.size());
  for (u32 id = 0; id < tiles_.size(); ++id)
    if (tiles_[id].awake) awake.push_back(id);
  if (awake.empty()) return;

  parallelFor(awake.size(), [&](size_t i) { updateHeads(tiles_[awake[i]]); });
  parallelFor(awake.size(), [&](size_t i) { updateFluxes(awake[i], dt); });
  parallelFor(awake.size(), [&](size_t i) { updateOutScales(awake[i], dt); });
  if (set_.emitDrops) {
    for (u32 id : awake) advectVolumes(id, dt);
  } else {
    parallelFor(awake.size(), [&](size_t i) { advectVolumes(awake[i], dt); });
  }
  for (u32 id : awake) exchangeBoundaries(id);
}

void LayeredFlow::updateSleepAndStats(u32 substeps) {
  stats_.tiles = tiles_.size();
  stats_.activeTiles = 0;
  stats_.sleepingTiles = 0;
  stats_.wetColumns = 0;
  stats_.substeps = substeps;
  double maxSpeed = 0.0;
  double maxWave = 0.0;

  for (auto& t : tiles_) {
    if (!t.awake) {
      ++stats_.sleepingTiles;
      stats_.wetColumns += t.cachedWetCols;
      continue;
    }
    ++stats_.activeTiles;
    updateHeads(t);
    double maxFlux = 0.0;
    double maxDh = 0.0;
    double maxD = 0.0;
    double maxOpenRoof = 0.0;
    u64 massQ = 0;
    u32 wetCols = 0;

    for (u32 c = 0; c < kTileCols; ++c) {
      bool wet = false;
      for (u32 k = 0; k < kMaxLayers; ++k) {
        const auto& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid)) continue;
        if (!(L.flags & kLayerBoundary)) {
          massQ += L.waterQ;
          if (L.waterQ > 0) {
            wet = true;
            const double d = double(L.waterQ) * kQuantum / double(t.area[c]);
            maxD = std::max(maxD, d);
            if (L.flags & kLayerRoofed) {
              const double oh = double(L.ceilY) - double(L.floorY);
              if (d > oh * 0.85) maxOpenRoof = std::max(maxOpenRoof, oh);
            }
          }
        }
        maxDh = std::max(maxDh, std::abs(double(L.head) - double(L.prevHead)));
      }
      if (wet) ++wetCols;
    }
    for (const auto& P : t.portals) {
      if (!(P.flags & kPortalValid)) continue;
      maxFlux = std::max(maxFlux, std::abs(double(P.fluxQ)));
    }
    const double maxWaveBudget = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
    const double speedEst = maxFlux / std::max(t.spacing * std::max(maxD, 0.25), 0.1);
    maxSpeed = std::max(maxSpeed, speedEst);
    const double cFree = std::sqrt(set_.gravity * std::max(maxD, 0.1));
    const double aEff = effectiveAlpha(maxOpenRoof, set_.preissmannAlpha, set_.gravity, maxWaveBudget);
    const double cPress = maxOpenRoof > 0.0 ? std::sqrt(set_.gravity * maxOpenRoof / aEff) : 0.0;
    maxWave = std::max(maxWave, speedEst + std::max(cFree, cPress));

    t.hasWater = massQ > 0;
    t.cachedMassQ = massQ;
    t.cachedWetCols = wetCols;
    stats_.wetColumns += wetCols;

    if (set_.sleepTicks > 0 && maxFlux < set_.sleepFlux && maxDh < set_.sleepHead) {
      if (++t.calmTicks >= set_.sleepTicks) t.awake = false;
    } else {
      t.calmTicks = 0;
    }
  }
  stats_.maxSpeed = maxSpeed;
  lastWaveSpeed_ = maxWave;
}

void LayeredFlow::advance(u32 ticks) {
  if (!ticks) return;
  if (gpu_) {
    gpu_->advance(*this, ticks);
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  u32 totalSubsteps = 0;

  for (u32 step = 0; step < ticks; ++step) {
    ensureHalos();
    // Estimate max wave speed from current state (including pressurized Preissmann tunnels).
    double cMax = lastWaveSpeed_;
    if (cMax <= 0.0) {
      double maxD = 1.0, maxRoofH = 0.0;
      for (const auto& t : tiles_) {
        if (!t.awake) continue;
        for (u32 c = 0; c < kTileCols; ++c) {
          for (u32 k = 0; k < kMaxLayers; ++k) {
            const auto& L = t.layers[c * kMaxLayers + k];
            if (!(L.flags & kLayerValid)) continue;
            const double d = double(L.waterQ) * kQuantum / double(t.area[c]);
            maxD = std::max(maxD, d);
            if ((L.flags & kLayerRoofed) && (t.hasWater || t.hasBoundary))
              maxRoofH = std::max(maxRoofH, double(L.ceilY) - double(L.floorY));
          }
        }
      }
      const double maxWaveBudget = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
      const double aEff = effectiveAlpha(maxRoofH, set_.preissmannAlpha, set_.gravity, maxWaveBudget);
      cMax = std::max(std::sqrt(set_.gravity * maxD),
                      maxRoofH > 0.0 ? std::sqrt(set_.gravity * maxRoofH / aEff) : 0.0);
    }
    const double dtMax = set_.cfl * set_.spacing / std::max(cMax, 1.0);
    const u32 substeps = std::clamp(u32(std::ceil(set_.tick / dtMax - 1e-9)), 1u, kMaxSubsteps);
    const double dt = set_.tick / double(substeps);
    for (u32 s = 0; s < substeps; ++s) stepCpu(dt);
    totalSubsteps += substeps;
    updateSleepAndStats(substeps);
  }
  stats_.substeps = totalSubsteps;
  stats_.lastTickMs =
      std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count() / float(ticks);
}

u64 LayeredFlow::storedQuanta() const {
  if (summarized_) return gpuStoredQ_;
  u64 total = 0;
  for (const auto& t : tiles_) {
    if (t.deviceOnly) {
      total += t.cachedMassQ;
      continue;
    }
    for (const auto& L : t.layers)
      if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary)) total += L.waterQ;
  }
  return total;
}

double LayeredFlow::stored() const { return double(storedQuanta()) * kQuantum; }

HashMap<u32, double> LayeredFlow::takeExchange() {
  HashMap<u32, double> out;
  for (const auto& [k, q] : exchangeQ_) out.emplace(k, double(q) * kQuantum);
  exchangeQ_.clear();
  return out;
}

std::vector<LayeredFlow::DropEvent> LayeredFlow::takeDropEvents() { return std::exchange(drops_, {}); }

double LayeredFlow::volumeInBox(double loX, double loZ, double hiX, double hiZ) const {
  syncToCpu();
  u64 sumQ = 0;
  for (const auto& t : tiles_) {
    const double h = t.spacing;
    const double ox = double(t.key.tx * kTileSide) * h;
    const double oz = double(t.key.tz * kTileSide) * h;
    for (i32 lz = 0; lz < kTileSide; ++lz) {
      const double cz = oz + (double(lz) + 0.5) * h;
      if (cz < loZ || cz > hiZ) continue;
      for (i32 lx = 0; lx < kTileSide; ++lx) {
        const double cx = ox + (double(lx) + 0.5) * h;
        if (cx < loX || cx > hiX) continue;
        const u32 c = colIdx(lx, lz);
        for (u32 k = 0; k < kMaxLayers; ++k) {
          const auto& L = t.layers[c * kMaxLayers + k];
          if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary)) sumQ += L.waterQ;
        }
      }
    }
  }
  return double(sumQ) * kQuantum;
}

double LayeredFlow::surfaceAt(double x, double z, double nearY) const {
  syncToCpu();
  const double h = set_.spacing;
  const i32 gx = i32(std::floor(x / h));
  const i32 gz = i32(std::floor(z / h));
  const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
  const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
  const u32 tid = findTile({0, tx, tz, 0});
  if (tid == kNone) return 0.0;
  const auto& t = tiles_[tid];
  const u32 c = colIdx(gx - tx * kTileSide, gz - tz * kTileSide);
  double bestDist = 1e30;
  double bestSurf = 0.0;
  for (u32 k = 0; k < kMaxLayers; ++k) {
    const auto& L = t.layers[c * kMaxLayers + k];
    if (!(L.flags & kLayerValid)) continue;
    const double d = double(L.waterQ) * kQuantum / double(t.area[c]);
    const double surf = std::min(double(L.floorY) + d, double(L.ceilY));
    const double dist = std::abs(surf - nearY);
    if (dist < bestDist) {
      bestDist = dist;
      bestSurf = surf;
    }
  }
  return bestSurf;
}

double LayeredFlow::depthAt(double x, double z, u32 layerIdx) const {
  syncToCpu();
  if (layerIdx >= kMaxLayers) return 0.0;
  const double h = set_.spacing;
  const i32 gx = i32(std::floor(x / h));
  const i32 gz = i32(std::floor(z / h));
  const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
  const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
  const u32 tid = findTile({0, tx, tz, 0});
  if (tid == kNone) return 0.0;
  const auto& t = tiles_[tid];
  const u32 c = colIdx(gx - tx * kTileSide, gz - tz * kTileSide);
  const auto& L = t.layers[c * kMaxLayers + layerIdx];
  if (!(L.flags & kLayerValid)) return 0.0;
  return double(L.waterQ) * kQuantum / double(t.area[c]);
}

double LayeredFlow::headAt(double x, double z, u32 layerIdx) const {
  syncToCpu();
  if (layerIdx >= kMaxLayers) return 0.0;
  const double h = set_.spacing;
  const i32 gx = i32(std::floor(x / h));
  const i32 gz = i32(std::floor(z / h));
  const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
  const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
  const u32 tid = findTile({0, tx, tz, 0});
  if (tid == kNone) return 0.0;
  const auto& t = tiles_[tid];
  const u32 c = colIdx(gx - tx * kTileSide, gz - tz * kTileSide);
  const auto& L = t.layers[c * kMaxLayers + layerIdx];
  if (!(L.flags & kLayerValid)) return 0.0;
  return double(L.head);
}

u32 LayeredFlow::layerCountAt(double x, double z) const {
  syncToCpu();
  const double h = set_.spacing;
  const i32 gx = i32(std::floor(x / h));
  const i32 gz = i32(std::floor(z / h));
  const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
  const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
  const u32 tid = findTile({0, tx, tz, 0});
  if (tid == kNone) return 0;
  const auto& t = tiles_[tid];
  const u32 c = colIdx(gx - tx * kTileSide, gz - tz * kTileSide);
  u32 n = 0;
  for (u32 k = 0; k < kMaxLayers; ++k)
    if (t.layers[c * kMaxLayers + k].flags & kLayerValid) ++n;
  return n;
}

} // namespace cms
