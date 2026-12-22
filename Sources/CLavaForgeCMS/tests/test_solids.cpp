// Built structures holding water (solids.hpp): thin walls at any angle, which
// sampling the ground at points would let through.

#include "headless_gpu.hpp"

#include "voxel/cms/gpu_layered_flow.hpp"
#include "voxel/cms/layered_flow.hpp"

#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

using namespace cms;

namespace {

vec3 turned(const vec3& v, float yaw) {
  const float c = std::cos(yaw), s = std::sin(yaw);
  return vec3(c * float(v.x) + s * float(v.z), v.y, -s * float(v.x) + c * float(v.z));
}

Solids::Box box(const vec3& centre, const vec3& half, float yaw = 0) {
  Solids::Box b;
  for (int i = 0; i < 3; ++i) b.centre[i] = float(centre[i]), b.half[i] = float(half[i]);
  b.axes = {turned(vec3(1, 0, 0), yaw), vec3(0, 1, 0), turned(vec3(0, 0, 1), yaw)};
  return b;
}

// A square yard of 0.25 m panels, 1 m square each, as built from foundations
// stood on end: `side` panels to a side, `rows` high, around `middle`.
std::vector<Solids::Box> yard(const vec3& middle, int side, int rows, float yaw) {
  std::vector<Solids::Box> out;
  for (int edge = 0; edge < 4; ++edge) {
    const float turn = yaw + float(edge) * 1.57079632679f;
    for (int r = 0; r < rows; ++r)
      for (int i = 0; i < side; ++i) {
        const vec3 local(float(i) + 0.5f - 0.5f * float(side), float(r) + 0.5f, 0.5f * float(side) - 0.125f);
        out.push_back(box(middle + turned(local, turn), vec3(0.5f, 0.5f, 0.125f), turn));
      }
  }
  return out;
}

LayeredFlow::Settings settings() {
  LayeredFlow::Settings s;
  s.spacing = 1.0;
  s.scanMinY = -8;
  s.scanMaxY = 40;
  return s;
}

const DensityFn flat = [](const vec3& p) { return float(p.y); };

// Water in columns whose middles are inside or outside a turned square.
std::pair<double, double> split(LayeredFlow& flow, const vec3& middle, float half, float yaw) {
  double in = 0, out = 0;
  flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
    for (i32 lz = 0; lz < LayeredFlow::kTileSide; ++lz)
      for (i32 lx = 0; lx < LayeredFlow::kTileSide; ++lx)
        for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
          const auto& L = (*v.layers)[u32(lz * LayeredFlow::kTileSide + lx) * LayeredFlow::kMaxLayers + k];
          if (!(L.flags & LayeredFlow::kLayerValid)) continue;
          const vec3 at = turned(vec3(float(v.tx * 16 + lx) + 0.5f, 0, float(v.tz * 16 + lz) + 0.5f) - middle, -yaw);
          const bool inside = std::abs(float(at.x)) < half && std::abs(float(at.z)) < half;
          (inside ? in : out) += double(L.waterQ) * LayeredFlow::kQuantum;
        }
  });
  return {in, out};
}

class CmsSolids : public ::testing::Test {
protected:
  static inline std::unique_ptr<GpuLayeredFlow> solver;
  static GpuLayeredFlow& gpu() {
    if (!solver) solver = std::make_unique<GpuLayeredFlow>(test::headless().ctx);
    return *solver;
  }
  static void TearDownTestSuite() { solver.reset(); }
  static std::vector<bool> devices() {
    return test::headless().ok ? std::vector<bool>{false, true} : std::vector<bool>{false};
  }
};

} // namespace

