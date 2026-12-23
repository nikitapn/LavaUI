#version 450
#extension GL_GOOGLE_include_directive : require

// The ocean's surface: each pixel's view ray meets the sea sphere, which
// writes its own depth so the opaque terrain in front still hides it. Its
// shading is waterSurface's (water.glsl), shared with the lakes.

#include "lighting.glsl"
#include "water.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vDir;
layout(location = 0) out vec4 outColor;

void main() {
  if (!oceanOn()) discard;
  vec3 d = normalize(vDir);
  vec3 center = oceanSphere.xyz;
  float radius = oceanSphere.w;
  float height = oceanParams.x;  // the eye's height above the sea, exact
  vec3 oc = pc.eye.xyz - center;
  float b = dot(oc, d);
  // |oc|^2 - r^2, without subtracting two numbers of 10^8.
  float c = height * (height + 2.0 * radius);
  float disc = b * b - c;
  if (disc < 0.0) discard;
  float s = sqrt(disc);
  bool below = height < 0.0;
  float t;
  if (below) {
    t = -b + s;
  } else {
    if (b >= 0.0) discard;
    t = c / (-b + s); // the near root, stable for a small `c`
  }
  vec3 hit = pc.eye.xyz + d * t;
  gSkyAt = hit;
  vec4 clip = pc.viewProj * vec4(hit, 1.0);
  float depth = clip.z / clip.w;
  if (clip.w <= 0.0 || depth < 0.0 || depth > 1.0) discard;
  // Three steps of the 32-bit depth buffer toward the eye (2^-24 each near
  // 1.0). Ground a few decimetres under the sea quantizes to the same depth
  // as the surface (0.2 m per step at 600 m, as near = 0.1 leaves it) and
  // would z-fight it; the steps grow with distance as that error does.
  gl_FragDepth = max(depth - 3.0 / 16777216.0, 0.0);

  vec3 q = hit - center;
  // The sea sphere only over the sea's cells of the water map: a hole in a
  // mountain crosses sea level in open air, and lakes stand at their own
  // levels (lake.frag).
  if (abs(waterLevelAt(oceanLocalDir(q)) - oceanMap.z) > 1e-3) discard;
  float footprint = max(length(dFdx(hit)), length(dFdy(hit)));
  outColor = waterSurface(hit, q, d, below, footprint, 1.0, max(pc.eye.w, 0.0));
}
