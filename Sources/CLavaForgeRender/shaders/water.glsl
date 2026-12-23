// Ocean water shared by the voxel ground under it (voxel_body.glsl) and the
// surface itself (ocean.frag). Include after lighting.glsl, whose Lights
// header carries oceanSphere, oceanParams and oceanColor.

#include "wave_noise.glsl"

bool oceanOn() { return oceanParams.z > 0.5; }

// A flat volume's frame (LFOcean::flat): no centre to rise from, up is the
// frame's +y everywhere, as its water falls along -y.
bool oceanFlat() { return oceanFlow.z > 0.5; }

// Whether there is a frame at all: a planet's radius, or a flat one.
bool oceanFramed() { return oceanSphere.w > 0.0 || oceanFlat(); }

// Up in world space at world offset `q` from the frame's centre: the
// frame's +y (the second row of the world-to-planet rotation) when flat.
vec3 oceanUp(vec3 q) { return oceanFlat() ? normalize(oceanLocal[1].xyz) : normalize(q); }

// Up in planet space at planet-space point `p`.
vec3 oceanUpLocal(vec3 p) { return oceanFlat() ? vec3(0.0, 1.0, 0.0) : p / max(length(p), 1e-6); }

// One texel of the water map: the four bytes of a float level.
float waterTexel(ivec2 at) {
  vec4 t = texelFetch(textures[nonuniformEXT(int(oceanMap.x))], at, 0);
  uvec4 b = uvec4(round(t * 255.0));
  return uintBitsToFloat(b.r | (b.g << 8) | (b.b << 16) | (b.a << 24));
}

// The water surface's height above the datum over planet-local direction
// `d`, from the planet's water map: as WaterMap::sample finds the cell, and
// as WaterChange::shown eases it from the map's second layer to its first
// while oceanFlow.x < 1. A dry end beside a wet one holds the cell's bed
// less 1e6 (WaterChange::kBedBias): the water sinks into it or rises from
// it. -1e30 where dry. Without a map, the sea covers everything.
// The water map's texel for planet-local direction `d` in its first layer,
// as WaterMap::cell finds it; x < 0 for none.
ivec2 waterCellAt(vec3 d) {
  int cells = int(oceanMap.y);
  vec3 a = abs(d);
  int axis = a.y > a.x ? 1 : 0;
  if (a.z > a[axis]) axis = 2;
  float m = a[axis];
  if (!(m > 0.0)) return ivec2(-1);
  int face = 2 * axis + (d[axis] < 0.0 ? 1 : 0);
  float u = d[(axis + 1) % 3] / m, v = d[(axis + 2) % 3] / m;
  int i = min(cells - 1, int(clamp((u + 1.0) * 0.5, 0.0, 1.0) * float(cells)));
  int j = min(cells - 1, int(clamp((v + 1.0) * 0.5, 0.0, 1.0) * float(cells)));
  return ivec2(face * cells + i, j);
}

float waterLevelAt(vec3 d) {
  int cells = int(oceanMap.y);
  if (oceanMap.x < 0.0 || cells <= 0) return oceanMap.z;
  ivec2 at = waterCellAt(d);
  if (at.x < 0) return -1e30;
  float to = waterTexel(at);
  float progress = oceanFlow.x;
  const float bed = -5e5; // below: a bed, less 1e6
  if (progress >= 1.0) return to < bed ? -1e30 : to;
  float from = waterTexel(at + ivec2(0, cells));
  bool fromWet = !isinf(from), toWet = !isinf(to);
  if (!fromWet && !toWet) return -1e30;
  float start = from < bed ? from + 1e6 : from;
  float end = to < bed ? to + 1e6 : to;
  if (!fromWet) start = end;
  if (!toWet) end = start;
  return mix(start, end, max(progress, 0.0));
}

