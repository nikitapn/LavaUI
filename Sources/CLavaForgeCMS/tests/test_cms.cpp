#include <unistd.h>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <bit>
#include <cstdio>
#include <array>
#include <map>
#include <random>
#include <thread>
#include <sstream>
#include <fstream>
#include <stdexcept>

#include <gtest/gtest.h>

#include "lava_forge_cms.h"
#include "voxel/cms/edit.hpp"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/snapshot.hpp"
#include "voxel/cms/qef.hpp"
#include "voxel/noise.hpp"

using namespace cms;

TEST(CmsQef, Rank1Plane) {
  // Plane z = 0 through the origin: all normals +Z, points on the plane.
  vec3 nrm[3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
  float rhs[3] = {0, 0, 0};
  const SvdNx3 svd = solveQefNx3(nrm, rhs, 3);
  EXPECT_NEAR(svd.S[0], std::sqrt(3.0f), 1e-4f);
  EXPECT_LT(svd.S[1], 1e-4f);
  EXPECT_NEAR(svd.x.z, 0.0f, 1e-4f);
}

// ---------------------------------------------------------------------------
// Stored Hermite voxel field
// ---------------------------------------------------------------------------

namespace {

// The reference the store is supposed to reproduce: the analytic seed with the
// same strokes folded in, in order.
float refField(Scene scene, const std::vector<Stroke>& strokes, const vec3& p) {
  float d = evalScene(scene, p);
  for (const Stroke& s : strokes) {
    const float b = s.distance(p);
    d = s.add ? std::min(d, b) : std::max(d, -b);
  }
  return d;
}

Stroke sphereStroke(bool add, vec3 c, float r) {
  Stroke s;
  s.add = add;
  s.isBox = false;
  s.sphere.center = c;
  s.sphere.radius = r;
  return s;
}

} // namespace

TEST(CmsField, DeepHomogeneousCutHasOneLeaf) {
  for (int depth : {12, 32, kMaxBrickDepth}) {
    BrickField field;
    field.bake(Scene::Sphere, 0.5f, depth); // entirely inside the sphere
    ASSERT_EQ(field.nodes().size(), 1u);
    ASSERT_EQ(field.liveBricks(), 0u);
    EXPECT_EQ(field.cellsPerSide(), i64(8) << depth);
    vec3 p, n;
    EXPECT_FALSE(field.crossingAtStride(0, LatticeIndex(0), field.brickStride(0), p, n));
    EXPECT_EQ(field.cellIndexOf(vec3(0)), LatticeIndex(i64(4) << depth));
    EXPECT_EQ(field.cellIndexOf(vec3(0.5f)), LatticeIndex(field.cellsPerSide() - 1));

    BrickMesher m;
    m.setLod(true);
    m.rebuild(field);
    EXPECT_EQ(m.cut().leafCount(), 1u);
    EXPECT_EQ(m.cut().levelOfBrick(LatticeIndex(m.cut().grid() - 1)), 0);
    EXPECT_EQ(m.stats().tris, 0u);
    m.refreshView(field);
    EXPECT_TRUE(m.changedNodes().empty());
    // Baked fields are references only. The generated twin persists.
    std::stringstream bytes;
    EXPECT_THROW(field.save(bytes), std::logic_error);
    BrickField generated, loaded;
    generated.generate(Scene::Sphere, 0.5f, depth);
    generated.save(bytes);
    loaded.load(bytes);
    EXPECT_EQ(loaded.cellsPerSide(), field.cellsPerSide());
    EXPECT_FALSE(loaded.hasEdits());
  }
}

TEST(CmsField, LoopKeysKeepAllCoordinateBitsAndLevel) {
  FaceSample first, wrong, next;
  first.p2.edge = {45, 1, {3, 4, 5}};
  next.p1.edge = first.p2.edge;
  for (int axis = 0; axis < 3; ++axis) {
    wrong.p1.edge = first.p2.edge;
    wrong.p1.edge.index[axis] += i64(1) << 40;
    EXPECT_NE(wrong.p1.edge, first.p2.edge);
    const auto loops = linkLoops({first, wrong, next});
    ASSERT_EQ(loops.front().size(), 2u);
    EXPECT_EQ(loops.front().back().p1.edge, next.p1.edge);
  }
  wrong.p1.edge = first.p2.edge;
  ++wrong.p1.edge.level;
  EXPECT_NE(wrong.p1.edge, first.p2.edge);
}

TEST(CmsLod, SparseCarveMatchesSmallVolumeBitForBit) {
  // Same cell size and stroke. The large field would need 2^36 dense
  // brick entries, yet the surface occupies only the eight central bricks.
  BrickField large, small;
  large.bake(Scene::Sphere, 0.5f, 12);
  small.bake(Scene::Sphere, 0.5f / 512, 3);
  const Stroke stroke = sphereStroke(false, vec3(0), 5.25f * large.cellSize());
  BrickMesher a, b;
  a.rebuild(large);
  large.applyStroke(stroke);
  small.applyStroke(stroke);
  a.update(large, stroke.aabbLo(), stroke.aabbHi());
  b.rebuild(small);
  ASSERT_GT(a.stats().tris, 0u);
  EXPECT_LT(a.cut().leafCount(), 10000u);
  EXPECT_EQ(a.mesh().indices, b.mesh().indices);
  const auto compare = [](const auto& lhs, const auto& rhs) {
    ASSERT_EQ(lhs.size(), rhs.size());
    for (size_t i = 0; i < lhs.size(); ++i)
      for (int axis = 0; axis < 3; ++axis)
        ASSERT_EQ(std::bit_cast<u32>(float(lhs[i][axis])), std::bit_cast<u32>(float(rhs[i][axis])));
  };
  compare(a.mesh().positions, b.mesh().positions);
  compare(a.mesh().normals, b.mesh().normals);
}

TEST(CmsField, PackValueNeverFlipsSign) {
  // A negative value rounding into 0 would read as outside and drag the
  // surface a whole cell.
  EXPECT_LT(packValue(-1e-9f, 1.0f), 0);
  EXPECT_EQ(packValue(0.0f, 1.0f), 0);
  EXPECT_EQ(packValue(-5.0f, 1.0f), -127);
  EXPECT_EQ(packValue(5.0f, 1.0f), 127);
  for (int q = -127; q <= 127; ++q) { // round-trip is stable
    const float v = unpackValue(static_cast<i8>(q), 0.75f);
    EXPECT_EQ(static_cast<int>(packValue(v, 0.75f)), q);
  }
}

TEST(CmsField, PackNormalRoundTrip) {
  float worst = 0.0f;
  for (int i = 0; i < 2000; ++i) {
    const float a = float(i) * 0.7213f, b = float(i) * 1.3171f;
    const vec3 n = hlslpp::normalize(vec3(std::sin(a) * std::cos(b),
                                          std::sin(a) * std::sin(b), std::cos(a)));
    worst = std::max(worst, float(hlslpp::length(unpackNormal(packNormal(n)) - n)));
  }
  EXPECT_LT(worst, 0.02f); // octahedral snorm8
}

TEST(CmsField, BakeMatchesSceneSigns) {
  for (int si = 0; si < int(Scene::Count); ++si) {
    const auto scene = static_cast<Scene>(si);
    BrickField f;
    f.bake(scene, 3.0f, 2); // 2 -> 4^3 bricks of 8^3 = 32^3 cells
    EXPECT_EQ(f.cellsPerSide(), 32);

    int mismatched = 0, total = 0;
    for (int z = 0; z <= 32; z += 1)
      for (int y = 0; y <= 32; y += 1)
        for (int x = 0; x <= 32; x += 1) {
          if (x == 32 || y == 32 || z == 32) continue; // unowned far wall
          const ivec3 g(x, y, z);
          const float got = f.cornerValue(g);
          const float want = evalScene(scene, f.cornerPoint(g));
          ++total;
          if ((got < 0.0f) != (want < 0.0f)) ++mismatched;
        }
    EXPECT_EQ(mismatched, 0) << sceneName(scene) << " of " << total;
  }
}

TEST(CmsField, BakedCrossingsLieOnTheSurface) {
  BrickField f;
  f.bake(Scene::Torus, 3.0f, 2);
  const float cell = f.cellSize();
  int found = 0;
  float worst = 0.0f, worstNormal = 0.0f;
  for (int z = 0; z < 32; ++z)
    for (int y = 0; y < 32; ++y)
      for (int x = 0; x < 32; ++x)
        for (int axis = 0; axis < 3; ++axis) {
          vec3 p, n;
          if (!f.crossing(axis, ivec3(x, y, z), p, n)) continue;
          ++found;
          worst = std::max(worst, std::abs(evalScene(Scene::Torus, p)));
          const vec3 want = sdfGradient(p, sceneFunction(Scene::Torus));
          worstNormal = std::max(worstNormal, float(hlslpp::length(n - want)));
        }
  EXPECT_GT(found, 1000);
  EXPECT_LT(worst, cell * 0.01f); // stored point, not a lerp of quantised ends
  EXPECT_LT(worstNormal, 0.05f);
}

TEST(CmsField, StrokesTrackTheAnalyticReference) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 2);
  std::vector<Stroke> strokes;
  std::mt19937 rng(4);
  std::uniform_real_distribution<float> U(-1.6f, 1.6f);

  for (int k = 0; k < 24; ++k) {
    const Stroke s = sphereStroke(k % 3 == 0, vec3(U(rng), U(rng), U(rng)), 0.55f);
    strokes.push_back(s);
    f.applyStroke(s);
  }

  // Quantisation moves a corner by at most half a step, so only corners within
  // half a step of zero may legitimately disagree in sign.
  int wrongSign = 0, total = 0;
  for (int z = 0; z < 32; ++z)
    for (int y = 0; y < 32; ++y)
      for (int x = 0; x < 32; ++x) {
        const ivec3 g(x, y, z);
        const float want = refField(Scene::Combo, strokes, f.cornerPoint(g));
        const float got = f.cornerValue(g);
        ++total;
        if ((got < 0.0f) != (want < 0.0f) && std::abs(want) > 0.02f) ++wrongSign;
      }
  EXPECT_EQ(wrongSign, 0) << " of " << total;
}

TEST(CmsField, UntouchedEdgesSurviveByteForByte) {
  BrickField a, b;
  a.bake(Scene::Sphere, 3.0f, 2);
  b.bake(Scene::Sphere, 3.0f, 2);
  // A stroke on one side must not perturb a single stored crossing on the far
  // side: that is the whole point of editing data instead of re-deriving it.
  b.applyStroke(sphereStroke(false, vec3(2.0f, 0.0f, 0.0f), 0.5f));

  int compared = 0;
  for (int z = 0; z < 32; ++z)
    for (int y = 0; y < 32; ++y)
      for (int x = 0; x < 16; ++x) // far half only
        for (int axis = 0; axis < 3; ++axis) {
          vec3 pa, na, pb, nb;
          const bool ca = a.crossing(axis, ivec3(x, y, z), pa, na);
          const bool cb = b.crossing(axis, ivec3(x, y, z), pb, nb);
          ASSERT_EQ(ca, cb);
          if (!ca) continue;
          ++compared;
          EXPECT_TRUE(hlslpp::all(pa == pb));
          EXPECT_TRUE(hlslpp::all(na == nb));
        }
  EXPECT_GT(compared, 500);
}

TEST(CmsField, UndoRestoresExactly) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 2);

  std::vector<float> before;
  before.reserve(32 * 32 * 32);
  for (int z = 0; z < 32; ++z)
    for (int y = 0; y < 32; ++y)
      for (int x = 0; x < 32; ++x) before.push_back(f.cornerValue(ivec3(x, y, z)));
  const u32 bricksBefore = f.liveBricks();

  f.applyStroke(sphereStroke(true, vec3(0.4f, 0.2f, 0.1f), 0.9f));
  f.applyStroke(sphereStroke(false, vec3(-0.7f, 0.3f, 0.5f), 0.8f));
  EXPECT_TRUE(f.undo());
  EXPECT_TRUE(f.undo());
  EXPECT_FALSE(f.undo());

  size_t i = 0;
  for (int z = 0; z < 32; ++z)
    for (int y = 0; y < 32; ++y)
      for (int x = 0; x < 32; ++x)
        ASSERT_EQ(before[i++], f.cornerValue(ivec3(x, y, z)));
  EXPECT_EQ(f.liveBricks(), bricksBefore);
}

TEST(CmsField, HomogeneousNodesMaterialiseAndCollapse) {
  BrickField f;
  f.bake(Scene::Sphere, 3.0f, 2);
  const u32 baseline = f.liveBricks();

  // Empty space far from the sphere: adding there must allocate storage.
  const Stroke add = sphereStroke(true, vec3(2.55f, 2.55f, 2.55f), 0.35f);
  const EditStats grew = f.applyStroke(add);
  EXPECT_GT(grew.bricksMaterialised, 0u);
  EXPECT_GT(f.liveBricks(), baseline);
  EXPECT_LT(f.cornerValue(ivec3(0, 0, 0) + ivec3(29, 29, 29)), 1e9f);

  // Taking it away again must hand the storage back.
  f.applyStroke(sphereStroke(false, vec3(2.55f, 2.55f, 2.55f), 0.6f));
  EXPECT_EQ(f.liveBricks(), baseline);
}

TEST(CmsField, StrokeCostFollowsTheBrushNotTheModel) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3); // 64^3 cells, 512 bricks max
  const size_t leaves = f.nodes().size();
  const EditStats st = f.applyStroke(sphereStroke(false, vec3(0.3f, 0.1f, 0.2f), 0.4f));
  // A brush a fraction of a cell-block wide must not visit the whole tree.
  EXPECT_LT(st.bricksVisited, 24u);
  EXPECT_GT(leaves, 100u);
}

// ---------------------------------------------------------------------------
// Meshing straight off the stored field
// ---------------------------------------------------------------------------

namespace {

// Canonical form so two meshes can be compared without depending on the order
// the brick cache happens to iterate in.
std::vector<std::array<float, 9>> canonical(const ShadedMesh& m) {
  std::vector<std::array<float, 9>> out;
  out.reserve(m.positions.size() / 3);
  for (size_t i = 0; i + 2 < m.positions.size(); i += 3) {
    out.push_back({m.positions[i].x,     m.positions[i].y,     m.positions[i].z,
                   m.positions[i + 1].x, m.positions[i + 1].y, m.positions[i + 1].z,
                   m.positions[i + 2].x, m.positions[i + 2].y, m.positions[i + 2].z});
  }
  std::sort(out.begin(), out.end());
  return out;
}

} // namespace

TEST(CmsBrickMesh, VerticesSitOnTheBakedSurface) {
  BrickField f;
  f.bake(Scene::Sphere, 3.0f, 2);
  BrickMesher m;
  m.rebuild(f);
  ASSERT_GT(m.stats().tris, 1000u);

  // Crossings come from the store, so surface vertices should be far more
  // accurate than a lerp of quantised corner values would give.
  float worst = 0.0f;
  double mean = 0.0;
  for (const vec3& p : m.mesh().positions) {
    const float e = std::abs(evalScene(Scene::Sphere, p));
    worst = std::max(worst, e);
    mean += e;
  }
  mean /= double(m.mesh().positions.size());
  EXPECT_LT(mean, f.cellSize() * 0.05f);
  EXPECT_LT(worst, f.cellSize() * 0.75f); // cell feature points, not crossings
}

