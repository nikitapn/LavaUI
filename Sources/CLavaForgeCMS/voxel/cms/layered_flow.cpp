#include "voxel/cms/layered_flow.hpp"
#include "voxel/cms/gpu_layered_flow.hpp"
#include "voxel/cms/parallel.hpp"

#include <algorithm>
#include <bit>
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

// Exact 1-to-1 cube-sphere cross-face cell neighbor across edge `side`:
// side 0 (+u, gx == M-1), 1 (-u, gx == 0), 2 (+v, gz == M-1), 3 (-v, gz == 0).
void crossFaceCell(u32 face, i32 gx, i32 gz, u32 side, u32 M, u32& nbFace, i32& nbGx, i32& nbGz) {
  const u32 axis = face / 2u, a1 = (axis + 1u) % 3u, a2 = (axis + 2u) % 3u;
  const double sign = (face % 2u) ? -1.0 : 1.0;
  const double u = -1.0 + (2.0 * double(gx) + 1.0) / double(M);
  const double v = -1.0 + (2.0 * double(gz) + 1.0) / double(M);
  double c[3]{};
  c[axis] = sign * (1.0 - 1.0 / double(M));
  u32 nbAxis = 0;
  if (side == 0u) {
    nbAxis = a1;
    nbFace = a1 * 2u + 0u;
    c[a1] = 1.0;
    c[a2] = v;
  } else if (side == 1u) {
    nbAxis = a1;
    nbFace = a1 * 2u + 1u;
    c[a1] = -1.0;
    c[a2] = v;
  } else if (side == 2u) {
    nbAxis = a2;
    nbFace = a2 * 2u + 0u;
    c[a2] = 1.0;
    c[a1] = u;
  } else {
    nbAxis = a2;
    nbFace = a2 * 2u + 1u;
    c[a2] = -1.0;
    c[a1] = u;
  }
  const u32 nbA1 = (nbAxis + 1u) % 3u, nbA2 = (nbAxis + 2u) % 3u;
  nbGx = std::clamp(i32(std::floor((c[nbA1] + 1.0) * 0.5 * double(M))), 0, i32(M) - 1);
  nbGz = std::clamp(i32(std::floor((c[nbA2] + 1.0) * 0.5 * double(M))), 0, i32(M) - 1);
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

void LayeredFlow::initPlanetGrid() {
  if (set_.planet && set_.planetRadius > 0.0 && set_.planetFaceTiles == 0) {
    // Mean cube-sphere face arc width is sqrt(4*pi/6) * R ~= 1.4472 * R.
    const double faceArc = 1.4472025 * set_.planetRadius;
    set_.planetFaceTiles = std::max(1u, u32(std::ceil(faceArc / (set_.spacing * double(kTileSide)))));
  }
  if (isPlanet() && set_.planetFaceTiles <= 1024u) {
    // Dense 6*F*F tile directory: O(1) indexed lookup on planets with zero hashing.
    planetTileDir_.assign(size_t(6) * set_.planetFaceTiles * set_.planetFaceTiles, kNone);
  }
}

LayeredFlow::LayeredFlow(DensityFn density, Settings settings)
    : density_(std::move(density)), set_(settings) {
  if (!density_ || !(set_.spacing > 0.0) || !(set_.tick > 0.0) || !(set_.cfl > 0.0))
    throw std::invalid_argument("LayeredFlow: invalid settings");
  initPlanetGrid();
}

LayeredFlow::LayeredFlow(ColumnFn columns, Settings settings)
    : columnFn_(std::move(columns)), set_(settings) {
  if (!columnFn_ || !(set_.spacing > 0.0) || !(set_.tick > 0.0) || !(set_.cfl > 0.0))
    throw std::invalid_argument("LayeredFlow: invalid settings");
  initPlanetGrid();
}

static bool planetary(const LayeredFlow::Settings& s) { return s.planet && s.planetRadius > 0.0 && s.planetFaceTiles > 0; }

void LayeredFlow::columnRay(const TileKey& tk, double lxFrac, double lzFrac, vec3& datumPos, vec3& upDir) const {
  ray(set_, tk, lxFrac, lzFrac, datumPos, upDir);
}

void LayeredFlow::ray(const Settings& set, const TileKey& tk, double lxFrac, double lzFrac, vec3& datumPos, vec3& upDir) {
  if (!planetary(set)) {
    const double h = set.spacing * double(1u << tk.level);
    const double x = (double(tk.tx * kTileSide) + lxFrac) * h;
    const double z = (double(tk.tz * kTileSide) + lzFrac) * h;
    datumPos = vec3(float(x), 0.0f, float(z));
    upDir = vec3(0.0f, 1.0f, 0.0f);
    return;
  }
  const u32 cellsPerEdge = set.planetFaceTiles * u32(kTileSide);
  const double step = 2.0 / double(cellsPerEdge);
  const double u = std::clamp(-1.0 + (double(tk.tx * kTileSide) + lxFrac) * step, -1.0, 1.0);
  const double v = std::clamp(-1.0 + (double(tk.tz * kTileSide) + lzFrac) * step, -1.0, 1.0);
  const u32 face = u32(std::clamp(tk.face, 0, 5));
  double d[3];
  d[face / 2] = (face % 2) ? -1.0 : 1.0;
  d[(face / 2 + 1) % 3] = u;
  d[(face / 2 + 2) % 3] = v;
  const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
  upDir = vec3(float(d[0] / len), float(d[1] / len), float(d[2] / len));
  datumPos = upDir * float(set.planetRadius);
}

vec3 LayeredFlow::worldPos(const TileKey& tk, double lxFrac, double lzFrac, double elev) const {
  vec3 datumPos, upDir;
  columnRay(tk, lxFrac, lzFrac, datumPos, upDir);
  return datumPos + upDir * float(elev);
}

bool LayeredFlow::locateWorld(const vec3& pos, TileKey& tk, i32& lx, i32& lz, double& elev) const {
  return locate(set_, pos, tk, lx, lz, elev);
}

bool LayeredFlow::locate(const Settings& set, const vec3& pos, TileKey& tk, i32& lx, i32& lz, double& elev) {
  if (!planetary(set)) {
    const double h = set.spacing;
    const i32 gx = i32(std::floor(double(pos.x) / h));
    const i32 gz = i32(std::floor(double(pos.z) / h));
    const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
    const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
    tk = {0, tx, tz, 0};
    lx = gx - tx * kTileSide;
    lz = gz - tz * kTileSide;
    elev = double(pos.y);
    return true;
  }
  const double c[3] = {double(pos.x), double(pos.y), double(pos.z)};
  const double r = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
  if (!(r > 1e-6)) return false;
  u32 axis = 0;
  if (std::abs(c[1]) > std::abs(c[axis])) axis = 1;
  if (std::abs(c[2]) > std::abs(c[axis])) axis = 2;
  const u32 face = axis * 2u + (c[axis] < 0.0 ? 1u : 0u);
  const double w = std::abs(c[axis]);
  const double u = std::clamp(c[(axis + 1) % 3] / w, -1.0, 1.0);
  const double v = std::clamp(c[(axis + 2) % 3] / w, -1.0, 1.0);
  const i32 cellsPerEdge = i32(set.planetFaceTiles * u32(kTileSide));
  const i32 gx = std::clamp(i32(std::floor((u + 1.0) * 0.5 * double(cellsPerEdge))), 0, cellsPerEdge - 1);
  const i32 gz = std::clamp(i32(std::floor((v + 1.0) * 0.5 * double(cellsPerEdge))), 0, cellsPerEdge - 1);
  const i32 tx = gx / kTileSide, tz = gz / kTileSide;
  tk = {i32(face), tx, tz, 0};
  lx = gx - tx * kTileSide;
  lz = gz - tz * kTileSide;
  elev = r - set.planetRadius;
  return true;
}

void LayeredFlow::portalDropPosVel(u32 ownerTileId, u32 axis, i32 lxA, i32 lzA, float elev, float vTan,
                                   vec3& outPos, vec3& outVel) const {
  const auto& t = tiles_[ownerTileId];
  const double lxF = double(lxA) + (axis == 0 ? 1.0 : 0.5);
  const double lzF = double(lzA) + (axis == 1 ? 1.0 : 0.5);
  outPos = worldPos(t.key, lxF, lzF, double(elev));
  if (!isPlanet()) {
    outVel = vec3(axis == 0 ? vTan : 0.0f, 0.0f, axis == 1 ? vTan : 0.0f);
    return;
  }
  const vec3 p0 = worldPos(t.key, lxF - (axis == 0 ? 0.1 : 0.0), lzF - (axis == 1 ? 0.1 : 0.0), double(elev));
  const vec3 p1 = worldPos(t.key, lxF + (axis == 0 ? 0.1 : 0.0), lzF + (axis == 1 ? 0.1 : 0.0), double(elev));
  const vec3 tan = p1 - p0;
  const float len = float(hlslpp::length(tan));
  outVel = len > 1e-6f ? (tan / len) * vTan : vec3(0.0f);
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
  if (!planetTileDir_.empty() && k.level == 0) {
    if (k.face < 0 || k.face >= 6 || k.tx < 0 || k.tz < 0 ||
        k.tx >= i32(set_.planetFaceTiles) || k.tz >= i32(set_.planetFaceTiles))
      return kNone;
    return planetTileDir_[(size_t(k.face) * set_.planetFaceTiles + size_t(k.tz)) * set_.planetFaceTiles + size_t(k.tx)];
  }
  const auto it = tileIndex_.find(packKey(k));
  return it == tileIndex_.end() ? kNone : it->second;
}

u32 LayeredFlow::ensureTile(const TileKey& k, bool extractNow, double hintLo, double hintHi) {
  if (const u32 id = findTile(k); id != kNone) return id;
  const u32 id = u32(tiles_.size());
  auto& t = tiles_.emplace_back();
  t.key = k;
  if (k.level > 0) hasMultiLevel_ = true;
  t.spacing = set_.spacing * double(1u << k.level);
  if (isPlanet()) {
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
    t.spacing = std::sqrt(std::max(t.colArea, 1e-6));
  } else {
    t.colArea = t.spacing * t.spacing;
    t.area.fill(float(t.colArea));
  }
  if (!planetTileDir_.empty() && k.level == 0 && k.face >= 0 && k.face < 6 &&
      k.tx >= 0 && k.tz >= 0 && k.tx < i32(set_.planetFaceTiles) && k.tz < i32(set_.planetFaceTiles)) {
    planetTileDir_[(size_t(k.face) * set_.planetFaceTiles + size_t(k.tz)) * set_.planetFaceTiles + size_t(k.tx)] = id;
  } else {
    tileIndex_.emplace(packKey(k), id);
  }
  linkNeighbors(id);
  if (extractNow) {
    extractColumns(t, hintLo, hintHi);
    rebuildBoundary(id);
    rebuildPortals(id);
    // Also rebuild neighbor portals on -X and -Z edges pointing into this new tile.
    if (t.near[1] != kNone) rebuildPortalsRange(t.near[1], kTileSide - 1, 0, kTileSide - 1, kTileSide - 1);
    if (t.near[3] != kNone) rebuildPortalsRange(t.near[3], 0, kTileSide - 1, kTileSide - 1, kTileSide - 1);
    if (isOnFaceBoundary(k) || hasMultiLevel_) {
      const std::vector<u32> one{id};
      rebuildSeams(&one);
    }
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
    if (isPlanet()) {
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

// For all of a tile's columns at once: most have no edits anywhere.
bool LayeredFlow::editedNear(const Tile& t, double yLo, double yHi) const {
  if (!edited_) return false;
  // Scans look for rock and sky past their band.
  constexpr double kPast = 256.0;
  const double lo = std::max(yLo - kPast, set_.scanMinY), hi = std::min(yHi + kPast, set_.scanMaxY);
  vec3 a(1e30f), b(-1e30f);
  for (const double x : {0.0, double(kTileSide)})
    for (const double z : {0.0, double(kTileSide)}) {
      vec3 datum, up;
      columnRay(t.key, x, z, datum, up);
      for (const double y : {lo, hi}) {
        const vec3 p = datum + up * float(y);
        a = hlslpp::min(a, p), b = hlslpp::max(b, p);
      }
    }
  const vec3 slack(float(t.spacing));
  return edited_(a - slack, b + slack);
}

void LayeredFlow::extractColumn(Tile& t, i32 lx, i32 lz, double yLo, double yHi, bool edited) {
  const u32 c = colIdx(lx, lz);
  Interval ivs[kMaxLayers];
  u32 count = 0;

  if (columnFn_) {
    count = std::min(columnFn_(t.key, lx, lz, ivs), kMaxLayers);
  } else {
    // Adaptive band-limited raymarch along column ray through DensityFn
    // (negative = rock, positive = open air). Never scans +/-extent unnecessarily.
    vec3 datumPos, upDir;
    columnRay(t.key, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
    const auto sampleAt = [&](double elev) -> float {
      return density_(datumPos + upDir * float(elev));
    };

    const double step = std::max(set_.scanStep, 0.05);
    const double probeJump = std::max(32.0, 8.0 * t.spacing);
    const double marchJump = std::max(8.0, 4.0 * t.spacing);
    const double minLimit = isPlanet() ? std::max(set_.scanMinY, -0.5 * set_.planetRadius) : set_.scanMinY;
    const double maxLimit = set_.scanMaxY;

    double lo = std::clamp(yLo, minLimit, maxLimit);
    double hi = std::clamp(yHi, lo, maxLimit);

    // If the scan band starts in open air above ground, probe downward with large
    // Lipschitz steps until rock is found (or minLimit is reached).
    float dLo = sampleAt(lo);
    if (dLo > 0.0f && lo > minLimit) {
      double probe = lo;
      float dp = dLo;
      for (int iter = 0; iter < 128 && probe > minLimit && dp > 0.0f; ++iter) {
        const double jump = std::max(step, std::min(double(dp) * 0.85, probeJump));
        probe = std::max(minLimit, probe - jump);
        dp = sampleAt(probe);
      }
      lo = std::max(minLimit, probe - step);
      dLo = sampleAt(lo);
    }

    // If the scan band ends inside solid rock, probe upward with large Lipschitz
    // steps to find the sky surface above (up to maxLimit).
    if (hi < maxLimit) {
      float dHi = sampleAt(hi);
      if (dHi <= 0.0f) {
        double probe = hi;
        float dp = dHi;
        for (int iter = 0; iter < 128 && probe < maxLimit && dp <= 0.0f; ++iter) {
          const double jump = std::max(step, std::min(double(-dp) * 0.85, probeJump));
          probe = std::min(maxLimit, probe + jump);
          dp = sampleAt(probe);
        }
        if (dp > 0.0f) hi = std::min(maxLimit, probe + 2.0 * step);
      }
    }

    // Rock beside a pit says how far it was to the surface before anybody dug,
    // and a step as long as that goes past the pit's floor. So none longer than
    // this goes through ground that was edited.
    const double careful = std::max(step, 1.0);
    const auto touched = [&](double from, double to) {
      const vec3 a = datumPos + upDir * float(from), b = datumPos + upDir * float(to), slack(0.01f);
      return edited_(hlslpp::min(a, b) - slack, hlslpp::max(a, b) + slack);
    };
    // One question for a long way ahead: there are hundreds of steps.
    double clearTo = edited ? lo : 1e30;
    const auto safe = [&](double from, double jump) {
      if (jump <= careful || from + jump <= clearTo) return jump;
      const double ahead = std::max(32.0, jump);
      if (!touched(from, from + ahead)) {
        clearTo = from + ahead;
        return jump;
      }
      while (jump > careful && touched(from, from + jump)) jump = std::max(careful, jump * 0.5);
      return jump;
    };

    double y = lo;
    float prevD = dLo;
    bool inOpen = prevD > 0.0f;
    float curFloor = float(y);

    while (y < hi) {
      const double jump = safe(y, std::max(step, std::min(double(std::abs(prevD)) * 0.85, marchJump)));
      const double ny = std::min(y + jump, hi);
      const float curD = sampleAt(ny);

      if (!inOpen && curD > 0.0f) {
        const float frac = prevD < curD ? (-prevD) / (curD - prevD) : 0.5f;
        curFloor = float(y + (ny - y) * double(std::clamp(frac, 0.0f, 1.0f)));
        inOpen = true;
      } else if (inOpen && curD <= 0.0f) {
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
      ivs[count++] = {curFloor, kSkyCeil};
    }
  }

  if (solids_ && count) {
    // What stands in the column's middle closes its height there.
    vec3 datumPos, upDir;
    columnRay(t.key, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
    thread_local std::vector<Solids::Span> spans;
    solids_->spans(datumPos, datumPos, upDir, set_.scanMinY, set_.scanMaxY, spans);
    if (!spans.empty()) {
      Interval cut[kMaxLayers];
      u32 kept = 0;
      const auto keep = [&](float floorY, float ceilY) {
        if (ceilY - floorY >= float(set_.minOpening) && kept < kMaxLayers) cut[kept++] = {floorY, ceilY};
      };
      for (u32 k = 0; k < count; ++k) {
        float from = ivs[k].floorY;
        for (const auto& s : spans) {
          if (s.hi <= from || s.lo >= ivs[k].ceilY) continue;
          keep(from, float(s.lo));
          from = float(s.hi);
        }
        keep(from, ivs[k].ceilY);
      }
      std::copy(cut, cut + kept, ivs);
      count = kept;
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
    }
  }
}

void LayeredFlow::updateTileBounds(Tile& t) {
  float minY = 1e30f, maxY = -1e30f;
  bool roofed = false;
  for (u32 i = 0; i < kTileCols * kMaxLayers; ++i) {
    const auto& L = t.layers[i];
    if (!(L.flags & kLayerValid)) continue;
    minY = std::min(minY, L.floorY);
    if (L.flags & kLayerRoofed) {
      roofed = true;
      maxY = std::max(maxY, L.ceilY);
    } else {
      maxY = std::max(maxY, L.floorY + 16.0f);
    }
  }
  t.hasRoofed = roofed;
  if (maxY > minY) {
    t.minFloorY = minY;
    t.maxCeilY = maxY;
  } else {
    t.minFloorY = float(set_.scanMinY);
    t.maxCeilY = float(set_.scanMaxY);
  }
}

void LayeredFlow::extractColumns(Tile& t, double yLo, double yHi) {
  const bool edited = editedNear(t, yLo, yHi);
  for (i32 lz = 0; lz < kTileSide; ++lz)
    for (i32 lx = 0; lx < kTileSide; ++lx)
      extractColumn(t, lx, lz, yLo, yHi, edited);
  updateTileBounds(t);
  t.dirtyGeo = true;
  t.dirtyState = true;
  ++t.gen;
}

void LayeredFlow::rebuildBoundaryRange(u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1,
                                       std::vector<std::pair<u32, i64>>* deferredTrades) {
  auto& t = tiles_[id];
  const bool hadBoundary = t.hasBoundary;
  bool changed = false;

  lx0 = std::clamp(lx0, 0, kTileSide - 1);
  lz0 = std::clamp(lz0, 0, kTileSide - 1);
  lx1 = std::clamp(lx1, 0, kTileSide - 1);
  lz1 = std::clamp(lz1, 0, kTileSide - 1);

  for (i32 lz = lz0; lz <= lz1; ++lz) {
    for (i32 lx = lx0; lx <= lx1; ++lx) {
      const u32 c = colIdx(lx, lz);
      std::optional<Standing> st;
      if (reservoir3D_) {
        vec3 datumPos, upDir;
        columnRay(t.key, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
        st = reservoir3D_(datumPos, upDir);
      }

      for (u32 k = 0; k < kMaxLayers; ++k) {
        Layer& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid)) continue;
        const bool wasBoundary = (L.flags & kLayerBoundary) != 0;
        const bool lakeLayer = st && (L.flags & kLayerOpenSky) &&
                               double(L.floorY) >= st->floor && double(L.floorY) < st->level;
        const bool live = lakeLayer && t.liveLake[c] != 0 && st->level - double(L.floorY) <= set_.liveLakeDepth;
        const bool wantBoundary = lakeLayer && !live;

        if (live) {
          // The lake lends this column its water at its level: a trade from
          // the lake, as a boundary's outflow is, so the ledger stays exact.
          // Taken back by the wantBoundary branch once the zone ends.
          if (wasBoundary) {
            const u64 lent = u64(std::llround(std::max(0.0, st->level - double(L.floorY)) *
                                              double(t.area[c]) / kQuantum));
            if (deferredTrades) {
              deferredTrades->emplace_back(st->key, i64(lent));
            } else {
              exchangeQ_[st->key] += i64(lent);
              exchangedQ_ += i64(lent);
            }
            L.flags &= ~kLayerBoundary;
            L.waterQ = lent;
            L.boundaryTargetQ = 0;
            L.boundaryDeltaQ = 0;
            L.head = float(st->level);
            L.prevHead = L.head;
            changed = true;
          }
          if (!(L.flags & kLayerLive) || L.reservoirKey != st->key) changed = true;
          L.flags |= kLayerLive;
          L.reservoirKey = st->key;
          continue;
        }
        if (!lakeLayer && (L.flags & kLayerLive)) {
          L.flags &= ~kLayerLive; // the lake left: its lent water stays the solver's
          changed = true;
        }

        if (wantBoundary) {
          L.flags &= ~kLayerLive;
          // Hand any pre-existing solver water in this layer over to the reservoir
          // so the exact global ledger stays balanced.
          if (!wasBoundary && L.waterQ > 0) {
            if (deferredTrades) {
              deferredTrades->emplace_back(st->key, -i64(L.waterQ));
            } else {
              exchangeQ_[st->key] -= i64(L.waterQ);
              exchangedQ_ -= i64(L.waterQ);
            }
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
        } else if (wasBoundary) {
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
      }
      // Remember the reservoir over solver layers below its level: their
      // water may lie in depth the reservoir counts too (heldByReservoirs).
      bool under = false;
      if (st) {
        for (u32 k = 0; k < kMaxLayers; ++k) {
          const Layer& L = t.layers[c * kMaxLayers + k];
          if (!(L.flags & kLayerValid)) break;
          if (!(L.flags & kLayerBoundary) && double(L.floorY) < st->level) under = true;
        }
      }
      t.underLake[c] = under;
    }
  }

  // Recompute tile-wide water & boundary summary cheaply across all 256 columns.
  u64 massQ = 0;
  u32 wetCols = 0;
  bool anyBoundary = false;
  for (u32 c = 0; c < kTileCols; ++c) {
    bool colWet = false;
    for (u32 k = 0; k < kMaxLayers; ++k) {
      const auto& L = t.layers[c * kMaxLayers + k];
      if (!(L.flags & kLayerValid)) continue;
      if (L.flags & kLayerBoundary) {
        anyBoundary = true;
      } else if (L.waterQ > 0) {
        massQ += L.waterQ;
        colWet = true;
      }
    }
    if (colWet) ++wetCols;
  }
  t.hasBoundary = anyBoundary;
  t.hasWater = massQ > 0;
  t.cpuHadWater = t.hasWater;
  t.cachedMassQ = massQ;
  t.cachedWetCols = wetCols;
  if (changed || hadBoundary != t.hasBoundary) {
    t.awake = true;
    t.calmTicks = 0;
    t.dirtyGeo = true;
    t.dirtyState = true;
    ++t.gen;
  }
}

void LayeredFlow::rebuildBoundary(u32 id) {
  rebuildBoundaryRange(id, 0, 0, kTileSide - 1, kTileSide - 1, nullptr);
}

u32 LayeredFlow::openings(const vec3& a, const vec3& b, float sill, float lintel, Opening out[kMaxPortals],
                          Wall& wall) const {
  if (!solids_) {
    out[0] = {sill, lintel};
    return 1;
  }
  vec3 up(0, 1, 0);
  if (isPlanet()) up = hlslpp::normalize(a + b);
  // Heights over the sill, where a and b are: the two columns of a planet
  // lean apart by a hair, which only adds up over kilometres.
  const double top = std::min(double(lintel), std::max(set_.scanMaxY, double(sill) + 1.0)) - sill;
  thread_local std::vector<Solids::Span> spans;
  solids_->spans(a, b, up, 0.0, top, spans);
  u32 count = 0;
  float from = sill;
  const auto keep = [&](float to) {
    if (to - from >= float(set_.minOpening) && count < kMaxPortals) out[count++] = {from, to};
  };
  for (const auto& s : spans) {
    keep(sill + float(s.lo));
    from = sill + float(s.hi);
    if (s.hi - s.lo > wall.hi - wall.lo) wall = {sill + float(s.lo), from, float(s.at)};
  }
  keep(lintel);
  return count;
}

void LayeredFlow::rebuildPortalsRange(u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1, bool keepFlux) {
  auto& t = tiles_[id];
  const double h = t.spacing;
  lx0 = std::clamp(lx0, 0, kTileSide - 1);
  lz0 = std::clamp(lz0, 0, kTileSide - 1);
  lx1 = std::clamp(lx1, 0, kTileSide - 1);
  lz1 = std::clamp(lz1, 0, kTileSide - 1);

  for (u32 axis = 0; axis < 2; ++axis) {
    for (i32 lz = lz0; lz <= lz1; ++lz) {
      for (i32 lx = lx0; lx <= lx1; ++lx) {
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
        std::array<Portal, kMaxPortals> had;
        std::copy(out, out + kMaxPortals, had.begin());
        for (u32 p = 0; p < kMaxPortals; ++p) out[p] = Portal{};
        if (nbTile == kNone) continue;

        const auto& tB = tiles_[nbTile];
        const u32 cB = colIdx(nx, nz);

        // Merge-walk the two sorted vertical interval lists (O(K)).
        u32 pCount = 0;
        u32 ia = 0, ib = 0;
        Wall wall;
        while (ia < kMaxLayers && ib < kMaxLayers && pCount < kMaxPortals) {
          const Layer& LA = t.layers[cA * kMaxLayers + ia];
          const Layer& LB = tB.layers[cB * kMaxLayers + ib];
          if (!(LA.flags & kLayerValid)) break;
          if (!(LB.flags & kLayerValid)) break;

          const float sill = std::max(LA.floorY, LB.floorY);
          const float lintel = std::min(LA.ceilY, LB.ceilY);
          if (lintel - sill >= float(set_.minOpening)) {
            Opening open[kMaxPortals];
            const u32 ways = !solids_ ? openings({}, {}, sill, lintel, open, wall)
                                      : openings(worldPos(t.key, lx + 0.5, lz + 0.5, double(sill)),
                                                 worldPos(t.key, lx + 0.5 + (axis == 0), lz + 0.5 + (axis == 1), double(sill)),
                                                 sill, lintel, open, wall);
            for (u32 w = 0; w < ways && pCount < kMaxPortals; ++w) {
              const auto [lo, hi] = open[w];
              float aperture = 1.0f;
              if (density_) {
                // Sample shared face between A and B to catch thin walls/doors (works flat & planet).
                const float topSample = hi < kSkyCeil * 0.5f ? hi : lo + float(2.0 * h);
                const float span = std::max(topSample - lo, float(set_.minOpening));
                u32 openHits = 0;
                constexpr double off[2] = {-0.25, 0.25};
                constexpr float yf[2] = {0.25f, 0.75f};
                for (float fy : yf) {
                  for (double fo : off) {
                    const double lxF = double(lx) + (axis == 0 ? 1.0 : 0.5 + fo);
                    const double lzF = double(lz) + (axis == 1 ? 1.0 : 0.5 + fo);
                    const float sy = lo + fy * span;
                    if (density_(worldPos(t.key, lxF, lzF, double(sy))) > 0.0f) ++openHits;
                  }
                }
                aperture = float(openHits) * 0.25f;
              }
              if (aperture > 0.0f) {
                Portal& P = out[pCount++];
                P.layerA = u8(ia);
                P.layerB = u8(ib);
                P.flags = kPortalValid;
                P.sillY = lo;
                P.lintelY = hi;
                P.aperture = aperture;
                P.fluxQ = 0.0f;
                if (keepFlux)
                  for (const Portal& old : had)
                    if ((old.flags & kPortalValid) && old.layerA == P.layerA && old.layerB == P.layerB && old.sillY == P.sillY)
                      P.fluxQ = old.fluxQ;
              }
            }
          }

          if (LA.ceilY < LB.ceilY) ++ia;
          else ++ib;
        }
        if (wall.hi > wall.lo && pCount < kMaxPortals) {
          Portal& P = out[pCount];
          P.flags = kPortalWall;
          P.sillY = wall.lo;
          P.lintelY = wall.hi;
          P.aperture = std::clamp(wall.at, 0.02f, 0.98f);
        }
      }
    }
  }
  t.dirtyGeo = true;
  t.dirtyFlux = true;
}

void LayeredFlow::rebuildPortals(u32 id) {
  rebuildPortalsRange(id, 0, 0, kTileSide - 1, kTileSide - 1);
}

void LayeredFlow::projectBoxToTiles(
    const std::array<double, 3>& lo, const std::array<double, 3>& hi, double pad,
    const std::function<void(const TileKey&, i32 lx0, i32 lz0, i32 lx1, i32 lz1,
                             double elevLo, double elevHi)>& fn) const {
  if (!isPlanet()) {
    const double h = set_.spacing;
    const i32 gx0 = i32(std::floor((lo[0] - pad) / h));
    const i32 gz0 = i32(std::floor((lo[2] - pad) / h));
    const i32 gx1 = i32(std::floor((hi[0] + pad) / h));
    const i32 gz1 = i32(std::floor((hi[2] + pad) / h));
    const auto divFloor = [](i32 a, i32 b) { return a >= 0 ? a / b : (a - b + 1) / b; };
    const i32 tx0 = divFloor(gx0, kTileSide);
    const i32 tz0 = divFloor(gz0, kTileSide);
    const i32 tx1 = divFloor(gx1, kTileSide);
    const i32 tz1 = divFloor(gz1, kTileSide);
    for (i32 tz = tz0; tz <= tz1; ++tz) {
      const i32 lz0 = std::max(0, gz0 - tz * kTileSide);
      const i32 lz1 = std::min(kTileSide - 1, gz1 - tz * kTileSide);
      for (i32 tx = tx0; tx <= tx1; ++tx) {
        const i32 lx0 = std::max(0, gx0 - tx * kTileSide);
        const i32 lx1 = std::min(kTileSide - 1, gx1 - tx * kTileSide);
        fn({0, tx, tz, 0}, lx0, lz0, lx1, lz1, lo[1], hi[1]);
      }
    }
    return;
  }

  // Cube-sphere AABB projection matching WaterGround::columnsThrough.
  const double lower[3] = {lo[0] - pad, lo[1] - pad, lo[2] - pad};
  const double upper[3] = {hi[0] + pad, hi[1] + pad, hi[2] + pad};
  double rNear = 1e30, rFar = 0.0;
  for (u32 k = 0; k < 8; ++k) {
    const double px = k & 1 ? upper[0] : lower[0];
    const double py = k & 2 ? upper[1] : lower[1];
    const double pz = k & 4 ? upper[2] : lower[2];
    const double r = std::sqrt(px * px + py * py + pz * pz);
    rNear = std::min(rNear, r);
    rFar = std::max(rFar, r);
  }
  const double elevLo = rNear - set_.planetRadius;
  const double elevHi = rFar - set_.planetRadius;
  const i32 cellsPerEdge = i32(set_.planetFaceTiles * u32(kTileSide));
  const double n = double(cellsPerEdge);

  for (u32 face = 0; face < 6; ++face) {
    const u32 axis = face / 2, a1 = (axis + 1) % 3, a2 = (axis + 2) % 3;
    const double sign = face % 2 ? -1.0 : 1.0;
    const double far = sign > 0 ? upper[axis] : -lower[axis];
    if (far <= 0.0 || lower[a1] > far || upper[a1] < -far || lower[a2] > far || upper[a2] < -far) continue;

    double l[3] = {lower[0], lower[1], lower[2]};
    double u[3] = {upper[0], upper[1], upper[2]};
    constexpr double ahead = 1e-3;
    if (sign > 0) l[axis] = std::max(l[axis], ahead);
    else u[axis] = std::min(u[axis], -ahead);
    if (!(l[axis] <= u[axis])) continue;

    double iLo = 1e30, iHi = -1e30, jLo = 1e30, jHi = -1e30;
    for (u32 k = 0; k < 8; ++k) {
      const double p[3] = {k & 1 ? u[0] : l[0], k & 2 ? u[1] : l[1], k & 4 ? u[2] : l[2]};
      const double w = sign * p[axis];
      const double ci = (p[a1] / w + 1.0) * 0.5 * n;
      const double cj = (p[a2] / w + 1.0) * 0.5 * n;
      iLo = std::min(iLo, ci);
      iHi = std::max(iHi, ci);
      jLo = std::min(jLo, cj);
      jHi = std::max(jHi, cj);
    }
    if (iLo >= n || jLo >= n || iHi < 0.0 || jHi < 0.0) continue;
    const i32 gx0 = std::clamp(i32(std::floor(iLo)), 0, cellsPerEdge - 1);
    const i32 gx1 = std::clamp(i32(std::floor(iHi)), 0, cellsPerEdge - 1);
    const i32 gz0 = std::clamp(i32(std::floor(jLo)), 0, cellsPerEdge - 1);
    const i32 gz1 = std::clamp(i32(std::floor(jHi)), 0, cellsPerEdge - 1);
    const i32 tx0 = gx0 / kTileSide, tx1 = gx1 / kTileSide;
    const i32 tz0 = gz0 / kTileSide, tz1 = gz1 / kTileSide;
    for (i32 tz = tz0; tz <= tz1; ++tz) {
      const i32 lz0 = std::max(0, gz0 - tz * kTileSide);
      const i32 lz1 = std::min(kTileSide - 1, gz1 - tz * kTileSide);
      for (i32 tx = tx0; tx <= tx1; ++tx) {
        const i32 lx0 = std::max(0, gx0 - tx * kTileSide);
        const i32 lx1 = std::min(kTileSide - 1, gx1 - tx * kTileSide);
        fn({i32(face), tx, tz, 0}, lx0, lz0, lx1, lz1, elevLo, elevHi);
      }
    }
  }
}

void LayeredFlow::activateBox3D(const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  std::vector<std::tuple<u32, double, double>> created;
  projectBoxToTiles(lo, hi, 0.0, [&](const TileKey& k, i32, i32, i32, i32, double elevLo, double elevHi) {
    if (findTile(k) == kNone) {
      created.emplace_back(ensureTile(k, false), elevLo - 24.0, elevHi + 24.0);
    }
  });
  if (created.empty()) return;
  std::vector<std::vector<std::pair<u32, i64>>> trades(created.size());
  parallelFor(created.size(), [&](size_t i) {
    const auto [id, yLo, yHi] = created[i];
    extractColumns(tiles_[id], yLo, yHi);
    rebuildBoundaryRange(id, 0, 0, kTileSide - 1, kTileSide - 1, &trades[i]);
  });
  for (const auto& tr : trades) {
    for (const auto& [key, dq] : tr) {
      exchangeQ_[key] += dq;
      exchangedQ_ += dq;
    }
  }
  // Rebuild portals for created tiles and the touching strip of their -X/-Z neighbors.
  struct PortalJob {
    u32 id;
    i32 lx0, lz0, lx1, lz1;
  };
  HashMap<u32, PortalJob> pJobs;
  auto addPortalJob = [&](u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1) {
    auto it = pJobs.find(id);
    if (it == pJobs.end()) {
      pJobs.emplace(id, PortalJob{id, lx0, lz0, lx1, lz1});
    } else {
      it->second.lx0 = std::min(it->second.lx0, lx0);
      it->second.lz0 = std::min(it->second.lz0, lz0);
      it->second.lx1 = std::max(it->second.lx1, lx1);
      it->second.lz1 = std::max(it->second.lz1, lz1);
    }
  };
  for (const auto& [id, yLo, yHi] : created) {
    addPortalJob(id, 0, 0, kTileSide - 1, kTileSide - 1);
    if (tiles_[id].near[1] != kNone) addPortalJob(tiles_[id].near[1], kTileSide - 1, 0, kTileSide - 1, kTileSide - 1);
    if (tiles_[id].near[3] != kNone) addPortalJob(tiles_[id].near[3], 0, kTileSide - 1, kTileSide - 1, kTileSide - 1);
  }
  std::vector<PortalJob> list;
  list.reserve(pJobs.size());
  for (const auto& [id, job] : pJobs) list.push_back(job);
  parallelFor(list.size(), [&](size_t i) {
    rebuildPortalsRange(list[i].id, list[i].lx0, list[i].lz0, list[i].lx1, list[i].lz1);
  });
  std::vector<u32> seamTiles;
  for (const auto& [id, yLo, yHi] : created)
    if (isOnFaceBoundary(tiles_[id].key)) seamTiles.push_back(id);
  if (!seamTiles.empty()) rebuildSeams(&seamTiles);
}

void LayeredFlow::activateBox(double loX, double loZ, double hiX, double hiZ) {
  activateBox3D({loX, set_.scanMinY, loZ}, {hiX, set_.scanMaxY, hiZ});
}

void LayeredFlow::activateTile(const TileKey& key, double hintLo, double hintHi) {
  ensureTile(key, true, hintLo, hintHi);
}

double LayeredFlow::fillBox(const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  if (gpu_) syncWetTiles();
  activateBox3D(lo, hi);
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
      const u32 tid = ensureTile({0, tx, tz, 0}, true, lo[1] - 24.0, hi[1] + 24.0);
      auto& t = tiles_[tid];
      if (t.deviceOnly && gpu_) gpu_->download(*this, {tid});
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
        t.cpuHadWater = true;
        t.awake = true;
        t.calmTicks = 0;
        t.dirtyState = true;
        t.dirtyFlux = true;
        ++t.gen;
      }
    }
  }
  addedQ_ += totalQ;
  if (totalQ) summarized_ = false;
  return double(totalQ) * kQuantum;
}

double LayeredFlow::addVolume(const TileKey& key, i32 lx, i32 lz, u32 layerIdx, double cubicMetres) {
  if (cubicMetres <= 0.0 || lx < 0 || lx >= kTileSide || lz < 0 || lz >= kTileSide || layerIdx >= kMaxLayers)
    return 0.0;
  const u32 tid = ensureTile(key, true);
  auto& t = tiles_[tid];
  if (t.deviceOnly && gpu_) gpu_->download(*this, {tid});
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
  t.cpuHadWater = true;
  t.awake = true;
  t.calmTicks = 0;
  t.dirtyState = true;
  t.dirtyFlux = true;
  ++t.gen;
  addedQ_ += addQ;
  summarized_ = false;
  return double(addQ) * kQuantum;
}

u32 LayeredFlow::nearestLayer(const Tile& t, u32 c, double nearY) const {
  const double area = double(t.area[c]);
  u32 bestK = kMaxLayers;
  double bestDist = 1e30;
  for (u32 k = 0; k < kMaxLayers; ++k) {
    const auto& L = t.layers[c * kMaxLayers + k];
    if (!(L.flags & kLayerValid)) continue;
    const double d = double(L.waterQ) * kQuantum / area;
    const double surf = std::min(double(L.floorY) + d, double(L.ceilY));
    double dist = 0.0;
    if (nearY < double(L.floorY)) dist = double(L.floorY) - nearY + 1.0;
    else if (nearY > double(L.ceilY)) dist = nearY - double(L.ceilY) + 1.0;
    else dist = std::abs(nearY - surf) * 0.1;
    if (dist < bestDist) {
      bestDist = dist;
      bestK = k;
    }
  }
  return bestK;
}

void LayeredFlow::springPoints(const vec3& pos, double radius, std::vector<vec3>& out) const {
  vec3 up(0.0f, 1.0f, 0.0f);
  if (isPlanet()) up = pos / std::max(float(hlslpp::length(pos)), 1e-6f);
  const vec3 ref = std::abs(float(up.x)) < 0.9f ? vec3(1.0f, 0.0f, 0.0f) : vec3(0.0f, 0.0f, 1.0f);
  const vec3 a = hlslpp::normalize(hlslpp::cross(ref, up)), b = hlslpp::cross(up, a);
  const i32 n = i32(std::floor(radius / set_.spacing));
  for (i32 j = -n; j <= n; ++j)
    for (i32 i = -n; i <= n; ++i)
      if (double(i * i + j * j) * set_.spacing * set_.spacing <= radius * radius)
        out.push_back(pos + a * float(i * set_.spacing) + b * float(j * set_.spacing));
}

u64 LayeredFlow::addSpring(const vec3& pos, double radius, u64 quanta) {
  if (!quanta) return 0;
  std::vector<vec3> points;
  springPoints(pos, radius, points);
  struct Column {
    u32 tile;
    i32 lx, lz;
    double elev;
  };
  std::vector<Column> columns;
  const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
  for (const vec3& p : points) {
    TileKey tk{};
    i32 lx = 0, lz = 0;
    double elev = 0.0;
    if (!locateWorld(p, tk, lx, lz, elev)) continue;
    const u32 id = ensureTile(tk, true, elev - 24.0, elev + 24.0);
    const auto same = [&](const Column& o) { return o.tile == id && o.lx == lx && o.lz == lz; };
    if (std::any_of(columns.begin(), columns.end(), same)) continue;
    if (tiles_[id].deviceOnly && gpu_) gpu_->download(*this, {id});
    const Tile& t = tiles_[id];
    const u32 c = colIdx(lx, lz);
    const u32 k = nearestLayer(t, c, elev);
    if (k >= kMaxLayers) continue;
    const Layer& L = t.layers[c * kMaxLayers + k];
    if ((L.flags & kLayerRoofed) && !(L.flags & kLayerBoundary) &&
        computeHead(L.floorY, L.ceilY, double(L.waterQ) * kQuantum / double(t.area[c]), set_.preissmannAlpha,
                    set_.preissmannDelta, set_.gravity, maxWave) > elev + kSpringHead)
      continue;
    columns.push_back({id, lx, lz, elev});
  }
  if (columns.empty()) return 0;
  addedQ_ += quanta;
  u64 left = quanta;
  for (size_t i = 0; i < columns.size(); ++i) {
    const u64 share = left / (columns.size() - i);
    left -= share;
    if (share) depositToColumn(columns[i].tile, columns[i].lx, columns[i].lz, columns[i].elev, share, 0.0, 0.0);
  }
  return quanta;
}

u64 LayeredFlow::fillTo(const std::vector<vec3>& points) {
  syncTilesUnder(points);
  u64 added = 0;
  for (const vec3& p : points) {
    TileKey tk{};
    i32 lx = 0, lz = 0;
    double elev = 0.0;
    if (!locateWorld(p, tk, lx, lz, elev)) continue;
    const u32 id = ensureTile(tk, true, elev - 24.0, elev + 24.0);
    if (tiles_[id].deviceOnly && gpu_) gpu_->download(*this, {id});
    const Tile& t = tiles_[id];
    const u32 c = colIdx(lx, lz);
    const u32 k = nearestLayer(t, c, elev);
    if (k >= kMaxLayers) continue;
    const Layer& L = t.layers[c * kMaxLayers + k];
    if (L.flags & kLayerBoundary) continue;
    const double area = double(t.area[c]);
    const double lack = std::min(elev, double(L.ceilY)) - double(L.floorY) - double(L.waterQ) * kQuantum / area;
    if (lack <= 1e-3) continue;
    const u64 before = addedQ_;
    addVolume(tk, lx, lz, k, lack * area);
    added += addedQ_ - before;
  }
  return added;
}

std::vector<float> LayeredFlow::tileWater() const {
  std::vector<float> out(tiles_.size());
  for (size_t i = 0; i < out.size(); ++i) out[i] = tiles_[i].hasWater ? float(double(tiles_[i].cachedMassQ) * kQuantum) : 0;
  return out;
}

void LayeredFlow::setStreams(const std::vector<vec3>& points) {
  std::vector<u32> ids;
  for (const vec3& p : points) {
    TileKey tk{};
    i32 lx = 0, lz = 0;
    double elev = 0.0;
    if (!locateWorld(p, tk, lx, lz, elev)) continue;
    const u32 id = findTile(tk);
    if (id != kNone && (ids.empty() || ids.back() != id)) ids.push_back(id);
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  const auto set = [&](u32 id, bool stream) {
    if (id >= tiles_.size() || tiles_[id].stream == stream) return;
    tiles_[id].stream = stream;
    tiles_[id].dirtyGeo = true;
  };
  for (const u32 id : streams_)
    if (!std::binary_search(ids.begin(), ids.end(), id)) set(id, false);
  for (const u32 id : ids) set(id, true);
  streams_ = std::move(ids);
}

u64 LayeredFlow::drainAt(const std::vector<vec3>& points) {
  syncTilesUnder(points);
  const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
  u64 taken = 0;
  std::vector<u32> touched;
  for (const vec3& p : points) {
    TileKey tk{};
    i32 lx = 0, lz = 0;
    double elev = 0.0;
    if (!locateWorld(p, tk, lx, lz, elev)) continue;
    const u32 id = findTile(tk);
    if (id == kNone) continue;
    Tile& t = tiles_[id];
    const u32 c = colIdx(lx, lz);
    const u32 k = nearestLayer(t, c, elev);
    if (k >= kMaxLayers) continue;
    Layer& L = t.layers[c * kMaxLayers + k];
    if ((L.flags & kLayerBoundary) || !L.waterQ) continue;
    taken += L.waterQ;
    L.waterQ = 0;
    L.head = L.prevHead = float(computeHead(L.floorY, L.ceilY, 0.0, set_.preissmannAlpha, set_.preissmannDelta,
                                            set_.gravity, maxWave));
    touched.push_back(id);
  }
  std::sort(touched.begin(), touched.end());
  touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
  for (const u32 id : touched) {
    Tile& t = tiles_[id];
    u64 sum = 0;
    for (const Layer& L : t.layers)
      if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary)) sum += L.waterQ;
    t.cachedMassQ = sum;
    t.hasWater = sum > 0;
    t.awake = true;
    t.calmTicks = 0;
    t.dirtyState = true;
    ++t.gen;
    summarized_ = false;
  }
  exchangedQ_ -= i64(taken);
  return taken;
}

void LayeredFlow::depositToColumn(u32 tid, i32 lx, i32 lz, double nearY, u64 quanta,
                                  double impulseVx, double impulseVz) {
  auto& t = tiles_[tid];
  if (t.deviceOnly && gpu_) gpu_->download(*this, {tid});
  const u32 c = colIdx(lx, lz);
  const double area = double(t.area[c]);
  const double h = t.spacing;

  const u32 bestK = nearestLayer(t, c, nearY);
  if (bestK >= kMaxLayers) {
    for (i32 r = 1; r <= 3; ++r)
      for (i32 dz = -r; dz <= r; ++dz)
        for (i32 dx = -r; dx <= r; ++dx) {
          const i32 nx = lx + dx, nz = lz + dz;
          if (nx < 0 || nx >= kTileSide || nz < 0 || nz >= kTileSide) continue;
          const u32 nc = colIdx(nx, nz);
          for (u32 k = 0; k < kMaxLayers; ++k) {
            auto& L = t.layers[nc * kMaxLayers + k];
            if (L.flags & kLayerValid) {
              if (L.flags & kLayerBoundary) {
                exchangeQ_[L.reservoirKey] -= i64(quanta);
                exchangedQ_ -= i64(quanta);
              } else {
                L.waterQ += quanta;
                t.hasWater = true;
                t.cpuHadWater = true;
                t.dirtyState = true;
                ++t.gen;
                summarized_ = false;
              }
              t.awake = true;
              t.calmTicks = 0;
              return;
            }
          }
        }
    pendingQ_ += quanta;
    return;
  }

  Layer& L = t.layers[c * kMaxLayers + bestK];
  if (L.flags & kLayerBoundary) {
    exchangeQ_[L.reservoirKey] -= i64(quanta);
    exchangedQ_ -= i64(quanta);
    return;
  }

  const double maxWave = set_.cfl * set_.spacing / (set_.tick / double(kMaxSubsteps));
  L.waterQ += quanta;
  const double newDepth = double(L.waterQ) * kQuantum / area;
  L.head = float(computeHead(L.floorY, L.ceilY, newDepth, set_.preissmannAlpha, set_.preissmannDelta,
                             set_.gravity, maxWave));
  L.prevHead = L.head;

  const double impMag = std::hypot(impulseVx, impulseVz);
  if (impMag > 0.05) {
    const double addVol = double(quanta) * kQuantum;
    const double scale = std::min(1.0, addVol / std::max(area * std::max(newDepth, 0.25), 0.1));
    for (u32 axis = 0; axis < 2; ++axis) {
      const double vComp = axis == 0 ? impulseVx : impulseVz;
      if (std::abs(vComp) < 0.05) continue;
      Portal* ps = &t.portals[(axis * kTileCols + c) * kMaxPortals];
      for (u32 p = 0; p < kMaxPortals; ++p) {
        if (!(ps[p].flags & kPortalValid)) break;
        if (ps[p].layerA == bestK) {
          const double hEff = std::min(newDepth, std::max(0.0, double(ps[p].lintelY) - double(ps[p].sillY)));
          ps[p].fluxQ += float(vComp * h * hEff * double(ps[p].aperture) * scale * 0.5);
          t.dirtyFlux = true;
        }
      }
    }
  }

  t.hasWater = true;
  t.cpuHadWater = true;
  t.awake = true;
  t.calmTicks = 0;
  t.dirtyState = true;
  ++t.gen;
  summarized_ = false;
}

void LayeredFlow::depositFromMpm(double x, double z, double nearY, u64 quanta,
                                 double impulseVx, double impulseVz) {
  if (!quanta) return;
  const double h = set_.spacing;
  const i32 gx = i32(std::floor(x / h));
  const i32 gz = i32(std::floor(z / h));
  const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
  const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
  const i32 lx = gx - tx * kTileSide;
  const i32 lz = gz - tz * kTileSide;
  // Pass tight vertical band hint around nearY so a newly touched tile never scans +/-extent.
  const u32 tid = ensureTile({0, tx, tz, 0}, true, nearY - 24.0, nearY + 24.0);
  depositToColumn(tid, lx, lz, nearY, quanta, impulseVx, impulseVz);
}

vec3 LayeredFlow::besideSolids(const vec3& pos) const {
  TileKey tk{};
  i32 lx = 0, lz = 0;
  double elev = 0.0;
  if (!solids_ || solids_->distance(pos, float(2.0 * set_.spacing)) >= float(2.0 * set_.spacing) ||
      !locateWorld(pos, tk, lx, lz, elev))
    return pos;
  const vec3 up = isPlanet() ? pos / float(hlslpp::length(pos)) : vec3(0, 1, 0);
  thread_local std::vector<Solids::Span> spans;
  const auto reaches = [&](const vec3& to) {
    solids_->spans(pos, to, up, -0.02, 0.02, spans);
    return spans.empty();
  };
  if (reaches(worldPos(tk, lx + 0.5, lz + 0.5, elev))) return pos;
  vec3 best = pos;
  float nearest = 1e30f;
  for (i32 dz = -1; dz <= 1; ++dz)
    for (i32 dx = -1; dx <= 1; ++dx) {
      const vec3 to = worldPos(tk, lx + dx + 0.5, lz + dz + 0.5, elev);
      const float d = float(hlslpp::length(to - pos));
      if (d < nearest && reaches(to)) nearest = d, best = to;
    }
  return best;
}

void LayeredFlow::depositFromMpm3D(const vec3& pos, const vec3& vel, u64 quanta) {
  if (!quanta) return;
  if (!isPlanet()) {
    depositFromMpm(double(pos.x), double(pos.z), double(pos.y), quanta, double(vel.x), double(vel.z));
    return;
  }
  TileKey tk{};
  i32 lx = 0, lz = 0;
  double elev = 0.0;
  if (!locateWorld(pos, tk, lx, lz, elev)) {
    pendingQ_ += quanta;
    return;
  }
  const u32 tid = ensureTile(tk, true, elev - 24.0, elev + 24.0);
  // Project 3D velocity onto local tile tangent axes (+X/+Z).
  const vec3 pC = worldPos(tk, double(lx) + 0.5, double(lz) + 0.5, elev);
  vec3 eU = worldPos(tk, double(lx) + 0.6, double(lz) + 0.5, elev) - pC;
  vec3 eV = worldPos(tk, double(lx) + 0.5, double(lz) + 0.6, elev) - pC;
  const float lU = float(hlslpp::length(eU)), lV = float(hlslpp::length(eV));
  const double vU = lU > 1e-6f ? double(hlslpp::dot(vel, eU / lU)) : 0.0;
  const double vV = lV > 1e-6f ? double(hlslpp::dot(vel, eV / lV)) : 0.0;
  depositToColumn(tid, lx, lz, elev, quanta, vU, vV);
}

bool LayeredFlow::ensurePipeIntakeTile3D(const vec3& pos) {
  TileKey tk{};
  i32 lx = 0, lz = 0;
  double elev = 0.0;
  if (!locateWorld(pos, tk, lx, lz, elev)) return false;
  if (findTile(tk) != kNone) return true;
  if (!reservoir3D_) return false;
  vec3 datumPos, upDir;
  columnRay(tk, double(lx) + 0.5, double(lz) + 0.5, datumPos, upDir);
  const auto st = reservoir3D_(datumPos, upDir);
  if (!st || elev > st->level + 0.25) return false;
  const double hintLo = std::min(elev, st->floor) - 8.0;
  const double hintHi = std::max(elev, st->level) + 8.0;
  ensureTile(tk, true, hintLo, hintHi);
  return true;
}

bool LayeredFlow::queryWaterSurface3D(const vec3& pos, double& outSurfaceElev,
                                      u64& outAvailQuanta, bool& outIsBoundary) const {
  outSurfaceElev = isPlanet() ? (double(hlslpp::length(pos)) - set_.planetRadius) : double(pos.y);
  outAvailQuanta = 0;
  outIsBoundary = false;

  TileKey tk{};
  i32 lx = 0, lz = 0;
  double elev = 0.0;
  if (!locateWorld(pos, tk, lx, lz, elev)) return false;
  const u32 tid = findTile(tk);
  if (tid == kNone) return false;

  if (tiles_[tid].deviceOnly) {
    syncToCpu();
  }
  const auto& t = tiles_[tid];
  const u32 c = colIdx(lx, lz);
  const double area = double(t.area[c]);
  if (area <= 0.0) return false;

  for (u32 k = 0; k < kMaxLayers; ++k) {
    const auto& L = t.layers[c * kMaxLayers + k];
    if (!(L.flags & kLayerValid)) continue;
    const bool isBnd = (L.flags & kLayerBoundary) != 0;
    const double depth = double(L.waterQ) * kQuantum / area;
    const double surf = isBnd ? double(L.boundaryHead) : (double(L.floorY) + depth);
    if (elev >= double(L.floorY) - 0.75 && elev <= surf + 0.15 && (depth > 0.01 || isBnd)) {
      outSurfaceElev = surf;
      outIsBoundary = isBnd;
      outAvailQuanta = isBnd ? (u64(1) << 40) : L.waterQ;
      return true;
    }
  }
  return false;
}

u64 LayeredFlow::withdrawToPipe3D(const vec3& pos, u64 maxQuanta) {
  if (!maxQuanta) return 0;
  TileKey tk{};
  i32 lx = 0, lz = 0;
  double elev = 0.0;
  if (!locateWorld(pos, tk, lx, lz, elev)) return 0;
  const u32 tid = findTile(tk);
  if (tid == kNone) return 0;

  if (tiles_[tid].deviceOnly) {
    syncToCpu();
  }
  auto& t = tiles_[tid];
  const u32 c = colIdx(lx, lz);
  const double area = double(t.area[c]);
  if (area <= 0.0) return 0;

  for (u32 k = 0; k < kMaxLayers; ++k) {
    auto& L = t.layers[c * kMaxLayers + k];
    if (!(L.flags & kLayerValid)) continue;
    const bool isBnd = (L.flags & kLayerBoundary) != 0;
    const double depth = double(L.waterQ) * kQuantum / area;
    const double surf = isBnd ? double(L.boundaryHead) : (double(L.floorY) + depth);
    if (elev >= double(L.floorY) - 0.75 && elev <= surf + 0.15 && (L.waterQ > 0 || isBnd)) {
      if (isBnd) {
        // Reservoir boundary supplies water via the exchange ledger (keeps global conservation exact).
        exchangedQ_ += i64(maxQuanta);
        exchangeQ_[L.reservoirKey] += i64(maxQuanta);
        return maxQuanta;
      }
      const u64 taken = std::min(L.waterQ, maxQuanta);
      if (taken > 0) {
        L.waterQ -= taken;
        t.dirtyState = true;
        t.awake = true;
        t.calmTicks = 0;
        t.gen++;
        t.cachedMassQ = t.cachedMassQ >= taken ? (t.cachedMassQ - taken) : 0;
        // Recompute hasWater if needed.
        if (t.cachedMassQ == 0) {
          u64 sum = 0;
          for (u32 cc = 0; cc < kTileCols; ++cc)
            for (u32 kk = 0; kk < kMaxLayers; ++kk) {
              const auto& LL = t.layers[cc * kMaxLayers + kk];
              if ((LL.flags & kLayerValid) && !(LL.flags & kLayerBoundary)) sum += LL.waterQ;
            }
          t.cachedMassQ = sum;
          t.hasWater = sum > 0;
        }
      }
      return taken;
    }
  }
  return 0;
}

u32 LayeredFlow::sampleTile(u32 tid, i32 lx, i32 lz, ColumnSample out[kMaxLayers]) const {
  const auto& t = tiles_[tid];
  const u32 c = colIdx(lx, lz);
  const double area = double(t.area[c]);
  u32 n = 0;
  for (u32 k = 0; k < kMaxLayers; ++k) {
    const auto& L = t.layers[c * kMaxLayers + k];
    if (!(L.flags & kLayerValid)) continue;
    ColumnSample s{};
    s.floorY = L.floorY;
    s.ceilY = L.ceilY;
    s.depth = float(double(L.waterQ) * kQuantum / area);
    s.valid = true;
    s.boundary = (L.flags & kLayerBoundary) != 0;
    s.roofed = (L.flags & kLayerRoofed) != 0;
    if (s.depth > 1e-3f) {
      for (u32 axis = 0; axis < 2; ++axis) {
        const Portal* ps = &t.portals[(axis * kTileCols + c) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) {
          if (!(ps[p].flags & kPortalValid)) break;
          if (ps[p].layerA == k) {
            const float v = ps[p].fluxQ / float(t.spacing * double(std::max(s.depth, 0.1f)));
            if (axis == 0) s.vx += v;
            else s.vz += v;
          }
        }
      }
    }
    out[n++] = s;
  }
  return n;
}

u32 LayeredFlow::sampleColumnFast(double x, double z, ColumnSample out[kMaxLayers]) const {
  const double h = set_.spacing;
  const i32 gx = i32(std::floor(x / h));
  const i32 gz = i32(std::floor(z / h));
  const i32 tx = gx >= 0 ? gx / kTileSide : (gx - kTileSide + 1) / kTileSide;
  const i32 tz = gz >= 0 ? gz / kTileSide : (gz - kTileSide + 1) / kTileSide;
  const u32 tid = findTile({0, tx, tz, 0});
  return tid == kNone ? 0 : sampleTile(tid, gx - tx * kTileSide, gz - tz * kTileSide, out);
}

u32 LayeredFlow::sampleColumn(double x, double z, ColumnSample out[kMaxLayers]) const {
  syncWetTiles();
  return sampleColumnFast(x, z, out);
}

u32 LayeredFlow::sampleColumnWorldFast(const vec3& pos, ColumnSample out[kMaxLayers], double* outElev) const {
  TileKey tk{};
  i32 lx = 0, lz = 0;
  double elev = 0.0;
  if (!locateWorld(pos, tk, lx, lz, elev)) return 0;
  if (outElev) *outElev = elev;
  const u32 tid = findTile(tk);
  return tid == kNone ? 0 : sampleTile(tid, lx, lz, out);
}

i32 LayeredFlow::sampleTileColumn(const TileKey& key, i32 lx, i32 lz, ColumnSample out[kMaxLayers]) const {
  const u32 tid = findTile(key);
  if (tid == kNone) return -1;
  const u32 n = sampleTile(tid, lx, lz, out);
  const Layer* layers = &tiles_[tid].layers[colIdx(lx, lz) * kMaxLayers];
  for (u32 k = 0, q = 0; k < kMaxLayers && q < n; ++k) {
    if (!(layers[k].flags & kLayerValid)) continue;
    if (out[q].boundary) out[q].depth = layers[k].boundaryHead - layers[k].floorY;
    ++q;
  }
  return i32(n);
}

void LayeredFlow::wetTileKeys(std::vector<TileKey>& out) const {
  for (const Tile& t : tiles_)
    if (t.hasWater || t.hasBoundary) out.push_back(t.key);
}

bool LayeredFlow::hasAnyWater() const {
  if (summarized_) return gpuStoredQ_ > 0;
  for (const auto& t : tiles_)
    if (t.hasWater) return true;
  return false;
}

bool LayeredFlow::tileBounds(std::array<double, 2>& loXZ, std::array<double, 2>& hiXZ) const {
  bool any = false;
  loXZ = {1e30, 1e30};
  hiXZ = {-1e30, -1e30};
  for (const auto& t : tiles_) {
    // Only tiles holding solver water belong in solver bounds; lakes are owned by Tier 1.
    if (!t.hasWater) continue;
    const double span = double(kTileSide) * t.spacing;
    const double ox = double(t.key.tx) * span;
    const double oz = double(t.key.tz) * span;
    loXZ[0] = std::min(loXZ[0], ox);
    loXZ[1] = std::min(loXZ[1], oz);
    hiXZ[0] = std::max(hiXZ[0], ox + span);
    hiXZ[1] = std::max(hiXZ[1], oz + span);
    any = true;
  }
  return any;
}

std::vector<std::array<float, 6>> LayeredFlow::cachedWetBoxes() const {
  std::vector<std::array<float, 6>> boxes;
  for (const auto& t : tiles_) {
    // Exclude boundary-only lake tiles so culling and optical grid stay tight around solver water.
    if (!t.hasWater) continue;
    if (!isPlanet()) {
      const float span = float(kTileSide) * float(t.spacing);
      const float ox = float(t.key.tx) * span;
      const float oz = float(t.key.tz) * span;
      boxes.push_back({ox, t.minFloorY, oz, ox + span, t.maxCeilY, oz + span});
    } else {
      vec3 lo(1e30f), hi(-1e30f);
      const double cs[2] = {0.0, double(kTileSide)};
      const double es[2] = {double(t.minFloorY), double(t.maxCeilY)};
      for (double lx : cs)
        for (double lz : cs)
          for (double e : es) {
            const vec3 p = worldPos(t.key, lx, lz, e);
            lo = hlslpp::min(lo, p);
            hi = hlslpp::max(hi, p);
          }
      boxes.push_back({float(lo.x), float(lo.y), float(lo.z), float(hi.x), float(hi.y), float(hi.z)});
    }
  }
  return boxes;
}

void LayeredFlow::forEachTile(const std::function<void(u32 id, const MeshTileView&)>& fn, bool syncAll) const {
  if (syncAll) syncToCpu();
  for (u32 id = 0; id < tiles_.size(); ++id) {
    const auto& t = tiles_[id];
    fn(id, {t.key, t.key.tx, t.key.tz, t.spacing, t.gen, t.hasWater, t.hasBoundary,
            t.minFloorY, t.maxCeilY, &t.area, &t.layers, &t.portals, t.near});
  }
}

void LayeredFlow::setDensity(DensityFn density, const std::array<double, 3>& lo, const std::array<double, 3>& hi) {
  setDensity(std::move(density), {{lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]}});
}

void LayeredFlow::setDensity(DensityFn density, const std::vector<std::array<double, 6>>& regions) {
  density_ = std::move(density);
  if (tiles_.empty() || regions.empty()) return;

  // Merge all edit boxes per existing tile into a single tight column rect & elevation range.
  struct TileEdit {
    i32 lx0 = kTileSide, lz0 = kTileSide, lx1 = -1, lz1 = -1;
    double elevLo = 1e30, elevHi = -1e30;
  };
  HashMap<u32, TileEdit> editMap;

  const double pad = std::max(set_.spacing, 1.0);
  for (const auto& r : regions) {
    const std::array<double, 3> lo{r[0], r[1], r[2]};
    const std::array<double, 3> hi{r[3], r[4], r[5]};
    // Sentinel whole-field reset (e.g. +/-1e30): rebuild all existing tiles.
    if ((hi[0] - lo[0]) > 1e12 || (hi[1] - lo[1]) > 1e12 || (hi[2] - lo[2]) > 1e12) {
      for (u32 id = 0; id < tiles_.size(); ++id) {
        auto& te = editMap[id];
        te.lx0 = 0;
        te.lz0 = 0;
        te.lx1 = kTileSide - 1;
        te.lz1 = kTileSide - 1;
        te.elevLo = set_.scanMinY;
        te.elevHi = set_.scanMaxY;
      }
      break;
    }
    projectBoxToTiles(lo, hi, pad,
                      [&](const TileKey& tk, i32 lx0, i32 lz0, i32 lx1, i32 lz1, double eLo, double eHi) {
                        const u32 id = findTile(tk);
                        if (id == kNone) return;
                        auto& te = editMap[id];
                        te.lx0 = std::min(te.lx0, lx0);
                        te.lz0 = std::min(te.lz0, lz0);
                        te.lx1 = std::max(te.lx1, lx1);
                        te.lz1 = std::max(te.lz1, lz1);
                        te.elevLo = std::min(te.elevLo, eLo);
                        te.elevHi = std::max(te.elevHi, eHi);
                      });
  }
  if (editMap.empty()) return;

  // Download the affected tiles whose water is on the GPU, and those that
  // dried out there while the CPU's copy still holds what they had: it is
  // carried over to the new columns below, which brought that water back.
  if (gpu_) {
    std::vector<u32> toDownload;
    for (const auto& [id, te] : editMap) {
      const auto& t = tiles_[id];
      if (t.deviceOnly && (t.hasWater || t.cpuHadWater || t.hasBoundary)) toDownload.push_back(id);
    }
    if (!toDownload.empty()) {
      gpu_->download(*this, toDownload);
      summarized_ = false;
    }
  }

  struct EditJob {
    u32 id;
    TileEdit te;
  };
  std::vector<EditJob> jobs;
  jobs.reserve(editMap.size());
  for (const auto& [id, te] : editMap) jobs.push_back({id, te});

  std::vector<std::vector<std::pair<u32, i64>>> deferredTrades(jobs.size());
  std::vector<u64> deferredPending(jobs.size(), 0);

  // Rebuild each affected tile once and in parallel, touching ONLY edited columns.
  parallelFor(jobs.size(), [&](size_t j) {
    const u32 id = jobs[j].id;
    const auto& te = jobs[j].te;
    auto& t = tiles_[id];

    struct Saved {
      float floorY, ceilY;
      u64 waterQ;
      bool valid, boundary;
    };
    const i32 w = te.lx1 - te.lx0 + 1;
    const i32 d = te.lz1 - te.lz0 + 1;
    std::vector<Saved> old(size_t(w * d) * kMaxLayers);

    for (i32 lz = te.lz0; lz <= te.lz1; ++lz) {
      for (i32 lx = te.lx0; lx <= te.lx1; ++lx) {
        const u32 c = colIdx(lx, lz);
        const size_t base = size_t((lz - te.lz0) * w + (lx - te.lx0)) * kMaxLayers;
        double colLo = te.elevLo;
        double colHi = te.elevHi;
        for (u32 k = 0; k < kMaxLayers; ++k) {
          const auto& L = t.layers[c * kMaxLayers + k];
          old[base + k] = {L.floorY, L.ceilY, L.waterQ, (L.flags & kLayerValid) != 0,
                           (L.flags & kLayerBoundary) != 0};
          if (L.flags & kLayerValid) {
            colLo = std::min(colLo, double(L.floorY));
            if (L.ceilY < kSkyCeil * 0.5f) colHi = std::max(colHi, double(L.ceilY));
            else colHi = std::max(colHi, double(L.floorY) + 4.0);
          }
        }
        extractColumn(t, lx, lz, colLo - 8.0, colHi + 8.0, bool(edited_));
      }
    }

    rebuildBoundaryRange(id, te.lx0, te.lz0, te.lx1, te.lz1, &deferredTrades[j]);

    // Conservatively remap old non-boundary water on edited columns.
    u64 localPending = 0;
    for (i32 lz = te.lz0; lz <= te.lz1; ++lz) {
      for (i32 lx = te.lx0; lx <= te.lx1; ++lx) {
        const u32 c = colIdx(lx, lz);
        const size_t base = size_t((lz - te.lz0) * w + (lx - te.lx0)) * kMaxLayers;
        for (u32 ok = 0; ok < kMaxLayers; ++ok) {
          const auto& s = old[base + ok];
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
            if (!placed) localPending += s.waterQ;
          }
        }
      }
    }
    deferredPending[j] = localPending;

    updateTileBounds(t);
    u64 massQ = 0;
    u32 wetCols = 0;
    for (u32 c = 0; c < kTileCols; ++c) {
      bool wet = false;
      for (u32 k = 0; k < kMaxLayers; ++k) {
        const auto& L = t.layers[c * kMaxLayers + k];
        if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary) && L.waterQ > 0) {
          massQ += L.waterQ;
          wet = true;
        }
      }
      if (wet) ++wetCols;
    }
    t.hasWater = massQ > 0;
    t.cpuHadWater = t.hasWater;
    t.cachedMassQ = massQ;
    t.cachedWetCols = wetCols;
    t.deviceOnly = false;
    t.awake = true;
    t.calmTicks = 0;
    t.dirtyGeo = true;
    t.dirtyState = true;
    ++t.gen;
    updateHeads(t);
  });

  for (size_t j = 0; j < jobs.size(); ++j) {
    pendingQ_ += deferredPending[j];
    for (const auto& [key, dq] : deferredTrades[j]) {
      exchangeQ_[key] += dq;
      exchangedQ_ += dq;
    }
  }
  summarized_ = false;

  // Rebuild portals ONLY for edited columns (plus -1 neighbor columns) in parallel.
  struct PortalJob {
    u32 id;
    i32 lx0, lz0, lx1, lz1;
  };
  HashMap<u32, PortalJob> pJobs;
  auto addPortalJob = [&](u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1) {
    auto it = pJobs.find(id);
    if (it == pJobs.end()) {
      pJobs.emplace(id, PortalJob{id, lx0, lz0, lx1, lz1});
    } else {
      it->second.lx0 = std::min(it->second.lx0, lx0);
      it->second.lz0 = std::min(it->second.lz0, lz0);
      it->second.lx1 = std::max(it->second.lx1, lx1);
      it->second.lz1 = std::max(it->second.lz1, lz1);
    }
  };
  for (const auto& job : jobs) {
    const u32 id = job.id;
    const auto& te = job.te;
    addPortalJob(id, std::max(0, te.lx0 - 1), std::max(0, te.lz0 - 1), te.lx1, te.lz1);
    if (te.lx0 == 0 && tiles_[id].near[1] != kNone)
      addPortalJob(tiles_[id].near[1], kTileSide - 1, te.lz0, kTileSide - 1, te.lz1);
    if (te.lz0 == 0 && tiles_[id].near[3] != kNone)
      addPortalJob(tiles_[id].near[3], te.lx0, kTileSide - 1, te.lx1, kTileSide - 1);
  }
  std::vector<PortalJob> pList;
  pList.reserve(pJobs.size());
  for (const auto& [id, job] : pJobs) pList.push_back(job);
  parallelFor(pList.size(), [&](size_t i) {
    rebuildPortalsRange(pList[i].id, pList[i].lx0, pList[i].lz0, pList[i].lx1, pList[i].lz1);
  });
  std::vector<u32> seamTiles;
  for (const auto& job : jobs) {
    if (isOnFaceBoundary(tiles_[job.id].key)) seamTiles.push_back(job.id);
  }
  if (!seamTiles.empty()) rebuildSeams(&seamTiles);
}

