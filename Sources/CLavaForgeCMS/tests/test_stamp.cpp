#include <algorithm>
#include <cmath>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/edit.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/stamp.hpp"

using namespace cms;

namespace {

struct TriMesh {
  std::vector<float> positions;
  std::vector<u32> indices;
  u32 add(vec3 p) {
    positions.insert(positions.end(), {float(p.x), float(p.y), float(p.z)});
    return u32(positions.size() / 3 - 1);
  }
  void tri(u32 a, u32 b, u32 c) { indices.insert(indices.end(), {a, b, c}); }
  SdfGrid bake(int resolution) const {
    return bakeStamp(positions.data(), positions.size() / 3,
                     indices.data(), indices.size(), resolution);
  }
};

// Twelve triangles wound counter-clockwise seen from outside, as Blender and
// glTF export them.
TriMesh boxMesh(vec3 c, vec3 h) {
  TriMesh m;
  for (int k = 0; k < 8; ++k)
    m.add(c + vec3((k & 1) ? h.x : -h.x, (k & 2) ? h.y : -h.y, (k & 4) ? h.z : -h.z));
  const u32 q[6][4] = {
    {0, 2, 3, 1}, {4, 5, 7, 6}, // -z, +z
    {0, 1, 5, 4}, {2, 6, 7, 3}, // -y, +y
    {0, 4, 6, 2}, {1, 3, 7, 5}, // -x, +x
  };
  for (const auto& f : q) {
    m.tri(f[0], f[1], f[2]);
    m.tri(f[0], f[2], f[3]);
  }
  return m;
}

// A UV sphere: `rings` bands pole to pole, `segments` around.
TriMesh sphereMesh(float r, int segments, int rings) {
  TriMesh m;
  const float pi = 3.14159265358979f;
  const u32 top = m.add(vec3(0.0f, r, 0.0f));
  for (int i = 1; i < rings; ++i) {
    const float th = pi * float(i) / float(rings);
    for (int j = 0; j < segments; ++j) {
      const float ph = 2.0f * pi * float(j) / float(segments);
      m.add(vec3(r * std::sin(th) * std::cos(ph), r * std::cos(th), r * std::sin(th) * std::sin(ph)));
    }
  }
  const u32 bottom = m.add(vec3(0.0f, -r, 0.0f));
  const auto ring = [&](int i, int j) { return u32(1 + (i - 1) * segments + (j % segments)); };
  for (int j = 0; j < segments; ++j) m.tri(top, ring(1, j + 1), ring(1, j));
  for (int i = 1; i + 1 < rings; ++i)
    for (int j = 0; j < segments; ++j) {
      m.tri(ring(i, j), ring(i, j + 1), ring(i + 1, j + 1));
      m.tri(ring(i, j), ring(i + 1, j + 1), ring(i + 1, j));
    }
  for (int j = 0; j < segments; ++j) m.tri(bottom, ring(rings - 1, j), ring(rings - 1, j + 1));
  return m;
}

vec3 samplePoint(const SdfGrid& g, int x, int y, int z) {
  return g.lo() + vec3(float(x), float(y), float(z)) * g.spacing();
}

// Rows are the rotated frame's axes, as BoxBrush and StampBrush store them.
mat3 rotation(vec3 axis, float angle) {
  axis = hlslpp::normalize(axis);
  const float c = std::cos(angle), s = std::sin(angle), t = 1.0f - c;
  const float x = axis.x, y = axis.y, z = axis.z;
  return mat3(vec3(t * x * x + c,     t * x * y - s * z, t * x * z + s * y),
              vec3(t * x * y + s * z, t * y * y + c,     t * y * z - s * x),
              vec3(t * x * z - s * y, t * y * z + s * x, t * z * z + c));
}

} // namespace