TEST(CmsBrickMesh, EveryLoopCloses) {
  for (Scene s : {Scene::Box, Scene::Sphere, Scene::Torus, Scene::Combo}) {
    BrickField f;
    f.bake(s, 3.0f, 2);
    BrickMesher m;
    m.rebuild(f);
    // Welded triangle soup: a closed surface traverses every shared edge once
    // in each direction.
    ankerl::unordered_dense::map<std::pair<i64, i64>, int> dir;
    const auto key = [](const vec3& p) {
      return (i64(std::llround(p.x * 4096.0f)) * 40961ll
            + i64(std::llround(p.y * 4096.0f))) * 40963ll
            + i64(std::llround(p.z * 4096.0f));
    };
    const auto& pos = m.mesh().positions;
    for (size_t i = 0; i + 2 < pos.size(); i += 3) {
      const i64 k[3] = {key(pos[i]), key(pos[i + 1]), key(pos[i + 2])};
      for (int e = 0; e < 3; ++e) {
        const i64 a = k[e], b = k[(e + 1) % 3];
        if (a == b) continue; // collapsed by the weld, see unbalancedEdges
        dir[{std::min(a, b), std::max(a, b)}] += (a < b) ? 1 : -1;
      }
    }
    int unbalanced = 0;
    for (const auto& [edge, net] : dir) if (net != 0) ++unbalanced;
    EXPECT_EQ(unbalanced, 0) << sceneName(s) << " of " << dir.size() << " edges";
  }
}

TEST(CmsBrickMesh, IncrementalUpdateMatchesFullRebuild) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 2);
  BrickMesher inc;
  inc.rebuild(f);

  std::mt19937 rng(21);
  std::uniform_real_distribution<float> U(-1.5f, 1.5f);
  for (int k = 0; k < 8; ++k) {
    const Stroke s = sphereStroke(k % 3 == 0, vec3(U(rng), U(rng), U(rng)), 0.5f);
    f.applyStroke(s);
    inc.update(f, s.aabbLo(), s.aabbHi());

    BrickMesher full;
    full.rebuild(f);
    ASSERT_EQ(canonical(inc.mesh()), canonical(full.mesh()))
      << "stroke " << k << ": incremental cache diverged from a full rebuild";
  }
}

TEST(CmsBrickMesh, UpdateTouchesOnlyTheBricksTheStrokeReached) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3); // 8^3 brick nodes
  BrickMesher m;
  m.rebuild(f);
  const u32 all = m.stats().remeshed;
  EXPECT_GT(all, 100u);

  const Stroke s = sphereStroke(false, vec3(0.3f, 0.1f, 0.2f), 0.4f);
  f.applyStroke(s);
  m.update(f, s.aabbLo(), s.aabbHi());
  EXPECT_LT(m.stats().remeshed, all / 8);
}

TEST(CmsBrickMesh, UndoRemeshesTheRegionItRestored) {
  // The app path: stroke -> update, then undo -> update over the region the
  // journal reports. Both must land on what a full rebuild would produce.
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 2);
  BrickMesher m;
  m.rebuild(f);
  const auto before = canonical(m.mesh());

  std::mt19937 rng(33);
  std::uniform_real_distribution<float> U(-1.5f, 1.5f);
  for (int k = 0; k < 6; ++k) {
    const Stroke s = sphereStroke(k % 2 == 0, vec3(U(rng), U(rng), U(rng)), 0.6f);
    f.applyStroke(s);
    m.update(f, s.aabbLo(), s.aabbHi());
  }
  for (int k = 0; k < 6; ++k) {
    const auto region = f.undo();
    ASSERT_TRUE(region.has_value());
    m.update(f, region->lo, region->hi);
  }
  EXPECT_EQ(f.editCount(), 0u);
  EXPECT_EQ(canonical(m.mesh()), before);
}

TEST(CmsBrickMesh, UndoOfAStrokeInEmptySpaceDropsTheBricks) {
  // Materialise-then-undo has to hand the storage back, and the mesher has to
  // drop the cache entries for bricks that went homogeneous again.
  BrickField f;
  f.bake(Scene::Sphere, 3.0f, 2);
  BrickMesher m;
  m.rebuild(f);
  const u32 bricks = f.liveBricks();
  const auto before = canonical(m.mesh());

  const Stroke s = sphereStroke(true, vec3(2.5f, 2.5f, 2.5f), 0.4f);
  f.applyStroke(s);
  m.update(f, s.aabbLo(), s.aabbHi());
  EXPECT_GT(f.liveBricks(), bricks);
  EXPECT_NE(canonical(m.mesh()), before);

  const auto region = f.undo();
  ASSERT_TRUE(region.has_value());
  m.update(f, region->lo, region->hi);
  EXPECT_EQ(f.liveBricks(), bricks);
  EXPECT_EQ(canonical(m.mesh()), before);
}

TEST(CmsField, TerrainSeedIsLipschitzBounded) {
  // buildNode collapses a subtree using the distance bound, so a seed whose
  // gradient exceeds 1 silently loses geometry (this is what Hyperbola does).
  std::mt19937 rng(5);
  std::uniform_real_distribution<float> P(-300.0f, 300.0f);
  std::uniform_real_distribution<float> D(-8.0f, 8.0f);
  float worst = 0.0f;
  for (int i = 0; i < 200000; ++i) {
    const vec3 a(P(rng), P(rng), P(rng));
    const vec3 b = a + vec3(D(rng), D(rng), D(rng));
    const float d = hlslpp::length(b - a);
    if (d < 1e-4f) continue;
    worst = std::max(worst, std::abs(evalScene(Scene::Terrain, b)
                                   - evalScene(Scene::Terrain, a)) / d);
  }
  EXPECT_LE(worst, 1.0f) << "terrain gradient bound too optimistic";
}

TEST(CmsField, TerrainBakesAtDomain256) {
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4); // 128^3 cells
  EXPECT_EQ(f.cellsPerSide(), 128);
  // A heightfield only occupies a shell of the volume, so most of the tree
  // should be homogeneous and carry no storage at all.
  u32 leaves = 0, homogeneous = 0;
  for (const FieldNode& n : f.nodes()) {
    if (!n.isLeaf()) continue;
    ++leaves;
    if (!n.hasBrick()) ++homogeneous;
  }
  EXPECT_GT(double(homogeneous) / double(leaves), 0.5);

  int wrong = 0;
  std::mt19937 rng(6);
  std::uniform_int_distribution<int> I(0, 127);
  for (int i = 0; i < 40000; ++i) {
    const ivec3 g(I(rng), I(rng), I(rng));
    const float want = evalScene(Scene::Terrain, f.cornerPoint(g));
    if ((f.cornerValue(g) < 0.0f) != (want < 0.0f) && std::abs(want) > 0.05f) ++wrong;
  }
  EXPECT_EQ(wrong, 0);
}

TEST(CmsField, RaycastEntersFromOutsideTheDomain) {
  BrickField f;
  f.bake(Scene::Sphere, 3.0f, 2);
  // Straight at the origin from well outside: must land on the sphere, not on
  // the domain wall.
  const auto hit = f.raycast(vec3(0.0f, 0.0f, 40.0f), vec3(0.0f, 0.0f, -1.0f));
  ASSERT_TRUE(hit.has_value());
  EXPECT_NEAR(float(hlslpp::length(*hit)), 2.0f, f.cellSize() * 0.5f);

  // A ray that misses the sphere but crosses the domain must report nothing
  // rather than stopping at the wall.
  EXPECT_FALSE(f.raycast(vec3(2.9f, 2.9f, 40.0f), vec3(0.0f, 0.0f, -1.0f)).has_value());
  // A ray that never meets the domain at all.
  EXPECT_FALSE(f.raycast(vec3(0.0f, 100.0f, 40.0f), vec3(0.0f, 0.0f, -1.0f)).has_value());
}

// ---------------------------------------------------------------------------
// LOD
// ---------------------------------------------------------------------------

namespace {

// A closed surface traverses every shared edge once in each direction. A crack
// between two LOD levels shows up here as an unmatched edge, which makes this
// the crack detector.
int unbalancedEdges(const ShadedMesh& m) {
  // Weld at 1/65536. At 1/4096 two genuinely distinct crossings either side of
  // a lattice corner can merge and report a phantom unmatched edge -- sculpted
  // geometry puts crossings that close together.
  const auto key = [](const vec3& p) {
    return (i64(std::llround(p.x * 65536.0f)) * 40961ll
          + i64(std::llround(p.y * 65536.0f))) * 40963ll
          + i64(std::llround(p.z * 65536.0f));
  };
  ankerl::unordered_dense::map<std::pair<i64, i64>, int> dir;
  const auto& pos = m.positions;
  for (size_t i = 0; i + 2 < pos.size(); i += 3) {
    const i64 k[3] = {key(pos[i]), key(pos[i + 1]), key(pos[i + 2])};
    for (int e = 0; e < 3; ++e) {
      const i64 a = k[e], b = k[(e + 1) % 3];
      // An edge shorter than the weld collapses to a point; it has no
      // direction to cancel, and no gap either.
      if (a == b) continue;
      dir[{std::min(a, b), std::max(a, b)}] += (a < b) ? 1 : -1;
    }
  }
  int bad = 0;
  for (const auto& [edge, net] : dir) if (net != 0) ++bad;
  return bad;
}

} // namespace

TEST(CmsLod, UniformLevelsStayWatertight) {
  // Closed scenes only: the terrain genuinely runs off the domain wall, so its
  // mesh is open there and the count would not mean anything.
  for (Scene sc : {Scene::Sphere, Scene::Torus, Scene::Combo}) {
    BrickField f;
    f.bake(sc, 3.0f, 3);
    for (int lv = 3; lv >= 1; --lv) {
      BrickMesher m;
      m.setUniformLevel(lv);
      m.rebuild(f);
      if (m.stats().tris == 0) continue;
      EXPECT_EQ(unbalancedEdges(m.mesh()), 0)
        << sceneName(sc) << " at level " << lv;
    }
  }
}

TEST(CmsLod, UniformLevelsCutTriangleCountAndStayOnTheSurface) {
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  u32 prev = ~0u;
  for (int lv = 4; lv >= 2; --lv) {
    BrickMesher m;
    m.setUniformLevel(lv);
    m.rebuild(f);
    EXPECT_LT(m.stats().tris, prev) << "level " << lv << " did not coarsen";
    prev = m.stats().tris;
    // A coarse cell still reads the one stored copy of the crossings, so its
    // vertices stay on the surface -- they are just further apart.
    double mean = 0.0;
    for (const vec3& p : m.mesh().positions) mean += std::abs(evalScene(Scene::Terrain, p));
    mean /= double(m.mesh().positions.size());
    EXPECT_LT(mean, f.cellSize() * float(1 << (4 - lv))) << "level " << lv;
  }
}

TEST(CmsLod, CoarseCellsAreSkippedOnlyWhereTheOctreeProvesThemEmpty) {
  // The corner signs cannot carry this: the stored value saturates a couple of
  // fine cells out, so eight agreeing coarse corners say nothing about the
  // middle of a wide cell.
  // regionHasSurface is exact (SurfaceQueryIsExactAndSound), so every span
  // counted here really does change sign somewhere inside.
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3);
  const int stride = 4;
  int surfaceSpansMissedByCorners = 0;
  for (int z = 0; z + stride <= f.cellsPerSide(); z += stride)
    for (int y = 0; y + stride <= f.cellsPerSide(); y += stride)
      for (int x = 0; x + stride <= f.cellsPerSide(); x += stride) {
        const ivec3 g(x, y, z);
        const bool neg = f.cornerValue(g) < 0.0f;
        bool mixed = false;
        for (int k = 1; k < 8 && !mixed; ++k)
          mixed = (f.cornerValue(g + cornerOffset(k) * stride) < 0.0f) != neg;
        if (!mixed && f.regionHasSurface(g, stride)) ++surfaceSpansMissedByCorners;
      }
  EXPECT_GT(surfaceSpansMissedByCorners, 0);
}

// The per-subtree brick count is maintained incrementally through bake,
// materialise, collapse and undo. Recount it from scratch and compare.
int miscountedSubtrees(const BrickField& f) {
  const auto& nodes = f.nodes();
  std::vector<u32> count(nodes.size(), 0);
  // Children are always appended after their parent.
  for (size_t i = nodes.size(); i-- > 0;) {
    if (nodes[i].hasBrick()) ++count[i];
    if (nodes[i].parent != ~0u) count[nodes[i].parent] += count[i];
  }
  int bad = 0;
  for (size_t i = 0; i < nodes.size(); ++i) bad += count[i] != nodes[i].bricksBelow;
  return bad;
}

TEST(CmsLod, SubtreeBrickCountsSurviveSculptingAndUndo) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 4);
  ASSERT_EQ(miscountedSubtrees(f), 0) << "after bake";
  std::mt19937 rng(77);
  std::uniform_real_distribution<float> U(-2.5f, 2.5f);
  for (int k = 0; k < 8; ++k) {
    f.applyStroke(sphereStroke(k % 3 == 0, vec3(U(rng), U(rng), U(rng)), 0.5f));
    ASSERT_EQ(miscountedSubtrees(f), 0) << "after stroke " << k;
    ASSERT_EQ(f.nodes()[0].bricksBelow, f.liveBricks());
  }
  while (f.undo()) {
    ASSERT_EQ(miscountedSubtrees(f), 0) << "after undo";
  }
}

TEST(CmsLod, SurfaceQueryIsExactAndSound) {
  // For a span aligned to its stride, true iff some corner of the CLOSED span
  // disagrees in sign with the rest. False is what lets the mesher skip the
  // cell, and a sign change is the only way any edge in or on it can cross --
  // so this is both "never skips surface" and "skips everything else".
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3);
  std::mt19937 rng(5);
  std::uniform_real_distribution<float> U(-2.5f, 2.5f);
  for (int k = 0; k < 6; ++k)
    f.applyStroke(sphereStroke(k % 2 == 0, vec3(U(rng), U(rng), U(rng)), 0.6f));

  const int n = f.cellsPerSide();
  int skipped = 0, kept = 0;
  for (int stride : {2, 4, 8, 16, 32}) {
    for (int z = 0; z + stride <= n; z += stride)
      for (int y = 0; y + stride <= n; y += stride)
        for (int x = 0; x + stride <= n; x += stride) {
          const ivec3 g(x, y, z);
          const bool neg = f.cornerValue(g) < 0.0f;
          bool mixed = false;
          for (int cz = 0; cz <= stride && !mixed; ++cz)
            for (int cy = 0; cy <= stride && !mixed; ++cy)
              for (int cx = 0; cx <= stride && !mixed; ++cx)
                mixed = (f.cornerValue(g + ivec3(cx, cy, cz)) < 0.0f) != neg;
          ASSERT_EQ(f.regionHasSurface(g, stride), mixed)
            << "stride " << stride << " at " << x << "," << y << "," << z;
          ++(mixed ? kept : skipped);
        }
  }
  EXPECT_GT(skipped, 0);
  EXPECT_GT(kept, 0);
}

TEST(CmsLod, AdaptiveCutStaysBalanced) {
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  BrickMesher m;
  m.setLod(true, 70.0f);
  m.rebuild(f);
  ASSERT_LT(m.stats().minLevel, m.stats().maxLevel) << "cut is uniform, proves nothing";

  // The face stitch assumes a 2:1 ratio, across edges as well as faces.
  const int n = f.cellsPerSide();
  const int step = static_cast<int>(kBrickCells);
  int worst = 0;
  for (int z = 0; z < n; z += step)
    for (int y = 0; y < n; y += step)
      for (int x = 0; x < n; x += step) {
        const int lv = m.levelOfCell(f, ivec3(x, y, z));
        for (int dz = -1; dz <= 1; ++dz)
          for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
              if (std::abs(dx) + std::abs(dy) + std::abs(dz) > 2) continue;
              const ivec3 q(x + dx * step, y + dy * step, z + dz * step);
              if (hlslpp::any(q < ivec3(0))
               || hlslpp::any(q >= ivec3(n))) continue;
              worst = std::max(worst, std::abs(lv - int(m.levelOfCell(f, q))));
            }
      }
  EXPECT_LE(worst, 1);
}

