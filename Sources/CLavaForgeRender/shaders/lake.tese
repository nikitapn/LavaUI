#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

// Tessellation evaluation shader for static lakes: re-projects subdivided
// vertices onto the planet sphere, samples the water map for shoreline depth
// damping, and applies 3D Gerstner wave displacement + analytical normals.

layout(triangles, fractional_even_spacing, ccw) in;

#include "lake_waves.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

// Header of the Lights SSBO (layout matches lighting.glsl).
layout(std430, set = 0, binding = 1) readonly buffer LightsHeader {
  uint lightCount;
  uint frameIndex;
  int envTexIndex;
  float envMaxLod;
  vec4 shadowRanges;
  vec4 oceanSphere;
  vec4 oceanParams;
  vec4 oceanColor;
  vec4 oceanMap;
  vec4 oceanLocal[3];
  vec4 oceanFlow;
  vec4 floodOrigin;
  vec4 floodCells;
  vec4 floodEye;
};

layout(set = 2, binding = 0) uniform sampler2D textures[];

layout(location = 0) in vec3 tcPos[];
layout(location = 1) in vec3 tcNorm[];

layout(location = 0) out vec3 vLocal;
layout(location = 1) out vec3 vNormal;   // world-space analytical Gerstner normal
layout(location = 2) out vec2 vWaveInfo; // x = shoreDamp, y = 1.0 (tessellated)

float waterTexel(ivec2 at) {
  vec4 t = texelFetch(textures[nonuniformEXT(int(oceanMap.x))], at, 0);
  uvec4 b = uvec4(round(t * 255.0));
  return uintBitsToFloat(b.r | (b.g << 8) | (b.b << 16) | (b.a << 24));
}

// Column depth in world metres at cube-sphere cell (face, i, j); 0 where dry.
float cellWaterDepth(int face, int i, int j, int cells, int bedRow) {
  ivec2 at = ivec2(face * cells + clamp(i, 0, cells - 1), clamp(j, 0, cells - 1));
  float lvl = waterTexel(at);
  const float kBedThreshold = -5e5;
  if (isinf(lvl) || lvl < kBedThreshold) return 0.0;
  if (bedRow <= 0) return 3.0; // no bed layer: treat wet interior as deep
  float bed = waterTexel(at + ivec2(0, bedRow));
  if (isinf(bed)) return 0.0;
  return max(lvl - bed, 0.0) * oceanMap.w;
}

// Smooth shoreline damping factor in [0, 1]: 0 at dry shore edges and shallow
// water, ramping smoothly to 1 in deeper open lake water.
float sampleShoreDamp(vec3 p) {
  int cells = int(oceanMap.y);
  if (oceanMap.x < 0.0 || cells <= 0) return 1.0;

  vec3 a = abs(p);
  int axis = a.y > a.x ? 1 : 0;
  if (a.z > a[axis]) axis = 2;
  float m = a[axis];
  if (!(m > 0.0)) return 0.0;

  int face = 2 * axis + (p[axis] < 0.0 ? 1 : 0);
  float u = p[(axis + 1) % 3] / m;
  float v = p[(axis + 2) % 3] / m;
  vec2 fc = vec2(clamp((u + 1.0) * 0.5, 0.0, 1.0),
                 clamp((v + 1.0) * 0.5, 0.0, 1.0)) * float(cells) - 0.5;
  ivec2 i0 = ivec2(floor(fc));
  vec2 f = clamp(fc - vec2(i0), 0.0, 1.0);

  int bedRow = int(oceanFlow.y);
  float d00 = cellWaterDepth(face, i0.x,     i0.y,     cells, bedRow);
  float d10 = cellWaterDepth(face, i0.x + 1, i0.y,     cells, bedRow);
  float d01 = cellWaterDepth(face, i0.x,     i0.y + 1, cells, bedRow);
  float d11 = cellWaterDepth(face, i0.x + 1, i0.y + 1, cells, bedRow);
  float depth = mix(mix(d00, d10, f.x), mix(d01, d11, f.x), f.y);

  // Also ensure waves die out cleanly against any dry adjacent cell so the
  // water mesh stays pinned to the terrain shoreline.
  float w00 = d00 > 0.0 ? 1.0 : 0.0;
  float w10 = d10 > 0.0 ? 1.0 : 0.0;
  float w01 = d01 > 0.0 ? 1.0 : 0.0;
  float w11 = d11 > 0.0 ? 1.0 : 0.0;
  float wetMask = mix(mix(w00, w10, f.x), mix(w01, w11, f.x), f.y);

  return smoothstep(0.15, 2.5, depth) * smoothstep(0.5, 1.0, wetMask);
}

vec3 planetToWorldOffset(vec3 p) {
  return (oceanLocal[0].xyz * p.x + oceanLocal[1].xyz * p.y + oceanLocal[2].xyz * p.z) * oceanMap.w;
}

vec3 worldOffsetToPlanet(vec3 w) {
  float invScale = 1.0 / max(oceanMap.w, 1e-6);
  return vec3(dot(oceanLocal[0].xyz, w),
              dot(oceanLocal[1].xyz, w),
              dot(oceanLocal[2].xyz, w)) * invScale;
}

void main() {
  vec3 b = gl_TessCoord;
  vec3 p = tcPos[0] * b.x + tcPos[1] * b.y + tcPos[2] * b.z;

  bool isFlat = oceanFlow.z > 0.5;
  if (!isFlat) {
    // Re-project onto the planet sphere so subdivided lake quads curve smoothly.
    float r = length(tcPos[0]) * b.x + length(tcPos[1]) * b.y + length(tcPos[2]) * b.z;
    float pLen = length(p);
    if (pLen > 1e-6) p *= (r / pLen);
  }

  vec3 q = planetToWorldOffset(p);
  vec3 up = isFlat ? normalize(oceanLocal[1].xyz) : normalize(q);
  vec3 worldPos = oceanSphere.xyz + q;

  float dist = max(length(worldPos - pc.eye.xyz), 1.0);
  float triSize = max(0.7, dist * 0.014);
  float shoreDamp = sampleShoreDamp(p);

  vec3 dispWorld, normalWorld;
  // Total steepness over all trains: the longest swell reaches about 0.5 m,
  // and up to 0.75 m where its groups build.
  evalLakeGerstner(q, up, oceanParams.y, 0.5, 1.5, shoreDamp, triSize,
                   dispWorld, normalWorld);

  vec3 displacedP = p + worldOffsetToPlanet(dispWorld);
  vLocal = displacedP;
  vNormal = normalWorld;
  vWaveInfo = vec2(shoreDamp, 1.0);
  gl_Position = pc.viewProj * vec4(displacedP, 1.0);
}
