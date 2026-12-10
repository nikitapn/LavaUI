#version 450
#extension GL_GOOGLE_include_directive : require
#include "hdr_encode.glsl"
// 13-tap Jiminez downsample for HDR bloom.
// On mip 0 (params.z > 0.5), applies a Karis average + soft-knee threshold so
// bright emissive wax and specular glints bloom cleanly without firefly shimmer.

layout(set = 0, binding = 0) uniform sampler2D srcTex;

layout(push_constant) uniform Push {
  vec4 params; // xy = srcTexelSize, z = isFirstMip (0 or 1), w = threshold
} pc;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

vec3 karisWeight(vec3 c) {
  float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
  return c / (1.0 + luma);
}

vec3 softThreshold(vec3 c, float threshold) {
  float br = max(c.r, max(c.g, c.b));
  float knee = threshold * 0.5;
  float soft = br - threshold + knee;
  soft = clamp(soft, 0.0, 2.0 * knee);
  soft = (soft * soft) / max(4.0 * knee, 1e-5);
  float contrib = max(soft, br - threshold) / max(br, 1e-5);
  return c * contrib;
}

// A tap of the source: the scene, decoded (hdr_encode.glsl), on the first
// mip; the mips below it, which this pass wrote, as they are.
vec3 tap(vec2 offset) {
  vec2 uv = vUv + pc.params.xy * offset;
  return pc.params.z > 0.5 ? hdrSample(srcTex, uv) : texture(srcTex, uv).rgb;
}

void main() {

  vec3 a = tap(vec2(-2.0,  2.0)).rgb;
  vec3 b = tap(vec2( 0.0,  2.0)).rgb;
  vec3 c = tap(vec2( 2.0,  2.0)).rgb;

  vec3 d0 = tap(vec2(-2.0,  0.0)).rgb;
  vec3 e  = tap(vec2( 0.0,  0.0)).rgb;
  vec3 f  = tap(vec2( 2.0,  0.0)).rgb;

  vec3 g = tap(vec2(-2.0, -2.0)).rgb;
  vec3 h = tap(vec2( 0.0, -2.0)).rgb;
  vec3 i = tap(vec2( 2.0, -2.0)).rgb;

  vec3 j = tap(vec2(-1.0,  1.0)).rgb;
  vec3 k = tap(vec2( 1.0,  1.0)).rgb;
  vec3 l = tap(vec2(-1.0, -1.0)).rgb;
  vec3 m = tap(vec2( 1.0, -1.0)).rgb;

  vec3 result;
  if (pc.params.z > 0.5) {
    float thr = pc.params.w;
    vec3 g0 = karisWeight(softThreshold((a + b + d0 + e) * 0.25, thr));
    vec3 g1 = karisWeight(softThreshold((b + c + e + f) * 0.25, thr));
    vec3 g2 = karisWeight(softThreshold((d0 + e + g + h) * 0.25, thr));
    vec3 g3 = karisWeight(softThreshold((e + f + h + i) * 0.25, thr));
    vec3 g4 = karisWeight(softThreshold((j + k + l + m) * 0.25, thr));
    result = (g0 + g1 + g2 + g3) * 0.125 + g4 * 0.5;
  } else {
    result = e * 0.125
           + (a + c + g + i) * 0.03125
           + (b + d0 + f + h) * 0.0625
           + (j + k + l + m) * 0.125;
  }

  outColor = vec4(max(result, vec3(0.0)), 1.0);
}