void LayeredFlow::setReservoir3D(Reservoir3DFn reservoir, TileFilter filter) {
  reservoir3D_ = std::move(reservoir);
  if (tiles_.empty()) return;

  std::vector<u32> affected;
  affected.reserve(tiles_.size());
  for (u32 id = 0; id < tiles_.size(); ++id) {
    if (!filter || filter(tiles_[id].key)) affected.push_back(id);
  }
  if (affected.empty()) return;

  if (gpu_) {
    std::vector<u32> toDownload;
    for (u32 id : affected) {
      const auto& t = tiles_[id];
      if (t.deviceOnly && (t.hasWater || t.cpuHadWater)) toDownload.push_back(id);
    }
    if (!toDownload.empty()) gpu_->download(*this, toDownload);
  }
  for (u32 id : affected) {
    // Dry/boundary-only tiles have zero solver water on GPU; clear deviceOnly so
    // any boundary->non-boundary transition uploads its cleared state to GPU.
    tiles_[id].deviceOnly = false;
    rebuildBoundary(id);
  }
  summarized_ = false;
}

void LayeredFlow::setReservoir(ReservoirFn reservoir) {
  if (!reservoir) {
    setReservoir3D({});
    return;
  }
  setReservoir3D([fn = std::move(reservoir)](const vec3& datumPos, const vec3&) {
    return fn(double(datumPos.x), double(datumPos.z));
  });
}

