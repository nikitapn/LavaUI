// The sky of a planet: air that scatters sunlight, the sun, moons, planets
// and stars. skybox.frag draws it; everything lit takes its light from the
// same air (evalEnvironment, skySunlight). Include after the Lights header.
// skies.cpp has the same air for the tables of what comes down.
//
// Points are offsets from the planet's centre, in world units.

bool skyOn() { return skyFrame.w > 0.0; }

// The air's optical depth straight up: Rayleigh's, stronger towards blue,
// and haze's, alike for all colours.
const vec3 kAirRayleigh = vec3(0.055, 0.130, 0.318);
const float kAirHaze = 0.020;
// What ozone swallows of sunlight on its way: the green, which would tint
// every dusk.
const vec3 kAirOzone = vec3(0.030, 0.075, 0.006);
// How much brighter than its share of sunlight the air is drawn: there is no
// eye here to adapt to it.
const float kAirGain = 3.0;
// What is left of the light at night: starlight and airglow, far more than
// there is, so that there is something to see by.
const vec3 kNightGlow = vec3(0.105, 0.130, 0.190);

// The air between a point and space, against straight up from the ground:
// Chapman's function (Schueler's approximation) for `mu`, the cosine from
// the zenith. Falls to nothing sensible under the horizon, where the ground
// is in the way.
float airDepth(float r, float mu) {
  float h = skyAir.x, x = r / h;
  float c = sqrt(1.57079633 * x);
  float here = exp(clamp((skyFrame.w - r) / h, -80.0, 4.0));
  if (mu >= 0.0) return here * c / ((c - 1.0) * mu + 1.0);
  float s = sqrt(max(1.0 - mu * mu, 0.0));
  float low = exp(clamp((skyFrame.w - r * s) / h, -80.0, 4.0)); // at the ray's lowest
  return 2.0 * low * sqrt(1.57079633 * x * s) - here * c / ((c - 1.0) * -mu + 1.0);
}

vec3 airTransmittance(float depth) { return exp(-(kAirRayleigh + kAirHaze) * max(depth, 0.0)); }

// What is left of sunlight at height `r`. A small planet's air is crossed in
// a fraction of the Earth's low down; stretched there, its sun still sets red.
vec3 airSunlight(float r, float mu) {
  if (skyAir.w <= 0.0) return vec3(1.0);
  float slant = 1.0 + 1.6 * (1.0 - smoothstep(0.0, 0.35, mu));
  return exp(-(kAirRayleigh + kAirHaze + kAirOzone) * (max(airDepth(r, mu), 0.0) * slant));
}

// How much of the sun stands over the horizon of the bare sphere.
float airSunShown(float r, float mu) {
  float dip = acos(min(skyFrame.w / r, 1.0));
  return smoothstep(-0.02, 0.02, asin(clamp(mu, -1.0, 1.0)) + dip);
}

// What the air along a ray sends to `p`, and how much of what is behind
// it comes through.
vec3 airAlong(vec3 p, vec3 d, float far, out vec3 through) {
  through = vec3(1.0);
  if (skyAir.w <= 0.0) return vec3(0.0);
  float R = skyFrame.w, H = skyAir.x, top = R + 9.0 * H;
  float b = dot(p, d), r0 = length(p);
  float disc = top * top - (r0 - b / r0 * b) * r0; // top^2 - (r0^2 - b^2)
  if (disc <= 0.0) return vec3(0.0);
  float from = max(-b - sqrt(disc), 0.0), to = min(-b + sqrt(disc), far);
  float ground = R * R - (r0 - b / r0 * b) * r0;
  if (b < 0.0 && ground > 0.0 && r0 > R) to = min(to, -b - sqrt(ground));
  if (to <= from) return vec3(0.0);
  vec3 sun = skySun.xyz;
  float c = dot(d, sun);
  float rayleigh = 0.0596831 * (1.0 + c * c);
  const float g = 0.78;
  float haze = 0.0795775 * (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * c, 1e-3), 1.5);
  const int steps = 14;
  vec3 sum = vec3(0.0);
  float depth = 0.0, last = from;
  for (int i = 1; i <= steps; ++i) {
    // Shorter steps near the eye, where the air is thick.
    float u = float(i) / float(steps), next = mix(from, to, r0 < top ? u * u : u);
    float dt = next - last;
    vec3 q = p + d * (0.5 * (last + next));
    last = next;
    float r = length(q), mu = dot(q, sun) / r;
    float thick = exp(clamp((R - r) / H, -80.0, 1.0)) * dt / H;
    vec3 t = airTransmittance(depth + 0.5 * thick);
    vec3 lit = airSunlight(r, mu) * airSunShown(r, mu);
    // Light scattered more than once comes from all around, and lasts a
    // while after the sun has set.
    vec3 again = 0.035 * airTransmittance(2.0) * smoothstep(-0.30, 0.25, mu);
    sum += t * thick * (lit * (kAirRayleigh * rayleigh + kAirHaze * haze) + again * (kAirRayleigh + kAirHaze));
    depth += thick;
  }
  through = airTransmittance(depth);
  return sum * skyColor.rgb * (skyAir.y * kAirGain * mix(0.02, 1.0, skyColor.w));
}

