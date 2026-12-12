#pragma once

// A stamp: a signed distance field baked from a triangle mesh onto a regular
// grid, used as a sculpt brush (StampBrush) beside the sphere and the box.
//
// It stores distances, not an empty/full occupancy. The editor needs a real
// distance from every brush: edges find their crossing by bisecting it and take
// their normal from its gradient, and the stroke tree and the paint pass skip
// work by comparing it with bounds. Occupancy would give a terraced surface and
// make all of that unsound.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "voxel/cms/types.hpp"

namespace cms {

class SdfGrid {
public:
  SdfGrid() = default;
  // `values` is x-fastest, dims.x * dims.y * dims.z of them; sample (0,0,0)
  // sits at `lo`, neighbours `spacing` apart. Negative inside.
  SdfGrid(ivec3 dims, vec3 lo, float spacing, std::vector<float> values);

  bool  empty() const { return values_.empty(); }
  ivec3 dims() const { return dims_; }
  float spacing() const { return spacing_; }
  // The box the samples span, in the mesh's own units.
  vec3  lo() const { return lo_; }
  vec3  hi() const { return hi_; }
  const std::vector<float>& values() const { return values_; }

  // The mesh the grid was baked from (nine floats per triangle) and each
  // sample's nearest triangle, so normal() can answer from the faces.
  void setTriangles(std::vector<float> triangles, std::vector<int32_t> nearest);

  // The outward normal at a point near the surface: the face normal of the
  // closest of the triangles nearest to the eight corners of p's cell, turned
  // to agree with the grid's own gradient (so a mesh wound inside-out still
  // works). Zero when there is no mesh to ask.
  //
  // Why not the gradient: interpolation blends the two faces at a sharp edge
  // into a direction belonging to neither, and the mesher builds a sharp edge
  // only from normals that are the faces'. With the blend, a volcano's base
  // rim and every carved notch came out sawtoothed at the field's cell size.
  vec3 normal(const vec3& p) const;

  float at(int x, int y, int z) const {
    return values_[size_t((z * dims_.y + y) * dims_.x + x)];
  }

  // Trilinear inside the box. Outside it, the value at the nearest point of
  // the box plus the distance to that point: the bake pads the mesh, so the
  // box's surface reads positive, and this never undercuts the distance to the
  // box. The stroke tree's cull relies on exactly that (see StrokeTree).
  float sample(const vec3& p) const {
    const float px = float(p.x), py = float(p.y), pz = float(p.z);
    const float lx = float(lo_.x), ly = float(lo_.y), lz = float(lo_.z);
    const float hx = float(hi_.x), hy = float(hi_.y), hz = float(hi_.z);
    const float qx = std::clamp(px, lx, hx);
    const float qy = std::clamp(py, ly, hy);
    const float qz = std::clamp(pz, lz, hz);
    const float ox = px - qx, oy = py - qy, oz = pz - qz;
    const float outside = std::sqrt(ox * ox + oy * oy + oz * oz);

    const float gx = (qx - lx) * invSpacing_;
    const float gy = (qy - ly) * invSpacing_;
    const float gz = (qz - lz) * invSpacing_;
    const int x0 = std::min(int(gx), int(dims_.x) - 2);
    const int y0 = std::min(int(gy), int(dims_.y) - 2);
    const int z0 = std::min(int(gz), int(dims_.z) - 2);
    const float fx = gx - float(x0), fy = gy - float(y0), fz = gz - float(z0);

    const size_t sx = 1, sy = size_t(dims_.x), sz = size_t(dims_.x) * size_t(dims_.y);
    const float* v = values_.data() + size_t(x0) * sx + size_t(y0) * sy + size_t(z0) * sz;
    const float c00 = v[0]       + (v[sx] - v[0]) * fx;
    const float c10 = v[sy]      + (v[sy + sx] - v[sy]) * fx;
    const float c01 = v[sz]      + (v[sz + sx] - v[sz]) * fx;
    const float c11 = v[sz + sy] + (v[sz + sy + sx] - v[sz + sy]) * fx;
    const float c0 = c00 + (c10 - c00) * fy;
    const float c1 = c01 + (c11 - c01) * fy;
    return c0 + (c1 - c0) * fz + outside;
  }

private:
  ivec3 dims_{0, 0, 0};
  vec3  lo_{0.0f}, hi_{0.0f};
  float spacing_ = 0.0f;
  float invSpacing_ = 0.0f;
  std::vector<float> values_;
  std::vector<float> triangles_;
  std::vector<vec3> faceNormals_;
  std::vector<int32_t> nearest_;
};

// Bakes a triangle mesh (positions xyz, three indices per triangle) into a
// stamp, keeping the mesh's own units and origin: the model's origin becomes
// the brush's pivot and scale 1 its modelled size. `resolution` is the number
// of samples along the mesh's longest side; the grid adds a few cells of
// padding around the mesh on every side.
//
// Distances are exact near the surface and propagated outward from each
// point's neighbours' nearest triangles elsewhere. The sign is a vote of six
// rays, two per axis: a point is inside when a ray from it crosses the mesh an
// odd number of times. A closed mesh gets six equal votes; a hole in a mesh
// from Blender flips only the rays that pass through it, and the majority
// still holds. A tie is settled by which side of its nearest triangle the
// point lies on.
//
// Returns an empty grid and sets `error` when the mesh has no usable triangle.
SdfGrid bakeStamp(const float* positions, size_t vertexCount,
                  const u32* indices, size_t indexCount,
                  int resolution, std::string* error = nullptr);

// The brush: a baked stamp placed in the field. Rotation is stored like
// BoxBrush's (rows are the stamp's axes in field space); scale is uniform, so
// the scaled grid stays a true distance (a non-uniform one would not be).
struct StampBrush {
  std::shared_ptr<const SdfGrid> grid;
  vec3  center{0.0f};
  mat3  rot = mat3::identity();
  float scale = 1.0f;

  float distance(const vec3& p) const {
    const vec3 local = hlslpp::mul(rot, p - center) / scale;
    return grid->sample(local) * scale;
  }
  // SdfGrid::normal, in field space; zero when the grid has none. A uniform
  // scale does not turn a normal, so only the rotation applies.
  vec3 normal(const vec3& p) const {
    const vec3 n = grid->normal(hlslpp::mul(rot, p - center) / scale);
    return rot[0] * n.x + rot[1] * n.y + rot[2] * n.z;
  }
  // The rotated, scaled box of the grid. It contains the stamp's solid (the
  // bake pads the mesh), which is what the stroke tree's bounds need.
  vec3 aabbCenter() const {
    const vec3 c = 0.5f * (grid->lo() + grid->hi()) * scale;
    vec3 w = center;
    for (int j = 0; j < 3; ++j) w += rot[j] * c[j];
    return w;
  }
  vec3 aabbExtent() const {
    const vec3 half = 0.5f * (grid->hi() - grid->lo()) * scale;
    vec3 ext(0.0f);
    for (int j = 0; j < 3; ++j) ext += hlslpp::abs(rot[j]) * half[j];
    return ext;
  }
  vec3 aabbLo() const { return aabbCenter() - aabbExtent(); }
  vec3 aabbHi() const { return aabbCenter() + aabbExtent(); }
};

} // namespace cms