// A box is the hardest shape for the propagation (flat faces, sharp edges and
// corners), and its distance is known exactly. Its vertices also land exactly
// on grid lines along the longest side, which is where a ray parity test
// double-counts a crossing unless shared edges are tie-broken.
TEST(CmsStamp, BakedBoxIsItsDistanceField) {
  const vec3 c(0.1f, -0.2f, 0.05f), h(0.6f, 0.4f, 0.5f);
  const SdfGrid g = boxMesh(c, h).bake(48);
  ASSERT_FALSE(g.empty());
  const float step = g.spacing();
  float worst = 0.0f;
  int wrongSign = 0;
  for (int z = 0; z < int(g.dims().z); ++z)
    for (int y = 0; y < int(g.dims().y); ++y)
      for (int x = 0; x < int(g.dims().x); ++x) {
        const float want = sdf::box(samplePoint(g, x, y, z), c, h);
        const float got = g.at(x, y, z);
        worst = std::max(worst, std::abs(got - want));
        if (std::abs(want) > 1e-4f && (got < 0.0f) != (want < 0.0f)) ++wrongSign;
      }
  EXPECT_EQ(wrongSign, 0);
  EXPECT_LT(worst, 0.02f * step);

  // Between samples it is trilinear, which rounds the box's edges by less
  // than a cell.
  std::mt19937 rng(3);
  std::uniform_real_distribution<float> U(-1.0f, 1.0f);
  float between = 0.0f;
  for (int k = 0; k < 2000; ++k) {
    const vec3 p = c + vec3(U(rng), U(rng), U(rng)) * (h + vec3(2.0f * step));
    between = std::max(between, std::abs(g.sample(p) - sdf::box(p, c, h)));
  }
  EXPECT_LT(between, 0.5f * step);
}

TEST(CmsStamp, BakedSphereTracksTheSphere) {
  const int segments = 64, rings = 32;
  const SdfGrid g = sphereMesh(1.0f, segments, rings).bake(64);
  ASSERT_FALSE(g.empty());
  // The mesh is a polyhedron inside the sphere: off by at most its sag.
  const float sag = 1.0f - std::cos(3.14159265f / float(rings));
  float worst = 0.0f;
  int wrongSign = 0;
  for (int z = 0; z < int(g.dims().z); ++z)
    for (int y = 0; y < int(g.dims().y); ++y)
      for (int x = 0; x < int(g.dims().x); ++x) {
        const vec3 p = samplePoint(g, x, y, z);
        const float want = float(hlslpp::length(p)) - 1.0f;
        const float got = g.at(x, y, z);
        worst = std::max(worst, std::abs(got - want));
        if (std::abs(want) > sag && (got < 0.0f) != (want < 0.0f)) ++wrongSign;
      }
  EXPECT_EQ(wrongSign, 0);
  EXPECT_LT(worst, sag + 1e-3f);
}

// Meshes from Blender are not always closed. A missing triangle flips the
// parity of the rays that pass through the gap, and only those: with two holes
// on different axes a point can lose two of its six votes and still be right.
TEST(CmsStamp, SignSurvivesHolesInTheMesh) {
  TriMesh m = sphereMesh(1.0f, 32, 16);
  // Drop the triangles nearest the top pole and nearest +x.
  const auto centroidOf = [&](size_t t) {
    vec3 s(0.0f);
    for (int k = 0; k < 3; ++k) {
      const u32 i = m.indices[3 * t + size_t(k)];
      s += vec3(m.positions[3 * i], m.positions[3 * i + 1], m.positions[3 * i + 2]);
    }
    return s / 3.0f;
  };
  std::vector<u32> kept;
  size_t dropped = 0;
  for (size_t t = 0; t < m.indices.size() / 3; ++t) {
    const vec3 c = centroidOf(t);
    if (float(c.y) > 0.97f || float(c.x) > 0.97f) {
      ++dropped;
      continue;
    }
    kept.insert(kept.end(), {m.indices[3 * t], m.indices[3 * t + 1], m.indices[3 * t + 2]});
  }
  ASSERT_GT(dropped, 4u);
  m.indices = kept;

  const SdfGrid g = m.bake(48);
  ASSERT_FALSE(g.empty());
  const float margin = 2.0f * g.spacing();
  int wrongSign = 0, inside = 0;
  for (int z = 0; z < int(g.dims().z); ++z)
    for (int y = 0; y < int(g.dims().y); ++y)
      for (int x = 0; x < int(g.dims().x); ++x) {
        const float want = float(hlslpp::length(samplePoint(g, x, y, z))) - 1.0f;
        if (std::abs(want) < margin) continue;
        inside += want < 0.0f;
        if ((g.at(x, y, z) < 0.0f) != (want < 0.0f)) ++wrongSign;
      }
  EXPECT_GT(inside, 1000);
  EXPECT_EQ(wrongSign, 0);
}

