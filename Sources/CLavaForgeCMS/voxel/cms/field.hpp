#pragma once

// Hermite voxel field: baked leaves or a cache of generated nodes at any depth.
//
// Only baked and edited bricks own data. All other bricks can be regenerated
// from the seed and the sparse edit overlay.
//
// Layout
// ------
// A brick is dense over kBrickCells^3 CELLS. The lattice underneath it has
// three dense edge arrays -- X, Y and Z -- and every edge belongs to exactly
// one brick: the one owning its lower corner. So the Hermite records are dense
// and contiguous AND single-owner at the same time. The duplication people
// worry about comes from storing Hermite per CELL (12 edges each, every edge
// shared by 4 cells, four copies free to disagree); per-edge-in-a-brick has
// none of that. Cells inside the brick index the same slot.
//
// The +1 boundary corner layer is deliberately NOT stored -- it belongs to the
// neighbouring brick. Gather it once per brick when meshing, not once per cell.
//
// A crossing exists on an edge iff the two corner values straddle zero, so no
// per-edge "occupied" flag is needed and there is nothing to clear when an edge
// stops crossing: the record is simply never read. Corner signs are the single
// source of truth for topology.
//
// Sparsity is the homogeneous node: a subtree entirely inside or entirely
// outside carries no brick at all, just a saturated value.

#include <array>
#include <iosfwd>
#include <string>
#include <ankerl/unordered_dense.h>
#include <vector>

#include "voxel/cms/edit.hpp"
#include "voxel/cms/types.hpp"

namespace cms {

constexpr u32 kBrickCells    = 8; // cells per brick side
constexpr u32 kBrickVol      = kBrickCells * kBrickCells * kBrickCells;
constexpr u32 kBrickLogCells = 3; // log2(kBrickCells)
constexpr int kMaxBrickDepth = kMaxCellDepth - int(kBrickLogCells);
static_assert(kBrickCells == (1u << kBrickLogCells));

// Corner values are quantised against the brick's own cell size rather than a
// fixed world range, so the 8 bits land where they are needed. Beyond
// kValueCells cells from the surface the value saturates and only its sign
// still means anything, which is all the mesher asks of it out there.
constexpr float kValueCells = 2.0f;

// Surface occupancy inside a brick, at a granularity of kOccCells^3 cells:
// one bit per block, set iff the corners of its CLOSED box disagree in sign.
// For a span aligned to a stride >= kOccCells this is exact -- two adjacent
// corners that differ always share some block -- and it is the coarse-cell
// skip test the mesher (and later the GPU) reads instead of the corners.
constexpr u32 kOccCells = 2;
constexpr u32 kOccLog   = 1;
constexpr u32 kOccSide  = kBrickCells / kOccCells;
static_assert(kOccCells == (1u << kOccLog) && kOccSide * kOccSide * kOccSide == 64);

// Octahedral unit normal in two snorm8s.
struct PackedNormal {
  i8 x = 0, y = 0;
};

PackedNormal packNormal(const vec3& n);
vec3         unpackNormal(PackedNormal q);

// The exact intersection on one lattice edge. Meaningful only while the edge's
// two corner values straddle zero.
struct HermiteEdge {
  u16          t = 0; // crossing at mix(p0, p1, t / 65535)
  PackedNormal n{};
};
static_assert(sizeof(HermiteEdge) == 4);

// Quantised corner value. Never returns 0 for a negative input: 0 reads as
// outside, and a rounding step that flips a corner's sign would move the
// surface across a whole cell.
i8    packValue(float v, float scale);
float unpackValue(i8 q, float scale);

struct Brick {
  float scale = 1.0f; // world units at |q| == 127
  u8    flags = 0;
  u64   occupied = 0; // kOccSide^3 block mask, see kOccCells
  std::array<i8, kBrickVol>              corner{};
  std::array<HermiteEdge, 3 * kBrickVol> edge{};

