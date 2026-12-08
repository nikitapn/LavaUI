#version 450
// The scene pass's picture, into the buffer the compositor gets.
layout(set = 1, binding = 0) uniform sampler2D scene;
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() { outColor = vec4(texture(scene, vUv).rgb, 1.0); }