void LayeredFlow::useGpu(GpuLayeredFlow* gpu, bool resident) {
  if (gpu_ && gpu_ != gpu) syncToCpu();
  gpu_ = gpu;
  resident_ = gpu && resident;
  summarized_ = false;
  // It has nothing of this yet. Run without its seams, the GPU reads past
  // their buffer and hangs.
  dirtySeams_ = !seams_.empty();
  for (auto& t : tiles_) {
    t.dirtyGeo = true;
    t.dirtyState = true;
    t.dirtyFlux = true;
  }
}

std::vector<std::pair<u32, double>> LayeredFlow::heldByReservoirs() const {
  std::vector<u32> ids, toDownload;
  for (u32 id = 0; id < tiles_.size(); ++id) {
    const auto& t = tiles_[id];
    if (t.underLake.none()) continue;
    ids.push_back(id);
    if (gpu_ && t.deviceOnly && (t.hasWater || t.cpuHadWater)) toDownload.push_back(id);
  }
  if (!toDownload.empty()) gpu_->download(*this, toDownload);
  HashMap<u32, double> held;
  for (u32 id : ids) {
    const auto& t = tiles_[id];
    for (u32 c = 0; c < kTileCols; ++c) {
      if (!t.underLake[c] || !reservoir3D_) continue;
      // The reservoir as rebuildBoundaryRange saw it: the same function
      // until the next setReservoir3D, which refreshes this mask.
      vec3 datumPos, upDir;
      columnRay(t.key, double(c % kTileSide) + 0.5, double(c / kTileSide) + 0.5, datumPos, upDir);
      const auto st = reservoir3D_(datumPos, upDir);
      if (!st) continue;
      const double area = double(t.area[c]), level = st->level, bed = st->bed;
      double v = 0;
      for (u32 k = 0; k < kMaxLayers; ++k) {
        const Layer& L = t.layers[c * kMaxLayers + k];
        if (!(L.flags & kLayerValid)) break; // valid layers come first
        if ((L.flags & kLayerBoundary) || !L.waterQ) continue;
        const double floor = L.floorY, top = floor + double(L.waterQ) * kQuantum / area;
        v += std::max(0.0, std::min(top, level) - std::max(floor, bed)) * area;
      }
      if (v > 0) held[st->key] += v;
    }
  }
  std::vector<std::pair<u32, double>> out(held.begin(), held.end());
  std::sort(out.begin(), out.end());
  return out;
}

