#version 450
#extension GL_GOOGLE_include_directive : require
#include "hdr_encode.glsl"
// Final HDR composite: adds multi-scale bloom, applies AgX tonemapping, and
// encodes to sRGB for the compositor's R8G8B8A8_UNORM dma-buf.

layout(set = 0, binding = 0) uniform sampler2D hdrScene;
layout(set = 0, binding = 1) uniform sampler2D bloomTex;

layout(push_constant) uniform Push {
  vec4 params; // x = exposure, y = bloomStrength, z = 1: debug colours, as they are
} pc;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

vec3 toSrgb(vec3 c) {
  c = clamp(c, 0.0, 1.0);
  return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055,
             step(0.0031308, c));
}

// AgX tonemap (Troy Sobotka / Benjamin Wrensch minimal polynomial fit).
// Preserves warm orange/gold hues in bright highlights instead of shifting
// them to flat yellow.
vec3 agxDefaultContrastApprox(vec3 x) {
  vec3 x2 = x * x;
  vec3 x4 = x2 * x2;
  return + 15.5     * x4 * x2
         - 40.14    * x4 * x
         + 31.96    * x4
         - 6.868    * x2 * x
         + 0.4298   * x2
         + 0.1191   * x
         - 0.00232;
}

vec3 agxTonemap(vec3 val) {
  const mat3 agxMat = mat3(
    0.842479062253094,  0.0423282422610123, 0.0423756549057051,
    0.0784335999999992, 0.878468636469772,  0.0784336,
    0.0792237451477643, 0.0791661274605434, 0.879142973793104
  );
  const mat3 agxMatInv = mat3(
     1.19687900512017,   -0.0528968517574562, -0.0529716355144438,
    -0.0980208811401368,  1.15190312990417,   -0.0980434501171241,
    -0.0990297440797205, -0.0989611768448433,  1.15107367264116
  );
  const float minEv = -12.47393;
  const float maxEv = 4.026069;

  val = agxMat * max(val, vec3(1e-10));
  val = clamp(log2(val), minEv, maxEv);
  val = (val - minEv) / (maxEv - minEv);
  val = agxDefaultContrastApprox(val);
  val = agxMatInv * val;
  val = clamp(val, 0.0, 1.0);

  // AgX "Punchy" look: slight contrast and chroma lift so glowing wax and
  // dyed liquid stay jewel-toned instead of washing out to pastel peach/sage.
  val = pow(val, vec3(1.12));
  float luma = dot(val, vec3(0.2126, 0.7152, 0.0722));
  val = mix(vec3(luma), val, 1.18);
  return clamp(val, 0.0, 1.0);
}

void main() {
  vec4 hdr = texture(hdrScene, vUv);
  hdr.rgb = hdrDecode(hdr.rgb);
  if (pc.params.z > 0.5) {
    outColor = vec4(toSrgb(hdr.rgb), 1.0);
    return;
  }
  vec3 bloom = texture(bloomTex, vUv).rgb * pc.params.y;
  vec3 combined = (hdr.rgb + bloom) * pc.params.x;
  // `agxTonemap` already outputs display-referred sRGB-encoded values.
  vec3 mapped = agxTonemap(combined);

  // Preserve transparent background (e.g. LavaLock), while letting bright
  // bloom cast a soft halo past the lamp's silhouette.
  float bloomAlpha = clamp(max(bloom.r, max(bloom.g, bloom.b)) * 1.4, 0.0, 1.0);
  float outAlpha = clamp(max(hdr.a, bloomAlpha), 0.0, 1.0);
  outColor = vec4(mapped, outAlpha);
}