// How deep planet-local point `p` (unscaled, from the planet's centre, whose
// datum is `datum` from it) lies in the column water of the map: its water level less its height, <= 0
// where dry. The map's bed layer (oceanFlow.y, its first row; 0 for none)
// holds the lowest ground at each cell's corners. Ground further below
// it than kBedMargin is under rock, a cave beneath the lake, not the lake
// bed: the bed is only sampled at the lattice's corners, so real ground
// between them dips a little lower.
float waterDepthAt(vec3 p, float datum) {
  float height = length(p) - datum;
  float depth = waterLevelAt(p) - height;
  int bedRow = int(oceanFlow.y);
  if (depth <= 0.0 || bedRow <= 0 || oceanMap.x < 0.0 || int(oceanMap.y) <= 0) return depth;
  ivec2 at = waterCellAt(p);
  if (at.x < 0) return depth;
  const float kBedMargin = 4.0;
  return height < waterTexel(at + ivec2(0, bedRow)) - kBedMargin ? 0.0 : depth;
}

// The datum's radius in planet units: the sea's radius is the datum plus
// the sea level, in world units (LFOcean::radius).
float oceanDatum() { return oceanSphere.w / oceanMap.w - oceanMap.z; }

// Planet-local direction of a world-space offset from the planet's centre.
vec3 oceanLocalDir(vec3 q) {
  return vec3(dot(oceanLocal[0].xyz, q), dot(oceanLocal[1].xyz, q), dot(oceanLocal[2].xyz, q));
}

// The world-space offset from the planet's centre of planet-space point
// `p`: the inverse of oceanLocalDir's rotation, and the planet's scale.
vec3 oceanWorldOffset(vec3 p) {
  return (oceanLocal[0].xyz * p.x + oceanLocal[1].xyz * p.y + oceanLocal[2].xyz * p.z) * oceanMap.w;
}

// Extinction per world unit (metres on the shipped planets): red goes first,
// then green, as in open sea water. `clarity` stretches every distance.
vec3 oceanExtinction() {
  return vec3(0.30, 0.070, 0.040) / max(oceanParams.w, 0.05);
}

// What the water itself sends toward the eye from a long path through it:
// its colour lit by the sky above and the first directional light.
vec3 oceanInscatter(vec3 up, float ambientScale) {
  vec3 light = evalEnvironment(up, 1.0) * ambientScale;
  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    Light l = lights[i];
    if (int(l.posKind.w + 0.5) != 0) continue;
    vec3 falls = l.colorInt.rgb * l.colorInt.w * max(dot(up, normalize(-l.dirRange.xyz)), 0.0) * 0.25;
    if (skyLit(l)) {
      light += falls * skySunlight(gSkyAt - skyFrame.xyz, -l.dirRange.xyz);
      continue; // the sun, and the moons
    }
    light += falls;
    break;
  }
  return oceanColor.rgb * light;
}

// Ground lit through `depth` of water above it, seen through `path` of water
// on the way to the eye: what both take, and the water's own colour for
// what the path took.
vec3 throughWater(vec3 lit, float depth, float path, vec3 up, float ambientScale) {
  vec3 sigma = oceanExtinction();
  vec3 back = exp(-sigma * path);
  return lit * exp(-sigma * depth) * back + oceanInscatter(up, ambientScale) * (1.0 - back);
}

// Ground `depth` below the surface, seen from the eye through the water:
// sunlight loses `depth` of water on the way down and the slanted path on
// the way back up, and the water fills in its own colour for what it took.
// `up` points away from the planet, `toEye` from the ground to the eye.
vec3 underOcean(vec3 lit, float depth, vec3 up, vec3 toEye, float ambientScale) {
  float dist = length(toEye);
  vec3 v = toEye / max(dist, 1e-6);
  // Above the surface, only the part of the ray below it is water; a flat
  // sea is close enough over the few hundred metres light survives.
  float path = oceanParams.x < 0.0 ? dist : min(depth / max(dot(up, v), 0.05), dist);
  return throughWater(lit, depth, path, up, ambientScale);
}

// The planet's volumetric water (lf_cms_flood_grid): a box of cells whose
// liquid fractions are bytes, four along x to a texel, z slices tiled
// floodEye.w to a texture row. Points are in planet space.
bool floodOn() { return floodOrigin.w > 0.0; }