// The 2:1 stitch has to close the mesh, not just keep the ratio. This used to
// report 8 open edges on combo at brickDepth 4; they were crossings a few
// float steps either side of a lattice corner, welded into one point by the
// edge count, which then could not cancel the edge's two directions.
TEST(CmsLod, AdaptiveCutIsWatertightWhenBaked) {
  for (Scene sc : {Scene::Sphere, Scene::Torus, Scene::Combo, Scene::Box}) {
    for (int depth : {3, 4}) {
      BrickField f;
      f.bake(sc, 3.0f, depth);
      BrickMesher m;
      m.setLod(true, 70.0f);
      m.rebuild(f);
      EXPECT_EQ(unbalancedEdges(m.mesh()), 0) << sceneName(sc) << " depth " << depth;
      EXPECT_EQ(m.stats().openLoops, 0u) << sceneName(sc) << " depth " << depth;
    }
  }
}

// update() has to land on the mesh rebuild() makes. It used to drift and open
// holes three ways: balancing refined on top of the last balanced cut and never
// let go; a node that stopped being representable left its children outside
// the edit at its old coarse level; and a brick whose neighbour changed level
// kept fans built against the old stride on their shared face.
TEST(CmsLod, AdaptiveUpdateMatchesRebuild) {
  for (Scene sc : {Scene::Combo, Scene::Terrain}) {
    const float extent = sc == Scene::Terrain ? 256.0f : 3.0f;
    for (int seed : {1, 2}) {
      BrickField f;
      f.bake(sc, extent, 4);
      BrickMesher m;
      m.setLod(true, 70.0f);
      m.rebuild(f);
      const auto expectRebuilt = [&](const std::string& what) {
        BrickMesher fresh;
        fresh.setLod(true, 70.0f);
        fresh.rebuild(f);
        EXPECT_EQ(canonical(m.mesh()), canonical(fresh.mesh()))
          << sceneName(sc) << " seed " << seed << ", " << what;
      };
      std::mt19937 rng(static_cast<unsigned>(seed));
      std::uniform_real_distribution<float> U(-0.5f * extent, 0.5f * extent);
      for (int k = 0; k < 8; ++k) {
        vec3 c(U(rng), U(rng), U(rng));
        if (sc == Scene::Terrain) c.y = U(rng) * 0.05f; // near the ground
        const Stroke s = sphereStroke(k % 3 == 0, c, 0.12f * extent);
        f.applyStroke(s);
        m.update(f, s.aabbLo(), s.aabbHi());
        expectRebuilt("stroke " + std::to_string(k));
      }
      for (int k = 0; k < 3; ++k) {
        const auto region = f.undo();
        ASSERT_TRUE(region.has_value());
        m.update(f, region->lo, region->hi);
        expectRebuilt("undo " + std::to_string(k));
      }
      if (sc != Scene::Terrain) EXPECT_EQ(unbalancedEdges(m.mesh()), 0); // terrain is open at the walls
    }
  }
}

// The view cut: bricks near the eye stay fine, far ones coarsen, the 2:1
// stitch still closes the mesh, and moving the eye or sculpting lands on the
// mesh a fresh rebuild from that eye makes. On a sphere of radius r a cell of
// size h sags about h^2 / (8 r), so with a 0.25-pixel budget at focal 500 the
// side next to the eye needs full detail and the far side does not.
TEST(CmsLod, ViewCutCoarsensWithDistanceAndStaysClosed) {
  BrickField f;
  f.bake(Scene::Sphere, 3.0f, 4);
  for (bool shape : {false, true}) {
    const auto viewFrom = [](vec3 eye) { return LodView{eye, 500.0f, 0.25f}; };
    const auto fresh = [&](const LodView& v) {
      BrickMesher m;
      m.setLod(shape, 70.0f);
      m.setView(v);
      m.rebuild(f);
      return m;
    };
    LodView view = viewFrom(vec3(-2.9f, 0.3f, 0.2f));
    BrickMesher m;
    m.setLod(shape, 70.0f);
    m.setView(view);
    m.rebuild(f);
    // The sphere at x = -2 (near the eye) and +2. The view alone decides, so
    // the shape test must not keep the near side coarse: a smooth sphere is
    // representable at coarse levels, which used to win right at the eye.
    const int n = f.cellsPerSide();
    const int nearLevel = m.levelOfCell(f, ivec3(n / 6, n / 2, n / 2));
    const int farLevel = m.levelOfCell(f, ivec3(n - 1 - n / 6, n / 2, n / 2));
    EXPECT_EQ(nearLevel, f.brickDepth()) << "shape " << shape;
    EXPECT_LT(farLevel, nearLevel) << "shape " << shape;
    // Same cut whatever the shape flag says.
    {
      BrickMesher other;
      other.setLod(!shape, 70.0f);
      other.setView(view);
      other.rebuild(f);
      EXPECT_EQ(canonical(other.mesh()), canonical(m.mesh())) << "shape " << shape;
    }
    EXPECT_EQ(unbalancedEdges(m.mesh()), 0) << "shape " << shape;
    EXPECT_EQ(m.stats().openLoops, 0u) << "shape " << shape;

    // Walk the eye across the scene: only blocks whose level or neighbour's
    // level changed are remeshed, and that has to be enough.
    for (int k = 1; k <= 4; ++k) {
      view = viewFrom(vec3(-2.9f + 1.4f * float(k), 0.3f, 0.2f));
      m.setView(view);
      m.refreshView(f);
      EXPECT_EQ(canonical(m.mesh()), canonical(fresh(view).mesh())) << "shape " << shape << " step " << k;
    }
    const Stroke s = sphereStroke(false, vec3(1.0f, 0.5f, 1.5f), 0.7f);
    f.applyStroke(s);
    m.update(f, s.aabbLo(), s.aabbHi());
    EXPECT_EQ(canonical(m.mesh()), canonical(fresh(view).mesh())) << "shape " << shape << " stroke";
    EXPECT_EQ(unbalancedEdges(m.mesh()), 0) << "shape " << shape << " stroke";
    const auto region = f.undo();
    ASSERT_TRUE(region.has_value());
    m.update(f, region->lo, region->hi);
    EXPECT_EQ(canonical(m.mesh()), canonical(fresh(view).mesh())) << "shape " << shape << " undo";
  }
}

namespace {
// unbalancedEdges for terrain: it runs off the domain walls, so the mesh is
// open there. Only edges more than `margin` inside the walls count.
int interiorOpenEdges(const ShadedMesh& m, float wall, float margin) {
  const auto key = [](const vec3& p) {
    return (i64(std::llround(p.x * 65536.0f)) * 40961ll
          + i64(std::llround(p.y * 65536.0f))) * 40963ll
          + i64(std::llround(p.z * 65536.0f));
  };
  ankerl::unordered_dense::map<std::pair<i64, i64>, int> dir;
  ankerl::unordered_dense::map<std::pair<i64, i64>, vec3> mid;
  const auto& pos = m.positions;
  for (size_t i = 0; i + 2 < pos.size(); i += 3)
    for (int e = 0; e < 3; ++e) {
      const vec3 pa = pos[i + size_t(e)], pb = pos[i + size_t((e + 1) % 3)];
      const i64 a = key(pa), b = key(pb);
      if (a == b) continue; // collapsed by the weld, see unbalancedEdges
      dir[{std::min(a, b), std::max(a, b)}] += (a < b) ? 1 : -1;
      mid[{std::min(a, b), std::max(a, b)}] = 0.5f * (pa + pb);
    }
  int open = 0;
  for (const auto& [edge, net] : dir)
    if (net != 0 && !hlslpp::any(hlslpp::abs(mid[edge]) > vec3(wall - margin))) ++open;
  return open;
}
} // namespace

TEST(CmsGenerated, FullDetailMatchesBakedBuffers) {
  for (int scene = 0; scene < int(Scene::Count); ++scene) {
    SCOPED_TRACE(sceneName(Scene(scene)));
    const float extent = scene >= int(Scene::Terrain) ? 64.0f : 3.0f;
    BrickField baked, generated;
    baked.bake(Scene(scene), extent, 2);
    generated.generate(Scene(scene), extent, 2);
    ASSERT_EQ(generated.liveBricks(), 0u);
    BrickMesher a, b;
    a.rebuild(baked);
    b.rebuild(generated);
    EXPECT_EQ(generated.liveBricks(), baked.liveBricks());
    ASSERT_EQ(a.mesh().indices, b.mesh().indices);
    for (size_t i = 0; i < a.mesh().indices.size(); ++i)
      for (int axis = 0; axis < 3; ++axis) {
        ASSERT_EQ(std::bit_cast<u32>(float(a.mesh().positions[i][axis])),
                  std::bit_cast<u32>(float(b.mesh().positions[i][axis])));
        ASSERT_EQ(std::bit_cast<u32>(float(a.mesh().normals[i][axis])),
                  std::bit_cast<u32>(float(b.mesh().normals[i][axis])));
      }
  }
}

// Pruning and ray marching trust the density to be no further than the ground.
TEST(CmsGenerated, AMoonsDensityNeverOverstatesTheDistance) {
  constexpr float extent = 2560;
  const double r = planet::radius(extent);
  double low = 1, high = -1, steepest = 0;
  u32 h = 1;
  const auto draw = [&h] { h = h * 1664525u + 1013904223u; return double(h >> 8) / (1 << 23) - 1; };
  for (int i = 0; i < 400000; ++i) {
    double d[3] = {draw(), draw(), draw()};
    const double n = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (n < 0.1 || n > 1) continue;
    for (double& v : d) v /= n;
    const double height = planet::moonHeight(d[0], d[1], d[2]);
    low = std::min(low, height), high = std::max(high, height);
    // Two points near each other: the change may not exceed the way between.
    const double at = r * (1 + 0.2 * draw()), step = std::pow(10.0, 1.5 * draw());
    const vec3 a(float(d[0] * at), float(d[1] * at), float(d[2] * at));
    const vec3 b = a + vec3(float(draw() * step), float(draw() * step), float(draw() * step));
    const double way = double(hlslpp::length(b - a));
    if (way > 0.05) steepest = std::max(steepest, std::abs(double(planet::moon(a, extent)) - planet::moon(b, extent)) / way);
  }
  std::printf("[moon] relief %.1f to %.1f m, steepest change %.2f\n", low * r, high * r, steepest);
  EXPECT_GT(low, planet::kMoonLow);
  EXPECT_LT(high, planet::kMoonHigh);
  EXPECT_LE(steepest, 1.01);
  BrickField f;
  f.generate(Scene::Moon, extent, 10);
  EXPECT_TRUE(f.isAirless());
  EXPECT_NEAR(f.planetRadius(), 1562.5, 1e-6);
}

TEST(CmsGenerated, CoarseBrickUsesItsOwnLattice) {
  BrickField generated;
  generated.generate(Scene::Combo, 3, 12);
  BrickMesher m;
  for (int depth : {0, 2, 1, 2}) {
    SCOPED_TRACE(depth);
    m.setUniformLevel(depth);
    m.rebuild(generated);
    BrickField baked;
    baked.bake(Scene::Combo, 3, depth);
    BrickMesher reference;
    reference.setUniformLevel(depth);
    reference.rebuild(baked);
    ASSERT_EQ(canonical(m.mesh()), canonical(reference.mesh()));
  }
  // Cached levels never enter the snapshot: only the header and footer.
  std::stringstream bytes;
  EXPECT_EQ(generated.save(bytes), 176u);
}

TEST(CmsGenerated, FineEditInCoarseGroundRoundTripsAndUndoesExactly) {
  BrickField f;
  f.generate(Scene::Sphere, 3, 9);
  BrickMesher m;
  const LodView view{vec3(0, 0, 2.3f), 256, 12};
  m.setView(view);
  m.rebuild(f);
  const auto original = m.mesh();
  auto s = sphereStroke(false, vec3(0, 0, 2), 0.18f);
  s.material = 3;
  EXPECT_GT(f.applyStroke(s).edgesFromBrush, 0u);
  m.update(f, s.aabbLo(), s.aabbHi());
  ASSERT_TRUE(f.hasEdits());
  for (const auto& n : f.nodes()) if (n.edited) { EXPECT_EQ(n.depth, 4); }
  EXPECT_GT(m.stats().maxLevel, m.stats().minLevel);
  EXPECT_EQ(m.stats().openLoops, 0u);
  EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  EXPECT_NE(canonical(original), canonical(m.mesh()));
  EXPECT_GT(f.sample(vec3(0, 0, 1.95f)), 0);
  EXPECT_EQ(f.cornerMaterial(f.cellIndexOf(vec3(0, 0, 1.95f))), 3);
  std::stringstream bytes;
  f.save(bytes);
  BrickField copy;
  copy.load(bytes);
  ASSERT_TRUE(copy.generated());
  EXPECT_EQ(copy.liveBricks(), copy.nodes()[0].editsBelow);
  EXPECT_EQ(copy.editCount(), 0u);
  BrickMesher other;
  other.setView(view);
  other.rebuild(copy);
  EXPECT_EQ(canonical(m.mesh()), canonical(other.mesh()));
  std::stringstream again;
  copy.save(again);
  EXPECT_EQ(bytes.str(), again.str());
  auto bounds = f.undo();
  ASSERT_TRUE(bounds);
  m.update(f, bounds->lo, bounds->hi);
  EXPECT_FALSE(f.hasEdits());
  ASSERT_EQ(m.mesh().indices, original.indices);
  for (size_t i = 0; i < original.positions.size(); ++i) {
    ASSERT_TRUE(hlslpp::all(m.mesh().positions[i] == original.positions[i]));
    ASSERT_TRUE(hlslpp::all(m.mesh().normals[i] == original.normals[i]));
  }
}

TEST(CmsGenerated, SplitPreservesEditsAndCoarseBrushKeepsFineLeaves) {
  BrickField f;
  f.generate(Scene::Sphere, 3, 5);
  BrickMesher m;
  m.setUniformLevel(4);
  auto coarse = sphereStroke(false, vec3(0, 0, 2), 0.45f);
  coarse.targetDepth = 2;
  f.applyStroke(coarse);
  std::stringstream first;
  f.save(first);
  m.rebuild(f);
  const auto shape = canonical(m.mesh());
  EXPECT_EQ(m.cut().levelOfCell(f.cellIndexOf(coarse.sphere.center)), 2);
  EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  auto fine = sphereStroke(true, vec3(0, 0, 1.6f), 0.16f);
  fine.targetDepth = 4;
  f.applyStroke(fine);
  m.update(f, fine.aabbLo(), fine.aabbHi());
  EXPECT_EQ(m.cut().levelOfCell(f.cellIndexOf(fine.sphere.center)), 4);
  EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  std::stringstream second;
  f.save(second);
  f.applyStroke(coarse);
  EXPECT_GT(f.sample(fine.sphere.center), 0);
  EXPECT_TRUE(f.undo());
  std::stringstream restored;
  f.save(restored);
  EXPECT_EQ(second.str(), restored.str());
  auto b = f.undo();
  ASSERT_TRUE(b);
  m.update(f, b->lo, b->hi);
  std::stringstream restoredFirst;
  f.save(restoredFirst);
  EXPECT_EQ(first.str(), restoredFirst.str());
  EXPECT_EQ(shape, canonical(m.mesh()));
}