// Sunlight, or moonlight, from `L` where it falls on something at `p`: what
// the air leaves of it, and none once it is under the horizon. The horizon is
// level ground's: how far down the land around really lets it shine is not
// known here.
vec3 skySunlight(vec3 p, vec3 L) {
  float r = length(p), mu = dot(p, L) / r;
  // Far out it shines past the planet's edge, which has sunk well below level.
  float out1 = smoothstep(1.1, 1.5, r / skyFrame.w);
  float edge = -sqrt(max(1.0 - pow(min(skyFrame.w / r, 1.0), 2.0), 0.0)) * out1;
  return airSunlight(max(r, skyFrame.w), max(mu, 0.0)) * smoothstep(-0.015, 0.05, mu - edge);
}

// Where in the tables a sun is whose height's sine is `mu`: closest together
// about the horizon.
float skyRow(float mu) {
  float a = clamp(mu, -1.0, 1.0);
  return a < 0.0 ? 5.0 - 5.0 * sqrt(min(-a / 0.35, 1.0)) : 5.0 + 10.0 * sqrt(a);
}

// The sky's light from `dir` on something at `p`: from a spot for roughness 0,
// averaged over the half around it at 1.
vec3 skyEnvironment(vec3 p, vec3 dir, float roughness) {
  vec3 up = normalize(p);
  float sunMu = dot(up, skySun.xyz);
  float row = skyRow(sunMu);
  int i = min(int(row), 14);
  float f = row - float(i);
  vec3 zenith = mix(skyZenith[i].rgb, skyZenith[i + 1].rgb, f);
  vec3 toward = mix(skyToward[i].rgb, skyToward[i + 1].rgb, f);
  vec3 away = mix(skyAway[i].rgb, skyAway[i + 1].rgb, f);
  float mu = dot(dir, up);
  vec3 side = dir - up * mu, sunSide = skySun.xyz - up * sunMu;
  float az = dot(side, sunSide) / max(length(side) * length(sunSide), 1e-4);
  vec3 horizon = mix(away, toward, mix(pow(0.5 + 0.5 * az, 3.0), 0.35 + 0.15 * az, roughness));
  float eclipse = mix(0.02, 1.0, skyColor.w);
  vec3 above = mix(horizon, zenith, mix(sqrt(max(mu, 0.0)), 0.55 + 0.25 * mu, roughness)) * eclipse;
  above += kNightGlow;
  // The ground, by the light that falls on it.
  vec3 onto = skySunlight(p, skySun.xyz) * skyColor.rgb * (skyAir.y * skyColor.w * max(sunMu, 0.0) * 0.3183) +
              zenith * eclipse + kNightGlow;
  vec3 below = onto * (skyAir.w > 0.0 ? vec3(0.20, 0.17, 0.13) : vec3(0.12));
  float edge = mix(0.02, 1.0, roughness);
  return mix(below, above, smoothstep(-edge, edge, mu));
}

float skyHash(vec3 p) {
  p = fract(p * vec3(0.1031, 0.1030, 0.0973));
  p += dot(p, p.yzx + 33.33);
  return fract((p.x + p.y) * p.z);
}

float skyNoise(vec3 p) {
  vec3 i = floor(p), f = fract(p);
  f = f * f * (3.0 - 2.0 * f);
  float a = mix(mix(skyHash(i), skyHash(i + vec3(1, 0, 0)), f.x),
                mix(skyHash(i + vec3(0, 1, 0)), skyHash(i + vec3(1, 1, 0)), f.x), f.y);
  float b = mix(mix(skyHash(i + vec3(0, 0, 1)), skyHash(i + vec3(1, 0, 1)), f.x),
                mix(skyHash(i + vec3(0, 1, 1)), skyHash(i + vec3(1, 1, 1)), f.x), f.y);
  return mix(a, b, f.z);
}