// A hybrid flood's 2.5D map instead (floodEye.w 0, HybridWater::gridLayout):
// per cell the floor and surface of its top two water layers as four float
// texels, under a header row: mode (1 flat, 2 planet), then for a planet the
// gnomonic projection's centre and two tangent axes scaled by the datum
// radius. Flat maps run along x and z with heights in y; a planet's hold
// radial distances. floodOrigin.xz is the first cell's corner in map metres,
// floodOrigin.w the cell, floodCells.xz the cells.
bool floodMap() { return floodEye.w < 0.5; }

float floodTexel(ivec2 at) {
  vec4 t = texelFetch(textures[int(floodCells.w)], at, 0);
  uvec4 b = uvec4(round(t * 255.0));
  return uintBitsToFloat(b.r | (b.g << 8) | (b.b << 16) | (b.a << 24));
}

// Map metres (xy) and height (z) of planet-space point `p`; false where the
// map does not reach.
bool floodMapCoord(vec3 p, out vec3 m) {
  m = vec3(p.x, p.z, p.y);
  if (floodTexel(ivec2(0, 0)) < 1.5) return true;
  vec3 c = vec3(floodTexel(ivec2(1, 0)), floodTexel(ivec2(2, 0)), floodTexel(ivec2(3, 0)));
  vec3 t1 = vec3(floodTexel(ivec2(4, 0)), floodTexel(ivec2(5, 0)), floodTexel(ivec2(6, 0)));
  vec3 t2 = vec3(floodTexel(ivec2(7, 0)), floodTexel(ivec2(8, 0)), floodTexel(ivec2(9, 0)));
  float w = dot(p, c);
  float len = length(p);
  if (!(w > 0.5 * len)) return false;
  m = vec3(dot(p, t1) / w, dot(p, t2) / w, len);
  return true;
}

// Water above height `hgt` in map cell `i`: the layer holding it, or one
// whose floor lies within `margin` above it, since the ground under a coarse
// cell's column dips below the column's floor on a slope. Ground further
// down is under rock, a dry cave beneath the water.
// `sheet` grows to that layer's own thickness.
float floodMapCell(ivec2 i, float hgt, float margin, inout float sheet) {
  if (any(lessThan(i, ivec2(0))) || i.x >= int(floodCells.x) || i.y >= int(floodCells.z)) return 0.0;
  ivec2 at = ivec2(4 * i.x, i.y + 1);
  float f0 = floodTexel(at), s0 = floodTexel(at + ivec2(1, 0));
  float f1 = floodTexel(at + ivec2(2, 0)), s1 = floodTexel(at + ivec2(3, 0));
  bool in0 = hgt < s0 && hgt >= f0, in1 = hgt < s1 && hgt >= f1;
  if (!in0 && !in1) {
    in0 = hgt < s0 && hgt >= f0 - margin;
    in1 = hgt < s1 && hgt >= f1 - margin;
  }
  if (in0 || in1) {
    sheet = max(sheet, in0 ? s0 - f0 : s1 - f1);
    return (in0 ? s0 : s1) - hgt;
  }
  // Below zero over water less than `margin` down.
  float under = max(f0 <= s0 ? s0 - hgt : -1e30, f1 <= s1 ? s1 - hgt : -1e30);
  return under > -margin ? min(under, 0.0) : 0.0;
}

// Metres of water above `p` (planet space, unscaled), bilinear between cell
// centres so shorelines and sloping sheets are smooth. Cells lower down the
// slope count against those higher up: without them a film on a steep bank
// read as deep as the bank drops from one cell to the next. And no deeper than
// the sheets there are thick: the ground is drawn a little above or below the
// columns' beds, which is much more than a film.
float floodMapDepth(vec3 p) {
  vec3 m;
  if (!floodMapCoord(p, m)) return 0.0;
  float h = floodOrigin.w;
  vec2 c = (m.xy - floodOrigin.xz) / h - 0.5;
  ivec2 i = ivec2(floor(c));
  vec2 f = c - vec2(i);
  float margin = 1.0 + h, sheet = 0.0;
  float d00 = floodMapCell(i, m.z, margin, sheet);
  float d10 = floodMapCell(i + ivec2(1, 0), m.z, margin, sheet);
  float d01 = floodMapCell(i + ivec2(0, 1), m.z, margin, sheet);
  float d11 = floodMapCell(i + ivec2(1, 1), m.z, margin, sheet);
  return clamp(mix(mix(d00, d10, f.x), mix(d01, d11, f.x), f.y), 0.0, sheet);
}