TEST(CmsGenerated, CustomGeneratorEditsAreTransient) {
  BrickField f;
  f.generate(Generator{[](const vec3&) { return 5.0f; }}, 3, 12);
  auto s = sphereStroke(true, vec3(0), 0.4f);
  f.applyStroke(s);
  EXPECT_LT(f.sample(vec3(0)), 0);
  std::stringstream bytes;
  EXPECT_THROW(f.save(bytes), std::logic_error);
  EXPECT_TRUE(bytes.str().empty());
  EXPECT_TRUE(f.undo());
  EXPECT_FLOAT_EQ(f.sample(vec3(0)), 5);
}

TEST(CmsGenerated, LargeFieldOnlyMaterialisesRequestedLevels) {
  BrickField f;
  f.generate(Generator{sceneFunction(Scene::Sphere), [](const vec3&) -> u8 { return 3; }}, 3, 12);
  EXPECT_EQ(f.nodes().size(), 1u);
  EXPECT_EQ(f.cornerMaterial(LatticeIndex(0)), 3);
  EXPECT_TRUE(f.raycast(vec3(0, 0, 4), vec3(0, 0, -1)).has_value());
  BrickMesher m;
  m.setView(LodView{vec3(0, 0, 1000), 400, 12});
  m.rebuild(f);
  ASSERT_EQ(f.liveBricks(), 1u);
  EXPECT_EQ(f.cornerMaterial(LatticeIndex(0), f.brickStride(0)), 3);
  EXPECT_GT(m.stats().tris, 0u);
  EXPECT_EQ(m.stats().maxLevel, 0u);
  const auto root = canonical(m.mesh());
  m.setView(LodView{vec3(0, 0, 2.25f), 400, 12});
  m.refreshView(f);
  EXPECT_GT(m.stats().maxLevel, m.stats().minLevel);
  EXPECT_LT(m.stats().maxLevel, 12u);
  EXPECT_LT(f.liveBricks(), 3000u);
  EXPECT_TRUE(f.nodes()[0].hasBrick());
  EXPECT_FALSE(f.nodes()[0].isLeaf());
  EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  const u32 resident = f.liveBricks();
  m.refreshView(f);
  EXPECT_TRUE(m.changedNodes().empty());
  EXPECT_EQ(f.liveBricks(), resident);
  m.setView(LodView{vec3(0, 0, 1000), 400, 12});
  m.refreshView(f);
  EXPECT_EQ(canonical(m.mesh()), root);
  EXPECT_EQ(f.liveBricks(), resident);
}

TEST(CmsSources, ComposedPlanetMatchesPresetInBothMeshers) {
  constexpr float extent = 16384;
  const double radius = planet::radius(extent);
  TerrainSource rock{contentId("noise rock"), radius,
                     [radius](const vec3& p) { return planet::rock(p, radius); }};
  ProceduralSource caves{contentId("galleries"), 1, TerrainModifier{planet::carveCaves}};
  BrickField preset, composed;
  preset.generate(Scene::Planet, extent, 13);
  composed.generate(FieldSources{rock, caves}, extent, 13);
  EXPECT_EQ(composed.planetRadius(), preset.planetRadius());
  EXPECT_NE(composed.sourceIdentity(), preset.sourceIdentity());
  const vec3 cave(0, 0, 9870);
  ASSERT_LT(rock.density(cave), 0);
  ASSERT_GT(composed.sample(cave), 0);
  EXPECT_EQ(composed.sample(cave), preset.sample(cave));
  for (bool dc : {false, true}) {
    BrickMesher a, b;
    a.setDualContour(dc);
    b.setDualContour(dc);
    for (float z : {30000.f, 9900.f}) {
      SCOPED_TRACE(::testing::Message() << "dc=" << dc << " z=" << z);
      const LodView view{vec3(0, 0, z), 360, 32};
      a.setView(view);
      b.setView(view);
      a.refreshView(preset);
      b.refreshView(composed);
      ASSERT_FALSE(a.mesh().indices.empty());
      ASSERT_EQ(a.mesh().indices, b.mesh().indices);
      auto compare = [](const auto& lhs, const auto& rhs) {
        ASSERT_EQ(lhs.size(), rhs.size());
        for (size_t i = 0; i < lhs.size(); ++i)
          for (int axis = 0; axis < 3; ++axis)
            ASSERT_EQ(std::bit_cast<u32>(float(lhs[i][axis])), std::bit_cast<u32>(float(rhs[i][axis])));
      };
      compare(a.mesh().positions, b.mesh().positions);
      compare(a.mesh().normals, b.mesh().normals);
    }
  }
}

TEST(CmsSources, EditsOwnComposedDensityAndMaterial) {
  TerrainSource terrain{contentId("sphere r=2 clay"), 2, sceneFunction(Scene::Sphere),
                        [](const vec3&) -> u8 { return 2; }};
  TerrainModifier hollow{
    [](const vec3& p, double r, double base) {
      return std::max(base, r * 0.25 - double(hlslpp::length(p)));
    },
    [](const vec3&, u8 material) -> u8 { return material + 1; }, terrain.id};
  ProceduralSource recipe{contentId("hollow 0.25"), 1, hollow};
  BrickField a, b;
  a.generate(FieldSources{terrain, std::nullopt}, 3, 6);
  EXPECT_EQ(a.planetRadius(), 2);
  EXPECT_LT(a.sample(vec3(0)), 0);
  const auto center = a.cellIndexOf(vec3(0));
  EXPECT_EQ(a.cornerMaterial(center), 2);
  EXPECT_FALSE(a.sourceIdentity()->procedural);

  a.generate(FieldSources{terrain, recipe}, 3, 6);
  b.generate(FieldSources{terrain, recipe}, 3, 6);
  EXPECT_EQ(a.sourceIdentity(), b.sourceIdentity());
  EXPECT_EQ(a.sample(vec3(0)), 0.5f);
  EXPECT_EQ(a.cornerMaterial(center), 3);
  const auto hit = a.raycast(vec3(0), vec3(1, 0, 0));
  ASSERT_TRUE(hit);
  EXPECT_NEAR(float(hit->x), 0.5f, a.cellSize());
  auto fill = sphereStroke(true, vec3(0), 0.3f);
  fill.material = 1;
  a.applyStroke(fill);
  a.applyStroke(sphereStroke(false, vec3(0.22f, 0, 0), 0.1f));
  EXPECT_LT(a.sample(vec3(0)), 0);
  EXPECT_EQ(a.cornerMaterial(center), 1);
  EXPECT_EQ(b.sample(vec3(0)), 0.5f);
  EXPECT_EQ(b.cornerMaterial(center), 3);
  EXPECT_EQ(a.sourceIdentity(), b.sourceIdentity());
  // Edits persist against the composed identity. They attach only to a
  // field with the same terrain and recipe.
  std::stringstream out;
  a.save(out);
  b.load(out);
  EXPECT_LT(b.sample(vec3(0)), 0);
  EXPECT_EQ(b.cornerMaterial(center), 1);
  BrickField other;
  other.generate(FieldSources{terrain, std::nullopt}, 3, 6);
  out.clear();
  out.seekg(0);
  EXPECT_THROW(other.load(out), std::runtime_error);
  EXPECT_FALSE(other.hasEdits());
  EXPECT_FALSE(other.sourceIdentity()->procedural);
  ASSERT_TRUE(a.undo());
  ASSERT_TRUE(a.undo());
  EXPECT_EQ(a.sample(vec3(0)), 0.5f);
  EXPECT_EQ(a.cornerMaterial(center), 3);
}

TEST(CmsSources, CanonicalXxh3Identity) {
  // printf sphere | xxhsum -H128
  constexpr ContentId expected{0xbb, 0xa6, 0x87, 0xdb, 0x0f, 0xcf, 0xa3, 0xa3,
                               0xbf, 0x1b, 0xd4, 0x71, 0x73, 0xe9, 0x8b, 0x8f};
  EXPECT_EQ(contentId("sphere"), expected);
  EXPECT_NE(contentId(std::string_view("sphere\0", 7)), expected);
}

TEST(CmsSources, IdentityIncludesDomainContentAndEvaluator) {
  BrickField field;
  field.generate(Scene::Sphere, 3, 6);
  const auto id = field.sourceIdentity();
  ASSERT_TRUE(id);
  EXPECT_FALSE(id->terrain);
  EXPECT_EQ(id->procedural, contentId("sphere"));
  std::stringstream out;
  field.save(out);
  field.load(out);
  EXPECT_EQ(field.sourceIdentity(), id);
  field.generate(Scene::Sphere, 4, 6);
  EXPECT_NE(field.sourceIdentity(), id);
  field.generate(Scene::Sphere, 3, 5);
  EXPECT_NE(field.sourceIdentity(), id);
  field.generate(Scene::Box, 3, 6);
  EXPECT_NE(field.sourceIdentity(), id);
  ProceduralSource recipe{*id->procedural, id->evaluatorRevision + 1, Generator{sceneFunction(Scene::Sphere)}};
  field.generate(FieldSources{std::nullopt, recipe}, 3, 6);
  EXPECT_NE(field.sourceIdentity(), id);
  EXPECT_FALSE(field.isPlanet());
  field.generate(Generator{sceneFunction(Scene::Sphere)}, 3, 6);
  EXPECT_FALSE(field.sourceIdentity());
}

TEST(CmsSources, RejectsInvalidCombinationsBeforeReplacingField) {
  BrickField f;
  f.generate(Scene::Sphere, 3, 6);
  const auto original = f.sourceIdentity();
  TerrainSource terrain{contentId("rock"), 2, sceneFunction(Scene::Sphere)};
  ProceduralSource base{contentId("box"), 1, Generator{sceneFunction(Scene::Box)}};
  ProceduralSource caves{contentId("caves"), 1,
                         TerrainModifier{planet::carveCaves, {}, contentId("different rock")}};
  EXPECT_THROW(f.generate(FieldSources{}, 3, 6), std::invalid_argument);
  EXPECT_THROW(f.generate(FieldSources{std::nullopt, caves}, 3, 6), std::invalid_argument);
  EXPECT_THROW(f.generate(FieldSources{terrain, base}, 3, 6), std::invalid_argument);
  EXPECT_THROW(f.generate(FieldSources{terrain, caves}, 3, 6), std::invalid_argument);
  EXPECT_EQ(f.sourceIdentity(), original);
  EXPECT_EQ(f.sample(vec3(0)), -2);
}

TEST(CmsPlanet, OrbitToSurfaceAndBack) {
  BrickField f;
  f.generate(Scene::Planet, 16384, 13);
  EXPECT_FLOAT_EQ(f.cellSize(), 0.5f);
  const auto hit = f.raycast(vec3(0, 30000, 0), vec3(0, -1, 0), 60000);
  ASSERT_TRUE(hit);
  EXPECT_NEAR(float(hit->y), 10000, 600);
  BrickMesher m;
  const LodView orbit{vec3(0, 0, 30000), 480, 24};
  m.setView(orbit);
  m.refreshView(f);
  const auto original = m.mesh();
  ASSERT_FALSE(original.positions.empty());
  EXPECT_LT(f.liveBricks(), 1000u);
  m.setView(LodView{*hit + vec3(0, 4, 0), 480, 24});
  m.refreshView(f);
  EXPECT_EQ(m.stats().maxLevel, 13u);
  EXPECT_LT(m.stats().minLevel, 5u);
  EXPECT_LT(f.liveBricks(), 20000u);
  EXPECT_EQ(m.stats().openLoops, 0u);
  EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  m.setView(orbit);
  m.refreshView(f);
  ASSERT_EQ(m.mesh().positions.size(), original.positions.size());
  ASSERT_EQ(m.mesh().indices, original.indices);
  for (size_t i = 0; i < original.positions.size(); ++i)
    ASSERT_TRUE(hlslpp::all(m.mesh().positions[i] == original.positions[i]));
}

TEST(CmsPlanet, CaveAndSculptSurviveReload) {
  BrickField f;
  f.generate(Scene::Planet, 16384, 13);
  EXPECT_LT(f.sample(vec3(0, 0, 9600)), 0);
  EXPECT_GT(f.sample(vec3(0, 0, 9870)), 0);
  const auto hit = f.raycast(vec3(0, 30000, 0), vec3(0, -1, 0), 60000);
  ASSERT_TRUE(hit);
  const auto p = *hit - vec3(0, 1, 0);
  EXPECT_LT(f.sample(p), 0);
  EXPECT_GT(f.applyStroke(sphereStroke(false, *hit, 3)).edgesFromBrush, 0u);
  std::stringstream bytes;
  f.save(bytes);
  BrickField loaded;
  loaded.load(bytes);
  EXPECT_TRUE(loaded.isPlanet());
  EXPECT_GT(loaded.sample(p), 0);
  EXPECT_FLOAT_EQ(loaded.sample(vec3(0, 0, 9870)), f.sample(vec3(0, 0, 9870)));
  ASSERT_TRUE(f.undo());
  EXPECT_LT(f.sample(p), 0);
}

TEST(CmsGenerated, CApiStartsAtTheRequestedView) {
  LFCmsVolume* vol = lf_cms_create();
  lf_cms_set_cache_budget(vol, 0);
  lf_cms_generate(vol, LF_CMS_SCENE_SPHERE, 3, 12, 0, 0, 1000, 400, 12, nullptr, nullptr, 0);
  LFCmsStats far{}, near{};
  lf_cms_stats(vol, &far);
  EXPECT_EQ(far.live_bricks, 1u);
  EXPECT_GT(far.triangles, 0u);
  lf_cms_clear_dirty_chunks(vol);
  EXPECT_EQ(lf_cms_refresh_view(vol, 0, 0, 2.25f, 400, 12), 1);
  lf_cms_stats(vol, &near);
  EXPECT_GT(near.triangles, far.triangles);
  LFCmsCacheStats cache{};
  lf_cms_cache_stats(vol, &cache);
  EXPECT_EQ(cache.budget_bytes, 0u);
  EXPECT_EQ(cache.resident_bytes, cache.pinned_bytes);
  EXPECT_GT(cache.evictions, 0u);
  EXPECT_EQ(near.open_loops, 0u);
  lf_cms_destroy(vol);
}

TEST(CmsGenerated, MixedTerrainStaysClosedAcrossCameraMoves) {
  BrickField f;
  f.generate(Scene::Terrain, 256, 5);
  BrickMesher m;
  for (float x : {-180.0f, -100.0f, 120.0f}) {
    const LodView view{vec3(x, 20, -150), 480, 12};
    m.setView(view);
    m.refreshView(f);
    ASSERT_GT(m.stats().tris, 0u);
    EXPECT_GT(m.stats().maxLevel, m.stats().minLevel);
    EXPECT_EQ(interiorOpenEdges(m.mesh(), f.extent(), 16.0f), 0);
    BrickField fresh;
    fresh.generate(Scene::Terrain, 256, 5);
    BrickMesher ref;
    ref.setView(view);
    ref.rebuild(fresh);
    EXPECT_EQ(canonical(m.mesh()), canonical(ref.mesh()));
  }
}