void LayeredFlow::syncToCpu() const {
  if (!gpu_) return;
  std::vector<u32> ids;
  for (u32 id = 0; id < tiles_.size(); ++id)
    if (tiles_[id].deviceOnly) ids.push_back(id);
  if (!ids.empty()) gpu_->download(*this, ids);
  summarized_ = false;
}

void LayeredFlow::syncWetTiles() const {
  if (!gpu_) return;
  std::vector<u32> ids;
  for (u32 id = 0; id < tiles_.size(); ++id) {
    const auto& t = tiles_[id];
    // Never download boundary-only lake tiles: their water is rendered by Tier 1.
    if (t.deviceOnly && (t.hasWater || t.cpuHadWater)) ids.push_back(id);
  }
  if (!ids.empty()) gpu_->download(*this, ids);
}

void LayeredFlow::syncWetTilesInRect(double loX, double loZ, double hiX, double hiZ) const {
  if (!gpu_) return;
  if (isPlanet()) {
    syncWetTiles();
    return;
  }
  std::vector<u32> ids;
  for (u32 id = 0; id < tiles_.size(); ++id) {
    const auto& t = tiles_[id];
    if (!t.deviceOnly || !(t.hasWater || t.cpuHadWater)) continue;
    const double span = double(kTileSide) * t.spacing;
    const double ox = double(t.key.tx) * span, oz = double(t.key.tz) * span;
    if (ox + span <= loX || ox >= hiX || oz + span <= loZ || oz >= hiZ) continue;
    ids.push_back(id);
  }
  if (!ids.empty()) gpu_->download(*this, ids);
}