// How deep the sheet is whose surface `p` lies on, bilinear between cells.
float floodMapColumn(vec3 p) {
  vec3 m;
  if (!floodMapCoord(p, m)) return 0.0;
  vec2 c = (m.xy - floodOrigin.xz) / floodOrigin.w - 0.5;
  ivec2 i = ivec2(floor(c));
  vec2 f = c - vec2(i);
  float sum = 0.0;
  for (int k = 0; k < 4; ++k) {
    ivec2 o = ivec2(k & 1, k >> 1), n = i + o;
    if (any(lessThan(n, ivec2(0))) || n.x >= int(floodCells.x) || n.y >= int(floodCells.z)) continue;
    ivec2 at = ivec2(4 * n.x, n.y + 1);
    float s0 = floodTexel(at + ivec2(1, 0)), s1 = floodTexel(at + ivec2(3, 0));
    float f0 = floodTexel(at), f1 = floodTexel(at + ivec2(2, 0));
    // A wave's front passes through the depth of the sheets behind it.
    float d0 = f0 > s0 ? 1e30 : max(m.z - s0, f0 - m.z), d1 = f1 > s1 ? 1e30 : max(m.z - s1, f1 - m.z);
    bool lower = d1 < d0;
    float top = lower ? s1 : s0;
    float bed = lower ? f1 : f0;
    if (min(d0, d1) > 2.0) continue; // another sheet, or none
    vec2 w = mix(1.0 - f, f, vec2(o));
    sum += w.x * w.y * (top - bed);
  }
  return sum;
}

// The ground's height in the cell under `m` (floodMapCoord), as far as the map
// knows it: a sheet's bed, or dry ground (layered_mesh.comp's kDryGround).
float floodMapGround(vec3 m) {
  ivec2 i = ivec2(floor((m.xy - floodOrigin.xz) / floodOrigin.w));
  if (any(lessThan(i, ivec2(0))) || i.x >= int(floodCells.x) || i.y >= int(floodCells.z)) return -1e30;
  ivec2 at = ivec2(4 * i.x, i.y + 1);
  float f0 = floodTexel(at), f1 = floodTexel(at + ivec2(2, 0));
  if (f0 > 1e38) f0 = floodTexel(at + ivec2(1, 0));
  if (f1 > 1e38) f1 = floodTexel(at + ivec2(3, 0));
  return max(f0, f1);
}

// How much of the way `toEye` (planet space) from `p`, up to 1, is clear of
// that ground.
float floodMapClear(vec3 p, vec3 toEye) {
  const int steps = 5;
  for (int k = 1; k <= steps; ++k) {
    vec3 m;
    if (!floodMapCoord(p + toEye * (float(k) / float(steps)), m)) return 1.0;
    if (floodMapGround(m) > m.z + 0.3) return float(k - 1) / float(steps);
  }
  return 1.0;
}

// Whether a sheet with packFlow's `uv` lies under the open sky.
bool floodOpen(vec2 uv) { return uv.y < -200.0; }

// A velocity packed by layered_mesh.comp's packFlow, back in planet space:
// level at `p`, which the flat map's is anyway.
vec3 floodFlow(vec2 uv, vec3 p) {
  vec2 f = vec2(uv.x, uv.y + (floodOpen(uv) ? 300.0 : 100.0));
  if (floodTexel(ivec2(0, 0)) < 1.5) return vec3(f.x, 0.0, f.y);
  vec3 c = normalize(vec3(floodTexel(ivec2(1, 0)), floodTexel(ivec2(2, 0)), floodTexel(ivec2(3, 0))));
  vec3 t1 = normalize(vec3(floodTexel(ivec2(4, 0)), floodTexel(ivec2(5, 0)), floodTexel(ivec2(6, 0))));
  vec3 t2 = normalize(vec3(floodTexel(ivec2(7, 0)), floodTexel(ivec2(8, 0)), floodTexel(ivec2(9, 0))));
  vec3 v = t1 * f.x + t2 * f.y;
  vec3 up = normalize(p);
  return v - c * (dot(v, up) / max(dot(c, up), 0.1));
}

