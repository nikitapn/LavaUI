#version 450
// 9-tap tent-filter upsample, additively blended onto the next larger bloom mip.

layout(set = 0, binding = 0) uniform sampler2D srcTex;

layout(push_constant) uniform Push {
  vec4 params; // xy = srcTexelSize * filterRadius
} pc;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() {
  vec2 d = pc.params.xy;

  vec3 a = texture(srcTex, vUv + vec2(-d.x,  d.y)).rgb;
  vec3 b = texture(srcTex, vUv + vec2( 0.0,  d.y)).rgb;
  vec3 c = texture(srcTex, vUv + vec2( d.x,  d.y)).rgb;

  vec3 d0 = texture(srcTex, vUv + vec2(-d.x, 0.0)).rgb;
  vec3 e  = texture(srcTex, vUv).rgb;
  vec3 f  = texture(srcTex, vUv + vec2( d.x, 0.0)).rgb;

  vec3 g = texture(srcTex, vUv + vec2(-d.x, -d.y)).rgb;
  vec3 h = texture(srcTex, vUv + vec2( 0.0, -d.y)).rgb;
  vec3 i = texture(srcTex, vUv + vec2( d.x, -d.y)).rgb;

  vec3 result = (e * 4.0 + (b + d0 + f + h) * 2.0 + (a + c + g + i)) * (1.0 / 16.0);
  outColor = vec4(max(result, vec3(0.0)), 1.0);
}