// The stars from direction `s` of their own axes, a pixel being `pixel` wide.
vec3 skyStars(vec3 s, float pixel) {
  vec3 a = abs(s);
  int axis = a.y > a.x ? 1 : 0;
  if (a.z > a[axis]) axis = 2;
  vec2 uv = vec2(s[(axis + 1) % 3], s[(axis + 2) % 3]) / a[axis];
  // The galaxy's band.
  float across = dot(s, normalize(vec3(0.42, 0.78, -0.46)));
  float band = exp(-across * across * 22.0);
  float dust = skyNoise(s * 5.0) * 0.6 + skyNoise(s * 13.0) * 0.4;
  vec3 col = vec3(0.9, 0.95, 1.15) * (0.012 * band * smoothstep(0.25, 0.8, dust));
  for (int layer = 0; layer < 2; ++layer) {
    float n = layer == 0 ? 34.0 : 110.0;
    vec2 cell = floor(uv * n);
    vec3 id = vec3(cell, float(axis * 2 + (s[axis] < 0.0 ? 1 : 0) + layer * 6) * 17.0);
    float bright = skyHash(id + 3.1);
    if (bright > (layer == 0 ? 0.14 : 0.05 + 0.30 * band)) continue;
    vec2 at = (cell + 0.2 + 0.6 * vec2(skyHash(id + 7.7), skyHash(id + 11.3))) / n;
    vec3 to;
    to[axis] = sign(s[axis]);
    to[(axis + 1) % 3] = at.x;
    to[(axis + 2) % 3] = at.y;
    float size = max(pixel * 0.8, 0.0006);
    float off = length(normalize(to) - s) / size;
    float mag = skyHash(id + 19.9);
    float power = (layer == 0 ? 0.12 + 2.6 * pow(mag, 7.0) : 0.03 + 0.16 * mag * mag);
    vec3 tint = mix(vec3(1.0, 0.88, 0.76), vec3(0.80, 0.89, 1.0), skyHash(id + 23.5));
    col += tint * power * exp(-off * off);
  }
  return col;
}

// A world in the sky as it is, from the picture drawn of it (skyAirOnly), and
// how much of what is behind it hides. A small one is drawn larger than it
// shows, its ground being finer than a pixel, and averaged here.
vec4 skyPictured(vec3 d, vec4 ahead4, vec4 side, int picture, float pixel) {
  vec3 ahead = ahead4.xyz;
  float z = dot(d, ahead);
  if (z <= 0.0) return vec4(0.0);
  vec2 at = vec2(dot(d, side.xyz), -dot(d, cross(side.xyz, ahead))) / (z * side.w);
  if (max(abs(at.x), abs(at.y)) >= 1.0) return vec4(0.0);
  float across = 0.5 * pixel / side.w; // a pixel, of the picture's width
  int taps = clamp(int(ceil(0.5 * across * float(textureSize(textures[nonuniformEXT(picture)], 0).x))), 1, 4);
  vec4 c = vec4(0.0);
  for (int y = 0; y < taps; ++y)
    for (int x = 0; x < taps; ++x)
      c += textureLod(textures[nonuniformEXT(picture)],
                      0.5 + 0.5 * at + ((vec2(x, y) + 0.5) / float(taps) - 0.5) * across, 0.0);
  c /= float(taps * taps);
  if (c.a < 0.002) return vec4(0.0);
  // A moon high up is brighter than its dust is by day: an eye adapts to it.
  float gain = mix(2.0, 1.0, smoothstep(0.018, 0.040, ahead4.w));
  return vec4(hdrDecode(c.rgb / c.a) * gain, min(c.a, 1.0));
}

// The planet itself, where its ground is not drawn: far off the edge of what
// is, or from under it. False where there is only sky.
bool skyGround(vec3 p, vec3 d, inout vec3 far) {
  float r0 = length(p), b = dot(p, d);
  float low = r0 * r0 - b * b;
  if (b >= 0.0 || low >= skyFrame.w * skyFrame.w) return false;
  vec3 n = normalize(p + d * max(-b - sqrt(skyFrame.w * skyFrame.w - low), 0.0));
  far = skyEnvironment(n * skyFrame.w, -n, 1.0);
  return true;
}

// For a picture: the planet's air with nothing behind it, encoded and
// premultiplied by how much of that it hides.
vec4 skyAirOnly(vec3 p, vec3 d) {
  vec3 through, far = vec3(0.0);
  vec3 air = airAlong(p, d, 1e30, through);
  bool ground = skyGround(p, d, far);
  vec3 col = air + far * through + kNightGlow * 0.05 * (1.0 - through);
  float hides = ground ? 1.0 : 1.0 - dot(through, vec3(1.0 / 3.0));
  return hides > 1e-4 ? vec4(hdrEncode(col / hides) * hides, hides) : vec4(0.0);
}

