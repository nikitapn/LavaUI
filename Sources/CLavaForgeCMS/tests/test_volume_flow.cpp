// W3 volumetric reference solver. Lengths in metres, volumes in m³.
#include <gtest/gtest.h>

#include "voxel/cms/volume_flow.hpp"
#include "voxel/sdf.hpp"

#include <cmath>
#include <vector>

using namespace cms;
using d3 = VolumeFlow::d3;
namespace {

// A rigid rotation between the test's own frame, where shapes are built
// with gravity along −Y, and the solver grid.
struct Frame {
  double m[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};

  static Frame tilted() { // 30° about Z, then 20° about X
    const double a = 30 * M_PI / 180, b = 20 * M_PI / 180;
    const double z[3][3] = {{std::cos(a), -std::sin(a), 0}, {std::sin(a), std::cos(a), 0}, {0, 0, 1}};
    const double x[3][3] = {{1, 0, 0}, {0, std::cos(b), -std::sin(b)}, {0, std::sin(b), std::cos(b)}};
    Frame f;
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) {
        f.m[i][j] = 0;
        for (int k = 0; k < 3; ++k) f.m[i][j] += x[i][k] * z[k][j];
      }
    return f;
  }
  d3 world(const d3& p) const {
    d3 r{};
    for (int i = 0; i < 3; ++i) r[i] = m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2];
    return r;
  }
  d3 local(const d3& p) const {
    d3 r{};
    for (int i = 0; i < 3; ++i) r[i] = m[0][i] * p[0] + m[1][i] * p[1] + m[2][i] * p[2];
    return r;
  }
};

struct Box {
  d3 lo, hi;
  bool contains(const d3& p) const {
    for (int a = 0; a < 3; ++a)
      if (p[a] < lo[a] || p[a] > hi[a]) return false;
    return true;
  }
  float sdf(const d3& p) const {
    const vec3 c(float((lo[0] + hi[0]) / 2), float((lo[1] + hi[1]) / 2), float((lo[2] + hi[2]) / 2));
    const vec3 e(float((hi[0] - lo[0]) / 2), float((hi[1] - lo[1]) / 2), float((hi[2] - lo[2]) / 2));
    return sdf::box(vec3(float(p[0]), float(p[1]), float(p[2])), c, e);
  }
};

// Rock everywhere except the union of `open` boxes, given in the frame.
DensityFn carve(const Frame& frame, std::vector<Box> open) {
  return [frame, open](const vec3& p) {
    const d3 q = frame.local({double(p.x), double(p.y), double(p.z)});
    float d = 1e9f;
    for (const auto& b : open) d = std::min(d, b.sdf(q));
    return -d;
  };
}

// The world-space bounds of a frame box, for fill() and setDensity().
std::pair<d3, d3> bounds(const Frame& frame, const Box& b) {
  d3 lo{1e9, 1e9, 1e9}, hi{-1e9, -1e9, -1e9};
  for (int corner = 0; corner < 8; ++corner) {
    const d3 p = frame.world({corner & 1 ? b.hi[0] : b.lo[0], corner & 2 ? b.hi[1] : b.lo[1],
                              corner & 4 ? b.hi[2] : b.lo[2]});
    for (int a = 0; a < 3; ++a) lo[a] = std::min(lo[a], p[a]), hi[a] = std::max(hi[a], p[a]);
  }
  return {lo, hi};
}

double pour(VolumeFlow& flow, const Frame& frame, const Box& b) {
  const auto [lo, hi] = bounds(frame, b);
  return flow.fill(lo, hi, [&](const d3& p) { return b.contains(frame.local(p)); });
}

// Water in a box padded by one cell: a tilted grid cuts boundary cells
// whose centres lie just outside the shape but which still hold water.
double held(const VolumeFlow& flow, const Frame& frame, Box b) {
  for (int a = 0; a < 3; ++a) b.lo[a] -= flow.spacing(), b.hi[a] += flow.spacing();
  const auto [lo, hi] = bounds(frame, b);
  return flow.volume(lo, hi, [&](const d3& p) { return b.contains(frame.local(p)); });
}

