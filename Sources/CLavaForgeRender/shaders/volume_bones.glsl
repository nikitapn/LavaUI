// The lamp model's bones (Bones.swift), as a field: shared by the pass that
// samples it onto the grid (volume_blobs.comp) and the one that puts the
// surface's vertices on it exactly (volume_cells.comp). Needs
// volume_common.glsl first; params.z is the number of bones.

// As LFBlob: start, reach; end, reach at the end; squash, temperature, the
// reach a third and two thirds along.
struct Blob {
  vec4 startReach;
  vec4 endReach;
  vec4 squashTemp;
};
layout(std430, set = 0, binding = 17) readonly buffer Blobs { Blob blobs[]; };

// The reach a fraction t along: a cubic Hermite curve through the four with
// Catmull-Rom slopes, as Bone.radius(_:at:) in Bones.swift.
float outline(vec4 r, float t) {
  float x = clamp(t, 0.0, 1.0) * 3.0;
  float i = min(floor(x), 2.0);
  float u = x - i;
  float r0 = i < 0.5 ? r.x : (i < 1.5 ? r.y : r.z);
  float r1 = i < 0.5 ? r.y : (i < 1.5 ? r.z : r.w);
  float m0 = i < 0.5 ? r.y - r.x : (i < 1.5 ? 0.5 * (r.z - r.x) : 0.5 * (r.w - r.y));
  float m1 = i < 0.5 ? 0.5 * (r.z - r.x) : (i < 1.5 ? 0.5 * (r.w - r.y) : r.w - r.z);
  float u2 = u * u, u3 = u2 * u;
  return max((2.0 * u3 - 3.0 * u2 + 1.0) * r0 + (u3 - 2.0 * u2 + u) * m0
           + (-2.0 * u3 + 3.0 * u2) * r1 + (u3 - u2) * m1, 0.0);
}

// The bones' summed field at `p`, and through `heat` their temperature
// weighted by it.
float bonesField(vec3 p, out float heat) {
  float f = 0.0;
  heat = 0.0;
  for (uint i = 0u; i < pc.params.z; ++i) {
    vec3 a = blobs[i].startReach.xyz;
    vec3 ab = blobs[i].endReach.xyz - a;
    float t = clamp(dot(p - a, ab) / max(dot(ab, ab), 1e-12), 0.0, 1.0);
    float r = outline(vec4(blobs[i].startReach.w, blobs[i].squashTemp.zw, blobs[i].endReach.w), t);
    if (r < 1e-6) continue;
    vec3 d = p - (a + t * ab);
    d.y /= max(blobs[i].squashTemp.x, 1e-3);
    float q2 = dot(d, d) / (r * r);
    if (q2 >= 1.0) continue;
    float w = (1.0 - q2) * (1.0 - q2) * (1.0 - q2);
    f += w;
    heat += w * blobs[i].squashTemp.y;
  }
  return f;
}

// The surface's signed function from a field value: above zero inside.
// Wax goes no further than the glass: past it the field is pushed under
// the threshold, so wax that reaches the glass lies flat against it
// instead of poking through the bottle. A smooth minimum rather than
// min(): the crease min() leaves where wax meets the glass has no vertex
// on it, and surface nets cut it into teeth.
float waxSurface(vec3 p, float f) {
  vec2 centerXZ = 0.5 * (pc.boxMin.xz + pc.boxMax.xz);
  float yNorm = (p.y - pc.boxMin.y) / max(boxSize().y, 1e-4);
  float outside = length(p.xz - centerXZ) - bottleRadius(yNorm);
  float a = f - pc.boxMin.w, b = -outside / cellSize().x;
  const float k = 0.25;
  float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
  return mix(b, a, h) - k * h * (1.0 - h);
}

float waxSurfaceAt(vec3 p) {
  float heat;
  return waxSurface(p, bonesField(p, heat));
}