void LayeredFlow::syncTilesUnder(const std::vector<vec3>& points) const {
  if (!gpu_) return;
  std::vector<u32> ids;
  for (const vec3& p : points) {
    TileKey tk{};
    i32 lx = 0, lz = 0;
    double elev = 0.0;
    if (!locateWorld(p, tk, lx, lz, elev)) continue;
    const u32 id = findTile(tk);
    if (id != kNone && tiles_[id].deviceOnly) ids.push_back(id);
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  if (!ids.empty()) gpu_->download(*this, ids);
}

bool LayeredFlow::isOnFaceBoundary(const TileKey& k) const {
  if (!isPlanet()) return false;
  const i32 n = i32(set_.planetFaceTiles);
  return k.tx == 0 || k.tx == n - 1 || k.tz == 0 || k.tz == n - 1;
}

LayeredFlow::TileKey LayeredFlow::crossFaceTileKey(const TileKey& k, u32 side) const {
  const u32 M = set_.planetFaceTiles * u32(kTileSide);
  const i32 gx = k.tx * kTileSide + (side == 0 ? kTileSide - 1 : (side == 1 ? 0 : kTileSide / 2));
  const i32 gz = k.tz * kTileSide + (side == 2 ? kTileSide - 1 : (side == 3 ? 0 : kTileSide / 2));
  u32 nbFace = 0;
  i32 nbGx = 0, nbGz = 0;
  crossFaceCell(u32(k.face), gx, gz, side, M, nbFace, nbGx, nbGz);
  return {i32(nbFace), nbGx / kTileSide, nbGz / kTileSide, k.level};
}

void LayeredFlow::rebuildSeams(const std::vector<u32>* onlyTiles) {
  if (!isPlanet() && !hasMultiLevel_) {
    seams_.clear();
    seamColorOffsets_.clear();
    dirtySeams_ = false;
    return;
  }

  // Incremental rebuild: preserve existing seams (and their fluxQ momentum!) on
  // untouched edges, and rebuild only edges incident to `onlyTiles`.
  std::vector<u8> touched;
  std::vector<SeamPortal> kept;
  if (onlyTiles && !onlyTiles->empty()) {
    touched.assign(tiles_.size(), 0u);
    for (u32 id : *onlyTiles)
      if (id < touched.size()) touched[id] = 1u;
    kept.reserve(seams_.size());
    for (const auto& S : seams_) {
      if (S.tileA < touched.size() && S.tileB < touched.size() && !touched[S.tileA] && !touched[S.tileB])
        kept.push_back(S);
    }
  }
  seams_ = std::move(kept);

  const i32 nTiles = i32(set_.planetFaceTiles);
  const u32 M = set_.planetFaceTiles * u32(kTileSide);
  constexpr i32 dx[4] = {1, -1, 0, 0};
  constexpr i32 dz[4] = {0, 0, 1, -1};

  for (u32 id = 0; id < tiles_.size(); ++id) {
    const auto& tA = tiles_[id];
    if (!isOnFaceBoundary(tA.key)) continue;
    for (u32 s = 0; s < 4; ++s) {
      const i32 ntx = tA.key.tx + dx[s];
      const i32 ntz = tA.key.tz + dz[s];
      if (ntx >= 0 && ntx < nTiles && ntz >= 0 && ntz < nTiles) continue; // interior same-face edge

      const TileKey nbKey = crossFaceTileKey(tA.key, s);
      const u32 nbId = findTile(nbKey);
      if (nbId == kNone) continue;
      // Canonical face ordering ensures each cross-face edge is built once.
      if (tA.key.face > nbKey.face) continue;
      if (!touched.empty() && !touched[id] && !touched[nbId]) continue;

      const auto& tB = tiles_[nbId];
      const float edgeH = float(0.5 * (tA.spacing + tB.spacing));

      for (i32 kEdge = 0; kEdge < kTileSide; ++kEdge) {
        const i32 lxA = (s == 0) ? (kTileSide - 1) : ((s == 1) ? 0 : kEdge);
        const i32 lzA = (s == 2) ? (kTileSide - 1) : ((s == 3) ? 0 : kEdge);
        const i32 gxA = tA.key.tx * kTileSide + lxA;
        const i32 gzA = tA.key.tz * kTileSide + lzA;
        u32 nbFace = 0;
        i32 nbGx = 0, nbGz = 0;
        crossFaceCell(u32(tA.key.face), gxA, gzA, s, M, nbFace, nbGx, nbGz);
        const i32 lxB = nbGx % kTileSide;
        const i32 lzB = nbGz % kTileSide;
        const u32 cA = colIdx(lxA, lzA);
        const u32 cB = colIdx(lxB, lzB);

        u32 ia = 0, ib = 0, pCount = 0;
        while (ia < kMaxLayers && ib < kMaxLayers && pCount < kMaxPortals) {
          const Layer& LA = tA.layers[cA * kMaxLayers + ia];
          const Layer& LB = tB.layers[cB * kMaxLayers + ib];
          if (!(LA.flags & kLayerValid)) break;
          if (!(LB.flags & kLayerValid)) break;

          const float sill = std::max(LA.floorY, LB.floorY);
          const float lintel = std::min(LA.ceilY, LB.ceilY);
          if (lintel - sill >= float(set_.minOpening)) {
            Opening open[kMaxPortals];
            Wall wall;
            const u32 ways = openings(worldPos(tA.key, double(lxA) + 0.5, double(lzA) + 0.5, double(sill)),
                                      worldPos(tB.key, double(lxB) + 0.5, double(lzB) + 0.5, double(sill)), sill, lintel, open, wall);
            for (u32 w = 0; w < ways && pCount < kMaxPortals; ++w) {
              const auto [lo, hi] = open[w];
              float aperture = 1.0f;
              if (density_) {
                const float topSample = hi < kSkyCeil * 0.5f ? hi : lo + 2.0f * edgeH;
                const float span = std::max(topSample - lo, float(set_.minOpening));
                u32 openHits = 0;
                constexpr float yf[2] = {0.25f, 0.75f};
                for (float fy : yf) {
                  const double sy = double(lo + fy * span);
                  const vec3 pA = worldPos(tA.key, double(lxA) + 0.5, double(lzA) + 0.5, sy);
                  const vec3 pB = worldPos(tB.key, double(lxB) + 0.5, double(lzB) + 0.5, sy);
                  if (density_(0.5f * (pA + pB)) > 0.0f) ++openHits;
                }
                aperture = float(openHits) * 0.5f;
              }
              if (aperture > 0.0f) {
                SeamPortal sp{};
                sp.tileA = id;
                sp.tileB = nbId;
                sp.colA = u16(cA);
                sp.colB = u16(cB);
                sp.layerA = u8(ia);
                sp.layerB = u8(ib);
                sp.flags = kPortalValid;
                sp.color = 0;
                sp.sillY = lo;
                sp.lintelY = hi;
                sp.aperture = aperture;
                sp.fluxQ = 0.0f;
                sp.spacing = edgeH;
                seams_.push_back(sp);
                ++pCount;
              }
            }
          }
          if (LA.ceilY < LB.ceilY) ++ia;
          else ++ib;
        }
      }
    }
  }

  // Phase H5: 2:1 cross-level SeamPortals between coarse tiles (level L) and fine
  // child tiles (level L - 1) when no same-level neighbor exists on side `s`.
  if (hasMultiLevel_) {
    for (u32 id = 0; id < tiles_.size(); ++id) {
      const auto& tA = tiles_[id];
      if (tA.key.level == 0) continue;
      const u8 fineLevel = u8(tA.key.level - 1u);
      for (u32 s = 0; s < 4; ++s) {
        if (tA.near[s] != kNone) continue;
        for (i32 sub = 0; sub < 2; ++sub) {
          TileKey fk = tA.key;
          fk.level = fineLevel;
          if (s == 0) {
            fk.tx = (tA.key.tx + 1) * 2;
            fk.tz = tA.key.tz * 2 + sub;
          } else if (s == 1) {
            fk.tx = tA.key.tx * 2 - 1;
            fk.tz = tA.key.tz * 2 + sub;
          } else if (s == 2) {
            fk.tx = tA.key.tx * 2 + sub;
            fk.tz = (tA.key.tz + 1) * 2;
          } else {
            fk.tx = tA.key.tx * 2 + sub;
            fk.tz = tA.key.tz * 2 - 1;
          }
          const u32 nbId = findTile(fk);
          if (nbId == kNone) continue;
          if (!touched.empty() && !touched[id] && !touched[nbId]) continue;

          const auto& tB = tiles_[nbId];
          const float fineH = float(tB.spacing);
          for (i32 kC = 0; kC < kTileSide / 2; ++kC) {
            const i32 coarseIdx = sub * (kTileSide / 2) + kC;
            const i32 lxA = (s == 0) ? (kTileSide - 1) : ((s == 1) ? 0 : coarseIdx);
            const i32 lzA = (s == 2) ? (kTileSide - 1) : ((s == 3) ? 0 : coarseIdx);
            const u32 cA = colIdx(lxA, lzA);
            for (i32 subCol = 0; subCol < 2; ++subCol) {
              const i32 fineIdx = kC * 2 + subCol;
              const i32 lxB = (s == 0) ? 0 : ((s == 1) ? (kTileSide - 1) : fineIdx);
              const i32 lzB = (s == 2) ? 0 : ((s == 3) ? (kTileSide - 1) : fineIdx);
              const u32 cB = colIdx(lxB, lzB);

              u32 ia = 0, ib = 0, pCount = 0;
              while (ia < kMaxLayers && ib < kMaxLayers && pCount < kMaxPortals) {
                const Layer& LA = tA.layers[cA * kMaxLayers + ia];
                const Layer& LB = tB.layers[cB * kMaxLayers + ib];
                if (!(LA.flags & kLayerValid)) break;
                if (!(LB.flags & kLayerValid)) break;

                const float sill = std::max(LA.floorY, LB.floorY);
                const float lintel = std::min(LA.ceilY, LB.ceilY);
                if (lintel - sill >= float(set_.minOpening)) {
                  Opening open[kMaxPortals];
                  Wall wall;
                  const u32 ways = openings(worldPos(tA.key, double(lxA) + 0.5, double(lzA) + 0.5, double(sill)),
                                            worldPos(tB.key, double(lxB) + 0.5, double(lzB) + 0.5, double(sill)), sill, lintel, open, wall);
                  for (u32 w = 0; w < ways && pCount < kMaxPortals; ++w) {
                    const auto [lo, hi] = open[w];
                    float aperture = 1.0f;
                    if (density_) {
                      const float topSample = hi < kSkyCeil * 0.5f ? hi : lo + 2.0f * fineH;
                      const float span = std::max(topSample - lo, float(set_.minOpening));
                      u32 openHits = 0;
                      constexpr float yf[2] = {0.25f, 0.75f};
                      for (float fy : yf) {
                        const double sy = double(lo + fy * span);
                        const vec3 pA = worldPos(tA.key, double(lxA) + 0.5, double(lzA) + 0.5, sy);
                        const vec3 pB = worldPos(tB.key, double(lxB) + 0.5, double(lzB) + 0.5, sy);
                        if (density_(0.5f * (pA + pB)) > 0.0f) ++openHits;
                      }
                      aperture = float(openHits) * 0.5f;
                    }
                    if (aperture > 0.0f) {
                      SeamPortal sp{};
                      sp.tileA = id;
                      sp.tileB = nbId;
                      sp.colA = u16(cA);
                      sp.colB = u16(cB);
                      sp.layerA = u8(ia);
                      sp.layerB = u8(ib);
                      sp.flags = kPortalValid;
                      sp.color = 0;
                      sp.sillY = lo;
                      sp.lintelY = hi;
                      sp.aperture = aperture;
                      sp.fluxQ = 0.0f;
                      sp.spacing = fineH;
                      seams_.push_back(sp);
                      ++pCount;
                    }
                  }
                }
                if (LA.ceilY < LB.ceilY) ++ia;
                else ++ib;
              }
            }
          }
        }
      }
    }
  }

  // Greedy conflict coloring by (tile, col, layer) endpoint so no two same-color
  // seams ever write to the same layerState or boundaryInfo slot concurrently on GPU
  // (even when a tall layer meets cave + open sky across a seam, or at cube corners).
  HashMap<u64, u64> usedColors;
  usedColors.reserve(seams_.size() * 2);
  u32 numColors = 0;
  for (auto& S : seams_) {
    const u64 epA = (u64(S.tileA) << 12u) | (u64(S.colA) << 4u) | u64(S.layerA);
    const u64 epB = (u64(S.tileB) << 12u) | (u64(S.colB) << 4u) | u64(S.layerB);
    const u64 mask = usedColors[epA] | usedColors[epB];
    const u32 c = std::min<u32>(u32(std::countr_one(mask)), 63u);
    S.color = u8(c);
    usedColors[epA] |= (u64(1) << c);
    usedColors[epB] |= (u64(1) << c);
    numColors = std::max(numColors, c + 1u);
  }

  std::stable_sort(seams_.begin(), seams_.end(),
                   [](const SeamPortal& a, const SeamPortal& b) { return a.color < b.color; });
  seamColorOffsets_.assign(numColors + 1u, 0u);
  for (u32 i = 0; i < seams_.size(); ++i) {
    // Assign portalId AFTER sorting so host DropEvent lookup seams_[id & ~bit] is exact!
    seams_[i].portalId = (1u << 31u) | i;
    ++seamColorOffsets_[size_t(seams_[i].color) + 1u];
  }
  for (u32 c = 1; c <= numColors; ++c) seamColorOffsets_[c] += seamColorOffsets_[c - 1u];
  dirtySeams_ = true;
}

void LayeredFlow::ensureHalos() {
  // Ensure every awake tile holding SOLVER water (`hasWater`) has its 4 cardinal
  // neighbors allocated (including across cube-sphere face seams!), and wake any
  // sleeping neighbor touching it. Boundary-only lake tiles MUST NOT expand halos.
  // Only water that moved last tick (calmTicks 0) reaches out: an awake but
  // calm tile has nothing to send its neighbours, and letting it wake them
  // made two calm wet tiles whose counts were out of step wake each other
  // forever, one falling asleep just as the other woke it.
  const u32 initial = u32(tiles_.size());
  std::vector<std::tuple<u32, double, double>> created;
  constexpr i32 dx[4] = {1, -1, 0, 0};
  constexpr i32 dz[4] = {0, 0, 1, -1};

  for (u32 id = 0; id < initial; ++id) {
    const auto& t = tiles_[id];
    if (!t.awake || !t.hasWater || t.calmTicks > 0) continue;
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
      if (hasMultiLevel_) {
        // Check if a coarser parent (level+1) or finer children (level-1) already occupy side `s`.
        bool covered = false;
        auto div2 = [](i32 v) { return v >= 0 ? v / 2 : (v - 1) / 2; };
        if (t.key.level < 4) {
          const TileKey pk{t.key.face, div2(nk.tx), div2(nk.tz), u8(t.key.level + 1)};
          if (const u32 pid = findTile(pk); pid != kNone) {
            if (!tiles_[pid].awake) {
              tiles_[pid].awake = true;
              tiles_[pid].calmTicks = 0;
            }
            covered = true;
          }
        }
        if (!covered && t.key.level > 0) {
          for (i32 sub = 0; sub < 2; ++sub) {
            TileKey fk = t.key;
            fk.level = u8(t.key.level - 1);
            if (s == 0) { fk.tx = (t.key.tx + 1) * 2; fk.tz = t.key.tz * 2 + sub; }
            else if (s == 1) { fk.tx = t.key.tx * 2 - 1; fk.tz = t.key.tz * 2 + sub; }
            else if (s == 2) { fk.tx = t.key.tx * 2 + sub; fk.tz = (t.key.tz + 1) * 2; }
            else { fk.tx = t.key.tx * 2 + sub; fk.tz = t.key.tz * 2 - 1; }
            if (const u32 fid = findTile(fk); fid != kNone) {
              if (!tiles_[fid].awake) {
                tiles_[fid].awake = true;
                tiles_[fid].calmTicks = 0;
              }
              covered = true;
            }
          }
        }
        if (covered) continue;
      }
      if (isPlanet()) {
        if (nk.tx < 0 || nk.tz < 0 || nk.tx >= i32(set_.planetFaceTiles) || nk.tz >= i32(set_.planetFaceTiles)) {
          nk = crossFaceTileKey(t.key, s);
          if (const u32 existing = findTile(nk); existing != kNone) {
            auto& nb = tiles_[existing];
            if (!nb.awake) {
              nb.awake = true;
              nb.calmTicks = 0;
            }
            continue;
          }
        }
      }
      created.emplace_back(ensureTile(nk, false), double(t.minFloorY) - 24.0, double(t.maxCeilY) + 24.0);
    }
  }
  if (created.empty()) return;
  std::vector<std::vector<std::pair<u32, i64>>> trades(created.size());
  parallelFor(created.size(), [&](size_t i) {
    const auto [id, yLo, yHi] = created[i];
    extractColumns(tiles_[id], yLo, yHi);
    rebuildBoundaryRange(id, 0, 0, kTileSide - 1, kTileSide - 1, &trades[i]);
  });
  for (const auto& tr : trades) {
    for (const auto& [key, dq] : tr) {
      exchangeQ_[key] += dq;
      exchangedQ_ += dq;
    }
  }
  struct PortalJob {
    u32 id;
    i32 lx0, lz0, lx1, lz1;
  };
  HashMap<u32, PortalJob> pJobs;
  auto addPortalJob = [&](u32 id, i32 lx0, i32 lz0, i32 lx1, i32 lz1) {
    auto it = pJobs.find(id);
    if (it == pJobs.end()) {
      pJobs.emplace(id, PortalJob{id, lx0, lz0, lx1, lz1});
    } else {
      it->second.lx0 = std::min(it->second.lx0, lx0);
      it->second.lz0 = std::min(it->second.lz0, lz0);
      it->second.lx1 = std::max(it->second.lx1, lx1);
      it->second.lz1 = std::max(it->second.lz1, lz1);
    }
  };
  std::vector<u32> seamTiles;
  for (const auto& [id, yLo, yHi] : created) {
    tiles_[id].awake = true;
    tiles_[id].calmTicks = 0;
    if (isOnFaceBoundary(tiles_[id].key)) seamTiles.push_back(id);
    addPortalJob(id, 0, 0, kTileSide - 1, kTileSide - 1);
    if (tiles_[id].near[1] != kNone) addPortalJob(tiles_[id].near[1], kTileSide - 1, 0, kTileSide - 1, kTileSide - 1);
    if (tiles_[id].near[3] != kNone) addPortalJob(tiles_[id].near[3], 0, kTileSide - 1, kTileSide - 1, kTileSide - 1);
  }
  std::vector<PortalJob> pList;
  pList.reserve(pJobs.size());
  for (const auto& [id, job] : pJobs) pList.push_back(job);
  // Loaded water runs already when it gets its dry neighbours, as a save has
  // only the wet tiles; two of them at once span the whole tile.
  std::vector<u32> onDevice;
  for (const auto& job : pList)
    if (gpu_ && tiles_[job.id].deviceOnly && (tiles_[job.id].hasWater || tiles_[job.id].cpuHadWater)) onDevice.push_back(job.id);
  if (!onDevice.empty()) gpu_->download(*this, onDevice);
  parallelFor(pList.size(), [&](size_t i) {
    rebuildPortalsRange(pList[i].id, pList[i].lx0, pList[i].lz0, pList[i].lx1, pList[i].lz1, true);
  });
  if (!seamTiles.empty()) rebuildSeams(&seamTiles);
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
          double qPrev = double(P.fluxQ);
          if (set_.advectMomentum) {
            // The velocity arriving from upstream along this face's axis: the
            // face behind A when the water moves A -> B, the face beyond B
            // when it moves back, over the depth of the column between them.
            // Without such a face (a cube edge, the domain's end) the face
            // keeps its own. layered_flow.comp's P_FLUX does the same.
            const double uF = qPrev / Ap;
            bool found = false;
            double uUp = 0.0;
            const auto upstream = [&](const Tile& U, u32 uc, u32 layer, bool matchB, const Tile& mid, u32 mc) {
              for (u32 q = 0; q < kMaxPortals; ++q) {
                const u32 qi = (axis * kTileCols + uc) * kMaxPortals + q;
                const Portal& Q = U.portals[qi];
                if (!(Q.flags & kPortalValid)) break;
                if ((matchB ? Q.layerB : Q.layerA) != layer) continue;
                const double d = double(mid.layers[mc * kMaxLayers + layer].waterQ) * kQuantum / double(mid.area[mc]);
                uUp = std::clamp(double(U.prevFlux[qi]) / (h * std::max(d, 0.05)), -vmax, vmax);
                found = true;
                return;
              }
            };
            if (uF > 0.0) {
              i32 px = lx - (axis == 0 ? 1 : 0), pz = lz - (axis == 1 ? 1 : 0);
              u32 ut = id;
              if (px < 0) ut = t.near[1], px = kTileSide - 1;
              else if (pz < 0) ut = t.near[3], pz = kTileSide - 1;
              if (ut != kNone && tiles_[ut].awake) upstream(tiles_[ut], colIdx(px, pz), P.layerA, true, t, cA);
            } else if (uF < 0.0) {
              upstream(tB, cB, P.layerB, false, tB, cB);
            }
            if (found) {
              const double a = std::min(std::abs(uF) * dt / h, 1.0);
              qPrev = (uF - a * (uF - uUp)) * Ap;
            }
          }
          double qStar = qPrev + dt * g * Ap * (dH / h);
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
              vec3 dPos, dVel;
              portalDropPosVel(id, axis, lx, lz, P.sillY + 0.5f * std::min(openH, 1.0f), v, dPos, dVel);
              drops_.push_back({
                  dPos,
                  dVel,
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
              vec3 dPos, dVel;
              portalDropPosVel(nbTile, axis, px, pz, P.sillY + 0.5f * std::min(openH, 1.0f), v, dPos, dVel);
              drops_.push_back({
                  dPos,
                  dVel,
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
      if (L.boundaryDeltaQ < 0 && set_.liveLakeRadius > 0.0)
        lakeInflow_[(u64(id) << 10) | (u64(c) << 2) | k] += u64(-L.boundaryDeltaQ);
      if (L.boundaryDeltaQ != 0) {
        exchangeQ_[L.reservoirKey] += L.boundaryDeltaQ;
        exchangedQ_ += L.boundaryDeltaQ;
        L.boundaryDeltaQ = 0;
      }
    }
  }
}

void LayeredFlow::updateSeamFluxes(double dt) {
  if (seams_.empty()) return;
  const double g = set_.gravity;
  const double drag = set_.drag;
  const double manning2 = set_.manning * set_.manning;
  const double dropTh = set_.dropThreshold;
  const double cd = set_.orificeCd;
  const double vmax = set_.speedLimit;

  for (auto& P : seams_) {
    if (!(P.flags & kPortalValid)) continue;
    const auto& tA = tiles_[P.tileA];
    const auto& tB = tiles_[P.tileB];
    if (!tA.awake || !tB.awake) {
      P.fluxQ = 0.0f;
      continue;
    }
    const Layer& LA = tA.layers[u32(P.colA) * kMaxLayers + P.layerA];
    const Layer& LB = tB.layers[u32(P.colB) * kMaxLayers + P.layerB];
    if ((LA.flags & kLayerBoundary) && (LB.flags & kLayerBoundary)) {
      P.fluxQ = 0.0f;
      continue;
    }
    const double h = double(P.spacing);
    const double sill = double(P.sillY);
    const double openH = double(P.lintelY) - sill;
    const bool dropB = double(LB.floorY) < sill - dropTh && double(LB.head) < sill - 0.5 * dropTh;
    const bool dropA = double(LA.floorY) < sill - dropTh && double(LA.head) < sill - 0.5 * dropTh;
    P.flags = u8(kPortalValid | (dropA ? kPortalDropA : 0) | (dropB ? kPortalDropB : 0));

    const double hA = dropA ? sill : std::max(double(LA.head), sill);
    const double hB = dropB ? sill : std::max(double(LB.head), sill);
    const double hEff = std::clamp(std::max(hA, hB) - sill, 0.0, openH);
    if (hEff <= 1e-6) {
      P.fluxQ = 0.0f;
      continue;
    }
    const double Ap = h * hEff * double(P.aperture);
    const double dH = hA - hB;
    const double qStar = double(P.fluxQ) + dt * g * Ap * (dH / h);
    const double vEst = std::abs(qStar) / std::max(Ap, 1e-6);
    const double quadDrag = manning2 * g * vEst / std::pow(std::max(hEff, 0.05), 4.0 / 3.0);
    double qNew = qStar / (1.0 + dt * (drag + quadDrag));
    const double vCap = std::min(vmax, cd * std::sqrt(2.0 * g * std::max(std::abs(dH), hEff)));
    const double qCap = Ap * vCap;
    P.fluxQ = float(std::clamp(qNew, -qCap, qCap));
  }
}

void LayeredFlow::advectSeamVolumes(double dt) {
  if (seams_.empty() || seamColorOffsets_.size() < 2) return;
  const double invQ = 1.0 / kQuantum;
  const u32 numColors = u32(seamColorOffsets_.size()) - 1u;
  for (u32 color = 0; color < numColors; ++color) {
    for (u32 i = seamColorOffsets_[color]; i < seamColorOffsets_[color + 1u]; ++i) {
      const auto& P = seams_[i];
      if (!(P.flags & kPortalValid) || P.fluxQ == 0.0f) continue;
      auto& tA = tiles_[P.tileA];
      auto& tB = tiles_[P.tileB];
      if (!tA.awake || !tB.awake) continue;

      Layer& LA = tA.layers[u32(P.colA) * kMaxLayers + P.layerA];
      Layer& LB = tB.layers[u32(P.colB) * kMaxLayers + P.layerB];
      const u64 want = u64(std::floor(std::abs(double(P.fluxQ)) * dt * invQ));
      if (!want) continue;

      const bool aToB = P.fluxQ > 0.0f;
      Layer& donor = aToB ? LA : LB;
      Layer& recv = aToB ? LB : LA;
      const bool isDrop = set_.emitDrops && (aToB ? ((P.flags & kPortalDropB) != 0) : ((P.flags & kPortalDropA) != 0));

      u64 paid = 0;
      if (donor.flags & kLayerBoundary) {
        paid = want;
        donor.boundaryDeltaQ += i64(paid);
      } else {
        paid = std::min(want, donor.waterQ);
        donor.waterQ -= paid;
      }
      if (!paid) continue;

      if (isDrop) {
        droppedQ_ += paid;
        const float openH = std::min(P.lintelY - P.sillY, 4.0f);
        const float v = float(std::abs(double(P.fluxQ)) / std::max(double(P.spacing) * double(std::max(openH, 0.2f)), 0.1));
        const double elev = double(P.sillY) + 0.5 * double(std::min(openH, 1.0f));
        const vec3 pA = worldPos(tA.key, double(P.colA % kTileSide) + 0.5, double(P.colA / kTileSide) + 0.5, elev);
        const vec3 pB = worldPos(tB.key, double(P.colB % kTileSide) + 0.5, double(P.colB / kTileSide) + 0.5, elev);
        const vec3 dir = aToB ? (pB - pA) : (pA - pB);
        const float dLen = float(hlslpp::length(dir));
        drops_.push_back({0.5f * (pA + pB), dLen > 1e-6f ? (dir / dLen) * v : vec3(0.0f),
                          u32(std::min<u64>(paid, ~u32(0))), P.portalId});
      } else if (recv.flags & kLayerBoundary) {
        recv.boundaryDeltaQ -= i64(paid);
      } else {
        recv.waterQ += paid;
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
  if (set_.advectMomentum) {
    parallelFor(awake.size(), [&](size_t i) {
      auto& t = tiles_[awake[i]];
      for (size_t p = 0; p < t.portals.size(); ++p) t.prevFlux[p] = t.portals[p].fluxQ;
    });
  }
  parallelFor(awake.size(), [&](size_t i) { updateFluxes(awake[i], dt); });
  updateSeamFluxes(dt);
  parallelFor(awake.size(), [&](size_t i) { updateOutScales(awake[i], dt); });
  if (set_.emitDrops) {
    for (u32 id : awake) advectVolumes(id, dt);
  } else {
    parallelFor(awake.size(), [&](size_t i) { advectVolumes(awake[i], dt); });
  }
  advectSeamVolumes(dt);
  for (u32 id : awake) exchangeBoundaries(id);
}

void LayeredFlow::disperseFilms() {
  // Once a tick, after the substeps: the CPU twin of P_SUMMARY's film loss
  // in layered_flow.comp, in the same float arithmetic. A column's film
  // moves if any face it shares, its own +X/+Z or its neighbours' toward
  // it, carries the layer faster than filmSpeed. Cross-face seams are not
  // looked at: a film creeping over a cube edge waits a few columns.
  if (!(set_.filmLifetime > 0.0)) return;
  const float rate = float(set_.tick / set_.filmLifetime);
  const float filmDepth = float(set_.filmDepth), filmSpeed = float(set_.filmSpeed);
  const float quantum = float(kQuantum);
  std::vector<u32> awake;
  for (u32 id = 0; id < tiles_.size(); ++id)
    if (tiles_[id].awake && tiles_[id].hasWater && !tiles_[id].stream) awake.push_back(id);
  std::vector<u64> lost(awake.size(), 0);
  parallelFor(awake.size(), [&](size_t i) {
    auto& t = tiles_[awake[i]];
    const auto flowOf = [&](const Tile& owner, u32 axis, u32 col, u32 k, bool asB) {
      float m = 0.0f;
      for (u32 p = 0; p < kMaxPortals; ++p) {
        const Portal& P = owner.portals[(axis * kTileCols + col) * kMaxPortals + p];
        if (!(P.flags & kPortalValid)) break;
        if ((asB ? P.layerB : P.layerA) == k) m = std::max(m, std::abs(P.fluxQ));
      }
      return m;
    };
    for (i32 lz = 0; lz < kTileSide; ++lz)
      for (i32 lx = 0; lx < kTileSide; ++lx) {
        const u32 c = colIdx(lx, lz);
        const float area = t.area[c];
        for (u32 k = 0; k < kMaxLayers; ++k) {
          Layer& L = t.layers[c * kMaxLayers + k];
          if (!(L.flags & kLayerValid)) continue;
          if ((L.flags & (kLayerBoundary | kLayerRoofed)) || L.waterQ == 0 || (L.waterQ >> 32)) continue;
          const float depth = float(L.waterQ) * quantum / area;
          if (!(depth < filmDepth)) continue;
          float flux = std::max(flowOf(t, 0, c, k, false), flowOf(t, 1, c, k, false));
          const Tile* wx = lx > 0 ? &t : (t.near[1] != kNone ? &tiles_[t.near[1]] : nullptr);
          const Tile* wz = lz > 0 ? &t : (t.near[3] != kNone ? &tiles_[t.near[3]] : nullptr);
          if (wx) flux = std::max(flux, flowOf(*wx, 0, colIdx((lx + kTileSide - 1) % kTileSide, lz), k, true));
          if (wz) flux = std::max(flux, flowOf(*wz, 1, colIdx(lx, (lz + kTileSide - 1) % kTileSide), k, true));
          const float speed = flux / (float(t.spacing) * std::max(depth, 1e-3f));
          if (!(speed > filmSpeed)) continue;
          u64 q = L.waterQ;
          if (!(depth < 0.05f * filmDepth)) q = std::min<u64>(L.waterQ, std::max<u64>(1, u64(float(L.waterQ) * rate)));
          L.waterQ -= q;
          lost[i] += q;
        }
      }
  });
  for (u64 q : lost) dispersedQ_ += q;
}

u32 LayeredFlow::substepsFor(double waveSpeed) const {
  const double dtMax = set_.cfl * set_.spacing / std::max(waveSpeed, 1.0);
  return std::clamp(u32(std::ceil(set_.tick / dtMax - 1e-9)), 1u, kMaxSubsteps);
}

std::vector<LayeredFlow::Island> LayeredFlow::islands(std::vector<TileDebug>* tileOut) const {
  // Union-find over wet tiles. Boundary-only tiles are the lakes', which
  // are not the solver's water, so they join nothing.
  const u32 n = u32(tiles_.size());
  std::vector<u32> parent(n);
  for (u32 i = 0; i < n; ++i) parent[i] = i;
  const auto find = [&](u32 x) {
    while (parent[x] != x) x = parent[x] = parent[parent[x]];
    return x;
  };
  const auto join = [&](u32 a, u32 b) {
    a = find(a), b = find(b);
    if (a != b) parent[std::max(a, b)] = std::min(a, b);
  };
  for (u32 id = 0; id < n; ++id) {
    const auto& t = tiles_[id];
    if (!t.hasWater) continue;
    for (u32 s : {0u, 2u})
      if (t.near[s] != kNone && tiles_[t.near[s]].hasWater) join(id, t.near[s]);
  }
  for (const auto& S : seams_)
    if ((S.flags & kPortalValid) && S.tileA < n && S.tileB < n && tiles_[S.tileA].hasWater && tiles_[S.tileB].hasWater)
      join(S.tileA, S.tileB);

  const u32 hotSteps = std::max(2u, substepsFor(lastWaveSpeed_));
  std::vector<Island> out;
  std::vector<u32> slot(n, kNone);
  std::vector<double> weight;
  for (u32 id = 0; id < n; ++id) {
    const auto& t = tiles_[id];
    if (!t.hasWater) continue;
    const u32 root = find(id);
    if (slot[root] == kNone) {
      slot[root] = u32(out.size());
      out.push_back({});
      out.back().lo = vec3(1e30f);
      out.back().hi = vec3(-1e30f);
      weight.push_back(0.0);
    }
    Island& is = out[slot[root]];
    TileDebug td;
    td.island = slot[root];
    td.activity = !t.awake ? kTileAsleep : substepsFor(t.wave) >= hotSteps ? kTileCostly : kTileAwake;
    const double side = double(kTileSide);
    for (u32 c = 0; c < 8; ++c) {
      td.corners[c] = worldPos(t.key, (c & 1) ? side : 0.0, (c & 2) ? side : 0.0,
                               (c & 4) ? double(t.maxCeilY) : double(t.minFloorY));
      is.lo = hlslpp::min(is.lo, td.corners[c]);
      is.hi = hlslpp::max(is.hi, td.corners[c]);
    }
    const double mass = double(t.cachedMassQ) * kQuantum;
    const vec3 mid = worldPos(t.key, 0.5 * side, 0.5 * side, 0.5 * (double(t.minFloorY) + double(t.maxCeilY)));
    is.centre += mid * float(mass);
    weight[slot[root]] += mass;
    is.volume += mass;
    ++is.tiles;
    is.awake += t.awake;
    is.costly += td.activity == kTileCostly;
    if (tileOut) tileOut->push_back(td);
  }
  for (size_t i = 0; i < out.size(); ++i)
    out[i].centre = weight[i] > 0.0 ? out[i].centre / float(weight[i]) : 0.5f * (out[i].lo + out[i].hi);
  // Largest first; tile records follow their islands' new order.
  std::vector<u32> order(out.size());
  for (u32 i = 0; i < order.size(); ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [&](u32 a, u32 b) { return out[a].volume > out[b].volume; });
  std::vector<u32> rank(out.size());
  std::vector<Island> sorted(out.size());
  for (u32 i = 0; i < order.size(); ++i) rank[order[i]] = i, sorted[i] = out[order[i]];
  if (tileOut)
    for (auto& td : *tileOut) td.island = rank[td.island];
  return sorted;
}

void LayeredFlow::updateLiveLakes() {
  // Calm zones go back to their lakes: rebuilding them takes each live
  // column's water back as a trade (rebuildBoundaryRange's wantBoundary).
  std::vector<u32> rebuild;
  for (u32 id : liveLakeCalm_) {
    auto& t = tiles_[id];
    if (!t.hasLiveLake) continue;
    t.liveLake.fill(0);
    t.hasLiveLake = false;
    rebuild.push_back(id);
  }
  liveLakeCalm_.clear();

  // This tick's inflows seed zones. Only flood water seeds one: a lake
  // column fed by a live column is at a zone's edge, and seeding there would
  // let a zone creep across the whole lake.
  if (!lakeInflow_.empty() && set_.liveLakeRadius > 0.0 && reservoir3D_) {
    const u64 minQ = std::max<u64>(1, u64(std::llround(set_.liveLakeInflow / kQuantum)));
    const double radius = set_.liveLakeRadius;
    const auto layersOf = [&](u32 id, i32 lx, i32 lz) -> const Layer* {
      if (lx < 0) id = tiles_[id].near[1], lx += kTileSide;
      else if (lx >= kTileSide) id = tiles_[id].near[0], lx -= kTileSide;
      if (id == kNone) return nullptr;
      if (lz < 0) id = tiles_[id].near[3], lz += kTileSide;
      else if (lz >= kTileSide) id = tiles_[id].near[2], lz -= kTileSide;
      if (id == kNone) return nullptr;
      return &tiles_[id].layers[colIdx(lx, lz) * kMaxLayers];
    };
    for (const auto& [key, q] : lakeInflow_) {
      if (q < minQ) continue;
      const u32 id = u32(key >> 10), c = u32((key >> 2) & 0xFFu);
      if (id >= tiles_.size() || tiles_[id].liveLake[c]) continue;
      const i32 lx = i32(c % kTileSide), lz = i32(c / kTileSide);
      bool fromLive = false;
      constexpr i32 dx[4] = {1, -1, 0, 0}, dz[4] = {0, 0, 1, -1};
      for (u32 s = 0; s < 4 && !fromLive; ++s) {
        const Layer* ls = layersOf(id, lx + dx[s], lz + dz[s]);
        for (u32 k = 0; ls && k < kMaxLayers; ++k) fromLive = fromLive || (ls[k].flags & kLayerLive);
      }
      if (fromLive) continue;
      // The lake's columns within the radius, over this tile and the eight
      // around it (the radius is under a tile's side).
      const vec3 centre = worldPos(tiles_[id].key, double(lx) + 0.5, double(lz) + 0.5, 0.0);
      const Tile& t = tiles_[id];
      std::array<u32, 9> around{id, t.near[0], t.near[1], t.near[2], t.near[3], kNone, kNone, kNone, kNone};
      for (u32 s = 0; s < 2; ++s) {
        if (t.near[s] == kNone) continue;
        around[5 + 2 * s] = tiles_[t.near[s]].near[2];
        around[6 + 2 * s] = tiles_[t.near[s]].near[3];
      }
      for (u32 u : around) {
        if (u == kNone) continue;
        auto& tu = tiles_[u];
        bool marked = false;
        for (i32 z = 0; z < kTileSide; ++z)
          for (i32 x = 0; x < kTileSide; ++x) {
            const u32 uc = colIdx(x, z);
            if (tu.liveLake[uc]) continue;
            const vec3 p = worldPos(tu.key, double(x) + 0.5, double(z) + 0.5, 0.0);
            if (double(hlslpp::length(p - centre)) > radius) continue;
            tu.liveLake[uc] = 1;
            marked = true;
          }
        if (marked) {
          tu.hasLiveLake = true;
          rebuild.push_back(u);
        }
      }
    }
  }
  lakeInflow_.clear();
  if (rebuild.empty()) return;
  std::sort(rebuild.begin(), rebuild.end());
  rebuild.erase(std::unique(rebuild.begin(), rebuild.end()), rebuild.end());
  // As setReservoir3D: the device holds the water, so read it back first.
  if (gpu_) {
    std::vector<u32> toDownload;
    for (u32 id : rebuild) {
      const auto& t = tiles_[id];
      if (t.deviceOnly && (t.hasWater || t.cpuHadWater)) toDownload.push_back(id);
    }
    if (!toDownload.empty()) gpu_->download(*this, toDownload);
  }
  for (u32 id : rebuild) {
    tiles_[id].deviceOnly = false;
    rebuildBoundary(id);
  }
  summarized_ = false;
  stats_.liveLakeColumns = 0;
  for (const auto& t : tiles_) {
    if (!t.hasLiveLake) continue;
    for (u32 c = 0; c < kTileCols; ++c)
      for (u32 k = 0; k < kMaxLayers; ++k) stats_.liveLakeColumns += (t.layers[c * kMaxLayers + k].flags & kLayerLive) != 0;
  }
}

void LayeredFlow::updateSleepAndStats(u32 substeps) {
  stats_.tiles = tiles_.size();
  stats_.activeTiles = 0;
  stats_.sleepingTiles = 0;
  stats_.wetColumns = 0;
  stats_.substeps = substeps;
  double maxSpeed = 0.0;
  double maxWave = 0.0;

  // Fold cross-face seam fluxes into per-tile maxFlux so tiles with seam flow don't sleep early.
  std::vector<double> tileSeamFlux(tiles_.size(), 0.0);
  for (const auto& S : seams_) {
    if (!(S.flags & kPortalValid)) continue;
    const double f = std::abs(double(S.fluxQ));
    if (S.tileA < tileSeamFlux.size()) tileSeamFlux[S.tileA] = std::max(tileSeamFlux[S.tileA], f);
    if (S.tileB < tileSeamFlux.size()) tileSeamFlux[S.tileB] = std::max(tileSeamFlux[S.tileB], f);
  }

  for (u32 tid = 0; tid < tiles_.size(); ++tid) {
    auto& t = tiles_[tid];
    if (!t.awake) {
      ++stats_.sleepingTiles;
      stats_.wetColumns += t.cachedWetCols;
      continue;
    }
    ++stats_.activeTiles;
    updateHeads(t);
    double maxFlux = tileSeamFlux[tid];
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
    t.wave = float(speedEst + std::max(cFree, cPress));
    maxWave = std::max(maxWave, double(t.wave));

    const bool hadWater = t.hasWater;
    t.hasWater = massQ > 0;
    t.cpuHadWater = t.hasWater;
    t.cachedMassQ = massQ;
    t.cachedWetCols = wetCols;
    if (t.hasWater || hadWater) ++t.gen;
    stats_.wetColumns += wetCols;

    if (set_.sleepTicks > 0 && maxFlux < set_.sleepFlux && maxDh < calmHead(t.colArea)) {
      if (++t.calmTicks >= set_.sleepTicks) {
        // A calm live zone goes back to its lake instead of sleeping.
        if (t.hasLiveLake) {
          liveLakeCalm_.push_back(tid);
          t.calmTicks = 0;
        } else {
          t.awake = false;
        }
      }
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
    gpu_->advance(*this, ticks); // updates live lakes after each tick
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
    disperseFilms();
    updateSleepAndStats(substeps);
    updateLiveLakes();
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

LayeredFlow::Snapshot LayeredFlow::exportSnapshot() const {
  syncWetTiles();
  Snapshot snap;
  snap.spacing = set_.spacing;
  snap.planet = set_.planet;
  snap.planetRadius = set_.planetRadius;
  snap.planetFaceTiles = set_.planetFaceTiles;
  snap.addedQ = addedQ_;
  snap.pendingQ = pendingQ_;
  snap.droppedQ = droppedQ_;
  snap.dispersedQ = dispersedQ_;
  snap.exchangedQ = exchangedQ_;
  snap.exchangeQ.reserve(exchangeQ_.size());
  for (const auto& [k, v] : exchangeQ_) snap.exchangeQ.emplace_back(k, v);

  for (const auto& t : tiles_) {
    if (!t.hasWater) continue;
    TileSnapshot ts;
    ts.key = t.key;
    for (u32 c = 0; c < kTileCols; ++c) {
      for (u32 k = 0; k < kMaxLayers; ++k) {
        const auto& L = t.layers[c * kMaxLayers + k];
        if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary) && L.waterQ > 0)
          ts.water.emplace_back(u16(c), u8(k), L.waterQ);
      }
      for (u32 axis = 0; axis < 2; ++axis) {
        const Portal* ps = &t.portals[(axis * kTileCols + c) * kMaxPortals];
        for (u32 p = 0; p < kMaxPortals; ++p) {
          if ((ps[p].flags & kPortalValid) && std::abs(ps[p].fluxQ) > 1e-5f)
            ts.fluxes.emplace_back(u8(axis), u16(c), u8(p), ps[p].fluxQ);
        }
      }
    }
    if (!ts.water.empty()) snap.tiles.push_back(std::move(ts));
  }
  return snap;
}

void LayeredFlow::evict() {
  tiles_.clear();
  streams_.clear();
  tileIndex_.clear();
  if (!planetTileDir_.empty()) std::fill(planetTileDir_.begin(), planetTileDir_.end(), kNone);
  seams_.clear();
  seamColorOffsets_.clear();
  drops_.clear();
  lakeInflow_.clear();
  liveLakeCalm_.clear();
  dirtySeams_ = false;
  summarized_ = false;
  gpuStoredQ_ = 0;
  lastWaveSpeed_ = 0.0;
  stats_ = {};
}

void LayeredFlow::importSnapshot(const Snapshot& snap) {
  if (gpu_) syncToCpu();
  tiles_.clear();
  streams_.clear();
  tileIndex_.clear();
  if (!planetTileDir_.empty()) std::fill(planetTileDir_.begin(), planetTileDir_.end(), kNone);
  seams_.clear();
  seamColorOffsets_.clear();
  drops_.clear();

  addedQ_ = snap.addedQ;
  pendingQ_ = snap.pendingQ;
  droppedQ_ = snap.droppedQ;
  dispersedQ_ = snap.dispersedQ;
  exchangedQ_ = snap.exchangedQ;
  exchangeQ_.clear();
  for (const auto& [k, v] : snap.exchangeQ) exchangeQ_.emplace(k, v);

  std::vector<u32> created;
  created.reserve(snap.tiles.size());
  for (const auto& ts : snap.tiles) created.push_back(ensureTile(ts.key, false));

  // Extract geometry in parallel for all saved wet tiles.
  std::vector<std::vector<std::pair<u32, i64>>> trades(created.size());
  parallelFor(created.size(), [&](size_t i) {
    extractColumns(tiles_[created[i]]);
    rebuildBoundaryRange(created[i], 0, 0, kTileSide - 1, kTileSide - 1, &trades[i]);
  });
  // Freshly extracted tiles are dry, so these are empty today; apply them
  // anyway so the ledger stays exact if that ever changes.
  for (const auto& tr : trades) {
    for (const auto& [key, dq] : tr) {
      exchangeQ_[key] += dq;
      exchangedQ_ += dq;
    }
  }
  // Rebuild portals and cross-face seams.
  parallelFor(created.size(), [&](size_t i) { rebuildPortals(created[i]); });
  rebuildSeams();

  // Restore exact water quanta & portal fluxes onto each tile.
  for (size_t i = 0; i < created.size(); ++i) {
    auto& t = tiles_[created[i]];
    const auto& ts = snap.tiles[i];
    u64 massQ = 0;
    u32 wetCols = 0;
    std::array<u8, kTileCols> colWet{};
    for (const auto& [c, k, wq] : ts.water) {
      if (c >= kTileCols || k >= kMaxLayers) {
        pendingQ_ += wq;
        continue;
      }
      Layer& L = t.layers[u32(c) * kMaxLayers + u32(k)];
      if ((L.flags & kLayerValid) && !(L.flags & kLayerBoundary)) {
        L.waterQ += wq;
        massQ += wq;
        colWet[c] = 1;
      } else {
        // Terrain shifted since save: place in any valid non-boundary layer in column, else pendingQ_.
        bool placed = false;
        for (u32 nk = 0; nk < kMaxLayers; ++nk) {
          Layer& alt = t.layers[u32(c) * kMaxLayers + nk];
          if ((alt.flags & kLayerValid) && !(alt.flags & kLayerBoundary)) {
            alt.waterQ += wq;
            massQ += wq;
            colWet[c] = 1;
            placed = true;
            break;
          }
        }
        if (!placed) pendingQ_ += wq;
      }
    }
    for (u8 w : colWet) wetCols += w;
    for (const auto& [axis, c, p, fl] : ts.fluxes) {
      if (axis < 2 && c < kTileCols && p < kMaxPortals) {
        Portal& P = t.portals[(u32(axis) * kTileCols + u32(c)) * kMaxPortals + u32(p)];
        if (P.flags & kPortalValid) P.fluxQ = fl;
      }
    }
    t.hasWater = massQ > 0;
    t.cpuHadWater = t.hasWater;
    t.cachedMassQ = massQ;
    t.cachedWetCols = wetCols;
    t.awake = true;
    t.calmTicks = 0;
    t.deviceOnly = false;
    t.dirtyGeo = true;
    t.dirtyState = true;
    t.dirtyFlux = true;
    ++t.gen;
    updateHeads(t);
  }
  summarized_ = false;
  if (gpu_) gpu_->releaseStorage();
}

} // namespace cms