VolumeFlow::Gravity down(const Frame& frame) {
  return VolumeFlow::uniform(frame.world({0, -9.81, 0}));
}

void checkBudget(const VolumeFlow& flow) {
  EXPECT_NEAR(flow.stored() + flow.pending(), flow.added(), 1e-9 * flow.added());
}

class CmsVolumeFlow : public testing::TestWithParam<bool> {
protected:
  Frame frame() const { return GetParam() ? Frame::tilted() : Frame{}; }
};

// Two 1 m square arms 3 m apart, joined by a 0.75 m channel along the
// bottom. The arms lie in different bricks (2 m at 0.25 m cells).
const Box leftArm{{-2, 0, -0.5}, {-1, 4.5, 0.5}};
const Box rightArm{{1, 0, -0.5}, {2, 4.5, 0.5}};
const Box channel{{-2, 0, -0.5}, {2, 0.75, 0.5}};
} // namespace

TEST_P(CmsVolumeFlow, UPipeLevelsEqualiseAcrossBricks) {
  const Frame f = frame();
  VolumeFlow::Settings set;
  set.spacing = 0.25;
  set.drag = 0.5;
  VolumeFlow flow(carve(f, {leftArm, rightArm, channel}), down(f), set);
  const double water = pour(flow, f, {{-2, 0, -0.5}, {-1, 3.5, 0.5}}) +
                       pour(flow, f, {{-1, 0, -0.5}, {2, 0.75, 0.5}});
  ASSERT_GT(water, 5);

  // Above the channel once held() pads them by a cell.
  const Box leftUpper{{-2, 1, -0.5}, {-1, 4.5, 0.5}};
  const Box rightUpper{{1, 1, -0.5}, {2, 4.5, 0.5}};
  EXPECT_EQ(held(flow, f, rightUpper), 0);
  flow.advance(20); // 1 s: the far arm starts to rise
  EXPECT_GT(held(flow, f, rightUpper), 0.1);
  checkBudget(flow);

  flow.advance(600); // 30 s
  checkBudget(flow);
  const double left = held(flow, f, leftUpper), right = held(flow, f, rightUpper);
  // One cell layer of an arm holds 1 × 0.25 × 1 m³. A tilted grid carves
  // the arms into stairs, so allow it a coarser match.
  EXPECT_NEAR(left, right, GetParam() ? 0.25 : 0.1) << "left " << left << " right " << right;
  EXPECT_LT(flow.rmsSpeed(), 0.02);
  EXPECT_GT(flow.stats().bricks, 2u);
  EXPECT_LT(flow.stats().residual, 1e-6);
  EXPECT_EQ(flow.stats().limited, 0u);
}