  static constexpr u32 cornerAt(u32 x, u32 y, u32 z) {
    return (z * kBrickCells + y) * kBrickCells + x;
  }
  static constexpr u32 edgeAt(u32 axis, u32 x, u32 y, u32 z) {
    return axis * kBrickVol + cornerAt(x, y, z);
  }
};

// Set when an edit found an edge the one-crossing-per-edge representation
// cannot hold. That is exactly SplitReason::EdgeAmbiguity, and refining the
// brick is the answer.
constexpr u8 kBrickEdgeAmbiguity = 1u;

struct FieldNode {
  LatticeIndex index{0};
  u8    depth   = 0;
  u32   child0  = ~0u; // ~0u = leaf
  u32   brick   = ~0u; // ~0u = homogeneous or not yet generated
  u32   parent  = ~0u; // ~0u = root
  u32   bricksBelow = 0; // bricks in this subtree, this node's own included
  u32   editsBelow = 0; // authoritative bricks in this subtree, including self
  bool  edited = false; // a storage leaf even when there are cached descendants
  i8    uniform = 0;   // saturated value of a homogeneous leaf

  bool isLeaf() const { return child0 == ~0u; }
  bool hasBrick() const { return brick != ~0u; }
};

struct EditStats {
  u32 bricksVisited      = 0;
  u32 bricksMaterialised = 0;
  u32 bricksCollapsed    = 0;
  u32 cornersChanged     = 0;
  u32 edgesKept          = 0; // brush never reached them; records survive untouched
  u32 edgesFromBrush     = 0; // new surface, solved analytically against the brush
  u32 edgesInterpolated  = 0; // fallback: neither candidate localised the crossing
  u32 edgesAmbiguous     = 0; // two crossings on one edge -> brick wants refining

  std::string str() const;
};

// Both functions must be deterministic and safe for concurrent reads.
// The signed distance bound prunes homogeneous subtrees before sampling.
struct Generator {
  DensityFn density;
  std::function<u8(const vec3&)> material{};
};

class BrickField {
public:
  // Seed the store from one of the analytic scenes. Everything after this is a
  // voxel edit; the analytic function is not consulted again.
  void bake(Scene scene, float extent, int brickDepth);

  // Attach a generator. Only the root exists until a cut requests
  // detail. An explicit uniform level or view limits the work of a rebuild.
  void generate(Generator generator, float extent, int maxDepth);
  void generate(Scene scene, float extent, int maxDepth) {
    generate(Generator{sceneFunction(scene)}, extent, maxDepth);
    scene_ = scene;
  }
  bool generated() const { return bool(generator_.density); }

  bool hasEdits() const { return !nodes_.empty() && nodes_[0].editsBelow != 0; }
  u64 slotVersion(u32 slot) const { return versions_[slot]; }

  bool  empty() const { return nodes_.empty(); }
  float extent() const { return extent_; }
  int   brickDepth() const { return brickDepth_; }
  int   cellDepth() const { return brickDepth_ + static_cast<int>(kBrickLogCells); }
  i64   cellsPerSide() const { return i64(1) << cellDepth(); }
  float cellSize() const { return 2.0f * extent_ / static_cast<float>(cellsPerSide()); }
  float domainLo() const { return -extent_; }
  float domainHi() const { return  extent_; }

  // Global fine-lattice coordinates, aligned to the requested power-of-two
  // stride. Baked fields always read the finest stored lattice.
  float cornerValue(LatticeIndex g, i64 stride = 1) const;
  vec3  cornerPoint(LatticeIndex g) const;
  /// Per-corner material ID (0=Auto, 1=Rock, 2=Dirt, 3=Snow, 4=Ice).
  u8    cornerMaterial(LatticeIndex g, i64 stride = 1) const;

  // The stored crossing on the edge from g to g + axis, if the corners
  // straddle zero. This is the accessor the mesher will read instead of
  // root-finding an analytic function.
  bool crossing(int axis, LatticeIndex g, vec3& p, vec3& n) const;