// Heights blocked between two places, against walking there in small steps.
TEST_F(CmsSolids, SpansAreWhereTheWayIsBlocked) {
  std::mt19937 rng(7);
  std::uniform_real_distribution<float> at(-4, 4), size(0.1f, 1.5f), angle(0, 6.28f);
  std::vector<Solids::Box> boxes;
  for (int i = 0; i < 40; ++i) {
    // Any way up, not only turned about the upright.
    Solids::Box b = box(vec3(at(rng), at(rng), at(rng)), vec3(size(rng), size(rng), size(rng)), angle(rng));
    const float t = angle(rng);
    const vec3 y = b.axes[1], z = b.axes[2];
    b.axes[1] = y * std::cos(t) + z * std::sin(t);
    b.axes[2] = z * std::cos(t) - y * std::sin(t);
    boxes.push_back(b);
  }
  const Solids solids(boxes);
  std::vector<Solids::Span> spans;
  size_t wrong = 0, blocked = 0, n = 0;
  for (int i = 0; i < 300; ++i) {
    const vec3 a(at(rng), 0, at(rng));
    const float t = angle(rng);
    const vec3 b = i % 3 ? a + vec3(std::cos(t), 0, std::sin(t)) : a;
    solids.spans(a, b, vec3(0, 1, 0), -8, 8, spans);
    for (size_t k = 1; k < spans.size(); ++k) EXPECT_GT(spans[k].lo, spans[k - 1].hi);
    for (float h = -7.93f; h < 8; h += 0.21f) {
      float d = 1e9f;
      for (int s = 0; s <= 100; ++s) d = std::min(d, solids.distance(a + (b - a) * (s * 0.01f) + vec3(0, h, 0), 1e9f));
      if (std::abs(d) < 0.02f) continue; // the skin, and between steps
      bool in = false;
      for (const auto& s : spans) in |= h > s.lo && h < s.hi;
      wrong += in != (d < 0);
      blocked += in;
      ++n;
    }
  }
  std::printf("[solids] %zu heights, %zu blocked, %zu wrong\n", n, blocked, wrong);
  EXPECT_GT(blocked, n / 20);
  EXPECT_LT(blocked, n * 19 / 20);
  EXPECT_EQ(wrong, 0u);
}

TEST_F(CmsSolids, ThinWallsHoldAPoolAtAnyAngle) {
  test::gValidationErrors = 0;
  for (const bool onGpu : devices())
    for (const float yaw : {0.0f, 0.2f, 0.5f, 0.7854f, 1.1f}) {
      // Off the columns' grid by a different amount each time.
      const vec3 middle(24.0f + yaw, 0, 24.3f - 0.7f * yaw);
      LayeredFlow flow(flat, settings());
      if (onGpu) flow.useGpu(&gpu(), true);
      flow.setSolids(std::make_shared<Solids>(yard(middle, 12, 8, yaw)));
      flow.activateBox(4, 4, 44, 44);
      // Let go all at once: its waves are not to get over the top.
      flow.fillBox({double(middle.x) - 3.4, 0, double(middle.z) - 3.4}, {double(middle.x) + 3.4, 4.5, double(middle.z) + 3.4});
      const double poured = flow.stored();
      flow.advance(400);
      auto [in, out] = split(flow, middle, 6, yaw);
      const float level = flow.surfaceAt(middle.x, middle.z, 1);
      std::printf("[solids] %s, turned %.2f: %.1f m^3 held to %.2f m, %.6f out\n", onGpu ? "GPU" : "CPU", yaw, in, level, out);
      EXPECT_GT(poured, 200);
      EXPECT_NEAR(in, poured, 1e-6);
      EXPECT_EQ(out, 0);
      EXPECT_GT(level, 1.0f);
      EXPECT_LT(level, 3.0f);

      // One panel of the bottom row gone, and it runs out.
      auto boxes = yard(middle, 12, 8, yaw);
      const auto r = Solids::bounds(boxes[6]);
      boxes.erase(boxes.begin() + 6);
      flow.setSolids(std::make_shared<Solids>(boxes));
      flow.setDensity(flat, {r});
      flow.advance(400);
      std::tie(in, out) = split(flow, middle, 6, yaw);
      std::printf("[solids]   a panel out: %.1f in, %.1f out\n", in, out);
      EXPECT_GT(out, 0.2 * poured);
      EXPECT_NEAR(in + out + flow.pending(), poured, 1e-6);
    }
  EXPECT_EQ(test::gValidationErrors, 0);
}

// Over a wall that is too low, and under one that hangs over the ground.
TEST_F(CmsSolids, WaterGoesOverAndUnder) {
  for (const bool onGpu : devices()) {
    LayeredFlow flow(flat, settings());
    if (onGpu) flow.useGpu(&gpu(), true);
    const vec3 middle(24.2f, 0, 24.4f);
    flow.setSolids(std::make_shared<Solids>(yard(middle, 12, 1, 0.3f)));
    flow.activateBox(-16, -16, 64, 64);
    for (int i = 0; i < 8; ++i) { // gently: one big wave takes most of itself over
      flow.fillBox({20, 0, 20}, {28, 1.4, 28});
      flow.advance(200);
    }
    const float level = flow.surfaceAt(middle.x, middle.z, 1);
    EXPECT_GT(level, 0.95f) << "up to the top of the wall";
    EXPECT_LT(level, 1.2f) << "and no higher";

    LayeredFlow under(flat, settings());
    if (onGpu) under.useGpu(&gpu(), true);
    auto hung = yard(middle, 12, 3, 0.3f);
    for (auto& b : hung) b.centre[1] += 0.5;
    under.setSolids(std::make_shared<Solids>(hung));
    under.activateBox(-16, -16, 64, 64);
    under.fillBox({21, 0, 21}, {27, 8, 27});
    under.advance(60);
    const auto [in, out] = split(under, middle, 6, 0.3f);
    std::printf("[solids] %s: held to %.2f m by a 1 m wall; %.0f of %.0f m^3 out under a raised one\n",
                onGpu ? "GPU" : "CPU", level, out, in + out);
    EXPECT_GT(out, 20);
    EXPECT_GT(in, 20) << "through half a metre, not as if nothing stood there";
  }
}