// A camera move remeshes only the blocks whose level changed, re-splits only
// the chunks they reach, and marks dirty only the chunks whose triangles
// differ: each refresh used to rebuild and re-upload all 64, which froze the
// frame. Whatever it skips, the chunks together must still be exactly the
// mesh a fresh mesher makes from the new eye.
TEST(CmsLod, ViewRefreshRedoesOnlyChangedChunks) {
  LFCmsVolume* vol = lf_cms_create();
  lf_cms_bake(vol, LF_CMS_SCENE_TERRAIN, 256.0f, 4);
  lf_cms_set_lod(vol, -1, 0, 70.0f, 1, 4.0f);
  const float focal = 1303.0f;
  ASSERT_EQ(lf_cms_refresh_view(vol, -200.0f, 20.0f, -180.0f, focal, 4.0f), 1);
  lf_cms_clear_dirty_chunks(vol);

  const vec3 eye(-160.0f, 20.0f, -150.0f);
  ASSERT_EQ(lf_cms_refresh_view(vol, eye.x, eye.y, eye.z, focal, 4.0f), 1);
  const uint32_t* ids = nullptr;
  uint32_t dirty = 0;
  lf_cms_dirty_chunks(vol, &ids, &dirty);
  EXPECT_GT(dirty, 0u);

  ShadedMesh got;
  const uint32_t* live = nullptr;
  uint32_t count = 0;
  lf_cms_chunk_ids(vol, &live, &count);
  EXPECT_LT(dirty, count) << "a short move redid the whole terrain";
  for (uint32_t j = 0; j < count; ++j) {
    const uint32_t c = live[j];
    float origin[3];
    lf_cms_chunk_origin(vol, c, origin);
    const LFCmsVertex* v = nullptr;
    const uint32_t* ix = nullptr;
    uint32_t nv = 0, ni = 0;
    lf_cms_chunk_mesh_data(vol, c, &v, &nv, &ix, &ni);
    for (uint32_t i = 0; i < ni; ++i) {
      got.positions.push_back(vec3(v[ix[i]].position[0], v[ix[i]].position[1], v[ix[i]].position[2])
                              + vec3(origin[0], origin[1], origin[2]));
      got.normals.push_back(vec3(v[ix[i]].normal[0], v[ix[i]].normal[1], v[ix[i]].normal[2]));
    }
  }
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  BrickMesher ref;
  ref.setLod(false, 70.0f);
  ref.setView(LodView{eye, focal, 4.0f});
  ref.rebuild(f);
  EXPECT_EQ(canonical(got), canonical(ref.mesh()));
  lf_cms_destroy(vol);
}

namespace {
// Every chunk vertex of a volume, as sorted tuples: position, normal and the
// material weights in uv, which is what a stale per-brick cache would get
// wrong after a paint stroke.
std::vector<std::array<float, 8>> chunkVertices(LFCmsVolume* vol) {
  std::vector<std::array<float, 8>> out;
  const uint32_t* live = nullptr;
  uint32_t count = 0;
  lf_cms_chunk_ids(vol, &live, &count);
  EXPECT_GT(count, 0u);
  for (uint32_t j = 0; j < count; ++j) {
    const uint32_t c = live[j];
    float origin[3];
    lf_cms_chunk_origin(vol, c, origin);
    const LFCmsVertex* v = nullptr;
    const uint32_t* ix = nullptr;
    uint32_t nv = 0, ni = 0;
    lf_cms_chunk_mesh_data(vol, c, &v, &nv, &ix, &ni);
    for (uint32_t i = 0; i < ni; ++i) {
      const LFCmsVertex& x = v[ix[i]];
      out.push_back({x.position[0] + origin[0], x.position[1] + origin[1], x.position[2] + origin[2],
                     x.normal[0], x.normal[1], x.normal[2], x.uv[0], x.uv[1]});
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}
} // namespace

namespace {
int waitForCut(LFCmsVolume* vol) {
  using namespace std::chrono;
  auto deadline = steady_clock::now() + seconds(30);
  int result;
  while ((result = lf_cms_poll(vol)) == -1 && steady_clock::now() < deadline)
    std::this_thread::sleep_for(milliseconds(1));
  return result;
}
} // namespace

TEST(CmsAsync, SplitAndMergePublishCompleteLocalMeshes) {
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  auto* vol = owner.get();
  lf_cms_set_async(vol, 1);
  lf_cms_generate(vol, LF_CMS_SCENE_TERRAIN, 256, 8, 0, 10000, 0, 600, 12, nullptr, nullptr, 0);
  const uint32_t* ids;
  uint32_t count;
  lf_cms_chunk_ids(vol, &ids, &count);
  EXPECT_EQ(count, 0u);
  ASSERT_EQ(waitForCut(vol), 1);
  lf_cms_chunk_ids(vol, &ids, &count);
  ASSERT_EQ(count, 1u);
  const auto overview = chunkVertices(vol);
  const auto root = ids[0];
  lf_cms_clear_dirty_chunks(vol);

  lf_cms_refresh_view(vol, -180, 20, -150, 600, 12);
  // Until poll, even a completed job leaves the published cut alone.
  lf_cms_refresh_view(vol, 0, 10000, 0, 600, 12);
  EXPECT_EQ(chunkVertices(vol), overview);
  lf_cms_dirty_chunks(vol, nullptr, &count);
  EXPECT_EQ(count, 0u);
  ASSERT_EQ(waitForCut(vol), 1);
  EXPECT_EQ(lf_cms_poll(vol), 0);
  lf_cms_chunk_ids(vol, &ids, &count);
  ASSERT_GT(count, 64u);
  std::vector<uint32_t> near(ids, ids + count);
  bool translated = false;
  uint32_t total = 0;
  for (auto id : near) {
    float p[3];
    lf_cms_chunk_origin(vol, id, p);
    translated |= p[0] != 0 || p[1] != 0 || p[2] != 0;
    uint32_t n;
    lf_cms_chunk_mesh_data(vol, id, nullptr, nullptr, nullptr, &n);
    total += n;
  }
  EXPECT_TRUE(translated);
  LFCmsStats stats{};
  lf_cms_stats(vol, &stats);
  EXPECT_EQ(total, 3 * stats.triangles);
  // Reassembling translated chunks must reproduce all attributes of the
  // volume-space mesh, including position-dependent material weights.
  {
    const LFCmsVertex* vertices;
    const uint32_t* indices;
    uint32_t n;
    lf_cms_mesh_data(vol, &vertices, nullptr, &indices, &n);
    ASSERT_EQ(total, n);
    std::vector<std::array<float, 8>> flat;
    flat.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
      const auto& v = vertices[indices[i]];
      flat.push_back({v.position[0], v.position[1], v.position[2],
                      v.normal[0], v.normal[1], v.normal[2], v.uv[0], v.uv[1]});
    }
    std::sort(flat.begin(), flat.end());
    EXPECT_EQ(chunkVertices(vol), flat);
  }
  lf_cms_dirty_chunks(vol, &ids, &count);
  EXPECT_NE(std::find(ids, ids + count, root), ids + count);
  lf_cms_clear_dirty_chunks(vol);

  lf_cms_refresh_view(vol, 0, 10000, 0, 600, 12);
  ASSERT_EQ(waitForCut(vol), 1);
  EXPECT_EQ(chunkVertices(vol), overview);
  lf_cms_dirty_chunks(vol, &ids, &count);
  EXPECT_EQ(count, near.size() + 1);
  for (auto id : near) {
    EXPECT_NE(std::find(ids, ids + count, id), ids + count);
    uint32_t n;
    lf_cms_chunk_mesh_data(vol, id, nullptr, &n, nullptr, nullptr);
    EXPECT_EQ(n, 0u);
  }
}

TEST(CmsAsync, StageOneCutWhileBuildingTheNext) {
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  auto* vol = owner.get();
  lf_cms_set_async(vol, 1);
  lf_cms_generate(vol, LF_CMS_SCENE_PLANET, 16384, 13, 0, 30000, 0, 480, 24, nullptr, nullptr, 0);
  ASSERT_EQ(waitForCut(vol), 1);
  const auto orbit = chunkVertices(vol);
  lf_cms_clear_dirty_chunks(vol);

  lf_cms_refresh_view(vol, 0, 10077, 0, 240, 30);
  ASSERT_EQ(waitForCut(vol), 1);
  const uint32_t* ids;
  uint32_t count;
  lf_cms_dirty_chunks(vol, &ids, &count);
  ASSERT_GT(count, 1u);
  const std::vector<uint32_t> staged(ids, ids + count);
  const auto surface = chunkVertices(vol);
  ASSERT_NE(surface.size(), orbit.size());

  lf_cms_refresh_view(vol, 0, 30000, 0, 480, 24);
  // Wait for the worker without publishing. The rest of the upload
  // must still see the original dirty list and all its vertex buffers.
  LFCmsCacheStats stats{};
  lf_cms_cache_stats(vol, &stats);
  lf_cms_dirty_chunks(vol, &ids, &count);
  EXPECT_EQ(std::vector<uint32_t>(ids, ids + count), staged);
  EXPECT_EQ(chunkVertices(vol), surface);
  lf_cms_clear_dirty_chunks(vol);
  ASSERT_EQ(lf_cms_poll(vol), 1);
  lf_cms_dirty_chunks(vol, &ids, &count);
  EXPECT_GT(count, 1u);
  EXPECT_EQ(chunkVertices(vol), orbit);
}

TEST(CmsAsync, BackToBackEditsPreserveUnacknowledgedChanges) {
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  auto* vol = owner.get();
  lf_cms_set_async(vol, 1);
  lf_cms_bake(vol, LF_CMS_SCENE_TERRAIN, 128, 3);
  ASSERT_EQ(waitForCut(vol), 1);
  const auto initial = chunkVertices(vol);
  lf_cms_clear_dirty_chunks(vol);
  lf_cms_apply_sphere(vol, 10, 0, -6, 9, 0, LF_CMS_MAT_SNOW, 1);
  lf_cms_apply_sphere(vol, -20, 2, 15, 6, 0, 0, 0);
  ASSERT_EQ(lf_cms_undo(vol), 1);
  ASSERT_EQ(lf_cms_undo(vol), 1);
  ASSERT_EQ(waitForCut(vol), 1);
  EXPECT_EQ(chunkVertices(vol), initial);
  uint32_t count;
  lf_cms_dirty_chunks(vol, nullptr, &count);
  EXPECT_GT(count, 0u);
  lf_cms_set_uniform_level(vol, 1); // destroy while a job is outstanding
}

// Many veins at once are many regions, and the worker takes one at a time. Ore
// makes the normals longer (makeVertex), and only of ground nobody filled.
TEST(CmsAsync, VeinsShowInTheGroundAndNotInWhatWasFilled) {
  std::unique_ptr<LFCmsVolume, decltype(&lf_cms_destroy)> owner(lf_cms_create(), lf_cms_destroy);
  auto* vol = owner.get();
  lf_cms_set_async(vol, 1);
  // Generated, as all ground of the game is. Baked ground forgets what is deep
  // inside of what was filled.
  char why[256]{};
  ASSERT_EQ(lf_cms_generate(vol, LF_CMS_SCENE_TERRAIN, 128, 5, 0, 0, 0, 0, 1, nullptr, why, sizeof why), 0) << why;
  ASSERT_GE(waitForCut(vol), 0);
  const auto longest = [&](float x0, float x1) {
    const LFCmsVertex* v;
    const uint32_t* i;
    uint32_t n, m;
    float most = 0;
    lf_cms_mesh_data(vol, &v, &n, &i, &m);
    for (uint32_t k = 0; k < n; ++k)
      if (v[k].position[0] >= x0 && v[k].position[0] < x1) most = std::max(most, std::hypot(v[k].normal[0], v[k].normal[1], v[k].normal[2]));
    return most;
  };
  EXPECT_LT(longest(-64, 64), 1.01f);
  std::vector<LFCmsVein> veins;
  for (int k = 0; k < 12; ++k) veins.push_back({{-44.0 + 8 * k, 0, 0}, {0, 0, 1}, {1, 0, 0}, 50, 60, 1.5f, uint32_t(k), k < 6 ? 1u : 2u});
  for (int round = 0; round < 6; ++round) {
    lf_cms_set_veins(vol, veins.data(), uint32_t(round % 2 ? veins.size() : 3));
    if (round % 3 == 0) lf_cms_apply_sphere(vol, float(round), 0, 0, 6, 0, LF_CMS_MAT_ROCK, 0);
  }
  ASSERT_GE(waitForCut(vol), 0);
  EXPECT_NEAR(longest(-64, -2), 2, 0.02f);
  EXPECT_NEAR(longest(6, 64), 3, 0.02f);
  // All of it filled over, and dug into again.
  lf_cms_apply_box(vol, 0, 0, 0, 70, 60, 70, nullptr, 1, LF_CMS_MAT_FILLED_ROCK, 0);
  lf_cms_apply_sphere(vol, 0, 60, 0, 20, 0, LF_CMS_MAT_ROCK, 0);
  ASSERT_GE(waitForCut(vol), 0);
  EXPECT_LT(longest(-64, 64), 1.01f);
}

// The chunk sync keeps each brick's chunk vertices between syncs. A paint
// stroke changes materials without remeshing, and vertices sample the corner
// materials around them, across brick borders too: the cache must drop every
// brick near an edit, or chunks keep the old colours. Checked against the
// same volume rebuilt from scratch (set_lod clears the cache).
TEST(CmsLod, ChunkVertexCacheFollowsPaintAndStrokes) {
  LFCmsVolume* vol = lf_cms_create();
  lf_cms_bake(vol, LF_CMS_SCENE_TERRAIN, 128.0f, 3);
  const auto fresh = [&] {
    lf_cms_set_lod(vol, -1, 0, 70.0f, 0, 2.0f);
    return chunkVertices(vol);
  };
  const auto expectFresh = [&](const char* what) {
    const auto cached = chunkVertices(vol);
    EXPECT_EQ(cached, fresh()) << what;
  };
  lf_cms_apply_sphere(vol, 10.0f, 0.0f, -6.0f, 9.0f, 0, 3, 1); // paint snow
  expectFresh("paint");
  lf_cms_apply_sphere(vol, -20.0f, 2.0f, 15.0f, 6.0f, 0, 0, 0); // carve
  expectFresh("carve");
  ASSERT_EQ(lf_cms_undo(vol), 1);
  expectFresh("undo");
  lf_cms_destroy(vol);
}

// Gentle terrain is where the stitch is tested hardest: the ground lies almost
// in the horizontal lattice planes, so coarse edges along it hide ripples, and
// some blocks reach their level by balancing without ever being tested at it.
// A coarse cell whose face borders a finer block used to see two crossings on
// an edge its other face saw once, and its loop stayed open -- 22 holes on a
// depth-5 terrain. The cut then refined every such block, which on a sculpted
// terrain held over half the bricks finer than a coarse view asked for; now
// the mesher reads each edge at the finest stride around it, so the coarse
// view case (32 px) is the one that would open first.
TEST(CmsLod, AdaptiveTerrainHasNoHoles) {
  {
    BrickField f;
    f.bake(Scene::Terrain, 256.0f, 5);
    BrickMesher m;
    m.setLod(true, 70.0f);
    m.rebuild(f);
    const float margin = 2.0f * f.cellSize() * float(1 << (f.brickDepth() - int(m.stats().minLevel)));
    EXPECT_EQ(interiorOpenEdges(m.mesh(), -f.domainLo(), margin), 0) << "shape cut";
    m.setLod(false, 70.0f);
    for (float px : {4.0f, 32.0f}) {
      m.setView(LodView{vec3(-200.0f, 20.0f, -180.0f), 1303.0f, px});
      m.rebuild(f);
      const float vm = 2.0f * f.cellSize() * float(1 << (f.brickDepth() - int(m.stats().minLevel)));
      EXPECT_EQ(interiorOpenEdges(m.mesh(), -f.domainLo(), vm), 0) << "view cut " << px << " px";
      // With a view, only the view and the 2:1 balance may hold a block fine.
      for (int z = 0; z < m.cut().grid(); ++z)
        for (int y = 0; y < m.cut().grid(); ++y)
          for (int x = 0; x < m.cut().grid(); ++x)
            ASSERT_NE(m.cut().reasonOfBrick(ivec3(x, y, z)), CutReason::SecondCrossing) << px << " px";
    }
  }
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  BrickMesher m;
  m.setLod(true, 70.0f);
  m.rebuild(f);
  std::mt19937 rng(11);
  std::uniform_real_distribution<float> U(-150.0f, 150.0f);
  for (int k = 0; k < 6; ++k) {
    const Stroke s = sphereStroke(k % 2 == 0, vec3(U(rng), 0.0f, U(rng)), 20.0f);
    f.applyStroke(s);
    m.update(f, s.aabbLo(), s.aabbHi());
    const float margin = 2.0f * f.cellSize() * float(1 << (f.brickDepth() - int(m.stats().minLevel)));
    EXPECT_EQ(interiorOpenEdges(m.mesh(), -f.domainLo(), margin), 0) << "stroke " << k;
  }
}

// This is the regression test for the collapse bug: a brick whose corner cell
// straddles only via the DIAGONAL neighbour's corner used to collapse anyway,
// leaving its share of a boundary face uncontoured -- a pinhole. Several seeds,
// because a single stroke sequence happens to miss the case entirely.
TEST(CmsLod, SculptingStaysWatertight) {
  for (int seed : {77, 1, 2, 3, 4, 5}) {
    BrickField f;
    f.bake(Scene::Combo, 3.0f, 3);
    BrickMesher m;
    m.rebuild(f);
    ASSERT_EQ(unbalancedEdges(m.mesh()), 0) << "baked field, seed " << seed;

    std::mt19937 rng(static_cast<unsigned>(seed));
    std::uniform_real_distribution<float> U(-1.5f, 1.5f);
    for (int k = 0; k < 10; ++k) {
      const Stroke s = sphereStroke(k % 3 == 0, vec3(U(rng), U(rng), U(rng)), 0.5f);
      f.applyStroke(s);
      m.update(f, s.aabbLo(), s.aabbHi());
      ASSERT_EQ(unbalancedEdges(m.mesh()), 0)
        << "pinhole after stroke " << k << ", seed " << seed;
      ASSERT_EQ(m.stats().openLoops, 0u) << "open loop, seed " << seed;
    }
  }
}

TEST(CmsBrickMesh, StrokeIntoAShallowHomogeneousNodeSplitsItFirst) {
  // A brick is 8^3 full-detail cells, so it may only hang on a node at
  // brickDepth. Materialising one on a homogeneous leaf higher up indexed the
  // brick with that node's larger span and read past its 512 corners.
  BrickField f;
  f.bake(Scene::Sphere, 3.0f, 4);
  const vec3 c(2.5f, 2.5f, 2.5f);
  bool shallow = false;
  for (u32 i = 0; i < static_cast<u32>(f.nodes().size()); ++i) {
    const FieldNode& n = f.nodes()[i];
    if (!n.isLeaf() || n.hasBrick() || int(n.depth) >= f.brickDepth()) continue;
    vec3 lo, hi;
    f.nodeBounds(i, lo, hi);
    shallow |= hlslpp::all(lo <= c) && hlslpp::all(c <= hi);
  }
  ASSERT_TRUE(shallow) << "stroke does not land in a shallow homogeneous leaf, proves nothing";

  BrickMesher m;
  m.rebuild(f);
  const u32 bricks = f.liveBricks();
  const auto before = canonical(m.mesh());

  const Stroke s = sphereStroke(true, c, 0.4f);
  f.applyStroke(s);
  m.update(f, s.aabbLo(), s.aabbHi());
  for (const FieldNode& n : f.nodes()) {
    if (n.hasBrick()) EXPECT_EQ(int(n.depth), f.brickDepth());
  }
  EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  EXPECT_EQ(m.stats().openLoops, 0u);
  EXPECT_NE(canonical(m.mesh()), before);

  const auto region = f.undo();
  ASSERT_TRUE(region.has_value());
  m.update(f, region->lo, region->hi);
  EXPECT_EQ(f.liveBricks(), bricks);
  EXPECT_EQ(canonical(m.mesh()), before);
}

// This used to record a limitation -- a brush finer than the LOD cell opening
// holes -- and it turned out to be the same collapse bug, not anything about
// LOD. Coarse levels lose detail, as they must, but they stay closed.
TEST(CmsLod, CoarseLevelsStayWatertightUnderSculpting) {
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3);
  BrickMesher coarse;
  coarse.setUniformLevel(2); // cells two fine cells wide
  coarse.rebuild(f);
  ASSERT_EQ(unbalancedEdges(coarse.mesh()), 0);