  // Same, for a lattice edge `stride` fine cells long -- the edge of a cell at
  // a coarser LOD. Generated fields read the brick at this stride. In a
  // baked field a coarse corner value IS the fine
  // value at that point, and a coarse edge's crossing is one of the fine
  // crossings it spans, so every level reads the one stored copy. Nothing to
  // downsample, nothing to rebuild after an edit.
  //
  // `extra` reports how many crossings the span really holds. More than one is
  // detail this level cannot represent -- the same thing kBrickEdgeAmbiguity
  // marks after an edit -- and the LOD selector refuses to coarsen there.
  // `sub` reports which fine sub-edge carried it, so a coarse walk and a fine
  // walk key the same crossing identically and loops still link where two
  // levels meet.
  bool crossingAtStride(int axis, LatticeIndex g, i64 stride, vec3& p, vec3& n,
                        int* extra = nullptr, i64* sub = nullptr) const;

  // How much a coarse edge loses, in field units, when its span changes sign
  // more than once. The edge stands for one sign change at most; the fine
  // corners on the wrong side of the best single split form the ripple it
  // drops, and their largest |value| -- a distance -- is the ripple's height.
  // 0 when the span changes sign at most once.
  float hiddenDetail(int axis, LatticeIndex g, i64 stride) const;

  // Fine cells per cell of a brick at this depth; 1 at brickDepth().
  i64 brickStride(u8 depth) const { return i64(1) << (brickDepth_ - int(depth)); }

  // Generated fields test this level's eight corner signs. The mesher
  // also visits the boundary layer touching finer neighbours.
  // For baked fields, false only when the octree can prove the span holds no surface: every
  // node it overlaps is homogeneous. Corner signs cannot be trusted for this
  // at a coarse stride: the value saturates a couple of fine cells from the
  // surface, so eight agreeing corners say nothing about the middle.
  //
  // Several homogeneous nodes are as good as one. A node only goes
  // homogeneous once every corner of its CLOSED box agrees (canCollapse), so
  // two that touch share boundary corners and therefore a sign, and no edge
  // on the span's own faces can cross either. The per-subtree brick count
  // lets the walk drop an empty subtree in one step instead of descending it.
  //
  // Inside a brick it reads the occupancy mask, so a span aligned to its
  // stride is answered exactly for every stride >= kOccCells.
  bool regionHasSurface(LatticeIndex g, i64 stride) const;

  // General sampling uses the generator or baked trilinear reconstruction.
  // The ambiguous-face test interpolates the shared face's lattice.
  float     sample(const vec3& p) const;
  float     faceSample(const vec3& p, i64 stride) const;
  DensityFn function() const;

  // Sphere-trace the store. Do not reach for the generic raycast() on
  // function(): outside the domain there is no field, sample() reports the
  // distance to the domain box, and a generic march happily "hits" the box
  // wall. This clips to the domain first and jumps over homogeneous nodes
  // rather than crawling at the saturated value.
  std::optional<vec3> raycast(vec3 origin, vec3 dir, float tmax = 4096.0f,
                              int steps = 512) const;

  LatticeIndex cellIndexOf(const vec3& p) const;

  // World-space region an edit changed, so the mesher knows what to redo.
  struct Bounds {
    vec3 lo{0.0f}, hi{0.0f};
  };

  // Materialising or splitting storage can affect a whole brick outside
  // the brush. Include those bounds in incremental mesh invalidation.
  Bounds updateBounds(vec3 lo, vec3 hi) const;
  EditStats applyStroke(const Stroke& s);
  // Undo the last stroke and report the region it restored.
  std::optional<Bounds> undo();
  u32       editCount() const { return static_cast<u32>(journal_.size()); }

  // Binary snapshot of the field (format in field_io.cpp). save() returns the
  // bytes written; load() replaces this field, or throws std::runtime_error
  // and leaves it untouched. The undo history is not saved, and load() drops
  // it.
  size_t save(std::ostream& out) const;
  void   load(std::istream& in);

