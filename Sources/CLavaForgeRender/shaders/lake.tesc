#version 450

// Tessellation control shader for static lakes (3-vertex triangle patches).
// Computes symmetric, distance-based outer tessellation levels per edge so
// adjacent triangles never crack, and culls off-screen patches early.

layout(vertices = 3) out;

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

layout(location = 0) in vec3 vPos[];
layout(location = 1) in vec3 vNorm[];

layout(location = 0) out vec3 tcPos[];
layout(location = 1) out vec3 tcNorm[];

vec3 toWorld(vec3 p) {
  vec3 q = (oceanLocal[0].xyz * p.x + oceanLocal[1].xyz * p.y + oceanLocal[2].xyz * p.z) * oceanMap.w;
  return oceanSphere.xyz + q;
}

float edgeTessLevel(vec3 a, vec3 b) {
  float edgeLen = length(b - a);
  vec3 mid = 0.5 * (a + b);
  float dist = max(length(mid - pc.eye.xyz), 1.0);
  // Target ~0.7m triangle edge up close, growing smoothly with distance.
  // Keep in step with lakeTriSize (lake_waves.glsl): the waves fade by it.
  float desiredEdge = max(0.7, dist * 0.014);
  return clamp(edgeLen / desiredEdge, 1.0, 32.0);
}

bool patchOutsideFrustum(vec4 c0, vec4 c1, vec4 c2) {
  // Pad clip planes slightly so Gerstner wave crests near screen edges stay visible.
  const float pad = 1.15;
  if (c0.x < -c0.w * pad && c1.x < -c1.w * pad && c2.x < -c2.w * pad) return true;
  if (c0.x >  c0.w * pad && c1.x >  c1.w * pad && c2.x >  c2.w * pad) return true;
  if (c0.y < -c0.w * pad && c1.y < -c1.w * pad && c2.y < -c2.w * pad) return true;
  if (c0.y >  c0.w * pad && c1.y >  c1.w * pad && c2.y >  c2.w * pad) return true;
  if (c0.z < -0.1 * c0.w && c1.z < -0.1 * c1.w && c2.z < -0.1 * c2.w) return true;
  if (c0.z >  c0.w * pad && c1.z >  c1.w * pad && c2.z >  c2.w * pad) return true;
  return false;
}

void main() {
  tcPos[gl_InvocationID] = vPos[gl_InvocationID];
  tcNorm[gl_InvocationID] = vNorm[gl_InvocationID];

  if (gl_InvocationID == 0) {
    vec4 c0 = pc.viewProj * vec4(vPos[0], 1.0);
    vec4 c1 = pc.viewProj * vec4(vPos[1], 1.0);
    vec4 c2 = pc.viewProj * vec4(vPos[2], 1.0);
    if (patchOutsideFrustum(c0, c1, c2)) {
      gl_TessLevelOuter[0] = 0.0;
      gl_TessLevelOuter[1] = 0.0;
      gl_TessLevelOuter[2] = 0.0;
      gl_TessLevelInner[0] = 0.0;
      return;
    }

    vec3 w0 = toWorld(vPos[0]);
    vec3 w1 = toWorld(vPos[1]);
    vec3 w2 = toWorld(vPos[2]);

    // Edge i is opposite vertex i in Vulkan/GLSL triangle tessellation.
    float t0 = edgeTessLevel(w1, w2);
    float t1 = edgeTessLevel(w2, w0);
    float t2 = edgeTessLevel(w0, w1);

    gl_TessLevelOuter[0] = t0;
    gl_TessLevelOuter[1] = t1;
    gl_TessLevelOuter[2] = t2;
    gl_TessLevelInner[0] = (t0 + t1 + t2) / 3.0;
  }
}
