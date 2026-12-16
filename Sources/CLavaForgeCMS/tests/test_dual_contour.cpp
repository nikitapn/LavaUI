// Dual Contouring shape: closed, and how often a triangle folds over.
//
// DC is watertight by construction (see test_stamp.cpp), but a QEF vertex
// can slide past its neighbours and fold a triangle onto its back, which
// the renderer culls into a visible slit. These tests pin the fold rate per
// scene and cut; docs/forge-dual-contouring.md lowers the ceilings step by
// step. CMS rows are the reference: it barely folds at all.

#include <cstdio>
#include <optional>

#include <gtest/gtest.h>

#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/gpu_brick_mesh.hpp"
#include "headless_gpu.hpp"
#include "mesh_checks.hpp"

using namespace cms;
using cms::test::checkMesh;
using cms::test::gValidationErrors;
using cms::test::headless;

namespace {

struct FoldCase {
  const char* name;
  Scene scene;
  float extent;
  int depth;
  std::optional<LodView> view; // nullopt: uniform full detail
  bool dc;
  // Terrain runs out through the sides of the volume, so its mesh has an
  // open rim there and only closed shapes can be checked for holes.
  bool closed;
  u32 maxFolded;               // the count when the ceiling was set, plus slack
};

// Same scenes and cameras as the measurements in the design note. CPU and
// Vulkan fold the same triangles, so one ceiling serves both. CMS is the
// target the DC ceilings should eventually reach.
const LodView kTerrainView{vec3(-180.0f, 20.0f, -150.0f), 480.0f, 12.0f};
const LodView kRidgedView{vec3(-180.0f, 40.0f, -150.0f), 480.0f, 12.0f};
const LodView kPlanetView{vec3(0.0f, 11200.0f, 0.0f), 600.0f, 32.0f};
const LodView kComboView{vec3(4.0f, 3.0f, 4.0f), 480.0f, 12.0f};

const FoldCase kCases[] = {
  {"terrain view CMS",      Scene::Terrain,         256.0f,   5, kTerrainView, false, false, 3},
  {"terrain view DC",       Scene::Terrain,         256.0f,   5, kTerrainView, true,  false, 185},
  {"terrain uniform DC",    Scene::Terrain,         256.0f,   5, std::nullopt, true,  false, 80},
  {"ridged view CMS",       Scene::RidgedMountains, 256.0f,   5, kRidgedView,  false, false, 110},
  {"ridged view DC",        Scene::RidgedMountains, 256.0f,   5, kRidgedView,  true,  false, 2520},
  {"planet view DC",        Scene::Planet,          16384.0f, 13, kPlanetView, true,  true, 30},
  {"combo view DC",         Scene::Combo,           3.0f,     4, kComboView,   true,  true, 0},
  {"combo uniform DC",      Scene::Combo,           3.0f,     4, std::nullopt, true,  true, 0},
};

template <class Mesher>
void configure(Mesher& m, const FoldCase& c) {
  m.setDualContour(c.dc);
  m.setUniformLevel(-1);
  m.setView(c.view);
}

void expectShape(const ShadedMesh& mesh, const FoldCase& c, const char* device) {
  const test::MeshCheck r = checkMesh(mesh);
  std::printf("  %-20s %-6s %7u tris, %4u folded (%.3f%%)\n", c.name, device, r.tris, r.folded,
              100.0 * r.foldedFraction());
  EXPECT_GT(r.tris, 0u) << c.name << " " << device;
  if (c.closed) EXPECT_EQ(r.unpaired, 0u) << c.name << " " << device << " has holes";
  EXPECT_LE(r.folded, c.maxFolded) << c.name << " " << device << " folds more than before";
}

} // namespace

namespace {

// A flat n x n grid of quads at z = 0, facing +z, optionally with a
// height per vertex row (y) to make a roof.
ShadedMesh grid(int n, float (*height)(int y), int flippedQuad) {
  ShadedMesh m;
  for (int y = 0; y <= n; ++y)
    for (int x = 0; x <= n; ++x) m.positions.push_back(vec3(float(x), float(y), height(y)));
  const auto at = [n](int x, int y) { return u32(y * (n + 1) + x); };
  for (int y = 0; y < n; ++y)
    for (int x = 0; x < n; ++x) {
      u32 q[6] = {at(x, y), at(x + 1, y), at(x + 1, y + 1), at(x, y), at(x + 1, y + 1), at(x, y + 1)};
      if (y * n + x == flippedQuad) {
        std::swap(q[1], q[2]);
        std::swap(q[4], q[5]);
      }
      m.indices.insert(m.indices.end(), q, q + 6);
    }
  return m;
}

} // namespace

TEST(CmsDualContour, FoldCountFindsAFlippedQuadButNotACrease) {
  // Both triangles of the flipped middle quad face -z and agree with each
  // other, so each has exactly two opposing neighbours.
  const test::MeshCheck flipped = checkMesh(grid(3, [](int) { return 0.0f; }, 4));
  EXPECT_EQ(flipped.folded, 2u);
  // The grid's own rim (12 edges) plus the flipped quad's, which now runs
  // the same way as its neighbours' edges.
  EXPECT_EQ(flipped.unpaired, 12u + 4u);

  // A knife-edge roof: slopes of 3 put the normals 143 degrees apart, past
  // the opposing threshold, yet every triangle on the ridge has only one
  // opposing neighbour, so none fold.
  const test::MeshCheck roof = checkMesh(grid(4, [](int y) { return y <= 2 ? 3.0f * float(y) : 3.0f * float(4 - y); }, -1));
  EXPECT_EQ(roof.folded, 0u);
  EXPECT_EQ(roof.unpaired, 16u); // the rim only
}

TEST(CmsDualContour, FoldsStayUnderCeilingsOnCpu) {
  for (const FoldCase& c : kCases) {
    BrickField f;
    f.generate(c.scene, c.extent, c.depth);
    BrickMesher m;
    configure(m, c);
    m.rebuild(f);
    expectShape(m.mesh(), c, "CPU");
  }
}

TEST(CmsDualContour, FoldsStayUnderCeilingsOnVulkan) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  for (const FoldCase& c : kCases) {
    BrickField f;
    f.generate(c.scene, c.extent, c.depth);
    GpuBrickMesher m(headless().ctx);
    configure(m, c);
    m.rebuild(f);
    ShadedMesh mesh;
    m.readMesh(mesh);
    expectShape(mesh, c, "Vulkan");
  }
  EXPECT_EQ(gValidationErrors, 0);
}
