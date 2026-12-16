// Ocean water shared by the voxel ground under it (voxel_body.glsl) and the
// surface itself (ocean.frag). Include after lighting.glsl, whose Lights
// header carries oceanSphere, oceanParams and oceanColor.

bool oceanOn() { return oceanParams.z > 0.5; }

// The water surface's height above the datum over planet-local direction
// `d`, from the planet's water map: as WaterMap::sample finds the cell, and
// the texel's four bytes are that cell's float. -1e30 where dry. Without a
// map, the sea covers everything.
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
  vec4 t = texelFetch(textures[nonuniformEXT(int(oceanMap.x))], ivec2(face * cells + i, j), 0);
  uvec4 b = uvec4(round(t * 255.0));
  float level = uintBitsToFloat(b.r | (b.g << 8) | (b.b << 16) | (b.a << 24));
  return isinf(level) ? -1e30 : level;
}

// Planet-local direction of a world-space offset from the planet's centre.
vec3 oceanLocalDir(vec3 q) {
  return vec3(dot(oceanLocal[0].xyz, q), dot(oceanLocal[1].xyz, q), dot(oceanLocal[2].xyz, q));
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
