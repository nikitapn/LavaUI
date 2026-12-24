#version 450
#extension GL_GOOGLE_include_directive : require

// What is behind everything: a cubemap, or a planet's sky (sky.glsl).

#include "lighting.glsl"

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) in vec3 vDir;
layout(location = 0) out vec4 outColor;

void main() {
  vec3 dir = normalize(vDir);
  if (skyAir.z < 0.0) {
    outColor = skyAirOnly(pc.eye.xyz - skyFrame.xyz, dir);
    return;
  }
  vec3 col = skyOn() ? skySeen(pc.eye.xyz - skyFrame.xyz, dir) : textureLod(skyboxCube, dir, 0.0).rgb;
  outColor = vec4(hdrEncode(col), 1.0);
}
