#pragma once

// Hermite voxel field: baked leaves or a cache of generated nodes at any depth.
//
// Only baked and edited bricks own data. All other bricks can be regenerated
// from the seed and the sparse edit overlay.
//
// Layout
// ------
// Each brick owns its 8^3 lower corners and the three outgoing edges
// per corner. The +1 shell belongs to neighbouring bricks. Only straddling
// edges have records. Corner signs remain the source of truth for topology.
//
// Sparsity is the homogeneous node: a subtree entirely inside or entirely
// outside carries no brick at all, just a saturated value.

#include <array>
#include <bit>
#include <cassert>
#include <deque>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>
#include <functional>
#include <ankerl/unordered_dense.h>
#include <vector>

#include "voxel/cms/edit.hpp"
#include "voxel/cms/field_sources.hpp"
#include "voxel/cms/types.hpp"

namespace cms {

constexpr u32 kBrickCells    = 8; // cells per brick side
constexpr u32 kBrickVol      = kBrickCells * kBrickCells * kBrickCells;
constexpr u32 kBrickLogCells = 3; // log2(kBrickCells)
constexpr int kMaxBrickDepth = kMaxCellDepth - int(kBrickLogCells);
static_assert(kBrickCells == (1u << kBrickLogCells));

// The identity a field generated from these inputs reports. Edit overlays
// store it and attach only to a field with the same one.
SourceIdentity sourceIdentity(const FieldSources& sources, float extent, int maxDepth);
SourceIdentity sceneIdentity(Scene scene, float extent, int maxDepth);
// The built-in preset an identity names, if any.
std::optional<Scene> builtinScene(const SourceIdentity& id);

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

// One bit per potential crossing. A prefix per 64 edges lets mesh workers
// find the packed record with a single popcount, without expanding the brick.
// Generation, load and CSG all append in axis/z/y/x order.
class LiveEdges {
public:
  const HermiteEdge* find(u32 e) const {
    const u32 word = e / 64;
    const u64 bit = u64(1) << (e % 64);
    if (!(mask_[word] & bit)) return nullptr;
    return &records_[base_[word] + std::popcount(mask_[word] & (bit - 1))];
  }

  HermiteEdge operator[](u32 e) const {
    const auto* edge = find(e);
    return edge ? *edge : HermiteEdge{};
  }

  HermiteEdge& append(u32 e, HermiteEdge edge = {}) {
    const u32 word = e / 64;
    const u64 bit = u64(1) << (e % 64);
    assert(mask_[word] < bit);
    if (!mask_[word]) base_[word] = u16(records_.size());
    mask_[word] |= bit;
    return records_.emplace_back(edge);
  }

  const auto& mask() const { return mask_; }
  const auto& records() const { return records_; }

  void expand(std::array<HermiteEdge, 3 * kBrickVol>& out) const {
    size_t i = 0;
    for (u32 word = 0; word < mask_.size(); ++word)
      for (u64 bits = mask_[word]; bits; bits &= bits - 1)
        out[word * 64 + std::countr_zero(bits)] = records_[i++];
  }
  void compact() { records_.shrink_to_fit(); }
  size_t size() const { return records_.size(); }
  size_t allocated() const { return records_.capacity() * sizeof(HermiteEdge); }

private:
  std::array<u64, 3 * kBrickVol / 64> mask_{};
  std::array<u16, 3 * kBrickVol / 64> base_{};
  std::vector<HermiteEdge> records_;
};

struct Brick {
  float scale = 1.0f; // world units at |q| == 127
  u8    flags = 0;
  u64   occupied = 0; // kOccSide^3 block mask, see kOccCells
  std::array<i8, kBrickVol> corner{};
  LiveEdges edge;
  std::vector<u8> materials; // empty for automatic material
  std::vector<std::pair<u32, int>> extraCrossings;
  u32 owner = ~0u;
  u64 version = 0;
  u64 lastUse = 0;

  u8 material(u32 at) const { return materials.empty() ? 0 : materials[at]; }
  void setMaterial(u32 at, u8 value) {
    if (materials.empty()) {
      if (!value) return;
      materials.resize(kBrickVol);
    }
    materials[at] = value;
  }
  size_t bytes() const {
    return sizeof(Brick) + edge.allocated() + materials.capacity()
         + extraCrossings.capacity() * sizeof(extraCrossings.front());
  }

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

