#version 450
// The scene pass's picture as it is, for what is drawn over it.
layout(set = 1, binding = 0) uniform sampler2D scene;
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() { outColor = texture(scene, vUv); }