// A pool on a 1.5 m slab above a dry cave. No face through the slab is
// open, so not one drop reaches the cave until a shaft is cut.
TEST_P(CmsVolumeFlow, SealedCaveStaysDryUntilOpened) {
  const Frame f = frame();
  VolumeFlow::Settings set;
  set.spacing = 0.25;
  const Box pool{{-1.5, 2, -1}, {1.5, 4, 1}};
  const Box cave{{-1.5, -1.5, -1}, {1.5, 0.5, 1}};
  const Box shaft{{-0.5, 0, -0.5}, {0.5, 2.5, 0.5}};
  VolumeFlow flow(carve(f, {pool, cave}), down(f), set);
  const double water = pour(flow, f, {{-1.5, 2, -1}, {1.5, 3.5, 1}});
  ASSERT_GT(water, 8);

  // A tilted grid fills the pool with a stepped surface; give it time to
  // level. Cut cells along walls oblique to the grid then keep trading
  // traces of water: a floor near 2 cm/s RMS at this drag, where the
  // aligned pool rests at ~1e-8 m/s.
  flow.advance(200); // 10 s
  EXPECT_EQ(held(flow, f, cave), 0);
  EXPECT_NEAR(held(flow, f, pool), water, 1e-9 * water);
  EXPECT_LT(flow.rmsSpeed(), GetParam() ? 0.03 : 1e-3);
  checkBudget(flow);

  const auto [lo, hi] = bounds(f, shaft);
  flow.setDensity(carve(f, {pool, cave, shaft}), lo, hi);
  flow.advance(40); // 2 s
  const double early = held(flow, f, cave);
  EXPECT_GT(early, 0);
  flow.advance(300); // 15 s more
  checkBudget(flow);
  const double drained = held(flow, f, cave);
  EXPECT_GT(drained, early);
  // The cave holds 12 m³, more than the pool, so it all ends up below the
  // slab except what wets the shaft and pool floor.
  EXPECT_GT(drained, 0.8 * water) << "cave " << drained << " of " << water;
  EXPECT_EQ(flow.pending(), 0);
  EXPECT_EQ(flow.stats().limited, 0u);
}

INSTANTIATE_TEST_SUITE_P(Gravity, CmsVolumeFlow, testing::Values(false, true),
                         [](const auto& info) { return info.param ? "Tilted" : "Aligned"; });

// Rock that closes over water hands it on, never loses it.
TEST(CmsVolumeFlowEdits, FillingRockDisplacesWater) {
  const Frame f;
  VolumeFlow::Settings set;
  set.spacing = 0.25;
  const Box basin{{-1, 0, -1}, {1, 3, 1}};
  VolumeFlow flow(carve(f, {basin}), down(f), set);
  const double water = flow.fill({-1, 0, -1}, {1, 1, 1});
  flow.advance(20);
  // Raise the floor by half a metre under the water.
  const Box raised{{-1, 0.5, -1}, {1, 3, 1}};
  flow.setDensity(carve(f, {raised}), {-1, 0, -1}, {1, 1, 1});
  flow.advance(200);
  checkBudget(flow);
  EXPECT_EQ(flow.pending(), 0);
  EXPECT_NEAR(flow.volume({-1, 0.5, -1}, {1, 3, 1}), water, 0.02 * water);
  EXPECT_LT(flow.rmsSpeed(), 0.02);
}

// The two halves of the tilted cases, apart. A surface oblique to the
// grid once circulated for ever (unsupported surface cells slid down it);
// cut walls once pumped fountains into slivers above the waterline.
TEST(CmsVolumeFlowRest, TiltedSurfaceBetweenGridWalls) {
  VolumeFlow::Settings set;
  set.spacing = 0.25;
  set.drag = 0.5;
  const Box pool{{-1.5, 0, -1.5}, {1.5, 3, 1.5}};
  VolumeFlow flow(carve(Frame{}, {pool}), down(Frame::tilted()), set);
  flow.fill({-1.5, 0, -1.5}, {1.5, 1.5, 1.5}); // level with the grid: it must tip
  flow.advance(600);
  checkBudget(flow);
  EXPECT_LT(flow.rmsSpeed(), 0.02);
}

TEST(CmsVolumeFlowRest, GridSurfaceBetweenTiltedWalls) {
  VolumeFlow::Settings set;
  set.spacing = 0.25;
  set.drag = 0.5;
  const Frame f = Frame::tilted();
  const Box pool{{-1.5, -1.5, -1.5}, {1.5, 1.5, 1.5}};
  VolumeFlow flow(carve(f, {pool}), down(Frame{}), set);
  flow.fill({-3, -3, -3}, {3, -0.5, 3}, [&](const d3& p) { return pool.contains(f.local(p)); });
  flow.advance(600);
  checkBudget(flow);
  EXPECT_LT(flow.rmsSpeed(), 0.02);
}
