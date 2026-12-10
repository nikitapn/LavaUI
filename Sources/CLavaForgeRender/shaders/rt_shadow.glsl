// Shared by mesh_rt.frag and shadow_rt.frag: the scene's lights, the TLAS,
// and the soft area-light shadow traced through it (VK_KHR_ray_query).
// Requires GL_EXT_ray_query in the including shader.

const float PI = 3.14159265359;

struct Light {
  vec4 posKind;    // xyz = world position, w = float(kind: 0 dir, 1 point, 2 spot)
  vec4 dirRange;   // xyz = normalized direction, w = range (0 = infinite)
  vec4 colorInt;   // rgb = linear color, w = intensity
  vec4 spotRadius; // x = innerCos, y = outerCos, z = source radius, w = shadowSlot
};

layout(std430, set = 0, binding = 1) readonly buffer Lights {
  uint lightCount;
  // Counts frames, for rotating the shadow rays between them: what the
  // temporal pass accumulates has to differ from one frame to the next.
  uint frameIndex;
  uint _pad1;
  uint _pad2;
  vec4 shadowRanges;
  Light lights[];
};

layout(set = 0, binding = 3) uniform accelerationStructureEXT topLevelAS;

// How many lights get a channel of the denoised shadow buffer (RGBA).
const uint kDenoisedLights = 4u;

// TLAS instance masks (renderer.cpp's kRayMask*): everything solid, and the
// wax. The wax's own shading traces with kMaskSolid so it does not shadow
// itself out of its glow.
const uint kMaskSolid = 0x01u;
const uint kMaskAll = 0xFFu;
// Light let through at each wax surface a ray crosses: a blob, in and out,
// passes about a fifth — wax is translucent, and its shadow should be soft
// and partial, not a hole.
const float kWaxTransmission = 0.45;

// Builds an orthonormal basis around unit vector `n`.
void makeBasis(vec3 n, out vec3 t, out vec3 b) {
  vec3 up = abs(n.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
  t = normalize(cross(up, n));
  b = cross(n, t);
}

// Direction to a light and, for a positional one, how far it is.
void lightDirection(Light light, vec3 p, out vec3 L, out float dist) {
  if (int(light.posKind.w + 0.5) == 0) {
    L = normalize(-light.dirRange.xyz);
    dist = 1e6;
  } else {
    vec3 toLight = light.posKind.xyz - p;
    dist = sqrt(max(dot(toLight, toLight), 1e-12));
    L = toLight / dist;
  }
}

// How much light gets from `origin` along `dir` to `tMax`: 0 behind anything
// solid, a factor of kWaxTransmission per wax surface crossed. Solid meshes
// are opaque geometry, so they commit by themselves and end the ray; the wax
// is not, and each of its triangles comes back here as a candidate, which is
// counted and never committed.
//
// An odd count means the ray ends inside the wax: the light is in it. The
// lamp's bulb sits in the pool at the bottom of the bottle, and that pool
// lights the room through itself — so the crossing out of it is not counted,
// only the blobs between, which a ray always crosses twice.
float traceShadowRay(vec3 origin, vec3 dir, float tMax, uint mask) {
  rayQueryEXT rq;
  rayQueryInitializeEXT(
    rq, topLevelAS, gl_RayFlagsTerminateOnFirstHitEXT,
    mask, origin, 0.001, dir, max(tMax, 0.002)
  );
  int crossings = 0;
  while (rayQueryProceedEXT(rq)) {
    if (rayQueryGetIntersectionTypeEXT(rq, false) ==
        gl_RayQueryCandidateIntersectionTriangleEXT) {
      // Past three blobs nothing worth drawing gets through.
      if (++crossings >= 7) {
        rayQueryTerminateEXT(rq);
        return 0.0;
      }
    }
  }
  if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
    return 0.0;
  }
  // A multiply per blob, not pow(): pow(0, 0) is undefined, and NaN here
  // spreads through the denoiser to the whole screen.
  float transmission = 1.0;
  for (int c = 1; c < crossings; c += 2) transmission *= kWaxTransmission * kWaxTransmission;
  return transmission;
}

// 4x4 ordered (Bayer) value in (0, 1): a different rotation of the sample
// disk for each pixel of a 4x4 block, with no structure longer than that.
float bayer4(vec2 pixel) {
  const int m[16] = int[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
  ivec2 q = ivec2(pixel) & 3;
  return (float(m[q.y * 4 + q.x]) + 0.5) / 16.0;
}

// Soft area-light shadow: 4 rays on the rim of the emitter's disk first, and
// if they agree (all lit, all blocked) that is the answer; otherwise
// `extra` more on a Vogel disk. `seed` in [0, 1) rotates the whole pattern.
//
// One frame's answer is noisy across a wide penumbra whatever `extra` is —
// the lamp's bulb sits 0.06 above the rim of its base with a radius of 0.18,
// so its penumbra covers most of what it lights. The shadow pass therefore
// traces few rays, a new rotation every frame, and the temporal and spatial
// passes average them (shadow_temporal.frag, shadow_filter.frag).
float traceSoftShadow(vec3 worldPos, vec3 N, vec3 L, float dist, float radius,
                      bool isDirectional, float seed, int extra, uint mask) {
  vec3 origin = worldPos + N * 0.0025;
  vec3 T, B;
  makeBasis(L, T, B);
  // Angular radius of the emitter as seen from `worldPos`.
  float angularRadius = isDirectional
    ? clamp(radius * 0.15, 0.005, 0.06)
    : clamp(radius / max(dist, 0.25), 0.004, 0.16);
  float tMax = isDirectional ? 80.0 : max(dist - max(radius, 0.05), 0.005);

  const float kGoldenAngle = 2.39996323;
  float rot = seed * 6.2831853;

  float lit4 = 0.0;
  for (int s = 0; s < 4; ++s) {
    float angle = float(s) * (0.5 * PI) + rot;
    vec3 rayDir = normalize(L + (T * cos(angle) + B * sin(angle)) * angularRadius);
    lit4 += traceShadowRay(origin, rayDir, tMax, mask);
  }
  // Only when the four agree exactly: anything through wax is partial.
  if (lit4 <= 0.0) return 0.0;
  if (lit4 >= 4.0) return 1.0;

  float litSum = lit4;
  for (int s = 0; s < extra; ++s) {
    float angle = float(s) * kGoldenAngle + rot;
    float r = sqrt((float(s) + 0.5) / float(extra)) * angularRadius;
    vec3 rayDir = normalize(L + (T * cos(angle) + B * sin(angle)) * r);
    litSum += traceShadowRay(origin, rayDir, tMax, mask);
  }
  return litSum / float(4 + extra);
}
