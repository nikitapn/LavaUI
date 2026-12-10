// What the HDR targets hold: linear light compressed as c / (1 + max(c)),
// so every channel is under one, and the hardware's MSAA resolve averages
// that rather than the light itself. Averaged as light, a sample of the
// bottle's rim at 20 beside background at 0 resolved to 10 — white again
// once the tone curve had it — and a half-covered pixel came out fully lit:
// stairs along every bright silhouette while the dim meshes stayed smooth.
// Averaged compressed, the half-covered pixel is about half as bright as it
// will look. Writers encode; whatever samples the image decodes first.
// Blending (see-through surfaces) happens compressed too, off by a little
// for anything bright, which nothing drawn that way is.

float hdrPeak(vec3 c) { return max(c.r, max(c.g, c.b)); }

vec3 hdrEncode(vec3 c) {
  c = max(c, vec3(0.0));
  return c / (1.0 + hdrPeak(c));
}

vec3 hdrDecode(vec3 y) {
  y = max(y, vec3(0.0));
  return y / max(1.0 - hdrPeak(y), 1.0 / 1024.0);
}

// A filtered lookup of an encoded image, in light: the four texels around
// `uv` decoded, then blended. Filtering first and decoding after averages
// the compressed values, and that crushes a small bright source — 20 beside
// 0 came back as 0.9, not 10 — which is exactly what bloom and refraction
// are there to carry.
vec3 hdrSample(sampler2D image, vec2 uv) {
  ivec2 size = textureSize(image, 0);
  vec2 p = uv * vec2(size) - 0.5;
  ivec2 i = ivec2(floor(p));
  vec2 f = p - vec2(i);
  ivec2 hi = size - 1;
  vec3 a = hdrDecode(texelFetch(image, clamp(i, ivec2(0), hi), 0).rgb);
  vec3 b = hdrDecode(texelFetch(image, clamp(i + ivec2(1, 0), ivec2(0), hi), 0).rgb);
  vec3 c = hdrDecode(texelFetch(image, clamp(i + ivec2(0, 1), ivec2(0), hi), 0).rgb);
  vec3 d = hdrDecode(texelFetch(image, clamp(i + ivec2(1, 1), ivec2(0), hi), 0).rgb);
  return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