// Whether `p` is in the water, from its own cell: the eye's test.
bool floodMapInside(vec3 p) {
  vec3 m;
  if (!floodMapCoord(p, m)) return false;
  ivec2 i = ivec2(floor((m.xy - floodOrigin.xz) / floodOrigin.w));
  float sheet = 0.0;
  return floodMapCell(i, m.z, 0.0, sheet) > 0.0;
}

float floodCell(ivec3 i) {
  ivec3 n = ivec3(floodCells.xyz);
  if (any(lessThan(i, ivec3(0))) || any(greaterThanEqual(i, n))) return 0.0;
  int tiles = int(floodEye.w);
  ivec2 at = ivec2((i.z % tiles) * (n.x >> 2) + (i.x >> 2), (i.z / tiles) * n.y + i.y);
  // floodCells.w is a UBO uniform across the draw (no nonuniformEXT waterfall).
  return texelFetch(textures[int(floodCells.w)], at, 0)[i.x & 3];
}

// The liquid fraction at `p`, trilinear between cell centres; in a map,
// 1 inside its water and 0 outside.
float floodAt(vec3 p) {
  if (floodMap()) return floodMapInside(p) ? 1.0 : 0.0;
  vec3 c = (p - floodOrigin.xyz) / floodOrigin.w - 0.5;
  ivec3 i = ivec3(floor(c));
  vec3 f = c - vec3(i);
  float x00 = mix(floodCell(i), floodCell(i + ivec3(1, 0, 0)), f.x);
  float x10 = mix(floodCell(i + ivec3(0, 1, 0)), floodCell(i + ivec3(1, 1, 0)), f.x);
  float x01 = mix(floodCell(i + ivec3(0, 0, 1)), floodCell(i + ivec3(1, 0, 1)), f.x);
  float x11 = mix(floodCell(i + ivec3(0, 1, 1)), floodCell(i + ivec3(1, 1, 1)), f.x);
  return mix(mix(x00, x10, f.y), mix(x01, x11, f.y), f.z);
}

// Metres of water between planet-space points `a` and `b`, marched in
// cell-sized steps (at most 32) over the part inside the grid's box using
// a single texelFetch per step (jittered per pixel to avoid banding).
float floodPath(vec3 a, vec3 b, float jitter) {
  float h = floodOrigin.w;
  vec3 lo = floodOrigin.xyz, hi = lo + floodCells.xyz * h;
  vec3 d = b - a;
  vec3 inv = 1.0 / mix(d, vec3(1e-9), equal(d, vec3(0.0)));
  vec3 t0 = (lo - a) * inv, t1 = (hi - a) * inv;
  float enter = max(max(min(t0.x, t1.x), min(t0.y, t1.y)), max(min(t0.z, t1.z), 0.0));
  float leave = min(min(max(t0.x, t1.x), max(t0.y, t1.y)), min(max(t0.z, t1.z), 1.0));
  if (leave <= enter) return 0.0;
  float len = length(d) * (leave - enter);
  int steps = clamp(int(ceil(len / h)), 1, 32);
  float invH = 1.0 / h;
  vec3 stepVec = d * ((leave - enter) / float(steps)) * invH;
  vec3 pos = (a + d * (enter + jitter * (leave - enter) / float(steps)) - lo) * invH;
  ivec3 n = ivec3(floodCells.xyz);
  int tiles = int(floodEye.w);
  int tileW = n.x >> 2;
  int texIdx = int(floodCells.w);
  float wet = 0.0;
  for (int k = 0; k < steps; ++k) {
    ivec3 c = ivec3(floor(pos));
    if (all(greaterThanEqual(c, ivec3(0))) && all(lessThan(c, n))) {
      ivec2 at = ivec2((c.z % tiles) * tileW + (c.x >> 2), (c.z / tiles) * n.y + c.y);
      float v = texelFetch(textures[texIdx], at, 0)[c.x & 3];
      wet += smoothstep(0.3, 0.7, v);
    }
    pos += stepVec;
  }
  return wet * len / float(steps);
}

