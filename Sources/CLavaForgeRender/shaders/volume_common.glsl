// Shared layout and helpers for the GPU FLIP/PIC lava-lamp fluid simulation
// and surface-nets isosurface extractor.

layout(push_constant) uniform Volume {
  // xyz: box min in volume-local space; w: isosurface threshold.
  vec4 boxMin;
  // xyz: box max in volume-local space; w: substep dt (seconds; 0 when paused).
  vec4 boxMax;
  // xyz: grid cell resolution; w: particle count.
  uvec4 res;
  // x: ping-pong / pass index; y: substep counter; z, w: unused.
  uvec4 params;
  // x: heaterPower, y: glassCooling, z: roomTemp, w: buoyancy
  vec4 fluid0;
  // x: crossoverTemp, y: surfaceTension, z: hotWaxDrag, w: viscositySensitivity
  vec4 fluid1;
  // x: liquidDrag, y: waxHeatDiffusion, z: cohesion, w: unused
  vec4 fluid2;
} pc;

struct Particle {
  // xyz: position in volume-local space; w: temperature in [0, 1].
  vec4 posTemp;
  // xyz: velocity in volume-local units/sec; w: unused.
  vec4 velPad;
};

const float kFixedScale = 65536.0;
const float kInvFixedScale = 1.0 / 65536.0;
const float kRestParticles = 4.0;

uvec3 points() { return pc.res.xyz + 1u; }

uint pointIndex(uvec3 g) {
  uvec3 n = points();
  return g.x + n.x * (g.y + n.y * g.z);
}

uint cellIndex(uvec3 c) {
  return c.x + pc.res.x * (c.y + pc.res.y * c.z);
}

uint cellIndexI(ivec3 c) {
  ivec3 r = ivec3(pc.res.xyz);
  ivec3 clamped = clamp(c, ivec3(0), r - 1);
  return cellIndex(uvec3(clamped));
}

vec3 boxSize() { return pc.boxMax.xyz - pc.boxMin.xyz; }

vec3 cellSize() { return boxSize() / vec3(pc.res.xyz); }

vec3 position(vec3 g) {
  return mix(pc.boxMin.xyz, pc.boxMax.xyz, g / vec3(pc.res.xyz));
}

vec3 cellCenter(uvec3 c) {
  return position(vec3(c) + 0.5);
}

// Inner radius of the tapered lava-lamp bottle at normalized height t in [0, 1],
// matching the BOTTLE lathe profile in Examples/ForgeDemo/Assets/make_lamp.py
// (inset slightly for the glass wall).
float bottleRadius(float t) {
  float halfW = 0.5 * min(boxSize().x, boxSize().z);
  float u = clamp(t, 0.0, 1.0);
  // Piecewise-linear profile (t, radius / halfW).
  const float ts[8] = float[8](0.00, 0.08, 0.22, 0.36, 0.55, 0.73, 0.89, 1.00);
  const float rs[8] = float[8](0.76, 0.90, 0.96, 0.95, 0.86, 0.72, 0.57, 0.46);
  for (int i = 0; i < 7; ++i) {
    if (u <= ts[i + 1]) {
      float f = (u - ts[i]) / max(ts[i + 1] - ts[i], 1e-4);
      return mix(rs[i], rs[i + 1], f) * halfW;
    }
  }
  return rs[7] * halfW;
}

bool isSolidCell(ivec3 c) {
  ivec3 r = ivec3(pc.res.xyz);
  if (c.x <= 0 || c.y <= 0 || c.z <= 0 ||
      c.x >= r.x - 1 || c.y >= r.y - 1 || c.z >= r.z - 1) {
    return true;
  }
  vec3 p = cellCenter(uvec3(c));
  vec2 centerXZ = 0.5 * (pc.boxMin.xz + pc.boxMax.xz);
  float yNorm = (p.y - pc.boxMin.y) / max(boxSize().y, 1e-4);
  return length(p.xz - centerXZ) >= bottleRadius(yNorm);
}