// A platform is a roof and a floor: water runs under it and stands on it.
TEST_F(CmsSolids, APlatformIsFloorAndRoof) {
  LayeredFlow flow(flat, settings());
  flow.setSolids(std::make_shared<Solids>(std::vector<Solids::Box>{box(vec3(8, 3, 8), vec3(4, 0.125f, 4))}));
  flow.activateBox(0, 0, 16, 16);
  EXPECT_EQ(flow.layerCountAt(8.5, 8.5), 2u);
  EXPECT_EQ(flow.layerCountAt(2.5, 8.5), 1u);
}

// On the planet the scenes are on, where positions are good to a millimetre.
TEST_F(CmsSolids, WallsHoldOnABigPlanet) {
  const double radius = 10000;
  LayeredFlow::Settings s = settings();
  s.planet = true;
  s.planetRadius = radius;
  const DensityFn ground = [&](const vec3& p) { return float(double(float(hlslpp::length(p))) - radius); };
  const vec3 up = hlslpp::normalize(vec3(0.3f, 0.8f, 0.52f));
  const vec3 east = hlslpp::normalize(hlslpp::cross(up, vec3(0, 0, 1))), north = hlslpp::cross(up, east);
  std::vector<Solids::Box> boxes;
  for (auto b : yard(vec3(0, -0.2f, 0), 12, 8, 0.35f)) {
    const auto place = [&](const vec3& v) { return east * v.x + up * v.y + north * v.z; };
    const vec3 c = place(vec3(float(b.centre[0]), float(b.centre[1]), float(b.centre[2])));
    for (int i = 0; i < 3; ++i) b.centre[i] = double(float(up[i])) * radius + double(float(c[i]));
    for (auto& a : b.axes) a = place(a);
    boxes.push_back(b);
  }
  for (const bool onGpu : devices()) {
    LayeredFlow flow(ground, s);
    if (onGpu) flow.useGpu(&gpu(), true);
    flow.setSolids(std::make_shared<Solids>(boxes));
    const vec3 at = up * float(radius);
    std::vector<vec3> points;
    for (float x = -3; x <= 3; x += 0.5f)
      for (float z = -3; z <= 3; z += 0.5f) points.push_back(at + east * x + north * z + up * 3.0f);
    flow.fillTo(points);
    const double poured = flow.stored();
    flow.advance(400);
      double out = 0, in = 0;
    flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& v) {
      for (u32 c = 0; c < LayeredFlow::kTileCols; ++c)
        for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
          const auto& L = (*v.layers)[c * LayeredFlow::kMaxLayers + k];
          if (!L.waterQ) continue;
          const vec3 p = flow.worldPos(v.key, (c % 16) + 0.5, (c / 16) + 0.5, 0) - at;
          const vec3 l = turned(vec3(float(hlslpp::dot(p, east)), 0, float(hlslpp::dot(p, north))), -0.35f);
          (std::abs(float(l.x)) < 6 && std::abs(float(l.z)) < 6 ? in : out) += double(L.waterQ) * LayeredFlow::kQuantum;
        }
    });
    std::printf("[solids] planet, %s: %.1f of %.1f m^3 held, %.6f out\n", onGpu ? "GPU" : "CPU", in, poured, out);
    EXPECT_GT(poured, 50);
    EXPECT_NEAR(in, poured, 1e-6);
    EXPECT_EQ(out, 0);
  }
}