// Travelling waves on the sphere's surface, each with a fixed 3D direction:
// their summed slope, which the caller projects onto the tangent plane.
// Each fades as a pixel grows to a third of its wavelength, as the
// terrain's noise does, so distant sea neither shimmers nor aliases.
vec3 waveSlope(vec3 q, float time, float footprint, float steepness) {
  // Twelve trains from 42 down to 1 unit, each a little shorter than the
  // last and in its own direction: with fewer, the two or three a pixel
  // resolves read as parallel stripes over shallow ground.
  const vec4 waves[12] = vec4[12](
    // xyz direction (unit), w wavelength
    vec4(-0.420, -0.833,  0.360, 42.00),
    vec4(-0.951,  0.080, -0.299, 30.24),
    vec4( 0.156, -0.209,  0.965, 21.77),
    vec4( 0.692, -0.699,  0.179, 15.68),
    vec4( 0.714, -0.656,  0.245, 11.29),
    vec4( 0.671, -0.269, -0.691,  8.13),
    vec4( 0.384, -0.210, -0.899,  5.85),
    vec4( 0.672,  0.454, -0.584,  4.21),
    vec4( 0.194,  0.066,  0.979,  3.03),
    vec4(-0.817, -0.175,  0.550,  2.18),
    vec4( 0.523,  0.822,  0.227,  1.57),
    vec4( 0.812, -0.403,  0.422,  1.13)
  );

  vec3 g = vec3(0.0);
  for (int i = 0; i < 12; ++i) {
    float lambda = waves[i].w;
    float fade = 1.0 - smoothstep(lambda * 0.08, lambda * 0.3, footprint);
    if (fade <= 0.0) continue;
    vec3 dir = waves[i].xyz;
    float wavenumber = 6.2831853 / lambda;
    float speed = sqrt(oceanFlow.w / wavenumber); // deep water
    float phase = wavenumber * (dot(dir, q) - speed * time);
    // The same steepness each (amplitude times wavenumber), so long and
    // short waves tilt the surface alike: the slope of A sin(phase) is
    // A k cos(phase).
    g += dir * (steepness * cos(phase) * fade);
  }
  return g;
}

// Fine micro-ripples only (wavelengths < 3.5m), used by tessellated lakes
// whose macro waves are already displaced in geometry (lake.tese). Like the
// macro trains they vary in space so they do not tile: a gust field drifting
// with the wind (kWaveWind) roughens patches and leaves others glassy, as
// cat's paws do, and each ripple's own strength follows finer noise.
vec3 waveMicroSlope(vec3 q, float time, float footprint, float steepness) {
  const vec4 waves[6] = vec4[6](
    // xyz direction (unit, within 95° of the wind), w wavelength (m)
    vec4( 0.412,  0.208, -0.887, 3.09),
    vec4( 0.570,  0.287, -0.770, 2.44),
    vec4( 0.214,  0.676, -0.705, 1.87),
    vec4( 0.019, -0.811, -0.584, 1.57),
    vec4( 0.667, -0.610, -0.428, 1.16),
    vec4(-0.775, -0.218, -0.594, 0.91)
  );
  // Every ripple has faded by here: skip the noise lookups.
  if (footprint >= waves[0].w * 0.3) return vec3(0.0);

  vec3 dx, dy, dz;
  // Gusts 28 m across, blowing downwind at 2.5 m/s; its other two fields
  // set the first two ripples' strength.
  vec3 gust = waveNoise3((q - kWaveWind * (2.5 * time)) / 28.0 + vec3(7.3, 1.9, 4.1),
                         dx, dy, dz);
  // Finer patches, 9 m, for the next three ripples (and the last one's).
  vec3 fine = waveNoise3((q - kWaveWind * (0.8 * time)) / 9.0 + vec3(2.2, 8.6, 5.5),
                         dx, dy, dz);
  float gustScale = mix(0.25, 1.5, smoothstep(0.2, 0.8, gust.x));
  float envs[6] = float[6](gust.y, gust.z, fine.x, fine.y, fine.z, 1.0 - fine.x);

  vec3 g = vec3(0.0);
  for (int i = 0; i < 6; ++i) {
    float lambda = waves[i].w;
    float fade = 1.0 - smoothstep(lambda * 0.08, lambda * 0.3, footprint);
    if (fade <= 0.0) continue;
    vec3 dir = waves[i].xyz;
    float wavenumber = 6.2831853 / lambda;
    float speed = sqrt(oceanFlow.w / wavenumber);
    float phase = wavenumber * (dot(dir, q) - speed * time) + float(i) * 2.39996;
    float env = mix(0.2, 1.6, smoothstep(0.15, 0.85, envs[i]));
    g += dir * (steepness * gustScale * env * cos(phase) * fade);
  }
  return g;
}

