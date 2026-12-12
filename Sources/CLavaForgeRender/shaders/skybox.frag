#version 450
#extension GL_GOOGLE_include_directive : require

#include "hdr_encode.glsl"

layout(set = 2, binding = 1) uniform samplerCube skyboxCube;

layout(location = 0) in vec3 vDir;
layout(location = 0) out vec4 outColor;

void main() {
  vec3 dir = normalize(vDir);
  vec3 col = textureLod(skyboxCube, dir, 0.0).rgb;
  outColor = vec4(hdrEncode(col), 1.0);
}