// The stroke tree skips a whole range of strokes from outside its bounds using
// the distance to them as a lower bound on every brush inside, so a stamp may
// never read less than the distance to its own box. Rotated and scaled, since
// both change that box.
TEST(CmsStamp, BrushNeverUndercutsItsBounds) {
  Stroke s;
  s.isStamp = true;
  s.stamp.grid = std::make_shared<const SdfGrid>(boxMesh(vec3(0.2f, 0.0f, 0.0f), vec3(0.5f, 0.3f, 0.4f)).bake(32));
  s.stamp.center = vec3(1.0f, -0.5f, 0.25f);
  s.stamp.rot = rotation(vec3(0.3f, 1.0f, 0.2f), 0.7f);
  s.stamp.scale = 2.5f;
  const vec3 lo = s.aabbLo(), hi = s.aabbHi();
  std::mt19937 rng(9);
  std::uniform_real_distribution<float> U(-8.0f, 8.0f);
  // Only from outside: inside the bounds the distance to them reads 0 while
  // the brush goes negative, and the tree never relies on it there.
  int undercut = 0, outside = 0;
  for (int k = 0; k < 20000; ++k) {
    const vec3 p(U(rng), U(rng), U(rng));
    const float bound = aabbDistance(p, lo, hi);
    if (bound <= 0.0f) continue;
    ++outside;
    if (s.distance(p) < bound - 1e-4f) ++undercut;
  }
  EXPECT_GT(outside, 10000);
  EXPECT_EQ(undercut, 0);

  // And the placement is the box's: rotated about its centre, scaled about
  // its pivot.
  // The mesh's centre is 0.2 along its own x, so 0.5 along rot[0] once scaled.
  const BoxBrush ref{s.stamp.center + 0.5f * s.stamp.rot[0],
                     vec3(0.5f, 0.3f, 0.4f) * 2.5f, s.stamp.rot};
  // Within two cells of the surface, which the bake's three cells of padding
  // keep inside the grid; past the grid the brush overestimates on purpose.
  const float cell = s.stamp.grid->spacing() * s.stamp.scale;
  std::uniform_real_distribution<float> N(-2.0f, 2.0f);
  float worst = 0.0f;
  int near = 0;
  for (int k = 0; k < 20000; ++k) {
    const vec3 p = ref.center + vec3(N(rng), N(rng), N(rng));
    if (std::abs(ref.distance(p)) > 2.0f * cell) continue;
    ++near;
    worst = std::max(worst, std::abs(s.distance(p) - ref.distance(p)));
  }
  EXPECT_GT(near, 500);
  EXPECT_LT(worst, 0.5f * cell);
}

