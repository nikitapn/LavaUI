// Ocean water shared by the voxel ground under it (voxel_body.glsl) and the
// surface itself (ocean.frag). Include after lighting.glsl, whose Lights
// header carries oceanSphere, oceanParams and oceanColor.

bool oceanOn() { return oceanParams.z > 0.5; }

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