  std::mt19937 rng(77);
  std::uniform_real_distribution<float> U(-1.5f, 1.5f);
  for (int k = 0; k < 10; ++k) {
    const Stroke s = sphereStroke(k % 3 == 0, vec3(U(rng), U(rng), U(rng)), 0.5f);
    f.applyStroke(s);
    coarse.update(f, s.aabbLo(), s.aabbHi());
    ASSERT_EQ(unbalancedEdges(coarse.mesh()), 0) << "hole after stroke " << k;
  }
}

// ---------------------------------------------------------------------------
// Adaptive octree read from the store
// ---------------------------------------------------------------------------

namespace {

// Interior edges whose two triangles face (nearly) opposite ways: a fin. The
// mesh stays closed through a fold, so unbalancedEdges cannot see one. Slivers
// are left out; their facing is rounding.
int foldedEdges(const ShadedMesh& m, const vec3& lo, const vec3& hi, float minArea) {
  const auto key = [](const vec3& p) {
    return (i64(std::llround(p.x * 65536.0f)) * 40961ll
          + i64(std::llround(p.y * 65536.0f))) * 40963ll
          + i64(std::llround(p.z * 65536.0f));
  };
  const auto& pos = m.positions;
  const auto unitNormal = [&](u32 t) {
    const vec3 n = hlslpp::cross(pos[t + 1] - pos[t], pos[t + 2] - pos[t]);
    const float l = hlslpp::length(n);
    return l > 2.0f * minArea ? n / l : vec3(0.0f);
  };
  ankerl::unordered_dense::map<std::pair<i64, i64>, std::vector<u32>> byEdge;
  for (u32 t = 0; t + 2 < pos.size(); t += 3) {
    const vec3 c = (pos[t] + pos[t + 1] + pos[t + 2]) / 3.0f;
    if (hlslpp::any(c < lo) || hlslpp::any(c > hi)) continue;
    for (int e = 0; e < 3; ++e) {
      const i64 a = key(pos[t + e]), b = key(pos[t + (e + 1) % 3]);
      if (a != b) byEdge[{std::min(a, b), std::max(a, b)}].push_back(t);
    }
  }
  int folds = 0;
  for (const auto& [edge, tris] : byEdge) {
    if (tris.size() != 2) continue;
    const vec3 na = unitNormal(tris[0]), nb = unitNormal(tris[1]);
    if (hlslpp::any(na != vec3(0.0f)) && hlslpp::any(nb != vec3(0.0f)) && float(hlslpp::dot(na, nb)) < -0.9f) ++folds;
  }
  return folds;
}

Stroke boxStroke(bool add, vec3 c, float half) {
  Stroke s;
  s.add = add;
  s.isBox = true;
  s.box.center = c;
  s.box.half = vec3(half);
  return s;
}

// First height above the ground at (x, z).
float groundHeight(const BrickField& f, float x, float z) {
  float y = f.domainLo();
  while (y < -f.domainLo() && f.sample(vec3(x, y, z)) < 0.0f) y += 0.25f;
  return y;
}

} // namespace

// Gently sloped ground lies almost in the horizontal lattice faces. The in-plane
// part of a crossing normal there is short and noisy, and two of them used to
// meet in a face "feature" well off the contour -- thousands of folded fans on
// an untouched terrain.
TEST(CmsBrickMesh, FlatGroundDoesNotFold) {
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  BrickMesher m;
  m.rebuild(f);
  const float cell = f.cellSize();
  const vec3 inner(-f.domainLo() - 2.0f * cell); // the domain walls cut the terrain open
  const int folds = foldedEdges(m.mesh(), -inner, inner, 0.01f * cell * cell);
  EXPECT_LT(folds, int(m.stats().tris / 2000)) << "of " << m.stats().tris << " triangles";
}

// The fins reported along the base of a box sunk into terrain: an axis-aligned
// wall meets gentle ground in a crease a few degrees off a lattice plane, which
// the clamp-and-project feature point never converged on, and a box corner
// meeting the ground just below a cell's floor, which no point in that cell can
// hold without folding.
TEST(CmsBrickMesh, BoxSunkIntoTerrainGrowsNoFins) {
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 5);
  BrickMesher m;
  m.rebuild(f);
  const float cell = f.cellSize();
  std::mt19937 rng(7);
  std::uniform_real_distribution<float> U(-150.0f, 150.0f);
  std::uniform_real_distribution<float> H(3.0f, 14.0f);
  std::uniform_real_distribution<float> D(-0.7f, 0.7f);
  int folds = 0;
  for (int k = 0; k < 16; ++k) {
    const float x = U(rng), z = U(rng), half = H(rng);
    const vec3 c(x, groundHeight(f, x, z) + D(rng) * half, z);
    // Nudged off the lattice as the app does.
    const Stroke s = boxStroke(k % 4 != 3, c + cell * 1e-3f * vec3(1.0f, 0.618034f, 0.381966f), half);
    const vec3 lo = s.aabbLo() - vec3(2.0f * cell), hi = s.aabbHi() + vec3(2.0f * cell);
    f.applyStroke(s);
    m.update(f, s.aabbLo(), s.aabbHi());
    folds += foldedEdges(m.mesh(), lo, hi, 0.01f * cell * cell);
  }
  EXPECT_LE(folds, 4);
  EXPECT_EQ(m.stats().openLoops, 674u) << "only the domain walls are open";
}

// A crossing's normal is the field's gradient: it points out of the solid. A
// subtract leaves max(d, -brush), so on the brush's surface that is minus the
// brush's gradient; the brush's own gradient was stored, and every carved
// surface came out with inward normals. Checked against the corner values:
// along an edge with a crossing the field rises toward the outside.
TEST(CmsField, StrokeNormalsPointOutOfTheSolid) {
  for (bool add : {false, true}) {
    BrickField f;
    f.bake(Scene::Combo, 3.0f, 3);
    const Stroke s = sphereStroke(add, vec3(0.2f, 2.5f, -0.6f), 1.0f);
    f.applyStroke(s);
    const ivec3 lo = ivec3(hlslpp::floor((s.aabbLo() - vec3(f.domainLo())) / f.cellSize()));
    const ivec3 hi = ivec3(hlslpp::ceil((s.aabbHi() - vec3(f.domainLo())) / f.cellSize()));
    int checked = 0, inward = 0;
    for (int a = 0; a < 3; ++a)
      for (int z = lo.z; z <= hi.z; ++z)
        for (int y = lo.y; y <= hi.y; ++y)
          for (int x = lo.x; x <= hi.x; ++x) {
            const ivec3 g(x, y, z);
            ivec3 g1 = g;
            g1[a] += 1;
            vec3 p, n;
            if (!f.crossing(a, g, p, n)) continue;
            ++checked;
            inward += (n[a] > 0.0f) != (f.cornerValue(g1) > f.cornerValue(g));
          }
    EXPECT_GT(checked, 100) << (add ? "add" : "subtract");
    EXPECT_EQ(inward, 0) << (add ? "add" : "subtract") << ", of " << checked;
  }
}

// The cavity a sphere carves into a flat face, at random spots and sizes. Its
// rim had fins from two causes: the inward normals above, which confused the
// fold guard, and cells where the cavity bites a small pocket off a corner,
// so the ring is not star-shaped around either the QEF point or the mass
// point. A crease corner of the ring itself sits in the pocket and fans
// cleanly; the guard now tries those too.
TEST(CmsBrickMesh, CavityRimsDoNotFold) {
  std::mt19937 rng(3);
  std::uniform_real_distribution<float> U(-1.2f, 1.2f);
  std::uniform_real_distribution<float> R(0.4f, 1.1f);
  for (int k = 0; k < 24; ++k) {
    BrickField f;
    f.bake(Scene::Combo, 3.0f, 3);
    BrickMesher m;
    m.rebuild(f);
    const float cell = f.cellSize();
    const vec3 c = vec3(U(rng), 2.5f + 0.3f * U(rng), U(rng) - 1.0f)
                 + cell * 1e-3f * vec3(1.0f, 0.618034f, 0.381966f); // off the lattice, as the app does
    const Stroke s = sphereStroke(false, c, R(rng));
    f.applyStroke(s);
    m.update(f, s.aabbLo(), s.aabbHi());
    EXPECT_EQ(foldedEdges(m.mesh(), s.aabbLo() - vec3(cell), s.aabbHi() + vec3(cell), 0.01f * cell * cell), 0)
      << "cavity " << k;
    EXPECT_EQ(unbalancedEdges(m.mesh()), 0) << "cavity " << k;
  }
}


namespace {
std::string snapshot(const BrickField& f) {
  std::ostringstream out(std::ios::binary);
  f.save(out);
  return out.str();
}
BrickField restored(const std::string& bytes) {
  std::istringstream in(bytes, std::ios::binary);
  BrickField f;
  f.load(in);
  return f;
}
} // namespace

