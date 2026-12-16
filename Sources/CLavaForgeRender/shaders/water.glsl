// Ocean water shared by the voxel ground under it (voxel_body.glsl) and the
// surface itself (ocean.frag). Include after lighting.glsl, whose Lights
// header carries oceanSphere, oceanParams and oceanColor.

bool oceanOn() { return oceanParams.z > 0.5; }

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
float waterLevelAt(vec3 d) {
  int cells = int(oceanMap.y);
  if (oceanMap.x < 0.0 || cells <= 0) return oceanMap.z;
  vec3 a = abs(d);
  int axis = a.y > a.x ? 1 : 0;
  if (a.z > a[axis]) axis = 2;
  float m = a[axis];
  if (!(m > 0.0)) return -1e30;
  int face = 2 * axis + (d[axis] < 0.0 ? 1 : 0);
  float u = d[(axis + 1) % 3] / m, v = d[(axis + 2) % 3] / m;
  int i = min(cells - 1, int(clamp((u + 1.0) * 0.5, 0.0, 1.0) * float(cells)));
  int j = min(cells - 1, int(clamp((v + 1.0) * 0.5, 0.0, 1.0) * float(cells)));
  ivec2 at = ivec2(face * cells + i, j);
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
    light += l.colorInt.rgb * l.colorInt.w * max(dot(up, normalize(-l.dirRange.xyz)), 0.0) * 0.25;
    break;
  }
  return oceanColor.rgb * light;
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
  vec3 sigma = oceanExtinction();
  vec3 back = exp(-sigma * path);
  return lit * exp(-sigma * depth) * back + oceanInscatter(up, ambientScale) * (1.0 - back);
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
    float speed = sqrt(9.81 / wavenumber); // deep water
    float phase = wavenumber * (dot(dir, q) - speed * time);
    // The same steepness each (amplitude times wavenumber), so long and
    // short waves tilt the surface alike: the slope of A sin(phase) is
    // A k cos(phase).
    g += dir * (steepness * cos(phase) * fade);
  }
  return g;
}

// A water surface at `hit`, `q` from the planet's centre, seen along `d`
// from above (or `below` it): what it adds over the scene, premultiplied.
// The colour under the surface is the voxel terrain's, already tinted by
// the water (underOcean), so from above the surface only adds what it
// reflects: sky by Fresnel and the sun's glint. `steepness` scales the
// waves: 1 for the open sea.
vec4 waterSurface(vec3 hit, vec3 q, vec3 d, bool below, float footprint, float steepness,
                  float ambientScale) {
  vec3 up = normalize(q);
  vec3 slope = waveSlope(q, oceanParams.y, footprint, 0.045 * steepness);
  slope -= up * dot(slope, up);
  vec3 N = normalize(up - slope);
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
