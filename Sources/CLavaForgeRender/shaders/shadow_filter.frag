#version 450
// Spatial filter over the accumulated shadows: a 5x5 bilateral blur that
// stays on one surface (same plane, same facing). Its reach follows how much
// history a pixel has — wide just after a reset, when one frame's rays are
// all there is, and a pixel's own neighbours once the frames have done the
// work — so a settled shadow keeps its contact edges.

layout(set = 0, binding = 0) uniform sampler2D accum;
layout(set = 0, binding = 1) uniform sampler2D historyLength;
layout(set = 0, binding = 2) uniform sampler2D posNow;
layout(set = 0, binding = 3) uniform sampler2D normalNow;

layout(location = 0) out vec4 outShadow;

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  vec4 center = texelFetch(accum, p, 0);
  vec4 here = texelFetch(posNow, p, 0);
  outShadow = center;
  if (here.w <= 0.0) return;

  vec3 n = texelFetch(normalNow, p, 0).xyz;
  float frames = texelFetch(historyLength, p, 0).r;
  int step = frames < 4.0 ? 3 : (frames < 12.0 ? 2 : 1);
  ivec2 size = textureSize(accum, 0);
  // How far off this pixel's plane a neighbour may be and still count:
  // a fraction of the view distance per pixel of offset.
  float planeScale = 1.0 / (0.004 * here.w * float(step));

  vec4 sum = vec4(0.0);
  float weight = 0.0;
  for (int y = -2; y <= 2; ++y) {
    for (int x = -2; x <= 2; ++x) {
      ivec2 t = p + ivec2(x, y) * step;
      if (any(lessThan(t, ivec2(0))) || any(greaterThanEqual(t, size))) continue;
      vec4 other = texelFetch(posNow, t, 0);
      if (other.w <= 0.0) continue;
      vec3 on = texelFetch(normalNow, t, 0).xyz;
      float facing = max(dot(on, n), 0.0);
      facing *= facing;
      facing *= facing;
      facing *= facing;  // ^8
      float plane = dot(other.xyz - here.xyz, n) * planeScale;
      float spatial = exp(-float(x * x + y * y) / 4.5);
      float w = spatial * facing * exp(-plane * plane);
      sum += texelFetch(accum, t, 0) * w;
      weight += w;
    }
  }
  if (weight > 1e-4) outShadow = sum / weight;
}