TEST(CmsFieldIo, GeneratedPagesAreIndependentlyAddressable) {
  BrickField f;
  f.generate(Scene::Sphere, 3, kMaxBrickDepth);
  std::istringstream empty(snapshot(f));
  const SnapshotIndex bare(empty);
  EXPECT_TRUE(bare.pages().empty());
  EXPECT_FALSE(bare.pageFor(LatticeIndex(0)));

  auto brush = sphereStroke(false, vec3(0, 0, 2), 0.85f);
  brush.material = 3;
  brush.targetDepth = 4;
  f.applyStroke(brush);
  brush.targetDepth = 5;
  brush.sphere.radius = 0.25f;
  brush.add = true;
  f.applyStroke(brush);

  // Opening a snapshot must not fetch even a single payload byte.
  struct CountingBuffer : std::stringbuf {
    using std::stringbuf::stringbuf;
    std::streamsize bytes = 0;
    std::streamsize xsgetn(char* dst, std::streamsize n) override {
      bytes += n;
      return std::stringbuf::xsgetn(dst, n);
    }
  } buf(snapshot(f));
  std::istream in(&buf);
  const SnapshotIndex index(in);
  ASSERT_GE(index.pages().size(), 2u);
  std::streamsize payload = 0;
  for (const auto& p : index.pages()) payload += p.storedBytes;
  for (const auto& p : index.derivedPages()) payload += p.storedBytes;
  EXPECT_EQ(buf.bytes, std::streamsize(buf.str().size()) - payload);
  EXPECT_EQ(index.edits().size(), f.nodes()[0].editsBelow);
  EXPECT_EQ(index.identity(), *f.sourceIdentity());
  EXPECT_EQ(index.depth(), kMaxBrickDepth);
  EXPECT_FALSE(index.pageFor(LatticeIndex(-1)));
  EXPECT_FALSE(index.pageFor(LatticeIndex(i64(1) << kMaxBrickDepth)));
  size_t visited = 0;
  for (size_t i = index.pages().size(); i-- > 0;) {
    const auto& p = index.pages()[i];
    EXPECT_LE(p.decodedBytes, 65536u);
    EXPECT_LT(p.storedBytes, p.decodedBytes);
    buf.bytes = 0;
    auto bricks = index.readPage(in, i);
    EXPECT_EQ(buf.bytes, p.storedBytes);
    for (const auto& b : bricks) {
      const i64 span = i64(1) << (index.depth() - b.depth);
      EXPECT_EQ(index.pageFor(b.index * span), i);
      EXPECT_EQ(index.pageFor(b.index * span + LatticeIndex(span - 1)), i);
      // The index is exact: a neighbour outside every edit has no page,
      // even when it falls inside this page's Morton range.
      for (int k = 1; k < 8; ++k) {
        const auto next = (b.index + cornerOffset(k)) * span;
        if (!next.inside(i64(1) << index.depth())) continue;
        bool covered = false;
        for (const auto& e : index.edits()) {
          const int shift = index.depth() - e.depth;
          covered |= (next.x >> shift) == e.index.x && (next.y >> shift) == e.index.y &&
                     (next.z >> shift) == e.index.z;
        }
        EXPECT_EQ(index.find(next).has_value(), covered);
      }
      u32 node = 0;
      for (int bit = b.depth - 1; bit >= 0; --bit) {
        ASSERT_FALSE(f.nodes()[node].isLeaf());
        node = f.nodes()[node].child0 + b.index.octant(bit);
      }
      ASSERT_TRUE(f.nodes()[node].edited);
      const auto& original = f.bricks()[f.nodes()[node].brick];
      EXPECT_EQ(original.corner, b.data.corner);
      EXPECT_EQ(original.edge.mask(), b.data.edge.mask());
      ASSERT_EQ(original.edge.size(), b.data.edge.size());
      if (original.edge.size()) {
        EXPECT_EQ(0, std::memcmp(original.edge.records().data(), b.data.edge.records().data(),
                                 original.edge.size() * sizeof(HermiteEdge)));
      }
      for (u32 k = 0; k < kBrickVol; ++k) ASSERT_EQ(original.material(k), b.data.material(k));
      ++visited;
    }
  }
  EXPECT_EQ(visited, f.nodes()[0].editsBelow);
}

TEST(CmsFieldIo, CorruptPageIsIsolatedAndFullLoadIsTransactional) {
  BrickField f;
  f.generate(Scene::Sphere, 3, 8);
  auto brush = sphereStroke(false, vec3(0, 0, 2), 0.9f);
  brush.targetDepth = 4;
  f.applyStroke(brush);
  const auto good = snapshot(f);
  std::istringstream in(good);
  const SnapshotIndex index(in);
  ASSERT_GE(index.pages().size(), 2u);
  auto damaged = good;
  damaged[index.pages().back().offset] ^= 1;
  std::istringstream partial(damaged);
  SnapshotIndex opened(partial);
  EXPECT_NO_THROW(opened.readPage(partial, 0));
  EXPECT_THROW(opened.readPage(partial, opened.pages().size() - 1), std::runtime_error);

  BrickField other;
  other.generate(Scene::Planet, 16384, 13);
  const auto before = snapshot(other);
  auto rejects = [&](std::string bytes) {
    std::istringstream broken(bytes);
    EXPECT_THROW(other.load(broken), std::runtime_error);
    EXPECT_EQ(snapshot(other), before);
  };
  rejects(damaged);
  rejects(good.substr(0, good.size() - 1));
  // Bytes past the published end are an interrupted append, not damage.
  {
    std::istringstream tail(good + "junk");
    BrickField appended;
    appended.load(tail);
    EXPECT_EQ(snapshot(appended), good);
  }
  for (size_t pos : {size_t(8), good.size() - 9, good.size() - 1}) {
    damaged = good;
    damaged[pos] ^= 1;
    rejects(damaged);
  }
}


// A loaded field is the saved one: every corner, every crossing the mesher can
// read, the same mesh at full detail and under the adaptive cut, and the same
// response to the next stroke.
TEST(CmsFieldIo, RoundTripIsExact) {
  for (Scene sc : {Scene::Combo, Scene::Terrain}) {
    const float extent = sc == Scene::Terrain ? 256.0f : 3.0f;
    BrickField f;
    f.generate(sc, extent, 3);
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> U(-0.5f * extent, 0.5f * extent);
    for (int k = 0; k < 6; ++k) {
      vec3 c(U(rng), U(rng), U(rng));
      if (sc == Scene::Terrain) c.y = U(rng) * 0.05f;
      auto s = sphereStroke(k % 2 == 0, c, 0.15f * extent);
      s.targetDepth = k % 3 + 1;
      s.material = u8(k % 5);
      f.applyStroke(s);
    }
    const std::string bytes = snapshot(f);
    BrickField g = restored(bytes);
    std::printf("%s: %zu bytes on disk, %zu in memory, %u bricks\n", sceneName(sc), bytes.size(), f.bytes(), f.liveBricks());

    EXPECT_EQ(g.extent(), f.extent());
    EXPECT_EQ(g.brickDepth(), f.brickDepth());
    EXPECT_EQ(g.nodes()[0].editsBelow, f.nodes()[0].editsBelow);
    EXPECT_EQ(g.editCount(), 0u);
    const int n = f.cellsPerSide();
    int corners = 0, crossings = 0;
    for (int z = 0; z <= n; ++z)
      for (int y = 0; y <= n; ++y)
        for (int x = 0; x <= n; ++x) {
          const ivec3 c(x, y, z);
          corners += f.cornerValue(c) != g.cornerValue(c) || f.cornerMaterial(c) != g.cornerMaterial(c);
          for (int a = 0; a < 3; ++a) {
            vec3 p0, n0, p1, n1;
            const bool h0 = f.crossing(a, c, p0, n0), h1 = g.crossing(a, c, p1, n1);
            crossings += h0 != h1 || (h0 && (hlslpp::any(p0 != p1) || hlslpp::any(n0 != n1)));
          }
        }
    EXPECT_EQ(corners, 0) << sceneName(sc);
    EXPECT_EQ(crossings, 0) << sceneName(sc);

    for (int level : {-1, 1}) {
      BrickMesher a, b;
      a.setUniformLevel(level);
      b.setUniformLevel(level);
      a.rebuild(f);
      b.rebuild(g);
      EXPECT_GT(a.stats().tris, 0u);
      EXPECT_EQ(canonical(a.mesh()), canonical(b.mesh())) << sceneName(sc) << " level " << level;
    }

    // Sculpting carries on as if nothing happened. (The occupancy masks and
    // subtree counts are rebuilt on load; a wrong one would show here.)
    const Stroke s = sphereStroke(false, vec3(0.1f, 0.0f, 0.2f) * extent, 0.2f * extent);
    f.applyStroke(s);
    g.applyStroke(s);
    BrickMesher a, b;
    a.rebuild(f);
    b.rebuild(g);
    EXPECT_EQ(canonical(a.mesh()), canonical(b.mesh())) << sceneName(sc) << " after a stroke";
    EXPECT_EQ(snapshot(f), snapshot(g)) << sceneName(sc) << " after a stroke";
  }
}

TEST(CmsFieldIo, BadInputThrowsAndLeavesTheFieldAlone) {
  BrickField f;
  f.generate(Scene::Sphere, 3.0f, 2);
  f.applyStroke(sphereStroke(false, vec3(0, 0, 2), 0.5f));
  const std::string good = snapshot(f);

  BrickField g;
  g.generate(Scene::Torus, 3.0f, 2);
  g.applyStroke(sphereStroke(true, vec3(2, 0, 0), 0.5f));
  const std::string before = snapshot(g);
  const auto rejects = [&](std::string bytes, const char* what) {
    std::istringstream in(bytes, std::ios::binary);
    EXPECT_THROW(g.load(in), std::runtime_error) << what;
    EXPECT_EQ(snapshot(g), before) << what;
  };
  rejects(good.substr(0, good.size() / 2), "truncated");
  rejects("", "empty");
  std::string flipped = good;
  flipped[flipped.size() / 2] ^= 0x10;
  rejects(flipped, "a flipped bit");
  std::string magic = good;
  magic[0] = 'X';
  rejects(magic, "wrong magic");
  // Earlier revisions are reported, never migrated.
  for (char version : {1, 2, 3, 4, 6}) {
    std::string old = good;
    old[4] = version;
    std::istringstream in(old, std::ios::binary);
    try {
      g.load(in);
      ADD_FAILURE() << "loaded version " << int(version);
    } catch (const std::runtime_error& e) {
      EXPECT_NE(std::string(e.what()).find("unsupported version " + std::to_string(version)), std::string::npos)
        << e.what();
    }
    EXPECT_EQ(snapshot(g), before);
  }
  // The header, including the recipe ID, is covered by the index checksum.
  std::string unknown = good;
  unknown[40] ^= 1;
  std::istringstream in(unknown, std::ios::binary);
  EXPECT_THROW(g.load(in), std::runtime_error);
  EXPECT_EQ(snapshot(g), before);
  BrickField baked;
  baked.bake(Scene::Sphere, 3.0f, 2);
  std::ostringstream none;
  EXPECT_THROW(baked.save(none), std::logic_error);
  EXPECT_TRUE(none.str().empty());
}

TEST(CmsGenerated, DerivedEdgesKeepFirstCrossingAndCountHiddenDetail) {
  BrickField f;
  f.generate(Scene::Sphere, 4, 12);
  auto s = sphereStroke(false, vec3(0.375f, 0, 0), 0.125f);
  s.targetDepth = 6;
  f.applyStroke(s);
  const auto origin = f.cellIndexOf(vec3(0));
  const i64 coarse = f.brickStride(0);
  vec3 p, n;
  int count = 0;
  for (int pass = 0; pass < 2; ++pass) {
    EXPECT_FALSE(f.crossingAtStride(0, origin, coarse, p, n, &count));
    EXPECT_EQ(count, 2);
    EXPECT_GT(f.hiddenDetail(0, origin, coarse), 0);
    BrickMesher m;
    m.setUniformLevel(0);
    m.rebuild(f);
  }
  s.sphere = {vec3(0.95f, 0, 0), 0.125f};
  f.applyStroke(s);
  BrickMesher m;
  m.setUniformLevel(0);
  m.rebuild(f);
  ASSERT_TRUE(f.crossingAtStride(0, origin, coarse, p, n, &count));
  EXPECT_EQ(count, 3);
  EXPECT_NEAR(p.x, 0.25f, 0.0001f);
  EXPECT_GT(n.x, 0.99f);
}

TEST(CmsGenerated, RayCannotSkipAnAdditionAndPaintSurvivesLoad) {
  BrickField f;
  f.generate(Scene::Sphere, 8, 10);
  auto s = sphereStroke(true, vec3(0, 0, 6), 0.25f);
  f.applyStroke(s);
  const auto hit = f.raycast(vec3(0, 0, 10), vec3(0, 0, -1));
  ASSERT_TRUE(hit);
  EXPECT_NEAR(hit->z, 6.25f, 0.005f);
  const auto before = snapshot(f);
  s.paintOnly = true;
  s.material = 4;
  f.applyStroke(s);
  const auto g = f.cellIndexOf(s.sphere.center);
  EXPECT_EQ(restored(snapshot(f)).cornerMaterial(g), 4);
  EXPECT_TRUE(f.undo());
  EXPECT_EQ(snapshot(f), before);
}

TEST(CmsGenerated, TerrainEditsMatchFreshCutAfterLoadAndViewChange) {
  BrickField f;
  f.generate(Scene::Terrain, 128, 7);
  BrickMesher m;
  const LodView view{vec3(-15, 12, 0), 200, 12};
  m.setView(view);
  m.rebuild(f);
  for (const int depth : {3, 6, 4}) {
    Stroke s = sphereStroke(depth == 6, vec3(-10, 0, 0), depth == 6 ? 2 : 9);
    s.targetDepth = depth;
    f.applyStroke(s);
    m.update(f, s.aabbLo(), s.aabbHi());
    EXPECT_EQ(interiorOpenEdges(m.mesh(), f.extent(), 16), 0);
    auto copy = restored(snapshot(f));
    BrickMesher fresh;
    fresh.setView(view);
    fresh.rebuild(copy);
    EXPECT_EQ(canonical(m.mesh()), canonical(fresh.mesh()));
    const auto bytes = snapshot(f);
    m.setView(LodView{vec3(-200, 500, 0), 200, 12});
    m.refreshView(f);
    EXPECT_EQ(bytes, snapshot(f));
    m.setView(view);
    m.refreshView(f);
    EXPECT_EQ(canonical(m.mesh()), canonical(fresh.mesh()));
  }
}

TEST(CmsGenerated, CApiEditsSaveAndLoadWithoutRequestingFullDepth) {
  auto* vol = lf_cms_create();
  lf_cms_generate(vol, LF_CMS_SCENE_SPHERE, 3, 12, 0, 0, 2.3f, 200, 12, nullptr, nullptr, 0);
  lf_cms_apply_sphere(vol, 0, 0, 2, 0.25f, 0, 1, 0);
  lf_cms_apply_box(vol, 0, 0, 2, 0.15f, 0.15f, 0.15f, nullptr, 1, 2, 0);
  LFCmsStats edited{};
  lf_cms_stats(vol, &edited);
  EXPECT_EQ(edited.edit_count, 2u);
  EXPECT_EQ(edited.open_loops, 0u);
  char path[] = "/tmp/cms-generated-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  char error[256] = {};
  EXPECT_EQ(lf_cms_save(vol, path, error, sizeof error), 0) << error;
  lf_cms_destroy(vol);
  vol = lf_cms_create();
  lf_cms_set_edit_cache_budget(vol, 0);
  EXPECT_EQ(lf_cms_load(vol, path, error, sizeof error), 0) << error;
  // Saving over the backing path must preserve unloaded pages on both handles.
  EXPECT_EQ(lf_cms_save(vol, path, error, sizeof error), 0) << error;
  BrickField saved;
  saved.loadFile(path);
  EXPECT_TRUE(saved.hasEdits());
  LFCmsCacheStats cache{};
  lf_cms_cache_stats(vol, &cache);
  EXPECT_EQ(cache.edit_budget_bytes, 0u);
  EXPECT_GT(cache.page_reads, 0u);
  std::remove(path);
  EXPECT_TRUE(lf_cms_is_generated(vol));
  lf_cms_refresh_view(vol, 0, 0, 2.3f, 200, 12);
  LFCmsStats loaded{};
  lf_cms_stats(vol, &loaded);
  EXPECT_EQ(loaded.edit_count, 0u);
  EXPECT_EQ(loaded.triangles, edited.triangles);
  EXPECT_LT(loaded.live_bricks, 5000u);
  lf_cms_apply_sphere(vol, 0, 0, 2, 0.25f, 0, 3, 1);
  EXPECT_EQ(lf_cms_undo(vol), 1);
  lf_cms_destroy(vol);
}

namespace {
// Baked fields have no snapshot. Compare their whole tree and every brick.
std::string bakedState(const BrickField& f) {
  // Walk the live tree, as the retired baked snapshot did. Undo can leave
  // recycled entries in the node array that the tree no longer reaches.
  std::string out;
  const auto put = [&](const void* p, size_t n) { out.append(static_cast<const char*>(p), n); };
  const auto walk = [&](auto&& self, u32 i) -> void {
    const auto& n = f.nodes()[i];
    if (!n.isLeaf()) {
      out.push_back('i');
      for (u32 k = 0; k < 8; ++k) self(self, n.child0 + k);
    } else if (!n.hasBrick()) {
      out.push_back('u');
      put(&n.uniform, 1);
    } else {
      out.push_back('b');
      const auto& b = f.bricks()[n.brick];
      put(b.corner.data(), b.corner.size());
      put(b.edge.mask().data(), sizeof(b.edge.mask()));
      put(b.edge.records().data(), b.edge.size() * sizeof(HermiteEdge));
      for (u32 k = 0; k < kBrickVol; ++k) out.push_back(char(b.material(k)));
    }
  };
  if (!f.empty()) walk(walk, 0);
  return out;
}
} // namespace