  u32   lastRequest = 0; // keep homogeneous boundary paths through this cut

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

class EditPages;
class SnapshotIndex;
namespace page { class File; }
class BrickField {
public:
  BrickField();
  ~BrickField();
  BrickField(BrickField&&) noexcept;
  BrickField& operator=(BrickField&&) noexcept;

  // Seed the store from one of the analytic scenes. Everything after this is a
  // voxel edit; the analytic function is not consulted again.
  void bake(Scene scene, float extent, int brickDepth);

  // Attach a generator. Only the root exists until a cut requests
  // detail. An explicit uniform level or view limits the work of a rebuild.
  void generate(Generator generator, float extent, int maxDepth);
  void generate(FieldSources sources, float extent, int maxDepth);
  void generate(Scene scene, float extent, int maxDepth);
  const std::optional<SourceIdentity>& sourceIdentity() const { return identity_; }
  double planetRadius() const { return generator_.planetRadius; }
  bool isPlanet() const { return planetRadius() > 0; }
  bool isAirless() const { return generator_.airless; }
  bool generated() const { return bool(generator_.density); }

  bool hasEdits() const { return !nodes_.empty() && nodes_[0].editsBelow != 0; }
  struct CacheStats {
    size_t budgetBytes = 0;
    size_t residentBytes = 0; // includes pinned bytes, excludes authored data
    size_t pinnedBytes = 0;
    size_t editedBytes = 0;
    u64 evictions = 0;
    size_t editBudgetBytes = 0;
    size_t pinnedEditBytes = 0;
    size_t decodedPageBytes = 0;
    u64 pageReads = 0, pageEvictions = 0, spillWrites = 0;
    u64 derivedPageReads = 0; // persisted ancestors, not included in pageReads
    u64 prefetchReads = 0, prefetchHits = 0; // pages read ahead, and later used
  };
  void setCacheBudget(size_t bytes);
  void setEditCacheBudget(size_t bytes);
  CacheStats cacheStats() const;
  bool pinned(const Brick& b) const { return epoch_ && b.lastUse == epoch_; }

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

  // The owned 8³ corners plus the positive shell shared with neighbours.
  static constexpr int kSide = kBrickCells + 1;
  using CornerSigns = std::array<bool, kSide * kSide * kSide>;
  CornerSigns cornerSigns(u32 node) const;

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
  // The generator's density, as if nothing were edited. Generated fields only.
  float     sourceSample(const vec3& p) const { return generator_.density(p); }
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
  // The regions edits own: each edited storage node's box, coarsest first
  // (an edited node's descendants are inside it).
  std::vector<Bounds> editedRegions() const;
  // Whether anybody edited ground in the box. Beside such ground the field is
  // still the distance to what was there before, and no step to trust.
  bool editedIn(const vec3& lo, const vec3& hi) const;
  u32       editCount() const { return static_cast<u32>(journal_.size()); }

  // V5 edit overlay (load requires a seekable input stream). Only generated
  // fields with identified sources can save; baked fields and custom
  // generators throw std::logic_error. save() returns the bytes written.
  //
  // Loading replaces this field with the same sources plus the file's edits.
  // The file's identity must match this field's, or name a built-in preset.
  // Otherwise, or on any other error, it throws std::runtime_error and
  // leaves the field untouched. The undo history is not saved and load()
  // drops it.
  size_t save(std::ostream& out) const;
  void   load(std::istream& in);
  // Keep a file open for random reads. The borrowed-stream overload cannot
  // assume the caller will keep the stream alive after load returns.
  void loadFile(const std::string& path);
  // Save to `path` and keep reading from it. When this field already reads
  // that file, only changed pages and a new index are appended, then a root
  // slot publishes the new generation; the previous one stays readable until
  // then. Otherwise, or when obsolete space exceeds the live data (above
  // 1 MiB), or on request, a complete file is written beside it and renamed
  // into place. On failure the field is unchanged and the file still opens
  // at its previous generation.
  struct CommitOptions {
    bool compact = false;
    // Tests: called at each write boundary; throwing simulates a crash.
    std::function<void(std::string_view stage)> interrupt;
  };
  struct CommitResult {
    u64 bytesWritten = 0, generation = 0;
    bool appended = false;
  };
  CommitResult commit(const std::string& path, const CommitOptions& options);
  CommitResult commit(const std::string& path) { return commit(path, CommitOptions{}); }
  // As loadFile, with a file and index the caller already opened and checked.
  void attachFile(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index);
  // Read ahead the edit and ancestor pages a cut from this view would use,
  // nearest first, within `budget` compressed bytes. Only the field owner
  // calls this; the reads complete on the I/O threads.
  void prefetch(vec3 eye, float focalPx, float pixelError, size_t budget) const;
  Brick copyEdit(u32 node) const;
  // The ancestor of edits at a branch node of the edit tree, as a cut would
  // derive it: resident, from the file's derived pages, or freshly derived.
  Brick derivedBrick(u32 node) const;

