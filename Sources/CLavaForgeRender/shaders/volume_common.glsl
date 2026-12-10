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
  // (t, radius / halfW), through which a cubic Hermite curve runs with
  // slopes from the neighbouring points, as the bottle's own profile does.
  const float ts[8] = float[8](0.00, 0.08, 0.22, 0.36, 0.55, 0.73, 0.89, 1.00);
  const float rs[8] = float[8](0.76, 0.90, 0.96, 0.95, 0.86, 0.72, 0.57, 0.46);
  int i = 0;
  while (i < 6 && u > ts[i + 1]) ++i;
  float h = ts[i + 1] - ts[i];
  float m0 = i == 0 ? (rs[1] - rs[0]) / (ts[1] - ts[0])
                    : (rs[i + 1] - rs[i - 1]) / (ts[i + 1] - ts[i - 1]);
  float m1 = i == 6 ? (rs[7] - rs[6]) / (ts[7] - ts[6])
                    : (rs[i + 2] - rs[i]) / (ts[i + 2] - ts[i]);
  float x = (u - ts[i]) / h;
  float x2 = x * x, x3 = x2 * x;
  float r = (2.0 * x3 - 3.0 * x2 + 1.0) * rs[i] + (x3 - 2.0 * x2 + x) * h * m0
          + (-2.0 * x3 + 3.0 * x2) * rs[i + 1] + (x3 - x2) * h * m1;
  return r * halfW;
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

// ─── Wax as a fluid of its own (position-based density constraint) ─────────
//
// The grid solves ONE incompressible fluid, and the wax particles in it are
// markers, like dye: nothing on the grid keeps wax and liquid apart. A
// cohesion force on the blurred density held wax together, and it could not
// be tuned — strong, and everything touching fused into one mass; weak, and
// the stirring spread the wax into a thin cloud three times its volume. So
// after the grid step, the particles themselves are moved toward the wax's
// rest density (Macklin & Müller, "Position Based Fluids", 2013): crowded
// particles spread, sparse ones close up. A blob keeps a packed body and a
// sharp edge, and a neck too thin to hold its density snaps into the two
// sides instead of stretching.

// Particles a bin keeps. Rest is 4 a cell and the constraint stops crowding
// well short of 16; one that does not fit is simply not seen as a neighbour.
const uint kBinCapacity = 16u;

// The kernel radius, in cells: one, so every neighbour is in the 3x3x3
// cells around a particle's own.
float pbfRadius() {
  vec3 d = cellSize();
  return max(d.x, max(d.y, d.z));
}

// Rest density in poly6-kernel units, from 4 particles a cell at a radius
// of one cell: a lattice sums to 3.8 and a random scatter to 5.3, so in
// between. Volume-preserving pressure on the grid starts at the same 4.
float pbfRestDensity() {
  float h = pbfRadius();
  return 4.5 / (h * h * h);
}

ivec3 cellOf(vec3 p) {
  return clamp(ivec3(floor((p - pc.boxMin.xyz) / cellSize())), ivec3(0),
               ivec3(pc.res.xyz) - 1);
}

// How far inside the bottle a point is (floor, cap and tapered glass), in
// volume units; the same walls fluid_g2p keeps particles inside.
float wallClearance(vec3 pos) {
  float h = max(boxSize().y, 1e-4);
  float yNorm = (pos.y - pc.boxMin.y) / h;
  vec2 centerXZ = 0.5 * (pc.boxMin.xz + pc.boxMax.xz);
  float side = (bottleRadius(yNorm) - 0.03) - length(pos.xz - centerXZ);
  float floorGap = pos.y - (pc.boxMin.y + 0.025);
  float capGap = (pc.boxMax.y - 0.04) - pos.y;
  return min(side, min(floorGap, capGap));
}

// Keeps a particle inside the bottle, taking the outward part of its
// velocity away.
void confine(inout vec3 pos, inout vec3 vel) {
  float h = max(boxSize().y, 1e-4);
  float yMin = pc.boxMin.y + 0.025;
  float yMax = pc.boxMax.y - 0.04;
  if (pos.y < yMin) {
    pos.y = yMin;
    if (vel.y < 0.0) vel.y = -0.1 * vel.y;
  } else if (pos.y > yMax) {
    pos.y = yMax;
    if (vel.y > 0.0) vel.y = -0.1 * vel.y;
  }
  vec2 centerXZ = 0.5 * (pc.boxMin.xz + pc.boxMax.xz);
  float yNorm = (pos.y - pc.boxMin.y) / h;
  float maxR = max(bottleRadius(yNorm) - 0.03, 0.05);
  vec2 radial = pos.xz - centerXZ;
  float dist = length(radial);
  if (dist > maxR && dist > 1e-5) {
    vec2 n = radial / dist;
    pos.xz = centerXZ + n * maxR;
    float vn = dot(vel.xz, n);
    if (vn > 0.0) vel.xz -= 1.1 * vn * n;
  }
}