// A sluice gate in a yard's wall, moved as the engine does, an eighth of a
// metre at a time: shut it holds, part open the water runs out under it no
// faster than its head can push it, and shut again it stops the stream
// without losing any. Straight and at an angle, on the CPU and the GPU.
TEST_F(CmsSolids, ASluiceGateStopsAndStartsTheStream) {
  for (const bool onGpu : devices())
    for (const float turn : {0.0f, 0.6f}) {
      LayeredFlow flow(flat, settings());
      if (onGpu) flow.useGpu(&gpu(), true);
      const vec3 u(std::cos(turn), 0, std::sin(turn)), v(-std::sin(turn), 0, std::cos(turn));
      const vec3 middle(24.3f, 0, 24.1f);
      const auto box = [&](float u0, float u1, float y0, float y1, float v0, float v1) {
        const vec3 c = middle + u * ((u0 + u1) / 2) + vec3(0, (y0 + y1) / 2, 0) + v * ((v0 + v1) / 2);
        Solids::Box b;
        b.centre = {double(c.x), double(c.y), double(c.z)};
        b.axes = {u, vec3(0, 1, 0), v};
        b.half = {(u1 - u0) / 2, (y1 - y0) / 2, (v1 - v0) / 2};
        return b;
      };
      // 10 m across inside, walls a metre thick, the gate in the one at +u.
      const auto yard = [&](float open) {
        const float up = 2 * open;
        return std::make_shared<Solids>(std::vector<Solids::Box>{
            box(-6, -5, -1, 4, -6, 6), box(-5, 5, -1, 4, -6, -5), box(-5, 5, -1, 4, 5, 6),
            box(5, 6, -1, 4, -6, -1.5f), box(5, 6, -1, 4, 1.5f, 6),
            box(5, 6, -1, 0, -1.5f, 1.5f), box(5, 6, 0, 4.25f, -1.5f, -1), box(5, 6, 0, 4.25f, 1, 1.5f),
            box(5, 6, 4, 4.25f, -1, 1), box(5.25f, 5.75f, up, 2 + up, -1, 1)});
      };
      const auto inside = [&] {
        double in = 0;
        flow.forEachTile([&](u32, const LayeredFlow::MeshTileView& tile) {
          for (u32 col = 0; col < LayeredFlow::kTileCols; ++col)
            for (u32 k = 0; k < LayeredFlow::kMaxLayers; ++k) {
              const vec3 at = vec3(float(tile.tx * 16) + float(col % 16) + 0.5f, 0, float(tile.tz * 16) + float(col / 16) + 0.5f) - middle;
              if (std::abs(float(hlslpp::dot(at, u))) < 5.5f && std::abs(float(hlslpp::dot(at, v))) < 5.5f)
                in += double((*tile.layers)[col * LayeredFlow::kMaxLayers + k].waterQ) * LayeredFlow::kQuantum;
            }
        });
        return in;
      };
      const auto move = [&](float from, float to) {
        const int steps = int(std::lround(std::abs(to - from) * 16));
        for (int k = 1; k <= steps; ++k) {
          const auto now = yard(from + (to - from) * float(k) / float(steps));
          flow.setSolids(now);
          const auto r = Solids::bounds(now->boxes().back());
          flow.setDensity(flat, {{r[0], -1, r[2], r[3], 5, r[5]}});
          flow.advance(5);
        }
      };
      flow.setSolids(yard(0));
      flow.activateBox(4, 4, 44, 44);
      flow.fillBox({double(middle.x) - 3, 0, double(middle.z) - 3}, {double(middle.x) + 3, 1.8, double(middle.z) + 3});
      flow.advance(400);
      const double all = flow.stored(), shut = inside();
      EXPECT_NEAR(shut, all, 1e-3) << "shut";
      move(0, 0.25f);
      const double before = inside();
      flow.advance(40); // 2 s
      const double rate = (before - inside()) / 2;
      move(0.25f, 0);
      flow.advance(20);
      const double held = inside();
      flow.advance(200);
      std::printf("[gate] %s turned %.1f: %.1f m3 held, %.2f m3/s through 2 x 0.5 m, %.2f left, %.2f after 10 s shut\n",
                  onGpu ? "GPU" : "CPU", turn, shut, rate, held, inside());
      const double head = before / 100;
      // A real gate gives 0.6 of the free fall; at an angle the columns make
      // the opening some narrower.
      EXPECT_GT(rate, 0.35 * std::sqrt(2 * 9.81 * head)) << "of a square metre";
      EXPECT_LT(rate, 0.8 * std::sqrt(2 * 9.81 * head));
      EXPECT_GT(held, 0.3 * all);
      EXPECT_NEAR(inside(), held, 1e-3) << "shut again";
      EXPECT_NEAR(flow.stored() + flow.pending(), all, 1e-6 * all);
    }
}
