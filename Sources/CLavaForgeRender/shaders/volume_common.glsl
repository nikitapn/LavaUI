// Shared by the three passes that turn a metaball volume into a mesh (naive
// surface nets): `volume_field` samples the field at the grid's points,
// `volume_cells` puts a vertex in every cell the surface crosses, and
// `volume_quads` joins the four cells around every grid edge it crosses.

layout(push_constant) uniform Volume {
  // xyz: the box in the volume's space; boxMin.w the threshold.
  vec4 boxMin;
  vec4 boxMax;
  // xyz: cells along each axis; w: blobs.
  uvec4 res;
} pc;

// xyz the centre, w how far its field reaches.
layout(std430, set = 0, binding = 0) readonly buffer Blobs { vec4 blobs[]; };
// One value per grid point, (res + 1) along each axis: field − threshold,
// positive inside.
layout(std430, set = 0, binding = 1) buffer Field { float field[]; };

uvec3 points() { return pc.res.xyz + 1u; }

uint pointIndex(uvec3 g) {
  uvec3 n = points();
  return g.x + n.x * (g.y + n.y * g.z);
}

uint cellIndex(uvec3 c) { return c.x + pc.res.x * (c.y + pc.res.y * c.z); }

vec3 position(vec3 g) {
  return mix(pc.boxMin.xyz, pc.boxMax.xyz, g / vec3(pc.res.xyz));
}

// The sum of every blob's (1 − d²/R²)³, which is 0 from R on: smooth, and
// cheap to stop at.
float fieldAt(vec3 p) {
  float f = 0.0;
  for (uint i = 0u; i < pc.res.w; ++i) {
    vec3 d = p - blobs[i].xyz;
    float q = dot(d, d) / (blobs[i].w * blobs[i].w);
    if (q < 1.0) {
      float k = 1.0 - q;
      f += k * k * k;
    }
  }
  return f;
}

// The field's gradient, exactly — smoother normals than a mesh's faces.
vec3 gradientAt(vec3 p) {
  vec3 g = vec3(0.0);
  for (uint i = 0u; i < pc.res.w; ++i) {
    vec3 d = p - blobs[i].xyz;
    float r2 = blobs[i].w * blobs[i].w;
    float q = dot(d, d) / r2;
    if (q < 1.0) {
      float k = 1.0 - q;
      g += -6.0 * k * k * d / r2;
    }
  }
  return g;
}