TEST(CmsBrickCache, OnlyLiveCrossingsSurviveSculptAndUndo) {
  BrickField f;
  f.bake(Scene::Sphere, 3, 3);
  const auto before = bakedState(f);
  const auto check = [&] {
    size_t total = 0;
    for (const auto& n : f.nodes()) {
      if (!n.hasBrick()) continue;
      const auto& b = f.bricks()[n.brick];
      total += b.bytes();
      size_t count = 0;
      for (u32 z = 0; z < kBrickCells; ++z)
        for (u32 y = 0; y < kBrickCells; ++y)
          for (u32 x = 0; x < kBrickCells; ++x) {
            const auto p = n.index * kBrickCells + LatticeIndex(x, y, z);
            for (int a = 0; a < 3; ++a) {
              auto q = p;
              ++q[a];
              if ((f.cornerValue(p) < 0) != (f.cornerValue(q) < 0)) ++count;
            }
          }
      ASSERT_EQ(count, b.edge.size());
    }
    const size_t dense = f.liveBricks() * (16 + kBrickVol + 3 * kBrickVol * sizeof(HermiteEdge));
    EXPECT_LT(5 * total, dense);
  };
  check();
  f.applyStroke(sphereStroke(false, vec3(0, 0, 2), 0.5f));
  check();
  ASSERT_TRUE(f.undo());
  check();
  EXPECT_EQ(bakedState(f), before);
}

TEST(CmsBrickCache, TrimmingPrefersTheMostRecentlyVisitedLevels) {
  BrickField f;
  f.generate(Scene::Sphere, 3, 8);
  BrickCut cut;
  for (int d : {0, 1, 2, 0}) {
    cut.setUniformLevel(d);
    cut.recut(f);
  }
  size_t oldest = 0;
  for (const auto& n : f.nodes())
    if (n.depth == 1 && n.hasBrick()) oldest += f.bricks()[n.brick].bytes();
  ASSERT_GT(oldest, 0u);
  const auto full = f.cacheStats();
  f.setCacheBudget(full.residentBytes - oldest);
  EXPECT_EQ(f.cacheStats().residentBytes, full.residentBytes - oldest);
  for (const auto& n : f.nodes()) {
    if (n.depth == 1) { EXPECT_FALSE(n.hasBrick()); }
  }
  EXPECT_TRUE(f.nodes()[0].hasBrick());
  EXPECT_GT(f.liveBricks(), 1u);
  f.setCacheBudget(0);
  EXPECT_EQ(f.liveBricks(), 1u);
  EXPECT_EQ(f.cacheStats().residentBytes, full.pinnedBytes);
}

TEST(CmsBrickCache, ScriptedTerrainFlightStaysWithinBudget) {
  BrickField f;
  constexpr size_t budget = 12u << 20;
  f.setCacheBudget(budget);
  f.generate(Scene::Terrain, 256, 8);
  BrickCut cut;
  for (int k = 0; k <= 12; ++k) {
    const float x = k == 12 ? -180.f : -180.f + k * 32;
    SCOPED_TRACE(x);
    cut.setView(LodView{vec3(x, 20, -150), 480, 12});
    cut.recut(f);
    const auto stats = f.cacheStats();
    EXPECT_EQ(stats.budgetBytes, budget);
    EXPECT_GT(stats.pinnedBytes, 0u);
    EXPECT_LE(stats.pinnedBytes, stats.residentBytes);
    EXPECT_LE(stats.residentBytes, budget);
    EXPECT_EQ(f.nodes()[0].bricksBelow, f.liveBricks());
    size_t bytes = 0;
    for (const auto& b : f.bricks()) {
      bytes += b.bytes();
      ASSERT_LT(b.owner, f.nodes().size());
      ASSERT_EQ(&b, &f.bricks()[f.nodes()[b.owner].brick]);
    }
    EXPECT_EQ(bytes, stats.residentBytes);
    // Old paths must be recycled, too. Without recycling this flight
    // leaves over 92,000 nodes in the field.
    EXPECT_LT(f.nodes().size(), 55000u);
  }
  EXPECT_GT(f.cacheStats().evictions, 20000u);
}

TEST(CmsBrickCache, EvictionPreservesEditsSnapshotsAndUndo) {
  BrickField f;
  f.generate(Scene::Sphere, 3, 8);
  f.setCacheBudget(0);
  BrickMesher m;
  const LodView near{vec3(0, 0, 2.3f), 240, 12};
  const LodView far{vec3(0, 0, 100), 240, 12};
  m.setView(near);
  m.rebuild(f);
  const auto original = canonical(m.mesh());
  auto s = sphereStroke(false, vec3(0, 0, 2), 0.4f);
  s.material = 3;
  f.applyStroke(s);
  m.update(f, s.aabbLo(), s.aabbHi());
  const auto sculpted = canonical(m.mesh());
  const auto bytes = snapshot(f);
  const auto fine = sphereStroke(true, vec3(0, 0, 1.63f), 0.125f);
  f.applyStroke(fine);
  m.update(f, fine.aabbLo(), fine.aabbHi());
  const auto edited = snapshot(f);
  const auto fineMesh = canonical(m.mesh());
  for (const auto& v : {far, near, far, near}) {
    m.setView(v);
    m.refreshView(f);
    const auto stats = f.cacheStats();
    EXPECT_EQ(stats.residentBytes, stats.pinnedBytes);
    EXPECT_GT(stats.editedBytes, 0u);
    EXPECT_EQ(snapshot(f), edited);
    EXPECT_EQ(unbalancedEdges(m.mesh()), 0);
  }
  EXPECT_GT(f.cacheStats().evictions, 0u);
  EXPECT_EQ(canonical(m.mesh()), fineMesh);
  auto bounds = f.undo();
  ASSERT_TRUE(bounds);
  m.update(f, bounds->lo, bounds->hi);
  EXPECT_EQ(snapshot(f), bytes);
  EXPECT_EQ(canonical(m.mesh()), sculpted);
  bounds = f.undo();
  ASSERT_TRUE(bounds);
  m.update(f, bounds->lo, bounds->hi);
  EXPECT_EQ(canonical(m.mesh()), original);
}

TEST(CmsBrickCache, FilePagesReloadAcrossCutsEditsAndUndo) {
  BrickField resident;
  resident.generate(Scene::Sphere, 3, 9);
  Stroke carve = sphereStroke(false, vec3(0, 0, 2), 0.85f);
  carve.material = 3;
  carve.targetDepth = 4;
  resident.applyStroke(carve);
  const auto original = snapshot(resident);
  char path[] = "/tmp/cms-paged-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  {
    std::ofstream file(path, std::ios::binary);
    resident.save(file);
  }
  BrickField paged;
  paged.setEditCacheBudget(128 * 1024);
  paged.loadFile(path);
  std::remove(path); // Future reads must use the open file.
  EXPECT_TRUE(paged.hasEdits());
  EXPECT_EQ(paged.nodes()[0].editsBelow, resident.nodes()[0].editsBelow);
  EXPECT_EQ(paged.liveBricks(), 0u);
  EXPECT_EQ(paged.cacheStats().editedBytes, 0u);
  EXPECT_EQ(paged.cacheStats().editBudgetBytes, 128 * 1024u);

  const auto point = vec3(0.1f, 0, 1.65f);
  EXPECT_FLOAT_EQ(paged.sample(point), resident.sample(point));
  const auto cell = paged.cellIndexOf(point);
  EXPECT_EQ(paged.cornerMaterial(cell), 3);
  const auto hit = paged.raycast(vec3(0, 0, 4), vec3(0, 0, -1));
  const auto expected = resident.raycast(vec3(0, 0, 4), vec3(0, 0, -1));
  ASSERT_TRUE(hit && expected);
  EXPECT_TRUE(hlslpp::all(*hit == *expected));
  EXPECT_EQ(snapshot(paged), original);
  const auto reads = paged.cacheStats().pageReads;
  EXPECT_GT(reads, 1u);
  EXPECT_GT(paged.cacheStats().pageEvictions, 0u);

  const LodView near{vec3(0, 0, 2.3f), 200, 12};
  const LodView far{vec3(0, 0, 100), 200, 12};
  BrickMesher cpu;
  paged.setCacheBudget(0);
  paged.setEditCacheBudget(0);
  const auto compare = [&](LodView view) {
    BrickMesher reference;
    reference.setView(view);
    reference.rebuild(resident);
    cpu.setView(view);
    cpu.refreshView(paged);
    EXPECT_EQ(canonical(cpu.mesh()), canonical(reference.mesh()));
    EXPECT_EQ(unbalancedEdges(cpu.mesh()), 0);
    const auto stats = paged.cacheStats();
    EXPECT_EQ(stats.editedBytes, stats.pinnedEditBytes);
    EXPECT_EQ(stats.decodedPageBytes, 0u);
  };
  compare(near);
  EXPECT_GT(paged.cacheStats().pinnedEditBytes, 0u);
  compare(far);
  EXPECT_EQ(paged.cacheStats().pinnedEditBytes, 0u);
  compare(near);
  EXPECT_GT(paged.cacheStats().pageReads, reads);
  EXPECT_EQ(paged.cacheStats().spillWrites, 0u);
  compare(far);

  auto fine = sphereStroke(true, vec3(0, 0, 1.25f), 0.18f);
  fine.targetDepth = 5;
  fine.material = 4;
  for (auto* f : {&resident, &paged}) f->applyStroke(fine);
  EXPECT_GT(paged.cacheStats().spillWrites, 0u);
  EXPECT_EQ(snapshot(paged), snapshot(resident));
  cpu.update(paged, fine.aabbLo(), fine.aabbHi());
  compare(near);
  compare(far);
  auto bounds = paged.undo();
  ASSERT_TRUE(bounds);
  ASSERT_TRUE(resident.undo());
  EXPECT_EQ(snapshot(paged), original);
  cpu.update(paged, bounds->lo, bounds->hi);
  compare(near);
}

// 7C: a file carries the ancestors of its edits. From orbit a densely
// edited planet reads only those coarse pages, never the fine edits, and
// produces the mesh the resident field does. Edits and undo fall back to
// deriving the ancestors they touch, and a save writes the same bytes.
TEST(CmsBrickCache, OrbitReadsPersistedAncestorsInsteadOfFineEdits) {
  BrickField resident;
  resident.generate(Scene::Planet, 16384, 13);
  const auto top = resident.raycast(vec3(0, 30000, 0), vec3(0, -1, 0), 60000);
  ASSERT_TRUE(top);
  std::mt19937 rng(11);
  std::uniform_real_distribution<float> U(-1500.f, 1500.f);
  for (int k = 0; k < 160; ++k) {
    const vec3 probe(U(rng), 30000, U(rng));
    const auto hit = resident.raycast(probe, vec3(0, -1, 0), 60000);
    ASSERT_TRUE(hit);
    // Large overlapping strokes cover the coarse lattice an orbital cut
    // samples, the case that used to read every fine page beneath it.
    auto s = sphereStroke(k % 3 == 0, *hit, 40.0f + float(k % 4) * 10);
    s.targetDepth = 9 + k % 2;
    s.material = u8(k % 5);
    resident.applyStroke(s);
  }
  ASSERT_GT(resident.nodes()[0].editsBelow, 500u);
  const auto original = snapshot(resident);
  char path[] = "/tmp/cms-ancestors-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  {
    std::ofstream file(path, std::ios::binary);
    file << original;
  }
  std::ifstream probe(path, std::ios::binary);
  const SnapshotIndex index(probe);
  EXPECT_EQ(index.edits().size(), resident.nodes()[0].editsBelow);
  EXPECT_FALSE(index.derived().empty());

  BrickField paged;
  paged.setCacheBudget(0);
  paged.setEditCacheBudget(0);
  paged.loadFile(path);
  std::remove(path);
  const LodView orbit{vec3(0, 30000, 0), 480, 24};
  const LodView near{*top + vec3(30, 40, 0), 480, 12};
  BrickMesher cpu;
  const auto compare = [&](const LodView& view) {
    BrickMesher reference;
    reference.setView(view);
    reference.rebuild(resident);
    cpu.setView(view);
    cpu.refreshView(paged);
    ASSERT_GT(cpu.stats().tris, 0u);
    EXPECT_EQ(canonical(cpu.mesh()), canonical(reference.mesh()));
    EXPECT_EQ(cpu.stats().openLoops, 0u);
  };
  compare(orbit);
  std::printf("%zu edits in %zu pages, %zu ancestors in %zu pages, %zu bytes; orbit read %llu ancestor pages\n",
              index.edits().size(), index.pages().size(), index.derived().size(), index.derivedPages().size(),
              original.size(), (unsigned long long)paged.cacheStats().derivedPageReads);
  EXPECT_EQ(paged.cacheStats().pageReads, 0u) << "orbit read fine edit pages";
  EXPECT_GT(paged.cacheStats().derivedPageReads, 0u);
  EXPECT_LE(paged.cacheStats().derivedPageReads, index.derivedPages().size());

  compare(near);
  const auto fine = paged.cacheStats().pageReads;
  EXPECT_GT(fine, 0u);
  compare(orbit);
  EXPECT_EQ(paged.cacheStats().pageReads, fine) << "returning to orbit re-read fine pages";
  EXPECT_EQ(snapshot(paged), original);

  // A stroke retires the ancestors it reaches. Those are derived again from
  // the fine edits, the rest still come from the file.
  auto s = sphereStroke(false, *top, 9.0f);
  s.targetDepth = 12;
  for (auto* f : {&resident, &paged}) f->applyStroke(s);
  cpu.update(paged, s.aabbLo(), s.aabbHi());
  compare(orbit);
  compare(near);
  EXPECT_EQ(snapshot(paged), snapshot(resident));
  ASSERT_TRUE(paged.undo());
  ASSERT_TRUE(resident.undo());
  compare(orbit);
  EXPECT_EQ(snapshot(paged), original);
}

TEST(CmsBrickCache, DirtyEditsCanSpillBeforeTheFirstSave) {
  BrickField f;
  f.setEditCacheBudget(0);
  f.generate(Scene::Sphere, 3, 7);
  auto edit = sphereStroke(false, vec3(0, 0, 2), 0.4f);
  edit.material = 2;
  f.applyStroke(edit);
  const auto saved = snapshot(f);
  EXPECT_EQ(f.cacheStats().editedBytes, 0u);
  EXPECT_GT(f.cacheStats().spillWrites, 0u);
  for (int i = 0; i < 3; ++i) {
    edit.paintOnly = true;
    edit.material = 4;
    f.applyStroke(edit);
    EXPECT_EQ(f.cornerMaterial(f.cellIndexOf(edit.sphere.center)), 4);
    EXPECT_NE(snapshot(f), saved);
    ASSERT_TRUE(f.undo());
    EXPECT_EQ(snapshot(f), saved);
    EXPECT_EQ(f.cacheStats().editedBytes, 0u);
  }
  ASSERT_TRUE(f.undo());
  EXPECT_FALSE(f.hasEdits());
}
