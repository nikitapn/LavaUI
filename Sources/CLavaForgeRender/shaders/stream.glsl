// The look of running water, for a river at rest (river.frag) and for the
// flood's where it runs (flood.frag), so that one meets the other without a
// line. Needs lighting.glsl and water.glsl.

// Noise carried downstream. One moving pattern would shear without end where
// neighbouring water runs at different speeds, so two take turns: each
// starts over while the other covers for it. xyz: its slope, w: its value.
vec4 carried(vec3 p, vec3 velocity, float time, float size) {
  const float period = 1.6;
  vec4 sum = vec4(0.0);
  for (int k = 0; k < 2; ++k) {
    float turn = time / period + 0.5 * float(k);
    float phase = fract(turn);
    vec3 at = (p - velocity * ((phase - 0.5) * period)) / size + vec3(17.3, 5.1, 9.7) * float(k);
    vec3 dx, dy, dz;
    vec3 n = waveNoise3(at, dx, dy, dz);
    float w = 1.0 - abs(2.0 * phase - 1.0);
    sum += vec4(dx.x, dy.x, dz.x, n.y) * w;
  }
  return sum;
}

// The ground is drawn coarser with distance and would cut through a river's
// water: the fragment's depth pulled toward the eye by `amount` (0..1) of
// about as much. `dist`: world units to the eye. For a far plane this
// distant, 1 - z is the near plane over the view depth.
float streamPull(float dist) { return min(0.04 + 0.03 * dist, 0.5 / gl_FragCoord.w); }
float streamDepth(float dist, float amount) {
  float w = 1.0 / gl_FragCoord.w;
  float pull = streamPull(dist) * amount;
  return clamp(1.0 - (1.0 - gl_FragCoord.z) * w / (w - pull), 0.0, 1.0);
}

// Ripples and foam at planet-space `p` of a surface facing `facing` (unit)
// whose water moves at `velocity` along it. xyz: the rippled normal, planet
// space; w: how much is white water, from how steeply it falls (`steepest`
// at most), in patches the current carries.
vec4 streamRipples(vec3 p, vec3 velocity, vec3 facing, float footprint, float steepest) {
  float speed = length(velocity);
  float time = oceanParams.y;
  float rough = mix(0.05, 0.4, smoothstep(0.2, 3.0, speed));
  vec3 ripple = vec3(0.0);
  float broken = 0.5;
  const float sizes[3] = float[3](2.6, 1.1, 0.42);
  for (int i = 0; i < 3; ++i) {
    float fade = 1.0 - smoothstep(sizes[i] * 0.25, sizes[i] * 0.8, footprint);
    if (fade <= 0.0) break;
    vec4 n = carried(p, velocity, time, sizes[i]);
    ripple += n.xyz * (rough * fade * (i == 0 ? 0.6 : 0.4));
    broken += (n.w - 0.5) * fade * (i == 0 ? 1.0 : 0.6);
  }
  ripple -= facing * dot(ripple, facing);
  float slope = clamp(-dot(velocity, oceanUpLocal(p)) / max(speed, 1e-4), 0.0, steepest);
  float rapid = smoothstep(0.04, 0.35, slope);
  float foam = smoothstep(0.95 - 0.75 * rapid, 1.2 - 0.6 * rapid, broken + 0.25 * rapid) * rapid;
  return vec4(normalize(facing - ripple), foam);
}

// What `depth` metres of water between the surface and the bed take and
// give, over the premultiplied `surface`. River water carries silt, so it
// hides its bed sooner than the sea's would.
vec4 streamBody(vec4 surface, vec3 q, vec3 d, float depth, float ambient) {
  vec3 worldUp = oceanUp(q);
  float path = depth * oceanMap.w / max(abs(dot(d, worldUp)), 0.25);
  float through = exp(-0.7 * path);
  vec3 body = oceanInscatter(worldUp, ambient) * vec3(2.6, 2.2, 1.7);
  return vec4(surface.rgb + hdrEncode(body) * (1.0 - through) * (1.0 - surface.a),
              1.0 - (1.0 - surface.a) * through);
}

// White water over the premultiplied `surface`. N in world space.
vec4 streamFoam(vec4 surface, float foam, vec3 hit, vec3 N, float ambient) {
  if (foam <= 0.0) return surface;
  vec3 lit = evalEnvironment(N, 1.0) * ambient * 0.5;
  uint count = min(lightCount, 64u);
  for (uint i = 0u; i < count; ++i) {
    int kind;
    vec3 L;
    float far;
    vec3 radiance;
    if (!evalLightVectors(lights[i], hit, kind, L, far, radiance)) continue;
    lit += radiance * (max(dot(N, L), 0.0) * 0.7 + 0.1) / 3.14159265;
  }
  return mix(surface, vec4(hdrEncode(lit * vec3(0.84, 0.9, 0.92)), 1.0), 0.85 * foam);
}
