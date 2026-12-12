#pragma once

// The per-cell back end both brick meshers share: link a cell's face segments
// into loops, fan each loop around its feature point, and give the triangles
// shading normals. brick_cells.comp carries GPU copies of all three.

#include <vector>

#include "voxel/cms/types.hpp"

namespace cms {

struct Fan {
  std::vector<Triangle> triangles;
  std::vector<vec3>     normals; // 3 per triangle
};

// Link one cell's face samples head to tail into closed loops.
std::vector<std::vector<FaceSample>> linkLoops(const std::vector<FaceSample>& samples);

// Fan one loop around its cell feature point. Shading normals are decided
// topologically: edge crossings keep their Hermite gradient; constructed
// vertices (feat, fp) take the section normal only at a real crease.
Fan fanTriangles(const vec3& fp, const std::vector<FaceSample>& loop,
                 float creaseDeg = kMeshCreaseAngleDeg);

struct ShadedMesh {
  std::vector<vec3> positions;
  std::vector<vec3> normals;
  std::vector<u32>  indices;
};

// `shadingNormals` (3 per triangle) is the topological path from fanTriangles.
// Empty falls back to welding by dihedral angle. `flat` is one normal per face.
ShadedMesh buildShadedMesh(const std::vector<Triangle>& triangles,
                           float creaseDeg = kMeshCreaseAngleDeg,
                           bool flat = false,
                           const std::vector<vec3>& shadingNormals = {});

} // namespace cms