// The point of the stamp: stamping a box model into the field lands on the
// same field as the analytic box brush. Both an add and a carve, rotated and
// scaled, over a scene the box overlaps.
TEST(CmsStamp, StampStrokeMatchesTheBoxStroke) {
  const vec3 half(0.7f, 0.5f, 0.6f);
  const auto grid = std::make_shared<const SdfGrid>(boxMesh(vec3(0.0f), half).bake(64));
  const vec3 center(0.3f, 1.1f, -0.4f);
  const mat3 rot = rotation(vec3(1.0f, 2.0f, 0.5f), 0.6f);
  const float scale = 1.3f;

  for (bool add : {true, false}) {
    Stroke box;
    box.add = add;
    box.isBox = true;
    box.box = BoxBrush{center, half * scale, rot};
    Stroke stamp;
    stamp.add = add;
    stamp.isStamp = true;
    stamp.stamp = StampBrush{grid, center, rot, scale};

    BrickField fb, fs;
    fb.bake(Scene::Combo, 3.0f, 3);
    fs.bake(Scene::Combo, 3.0f, 3);
    fb.applyStroke(box);
    fs.applyStroke(stamp);
    const float cell = fb.cellSize();

    int wrongSign = 0, crossings = 0, moved = 0, turned = 0, missing = 0;
    const int n = fb.cellsPerSide();
    for (int z = 0; z < n; ++z)
      for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
          const ivec3 g(x, y, z);
          const float want = fb.cornerValue(g), got = fs.cornerValue(g);
          if (std::abs(want) > 0.05f * cell && (got < 0.0f) != (want < 0.0f)) ++wrongSign;
          if (x + 1 >= n || y + 1 >= n || z + 1 >= n) continue;
          for (int a = 0; a < 3; ++a) {
            vec3 pb, nb, ps, ns;
            const bool hb = fb.crossing(a, g, pb, nb);
            const bool hs = fs.crossing(a, g, ps, ns);
            if (hb != hs) { ++missing; continue; }
            if (!hb) continue;
            ++crossings;
            if (float(hlslpp::length(pb - ps)) > 0.1f * cell) ++moved;
            if (float(hlslpp::dot(nb, ns)) < 0.9f) ++turned;
          }
        }
    const char* what = add ? "add" : "carve";
    EXPECT_EQ(wrongSign, 0) << what;
    // Only edges whose corner sits within quantisation of the surface may
    // disagree on having a crossing at all.
    EXPECT_LE(missing, crossings / 200) << what << " of " << crossings;
    // Crossings move only at the box's edges and corners, where the grid
    // rounds them over by less than a stamp cell.
    EXPECT_LE(moved, crossings / 500) << what << " of " << crossings;
    // Normals come from the mesh's faces, not the grid's gradient: the
    // gradient blends two faces at an edge, and with it 41 of 22672 carve
    // normals turned past 25 degrees (and the rims came out sawtoothed).
    EXPECT_LE(turned, crossings / 1000) << what << " of " << crossings;
    EXPECT_GT(crossings, 1000) << what;

    BrickMesher m;
    m.rebuild(fs);
    EXPECT_EQ(m.stats().openLoops, 0u) << what;
  }
}

// Through the C API, as the engine will use it: bake, stamp, undo, and the
// error path for a mesh with nothing in it.
TEST(CmsStamp, CApiStampsAndUndoes) {
  const TriMesh box = boxMesh(vec3(0.0f, 0.4f, 0.0f), vec3(0.5f, 0.4f, 0.3f));
  char err[128] = {};
  LFCmsStamp* stamp = lf_cms_stamp_bake(box.positions.data(), u32(box.positions.size() / 3),
                                        box.indices.data(), u32(box.indices.size()), 48,
                                        err, sizeof err);
  ASSERT_NE(stamp, nullptr) << err;
  float lo[3], hi[3];
  lf_cms_stamp_bounds(stamp, lo, hi);
  EXPECT_LT(lo[1], 0.0f);
  EXPECT_GT(hi[1], 0.8f);

  LFCmsVolume* vol = lf_cms_create();
  lf_cms_bake(vol, LF_CMS_SCENE_SPHERE, 3.0f, 3);
  LFCmsStats before{}, after{}, undone{};
  lf_cms_stats(vol, &before);
  lf_cms_apply_stamp(vol, stamp, 1.2f, 1.0f, 0.3f, nullptr, 1.5f, 1, 0, 0);
  lf_cms_stamp_destroy(stamp); // the applied stroke does not need it
  lf_cms_stats(vol, &after);
  EXPECT_NE(after.triangles, before.triangles);
  EXPECT_EQ(after.open_loops, 0u);
  EXPECT_EQ(lf_cms_undo(vol), 1);
  lf_cms_stats(vol, &undone);
  EXPECT_EQ(undone.triangles, before.triangles);
  lf_cms_destroy(vol);

  const float flat[9] = {0, 0, 0, 1, 0, 0, 2, 0, 0};
  const u32 idx[3] = {0, 1, 2};
  err[0] = 0;
  EXPECT_EQ(lf_cms_stamp_bake(flat, 3, idx, 3, 32, err, sizeof err), nullptr);
  EXPECT_NE(std::string(err), "");
}