  const std::vector<FieldNode>& nodes() const { return nodes_; }
  // Slot-indexed, freed slots included: FieldNode::brick indexes it directly.
  const std::deque<Brick>&      bricks() const { return bricks_; }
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
  // Hang a fresh brick on / take it off a node, keeping bricksBelow true on
  // the path to the root. Every brick assignment goes through these two.
  u32   attachBrick(u32 node) const;
  void  detachBrick(u32 node) const;
  void  fillUniform(Brick& b, i8 value, float scale) const;
  // Recompute a brick's occupancy mask from its closed corner range; reads
  // the neighbours' corners, so call it once every corner has settled.
  void  refreshOccupancy(u32 node) const;
  bool  canCollapse(u32 node, bool& solid) const;

  // Only the serial cut preparation grows this cache. Mesh workers read
  // stable node indices and slots after the cut has prepared all neighbours.
  friend class BrickCut;
  void rebindFile(std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index, bool sameFile);
  void attach(std::istream* in, std::shared_ptr<const page::File> file, std::shared_ptr<const SnapshotIndex> index);
  void trimCache() const;
  void trimEdits() const;
  std::shared_ptr<const Brick> authoredBrick(u32 node) const;
  void restoreBrick(u32 node) const;
  void forgetBacking(u32 node);
  void pinNeighbours(LatticeIndex origin, u8 depth) const;
  void pruneBelowCut(u32 node) const;
  void splitGenerated(u32 node) const;
  void requestBlock(LatticeIndex origin, u8 depth, std::vector<u32>& pending) const;
  void finishGeneration(const std::vector<u32>& pending) const;
  i8 uniformSign(const DensityFn& sdf, u32 node) const;
  u32 splitNode(u32 node) const;
  void fillCorners(const DensityFn& sdf, u32 node) const;
  void fillCorners(const DensityFn& sdf, u32 node, Brick& b) const;
  void buildNode(const DensityFn& sdf, u32 self);
  HermiteEdge sourceEdge(const DensityFn& sdf, LatticeIndex g, LatticeIndex end, i64 stride) const;
  void bakeEdges(const DensityFn& sdf, u32 node, bool materialising = false) const;
  void bakeEdges(const DensityFn& sdf, u32 node, Brick& b, bool materialising) const;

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
  std::optional<SourceIdentity> identity_;
  std::optional<Bounds> changed_;
  mutable u64 revision_ = 0;
  size_t budgetBytes_ = 64u << 20;
  size_t editBudgetBytes_ = 128u << 20;
  mutable std::unique_ptr<EditPages> pages_;
  mutable u64 epoch_ = 0;
  mutable u64 evictions_ = 0;
  mutable std::vector<FieldNode> nodes_;
  mutable std::vector<u32> freeChildGroups_;
  // A deque lets eviction release the payload immediately without relocating
  // every surviving brick or keeping a vector at the largest cut's capacity.
  mutable std::deque<Brick> bricks_;
  mutable std::vector<u32> freeBricks_;
  std::vector<EditRecord> journal_;
  float extent_     = 3.0f;
  int   brickDepth_ = 2;
};

} // namespace cms