// Everything in the direction `d` seen from `p`.
vec3 skySeen(vec3 p, vec3 d) {
  float pixel = max(length(dFdx(d)), length(dFdy(d)));
  vec3 through;
  vec3 air = airAlong(p, d, 1e30, through);
  vec3 far = skyStars(normalize(vec3(dot(skySystem[0].xyz, d), dot(skySystem[1].xyz, d), dot(skySystem[2].xyz, d))), pixel);
  // Daylight drowns them, as it does for an eye.
  far *= exp(-90.0 * max(air.r, max(air.g, air.b)));

  float sunAngle = 2.0 * asin(min(0.5 * length(d - skySun.xyz), 1.0));
  float edge = smoothstep(skySun.w + pixel, skySun.w - pixel, sunAngle);
  float limb = sqrt(max(1.0 - pow(min(sunAngle / skySun.w, 1.0), 2.0), 0.0));
  far = mix(far, skyColor.rgb * (skyAir.y * 14.0 * (0.45 + 0.55 * limb)), edge);
  // Its corona, seen when a moon covers it.
  float out1 = max(sunAngle / skySun.w - 1.0, 0.0);
  far += vec3(0.9, 0.93, 1.0) * (0.35 * exp(-out1 * 1.6) * (1.0 - skyColor.w) * (1.0 - edge));

  int count = min(int(skyAir.z + 0.5), 8);
  for (int i = 0; i < count; ++i) {
    vec4 at = skyBodies[4 * i], light = skyBodies[4 * i + 1], sun = skyBodies[4 * i + 2];
    if (sun.w > 1.5) {
      vec4 there = skyPictured(d, at, skyBodies[4 * i + 3], int(sun.w + 0.5) - 2, pixel);
      far = mix(far, there.rgb, there.a);
      continue;
    }
    // Never narrower than a pixel, only fainter.
    float size = max(at.w, 0.75 * pixel);
    float angle = 2.0 * asin(min(0.5 * length(d - at.xyz), 1.0));
    float cover = smoothstep(size + 0.5 * pixel, size - 0.5 * pixel, angle);
    if (cover <= 0.0) continue;
    float s = min(sin(angle) / sin(size), 1.0);
    vec3 side = d - at.xyz * dot(d, at.xyz);
    side = length(side) > 1e-7 ? normalize(side) : vec3(0.0);
    vec3 n = side * s - at.xyz * sqrt(1.0 - s * s);
    // The same marks whichever way the planet has turned.
    vec3 k = vec3(dot(skySystem[0].xyz, n), dot(skySystem[1].xyz, n), dot(skySystem[2].xyz, n)) + float(i) * 7.3;
    float marks = 0.55 * skyNoise(k * 3.0) + 0.3 * skyNoise(k * 8.0) + 0.15 * skyNoise(k * 21.0);
    float lit = smoothstep(-0.03, 0.10, dot(n, sun.xyz)) * (0.35 + 0.65 * max(dot(n, sun.xyz), 0.0));
    vec3 col = light.rgb * mix(0.55, 1.3, marks);
    if (sun.w > 0.5) {
      // Land and sea, ice at the poles, clouds and the air round its edge.
      float land = smoothstep(0.50, 0.54, 0.6 * skyNoise(k * 1.9) + 0.28 * skyNoise(k * 4.3) + 0.12 * skyNoise(k * 11.0));
      col = mix(vec3(0.012, 0.045, 0.085), mix(vec3(0.06, 0.09, 0.03), vec3(0.20, 0.14, 0.08), skyNoise(k * 3.1 + 5.0)), land);
      float north = abs(dot(skySystem[1].xyz, n));
      col = mix(col, vec3(0.62, 0.68, 0.74), smoothstep(0.86, 0.92, north + 0.10 * marks));
      vec3 swirl = k * vec3(2.6, 5.2, 2.6) + 1.7 * skyNoise(k * 2.2 + 9.0);
      float cloud = 0.55 * skyNoise(swirl) + 0.30 * skyNoise(swirl * 2.3) + 0.15 * skyNoise(swirl * 5.1);
      col = mix(col, vec3(0.70), smoothstep(0.50, 0.72, cloud) * 0.9);
      col = mix(col, vec3(0.16, 0.34, 0.70), 0.65 * pow(s, 6.0) + 0.10);
    }
    col *= skyColor.rgb;
    // In the planet's shadow only what its air bends round, red.
    col *= lit * (skyAir.y * 0.42 * light.w + 0.10 * vec3(1.0, 0.28, 0.12) * (1.0 - light.w));
    // Compared, not divided: a GPU's x / x can be a little under 1, which
    // turned whole planets flat grey now and then.
    if (size > at.w) {
      float faint = at.w / size;
      col = max(col, light.rgb * 2.0) * max(faint * faint, 0.3);
    }
    far = mix(far, col, cover);
  }
  skyGround(p, d, far);
  // The glow is the air's, so none of it is out in space.
  return air + far * through + kNightGlow * 0.05 * (1.0 - through);
}
