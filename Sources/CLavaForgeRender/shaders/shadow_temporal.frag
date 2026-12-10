#version 450
// Temporal accumulation of the ray-traced shadows (shadow_rt.frag): each
// pixel finds where its surface was last frame and blends this frame's rays
// into what had been accumulated there. Static geometry under a still camera
// converges on hundreds of rays a pixel in a fraction of a second.
//
// History is kept only where it is the same surface: the world position
// stored last frame, at the reprojected spot, must be within 1% of the view
// distance of this one's. Moving the camera keeps it; something moving into
// view starts over. A light or an occluder that moves changes the shadow
// without changing any surface, which no test here can see — the renderer
// drops all history when the lights or the instances' transforms change
// (`params.x`).

layout(set = 0, binding = 0) uniform sampler2D rawShadow;  // this frame's rays
layout(set = 0, binding = 1) uniform sampler2D posNow;     // this frame's surface
layout(set = 0, binding = 2) uniform sampler2D posBefore;  // last frame's surface
layout(set = 0, binding = 3) uniform sampler2D accumBefore;
layout(set = 0, binding = 4) uniform sampler2D lengthBefore;

layout(push_constant) uniform Push {
  mat4 prevViewProj;
  // x: 1 if history may be used; y: the most frames averaged.
  vec4 params;
} pc;

layout(location = 0) out vec4 outAccum;
layout(location = 1) out float outLength;

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  vec4 raw = texelFetch(rawShadow, p, 0);
  // A NaN kept in history never leaves it — mix() with NaN is NaN, and a
  // still scene keeps its history indefinitely — and the forward pass drops
  // a light whose shadow is NaN. So nothing non-finite goes in or comes back.
  if (any(isnan(raw)) || any(isinf(raw))) raw = vec4(1.0);
  vec4 here = texelFetch(posNow, p, 0);
  outAccum = raw;
  outLength = 1.0;
  if (here.w <= 0.0 || pc.params.x < 0.5) return;

  vec4 clip = pc.prevViewProj * vec4(here.xyz, 1.0);
  if (clip.w <= 1e-6) return;
  vec2 size = vec2(textureSize(posBefore, 0));
  // NDC to pixels: the projection's Y flip already matches the framebuffer.
  vec2 q = (clip.xy / clip.w * 0.5 + 0.5) * size - 0.5;
  ivec2 q0 = ivec2(floor(q));
  vec2 f = q - vec2(q0);

  // Bilinear over the four texels around the old position, each counted
  // only if it held this surface.
  float tolerance = 0.01 * here.w + 0.002;
  vec4 sum = vec4(0.0);
  float sumLength = 0.0;
  float weight = 0.0;
  for (int j = 0; j < 4; ++j) {
    ivec2 o = ivec2(j & 1, j >> 1);
    ivec2 t = q0 + o;
    if (any(lessThan(t, ivec2(0))) || any(greaterThanEqual(t, ivec2(size)))) continue;
    vec4 before = texelFetch(posBefore, t, 0);
    if (before.w <= 0.0 || distance(before.xyz, here.xyz) > tolerance) continue;
    float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
    sum += texelFetch(accumBefore, t, 0) * w;
    sumLength += texelFetch(lengthBefore, t, 0).r * w;
    weight += w;
  }
  if (weight < 0.05) return;

  vec4 history = sum / weight;
  if (any(isnan(history)) || any(isinf(history))) return;
  float n = min(sumLength / weight + 1.0, pc.params.y);
  outAccum = mix(history, raw, 1.0 / n);
  outLength = n;
}
