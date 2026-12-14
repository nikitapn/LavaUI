#pragma once

// Cubical Marching Squares straight off the stored field.
//
// Every node of the cut (BrickCut) is meshed as 8^3 cells at its stride. Inside
// a node the lattice is uniform, so every face has exactly four edges; a face
// shared with a finer node is contoured at that node's stride, as 2x2
// sub-faces, so no face ever needs a quadtree. Contouring reads the Hermite
// record written when the edit happened instead of root-finding a function,
// so the mesh keeps the exact intersection points the sculpt put there.
//
// The fan cache is keyed by brick. A stroke re-meshes the bricks it touched
// and leaves every other cached fan alone, which is what makes remeshing cost
// the brush rather than the model.

#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include "voxel/cms/brick_cut.hpp"
#include "voxel/cms/loops.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/types.hpp"

namespace cms {

struct MeshStats {
  u32 bricks   = 0; // in the cache
  u32 remeshed = 0; // rebuilt by the last call
  u32 minLevel = 0; // shallowest / deepest node in the cut
  u32 maxLevel = 0;
  u32 cells    = 0;
  u32 faces    = 0;
  u32 segs     = 0;
  u32 loops    = 0;
  u32 openLoops = 0; // rings that failed to link; a fan with a boundary
  u32 tris     = 0;

  std::string str() const;
};

// The renderer streams the cached bricks directly. Only flat readers
// need a second copy of the entire cut, in the original cache order.
template<class Mesher>
ShadedMesh assembleFlatMesh(const Mesher& mesher) {
  ShadedMesh mesh;
  const size_t total = size_t(mesher.stats().tris) * 3;
  mesh.positions.reserve(total);
  mesh.normals.reserve(total);
  mesher.forEachCachedBrick([&](u32, const ShadedMesh& part, u64) {
    mesh.positions.insert(mesh.positions.end(), part.positions.begin(), part.positions.end());
    mesh.normals.insert(mesh.normals.end(), part.normals.begin(), part.normals.end());
  });
  mesh.indices.resize(mesh.positions.size());
  std::iota(mesh.indices.begin(), mesh.indices.end(), 0u);
  return mesh;
}

class BrickMesher {
public:
  // Mesh everything at one level: `level` cells are 2^(brickDepth - level)
  // fine cells wide, and -1 means full detail. Crack-free by construction --
  // there are no transitions -- and exact, because a coarse cell still reads
  // the one stored copy of the crossings. This is the LOD to reach for.
  void setUniformLevel(int level);
  int  uniformLevel() const { return cut_.uniformLevel(); }

  // EXPERIMENTAL adaptive cut: coarsen per brick wherever no coarse edge hides
  // a second crossing and the crossing normals in every cell agree to within
  // `normalAngleDeg`. Verified crack-free to brickDepth 4, but see the note on
  // chooseCut -- it is off by default and it is not yet worth its cost.
  void setLod(bool on, float normalAngleDeg = kNormalAngleThresholdDeg);
  bool lod() const { return cut_.lod(); }
  // View-dependent cut (see LodView); while set it replaces the shape test, so
  // detail follows the camera. Applied by the next
  // rebuild / update, or right away by refreshView.
  void setView(const std::optional<LodView>& view) { cut_.setView(view); }
  // The camera moved: re-choose the cut and remesh only the blocks whose
  // level, or whose neighbour's level, changed.
  void refreshView(const BrickField& field);

  void rebuild(const BrickField& field);
  // Re-mesh only the bricks the edit reached. One cell of margin: a cell on a
  // brick boundary reads its neighbour's corners, so the neighbour's triangles
  // move when this brick does.
  void update(const BrickField& field, const vec3& lo, const vec3& hi);

  const ShadedMesh& mesh() const {
    if (!mesh_) mesh_ = assembleFlatMesh(*this);
    return *mesh_;
  }
  const MeshStats&  stats() const { return stats_; }
  // Nodes the last rebuild / update / refreshView remeshed or stopped
  // meshing: everything whose triangles may differ from before, so a caller
  // splitting the mesh into regions knows which regions to redo.
  const std::vector<u32>& changedNodes() const { return changed_; }

  // Loop contours for the debug view. Off by default because they roughly
  // double what the cache holds; turning them on invalidates it.
  void setCollectContours(bool on) {
    if (on == collectContours_) return;
    collectContours_ = on;
    cache_.clear();
  }
  bool collectContours() const { return collectContours_; }
  const std::vector<LineSeg>& contours() const { return contours_; }

  // Switch between Cubical Marching Squares (false) and Dual Contouring (true).
  // Both share the same BrickCut, Hermite QEF solver, and per-brick cache.
  void setDualContour(bool on) {
    if (on == dualContour_) return;
    dualContour_ = on;
    cache_.clear();
    mesh_.reset();
  }
  bool dualContour() const { return dualContour_; }

  // Cut level covering a fine cell; also what the debug view colours by.
  u8 levelOfCell(const BrickField&, LatticeIndex fineCell) const { return cut_.levelOfCell(fineCell); }
  const BrickCut& cut() const { return cut_; }

  float lastRemeshMs() const { return lastRemeshMs_; }
  float lastAssembleMs() const { return lastAssembleMs_; }

  /// Visits every cached brick's `(nodeIndex, ShadedMesh)` for chunked upload.
  template <class Fn>
  void forEachCachedBrick(Fn&& fn) const {
    for (const auto& [node, c] : cache_) {
      fn(node, c.shaded, c.version);
    }
  }
  size_t cachedBricks() const { return cache_.size(); }

private:
  // Shaded per brick, not at assemble time: buildShadedMesh is per-triangle
  // once explicit normals are supplied, so doing it here keeps that cost on
  // the remeshed bricks and lets flat readers concatenate on demand.
  struct Cached {
    // New for every meshBrick, never reused: a caller keeping something
    // derived from `shaded` knows it is stale when this differs.
    u64 version = 0;
    ShadedMesh shaded;
    std::vector<LineSeg> contours;
    u32 cells = 0, faces = 0, segs = 0, loops = 0;
    int lostDetail = 0; // crossings this level could not represent
    u32 openLoops = 0;
  };

  void meshBrick(const BrickField& field, u32 node, Cached& out) const;
  void meshBrickDC(const BrickField& field, u32 node, Cached& out) const;
  void assemble();

  void refreshCache(const BrickField& field,
                    const vec3* lo, const vec3* hi);

  BrickCut cut_;

  HashMap<u32, Cached> cache_;
  std::vector<u32> changed_;
  u64 nextVersion_ = 1;
  mutable std::optional<ShadedMesh> mesh_;
  std::vector<LineSeg> contours_;
  bool collectContours_ = false;
  bool dualContour_ = false;
  MeshStats  stats_;
  float lastRemeshMs_ = 0.0f;
  float lastAssembleMs_ = 0.0f;
};

} // namespace cms