  const std::vector<FieldNode>& nodes() const { return nodes_; }
  // Slot-indexed, freed slots included: FieldNode::brick indexes it directly.
  const std::vector<Brick>&     bricks() const { return bricks_; }
  void nodeBounds(u32 node, vec3& lo, vec3& hi) const;
  u32 liveBricks() const { return static_cast<u32>(bricks_.size() - freeBricks_.size()); }
  size_t bytes() const;
  std::string stats() const;

private:
  // Copy-on-write of every brick a stroke touches. Baked voxels cannot replay
  // CSG, so undo has to be a journal rather than dropping a stroke from a list.
  struct Saved {
    u32   node = ~0u;
    Brick data{};
    std::array<u8, kBrickVol> materials{};
    bool  wasHomogeneous = false;
    i8    uniform = 0;
  };
  struct EditRecord {
    std::vector<u32> created; // undo returns these nodes to the generator
    std::vector<Saved> saved;
    ankerl::unordered_dense::map<u32, u32> at; // node -> slot in saved
    Bounds bounds{};
  };
  static constexpr size_t kUndoDepth = 64;

  u32   findNode(LatticeIndex cell, i64 stride = 1) const;
  float nodeScale(u8 depth) const;
  u32   allocBrick() const;
  void  freeBrick(u32 idx);
  // Hang a fresh brick on / take it off a node, keeping bricksBelow true on
  // the path to the root. Every brick assignment goes through these two.
  u32   attachBrick(u32 node) const;
  void  detachBrick(u32 node);
  void  fillUniform(Brick& b, i8 value, float scale) const;
  // Recompute a brick's occupancy mask from its closed corner range; reads
  // the neighbours' corners, so call it once every corner has settled.
  void  refreshOccupancy(u32 node) const;
  bool  canCollapse(u32 node, bool& solid) const;

  // Only the serial cut preparation grows this cache. Mesh workers read
  // stable node indices and slots after the cut has prepared all neighbours.
  friend class BrickCut;
  void splitGenerated(u32 node) const;
  void requestBlock(LatticeIndex origin, u8 depth, std::vector<u32>& pending) const;
  void finishGeneration(const std::vector<u32>& pending) const;
  i8 uniformSign(const DensityFn& sdf, u32 node) const;
  u32 splitNode(u32 node) const;
  void fillCorners(const DensityFn& sdf, u32 node) const;
  void buildNode(const DensityFn& sdf, u32 self);
  void bakeEdges(const DensityFn& sdf, u32 node, bool materialising = false) const;

  float oldCornerValue(const EditRecord& rec, LatticeIndex g) const;
  void  resolveEdges(const Stroke& s, const EditRecord& rec, u32 node,
                     EditStats& st);

  void setEdited(u32 node, bool edited);
  u32 overlayOwner(LatticeIndex g, const EditRecord* before = nullptr) const;
  float overlayValue(LatticeIndex g, const EditRecord* before = nullptr) const;
  u8 overlayMaterial(LatticeIndex g) const;
  HermiteEdge overlayEdge(int axis, LatticeIndex g, i64 stride, int* count = nullptr) const;
  void prepareEdit(const Stroke& s, EditRecord& rec, std::vector<u32>& touched, EditStats& st);
  void invalidateOverlay(const Bounds& bounds);
  void expandGenerated(u32 node) const;
  void markChanged(u32 node) const;

  Generator generator_;
  std::optional<Scene> scene_;
  std::optional<Bounds> changed_;
  mutable u64 revision_ = 0;
  mutable std::vector<u64> versions_;
  // Sorted by edge in each derived slot. Single crossings need no metadata.
  mutable std::vector<std::vector<std::pair<u32, int>>> extraCrossings_;
  mutable std::vector<FieldNode> nodes_;
  mutable std::vector<Brick> bricks_;
  /// Parallel per-brick corner material IDs (same slot index as `bricks_`),
  /// kept separate from `Brick` so the GPU std430 layout of `Brick` stays
  /// byte-for-byte unchanged.
  mutable std::vector<std::array<u8, kBrickVol>> brickMaterials_;
  mutable std::vector<u32> freeBricks_;
  std::vector<EditRecord> journal_;
  float extent_     = 3.0f;
  int   brickDepth_ = 2;
};

} // namespace cms
