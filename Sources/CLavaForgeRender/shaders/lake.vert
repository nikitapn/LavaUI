#version 450

// A lake's surface: the flat quads lf_cms_water_lakes built, in planet
// space; also the flood's surface for flood.frag, whose `inUv` is a velocity
// where `inUv.y` is far below 0, else 0 in x. For this draw the push's viewProj is the planet's own clip transform
// (frame.cpp), because the Lights buffer that holds the planet's frame is
// bound to fragments only; lake.frag rebuilds the world position.
// While the water changes, a quad starts `inUv.x` above where it settles,
// along its normal, and eases down (or up) with debug.z, the progress.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

layout(push_constant) uniform Push {
  mat4 viewProj;
  vec4 eye;
  vec4 debug;
} pc;

layout(location = 0) out vec3 vLocal;
layout(location = 1) out vec3 vNormal;   // planet space, for flood.frag
layout(location = 2) out vec2 vWaveInfo; // fallback for lake.frag (y = 0: non-tessellated)
layout(location = 3) out vec2 vUv;       // for flood.frag: a falling streak or a velocity

void main() {
  vec3 p = inPosition + inNormal * ((inUv.y < -50.0 ? 0.0 : inUv.x) * (1.0 - clamp(pc.debug.z, 0.0, 1.0)));
  vLocal = p;
  vNormal = inNormal;
  vWaveInfo = vec2(1.0, 0.0);
  vUv = inUv;
  gl_Position = pc.viewProj * vec4(p, 1.0);
}