// A water surface at `hit`, `q` from the planet's centre, seen along `d`
// from above (or `below` it): what it adds over the scene, premultiplied.
// The colour under the surface is the voxel terrain's, already tinted by
// the water (underOcean), so from above the surface only adds what it
// reflects: sky by Fresnel and the sun's glint. `steepness` scales the
// waves: 1 for the open sea. The surface faces `facing` (unit, world space,
// out of the water): up for seas and lakes (waterSurface), any way for
// volumetric water's walls and falls; the sky and the inscatter stay the
// planet's.
vec4 waterShadeNormal(vec3 hit, vec3 q, vec3 N, vec3 d, bool below,
                      float ambientScale) {
  vec3 up = oceanUp(q);
  vec3 V = -d;
  if (below) N = -N;

  float NdotV = max(dot(N, V), 1e-4);
  if (below) {
    // From under the surface: past the critical angle the water mirrors
    // itself, so most of what is seen is its own colour.
    float tir = smoothstep(0.62, 0.70, 1.0 - NdotV);
    vec3 col = oceanInscatter(-up, ambientScale) * (0.6 + 0.4 * tir);
    return vec4(hdrEncode(col) * 0.85, 0.85);
  }

  float fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);
  vec3 R = reflect(d, N);
  // A wave can tilt the reflection under the horizon; the sky is what a
  // real sea mirrors there.
  if (dot(R, up) < 0.0) R = reflect(R, up);
  vec3 col = evalEnvironment(R, 0.05) * ambientScale * fresnel;

  const float roughness = 0.08;
  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    int kind;
    vec3 L;
    float dist;
    vec3 radiance;
    if (!evalLightVectors(lights[i], hit, kind, L, dist, radiance)) continue;
    float NdotL = max(dot(N, L), 0.0);
    col += evalDirectPBR(vec3(0.0), N, V, L, dist, lights[i].spotRadius.z, NdotV, NdotL,
                         0.0, roughness, roughness * roughness, vec3(0.02), radiance, 1.0, 1.0);
  }

  // Premultiplied: the water's own light adds, the scene shows through
  // what the surface does not reflect.
  return vec4(hdrEncode(col), fresnel);
}

vec4 waterSurfaceAlong(vec3 hit, vec3 q, vec3 facing, vec3 d, bool below, float footprint,
                       float steepness, float ambientScale) {
  vec3 slope = waveSlope(q, oceanParams.y, footprint, 0.045 * steepness);
  slope -= facing * dot(slope, facing);
  vec3 N = normalize(facing - slope);
  return waterShadeNormal(hit, q, N, d, below, ambientScale);
}

// A tessellated lake surface: `geomNormal` is already the analytical Gerstner
// normal from lake.tese, so only fine micro-ripples are layered on top.
vec4 waterSurfaceTessellated(vec3 hit, vec3 q, vec3 geomNormal, vec3 d, bool below,
                             float footprint, float microSteepness, float ambientScale) {
  vec3 slope = waveMicroSlope(q, oceanParams.y, footprint, 0.045 * microSteepness);
  slope -= geomNormal * dot(slope, geomNormal);
  vec3 N = normalize(geomNormal - slope);
  return waterShadeNormal(hit, q, N, d, below, ambientScale);
}

// A sea or lake surface: facing up, away from the planet's centre.
vec4 waterSurface(vec3 hit, vec3 q, vec3 d, bool below, float footprint, float steepness,
                  float ambientScale) {
  return waterSurfaceAlong(hit, q, oceanUp(q), d, below, footprint, steepness, ambientScale);
}
