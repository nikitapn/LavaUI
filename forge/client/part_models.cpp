#include "part_models.hpp"

#include "forge/glb.hpp"
#include "forge/screen.hpp"

#include <limits>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <glaze/glaze.hpp>
#include <numbers>
#include <sstream>

namespace forge {

/// parts.json once more, for how they look.
namespace lookfile {
struct Source {
  struct Name {
    std::string _0;
  };
  std::optional<Name> procedural, model;
};
struct Panel {
  Source mesh;
  std::array<float, 4> color{1, 1, 1, 1};
  float metallic = 0, roughness = 0.45f;
};
struct Part {
  std::string id;
  Source mesh;
  std::array<float, 4> defaultColor{1, 1, 1, 1};
  float metallic = 0, roughness = 0.45f;
  std::optional<Panel> panel;
};
}  // namespace lookfile

namespace {
/// All parts stand on grids of this.
constexpr float kCell = 0.25f;
/// Shapes are given in cells.
struct Builder {
  Mesh m;
  float scale = kCell;
  /// For the same shape larger, on more cells; `off` where the middle of the
  /// first of them goes.
  float grow = 1, off = 0;

  void vertex(Vec3 p, Vec3 n, float u, float v) {
    p = (p * grow + Vec3{off, off, off}) * scale;
    m.vertices.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}, {u, v}});
  }
  void box(Vec3 lo, Vec3 hi) {
    const Vec3 middle = (lo + hi) * 0.5f, half = (hi - lo) * 0.5f;
    struct Face {
      Vec3 n, u, v;
    };
    static constexpr Face kFaces[] = {{{0, 0, 1}, {1, 0, 0}, {0, 1, 0}},  {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}, {{1, 0, 0}, {0, 0, -1}, {0, 1, 0}},
                                      {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}}, {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}},  {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}};
    const auto by = [&](Vec3 way) { return Vec3{way.x * half.x, way.y * half.y, way.z * half.z}; };
    for (const Face& f : kFaces) {
      const uint32_t first = uint32_t(m.vertices.size());
      for (const auto& [s, t] : {std::pair{-1.f, -1.f}, {1.f, -1.f}, {1.f, 1.f}, {-1.f, 1.f}})
        vertex(middle + by(f.n) + by(f.u) * s + by(f.v) * t, f.n, (s + 1) / 2, (1 - t) / 2);
      for (const uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) m.indices.push_back(first + k);
    }
  }
  /// From `a` to `b`, so wide at each end, and closed.
  void tube(Vec3 a, Vec3 b, float wide, std::optional<float> wideThere = {}, int sides = 16) {
    const float there = wideThere.value_or(wide), far = length(b - a);
    const Vec3 way = (b - a) * (1 / far);
    const Vec3 u = normalized(cross(std::abs(way.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}, way)), v = cross(way, u);
    const auto out = [&](int i) {
      const float turn = float(i) / float(sides) * 2 * std::numbers::pi_v<float>;
      return u * std::cos(turn) + v * std::sin(turn);
    };
    const uint32_t first = uint32_t(m.vertices.size());
    for (int i = 0; i <= sides; ++i) {
      const Vec3 n = normalized(out(i) + way * ((wide - there) / far));
      vertex(a + out(i) * wide, n, float(i) / float(sides), 0), vertex(b + out(i) * there, n, float(i) / float(sides), 1);
    }
    for (uint32_t i = 0; i < uint32_t(sides); ++i)
      for (const uint32_t k : {0u, 2u, 3u, 0u, 3u, 1u}) m.indices.push_back(first + 2 * i + k);
    for (const bool end : {false, true}) {
      const uint32_t middle = uint32_t(m.vertices.size());
      const Vec3 n = end ? way : way * -1.0f;
      vertex(end ? b : a, n, 0.5f, 0.5f);
      for (int i = 0; i < sides; ++i) vertex((end ? b : a) + out(i) * (end ? there : wide), n, 0.5f, 0.5f);
      for (uint32_t i = 0; i < uint32_t(sides); ++i) {
        const uint32_t p = middle + 1 + i, q = middle + 1 + (i + 1) % uint32_t(sides);
        for (const uint32_t k : {middle, end ? p : q, end ? q : p}) m.indices.push_back(k);
      }
    }
  }
  static constexpr float kPipe = 0.38f;
  /// The ring at the end of a pipe that looks `out` there.
  void flange(Vec3 at, Vec3 out) { tube(at - out * 0.09f, at, kPipe * 1.28f); }
  void pipe(Vec3 a, Vec3 b, bool ringA = true, bool ringB = true) {
    tube(a, b, kPipe);
    const Vec3 way = normalized(b - a);
    if (ringA) flange(a, way * -1.0f);
    if (ringB) flange(b, way);
  }
  /// Round a quarter of the way from -Z to +X.
  void elbow() {
    constexpr int kSteps = 10, kSides = 14;
    const uint32_t first = uint32_t(m.vertices.size());
    for (int s = 0; s <= kSteps; ++s) {
      const float turn = float(s) / kSteps * std::numbers::pi_v<float> / 2;
      const Vec3 out{-std::cos(turn), 0, std::sin(turn)}, at = Vec3{0.5f, 0, -0.5f} + out * 0.5f;
      for (int j = 0; j <= kSides; ++j) {
        const float round = float(j) / kSides * 2 * std::numbers::pi_v<float>;
        const Vec3 n = out * std::cos(round) + Vec3{0, std::sin(round), 0};
        vertex(at + n * kPipe, n, float(s) / kSteps, float(j) / kSides);
      }
    }
    for (uint32_t s = 0; s < uint32_t(kSteps); ++s)
      for (uint32_t j = 0; j < uint32_t(kSides); ++j) {
        const uint32_t a = first + s * (kSides + 1) + j, b = a + kSides + 1;
        for (const uint32_t k : {a, b + 1, a + 1, a, b, b + 1}) m.indices.push_back(k);
      }
  }
};

Vec3 low(const Cell& c) { return {float(c[0]) - 0.5f, float(c[1]) - 0.5f, float(c[2]) - 0.5f}; }
Vec3 high(const Cell& c) { return {float(c[0]) + 0.5f, float(c[1]) + 0.5f, float(c[2]) + 0.5f}; }

void straight(Builder& b, int cells) { b.pipe({0, 0, -0.5f}, {0, 0, float(cells) - 0.5f}); }

/// By the names that parts.json has for them.
/// One of the seven parts of a radio mast, each six cells high, from the ground up.
void mastPart(Builder& b, int part) {
  constexpr float kM = 4, kFrom = 3.6f, kHigh = 6;
  const float low = kFrom + kHigh * float(part), high = low + kHigh;
  const auto post = [](int i, float y) { return Vec3{kM + 1.25f * std::cos(float(i % 3) * 2.0944f), y, kM + 1.25f * std::sin(float(i % 3) * 2.0944f)}; };
  for (int i = 0; i < 3; ++i) {
    b.tube(post(i, low), post(i, high), 0.24f, {}, 12);
    for (const float y : {low, low + kHigh / 2}) b.tube(post(i, y), post(i + 1, y), 0.13f, {}, 6), b.tube(post(i, y), post(i + 1, y + kHigh / 2), 0.11f, {}, 6);
  }
}

const std::map<std::string, std::function<void(Builder&, const PartDef&)>, std::less<>>& shapes() {
  static const std::map<std::string, std::function<void(Builder&, const PartDef&)>, std::less<>> all{
      {"pipe.straight.1", [](Builder& b, const PartDef&) { straight(b, 1); }},
      {"pipe.straight.2", [](Builder& b, const PartDef&) { straight(b, 2); }},
      {"pipe.straight.4", [](Builder& b, const PartDef&) { straight(b, 4); }},
      {"pipe.elbow90", [](Builder& b, const PartDef&) { b.elbow(), b.flange({0, 0, -0.5f}, {0, 0, -1}), b.flange({0.5f, 0, 0}, {1, 0, 0}); }},
      {"pipe.tee", [](Builder& b, const PartDef&) { straight(b, 1), b.pipe({}, {0.5f, 0, 0}, false); }},
      {"pipe.cross", [](Builder& b, const PartDef&) { straight(b, 1), b.pipe({-0.5f, 0, 0}, {0.5f, 0, 0}); }},
      {"pipe.valve",
       [](Builder& b, const PartDef&) {
         straight(b, 1);
         b.box({-0.28f, -0.28f, -0.22f}, {0.28f, 0.32f, 0.22f});
         b.tube({0, 0.3f, 0}, {0, 0.48f, 0}, 0.08f, {}, 10), b.tube({0, 0.44f, 0}, {0, 0.5f, 0}, 0.36f, {}, 14);
       }},
      {"pipe.pump",
       [](Builder& b, const PartDef&) {
         b.box({-0.45f, -0.5f, -0.45f}, {1.45f, -0.28f, 2.45f});
         straight(b, 3);
         b.tube({0, 0.15f, 0.35f}, {0, 0.15f, 1.65f}, 0.52f, {}, 18);
         // The motor beside it, its box, and an arrow the way the water goes.
         b.tube({0.95f, 0.55f, 0.15f}, {0.95f, 0.55f, 1.85f}, 0.48f);
         b.box({0.55f, 1, 0.55f}, {1.3f, 1.42f, 1.45f});
         b.tube({0, 0.72f, 0.45f}, {0, 0.72f, 1.25f}, 0.08f, {}, 8), b.tube({0, 0.72f, 1.25f}, {0, 0.72f, 1.65f}, 0.22f, 0.01f, 8);
       }},
      {"pipe.intake", [](Builder& b, const PartDef&) { b.pipe({0, 0, 0.2f}, {0, 0, 1.5f}, false), b.tube({0, 0, -0.5f}, {0, 0, 0.25f}, 0.48f, b.kPipe); }},
      {"pipe.outlet",
       [](Builder& b, const PartDef&) { b.pipe({0, 0, -0.5f}, {0, 0, 0.65f}, true, false), b.tube({0, 0, 0.65f}, {0, 0, 1.5f}, b.kPipe, 0.26f); }},
      {"pipe.tank.small",
       [](Builder& b, const PartDef&) {
         b.box({-0.42f, -0.5f, -0.42f}, {3.42f, -0.22f, 3.42f});
         b.tube({1.5f, -0.25f, 1.5f}, {1.5f, 5.25f, 1.5f}, 1.75f, {}, 24), b.tube({1.5f, 5.15f, 1.5f}, {1.5f, 5.38f, 1.5f}, 1.85f, {}, 24);
         b.pipe({1, 0, -0.5f}, {1, 0, 3.5f}), b.pipe({-0.5f, 0, 1}, {3.5f, 0, 1}), b.pipe({1, 5, 1}, {1, 5.5f, 1}, false);
       }},
      {"struct.foundation",
       [](Builder& b, const PartDef&) { b.box({-0.5f, -0.5f, -0.5f}, {3.5f, 0.425f, 3.5f}), b.box({-0.44f, 0.425f, -0.44f}, {3.44f, 0.5f, 3.44f}); }},
      {"struct.gate.sluice.panel",
       [](Builder& b, const PartDef& def) {
         if (!def.panel) return;
         // A plate with ribs across both of its faces.
         const Vec3 lo = low(def.panel->cells.lo), hi = high(def.panel->cells.hi);
         constexpr float kRib = 0.45f;
         b.box({lo.x, lo.y, lo.z + kRib}, {hi.x, hi.y, hi.z - kRib});
         for (int k = 0; k < 4; ++k) {
           const float y = lo.y + (hi.y - lo.y - kRib) * float(k) / 3;
           b.box({lo.x, y, lo.z}, {hi.x, y + kRib, lo.z + kRib}), b.box({lo.x, y, hi.z - kRib}, {hi.x, y + kRib, hi.z});
         }
       }},
      {"logic.plc",
       [](Builder& b, const PartDef&) {
         b.box({-0.44f, -0.46f, -0.44f}, {1.44f, 1.44f, 0.4f});
         b.box({-0.32f, 0.25f, 0.4f}, {1.32f, 1.3f, 0.48f}), b.box({-0.34f, -0.34f, 0.4f}, {1.34f, 0.12f, 0.47f});
         b.tube({1.15f, 1.44f, 0}, {1.15f, 1.85f, 0}, 0.04f, {}, 8);
       }},
      {"logic.plc.led", [](Builder& b, const PartDef&) { b.box({-0.26f, 1.14f, 0.48f}, {1.26f, 1.26f, 0.54f}); }},
      {"logic.hmi",
       [](Builder& b, const PartDef&) {
         constexpr ScreenGlass g;
         const float l = g.left, r = g.right, lo = g.low, hi = g.high;
         b.box({-0.46f, -0.46f, -0.42f}, {3.46f, 2.46f, 0.42f});
         // A rim round the screen.
         b.box({-0.46f, hi, 0.42f}, {3.46f, 2.46f, 0.48f}), b.box({-0.46f, -0.46f, 0.42f}, {3.46f, lo, 0.48f});
         b.box({-0.46f, lo, 0.42f}, {l, hi, 0.48f}), b.box({r, lo, 0.42f}, {3.46f, hi, 0.48f});
         b.tube({1.5f, 2.46f, 0}, {1.5f, 2.64f, 0}, 0.08f, {}, 10);
       }},
      // A board on two legs, with a tray for the pencils.
      {"prop.map_board",
       [](Builder& b, const PartDef&) {
         constexpr ScreenGlass g = kBoardGlass;
         for (const float x : {0.3f, 6.7f}) {
           b.box({x - 0.2f, -0.5f, -0.2f}, {x + 0.2f, 8.2f, 0.2f});
           b.box({x - 0.25f, -0.5f, -0.5f}, {x + 0.25f, -0.2f, 0.5f});
         }
         b.box({-0.4f, 2.0f, 0.1f}, {7.4f, 7.9f, 0.42f});
         b.box({-0.5f, 7.8f, 0.1f}, {7.5f, 8.1f, 0.5f}), b.box({-0.5f, 1.8f, 0.1f}, {7.5f, 2.1f, 0.5f});
         b.box({-0.5f, 2.1f, 0.1f}, {g.left, 7.8f, 0.5f}), b.box({g.right, 2.1f, 0.1f}, {7.5f, 7.8f, 0.5f});
         b.box({2.2f, 1.7f, 0.3f}, {4.8f, 1.8f, 0.5f});
       }},
      {"prop.map_board.sheet",
       [](Builder& b, const PartDef&) {
         const auto [l, r, lo, hi, glass] = kBoardGlass;
         b.vertex({l, lo, glass}, {0, 0, 1}, 0, 1), b.vertex({r, lo, glass}, {0, 0, 1}, 1, 1);
         b.vertex({r, hi, glass}, {0, 0, 1}, 1, 0), b.vertex({l, hi, glass}, {0, 0, 1}, 0, 0);
         b.m.indices = {0, 1, 2, 0, 2, 3};
       }},
      {"logic.hmi.screen",
       [](Builder& b, const PartDef&) {
         const auto [l, r, lo, hi, glass] = ScreenGlass{};
         b.vertex({l, lo, glass}, {0, 0, 1}, 0, 1), b.vertex({r, lo, glass}, {0, 0, 1}, 1, 1);
         b.vertex({r, hi, glass}, {0, 0, 1}, 1, 0), b.vertex({l, hi, glass}, {0, 0, 1}, 0, 0);
         b.m.indices = {0, 1, 2, 0, 2, 3};
       }},
      // A mast on four legs that go into the ground, with a wheel at the top.
      {"drill.core",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 9.5f, kTop = 57;
         const auto leg = [&](int corner, float y) {
           const float wide = 9.0f - 7.2f * y / kTop;
           return Vec3{kM + (corner == 0 || corner == 3 ? -wide : wide), y, kM + (corner < 2 ? -wide : wide)};
         };
         for (int c = 0; c < 4; ++c) {
           b.tube(leg(c, 0), leg(c, kTop), 0.42f, 0.3f, 10);
           b.tube(leg(c, 3.2f), leg(c, 4.1f), 1.3f, 1.1f, 14);
           for (int k = 0; k < 6; ++k) {
             const float low = 12 + 7.5f * float(k), high = low + 7.5f;
             b.tube(leg(c, low), leg((c + 1) % 4, low), 0.2f, {}, 6);
             b.tube(leg(c, low), leg((c + 1) % 4, high), 0.14f, {}, 6);
             b.tube(leg((c + 1) % 4, low), leg(c, high), 0.14f, {}, 6);
           }
         }
         b.box({kM - 2.3f, kTop - 0.4f, kM - 2.3f}, {kM + 2.3f, kTop + 0.4f, kM + 2.3f});
         b.tube({kM, kTop + 1.4f, kM - 0.4f}, {kM, kTop + 1.4f, kM + 0.4f}, 1.3f, {}, 20);
       }},
      // The pipe that lines the hole, the winch and what else stands by it.
      {"drill.core.skid",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 9.5f;
         b.tube({kM, 1, kM}, {kM, 6.2f, kM}, 2.4f, {}, 24), b.tube({kM, 6.2f, kM}, {kM, 7, kM}, 2.9f, {}, 24);
         b.box({2.5f, 2, 1.5f}, {16.5f, 4.4f, 5.5f});
         b.box({3, 4.4f, 1.9f}, {7.5f, 9, 5.1f}), b.tube({6.6f, 9, 3.5f}, {6.6f, 11.5f, 3.5f}, 0.3f, {}, 10);
         b.tube({8.4f, 6.4f, 3.5f}, {12.4f, 6.4f, 3.5f}, 1.5f, {}, 20);
         for (const float x : {8.3f, 12.3f}) b.tube({x, 6.4f, 3.5f}, {x + 0.3f, 6.4f, 3.5f}, 2, {}, 20);
         b.box({13.2f, 4.4f, 2.2f}, {16, 10.5f, 4.8f});
         b.box({2.5f, 2, 14}, {16.5f, 7, 17.5f}), b.tube({kM, 6, 14.2f}, {kM, 6, 11.5f}, 0.45f, {}, 12);
       }},
      // A mast of three posts, and a ring of short aerials round a cone at the
      // top. `red` is every other part of it.
      {"nav.vor",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 4;
         b.box({-0.4f, 0, -0.4f}, {8.4f, 3.6f, 8.4f}), b.box({1.4f, 3.6f, 5.9f}, {6.6f, 7.4f, 8});
         for (int part = 0; part < 7; part += 2) mastPart(b, part);
         b.tube({kM, 45.4f, kM}, {kM, 46, kM}, 4.4f, {}, 40), b.tube({kM, 46, kM}, {kM, 50.5f, kM}, 1.3f, 0.35f, 24);
         for (int i = 0; i < 12; ++i) {
           const float a = float(i) * std::numbers::pi_v<float> / 6;
           b.tube({kM + 3.8f * std::cos(a), 46, kM + 3.8f * std::sin(a)}, {kM + 3.8f * std::cos(a), 48, kM + 3.8f * std::sin(a)}, 0.28f, {}, 10);
         }
       }},
      {"nav.vor.red",
       [](Builder& b, const PartDef&) {
         for (int part = 1; part < 7; part += 2) mastPart(b, part);
       }},
      {"nav.vor.light", [](Builder& b, const PartDef&) { b.tube({4, 50.5f, 4}, {4, 51.6f, 4}, 0.55f, 0.4f, 16); }},
      // Four posts, rails for the weight to fall between, and a wheel.
      {"seismic.thumper",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 9.5f, kTop = 40;
         for (const float x : {1.6f, 17.4f})
           for (const float z : {1.6f, 17.4f}) {
             b.tube({x, 0, z}, {x, kTop, z}, 0.95f, {}, 18), b.tube({x, 3.1f, z}, {x, 4.2f, z}, 1.9f, 1.6f, 20);
             for (const float y : {14.0f, 27.0f}) b.tube({x, y - 0.5f, z}, {x, y + 0.5f, z}, 1.15f, {}, 18);
           }
         for (const float y : {14.0f, 27.0f, 39.0f})
           for (const float at : {1.6f, 17.4f}) b.tube({1.6f, y, at}, {17.4f, y, at}, 0.45f, {}, 12), b.tube({at, y, 1.6f}, {at, y, 17.4f}, 0.45f, {}, 12);
         for (const float at : {1.6f, 17.4f})
           for (const float y : {14.5f, 27.5f}) b.tube({at, y, 1.6f}, {at, y + 11, 17.4f}, 0.28f, {}, 8), b.tube({at, y, 17.4f}, {at, y + 11, 1.6f}, 0.28f, {}, 8);
         b.box({0.4f, kTop - 0.4f, kM - 2}, {18.6f, kTop + 1.4f, kM + 2}), b.box({kM - 2, kTop - 0.4f, 0.4f}, {kM + 2, kTop + 1.4f, 18.6f});
         b.tube({kM, kTop + 2.4f, kM - 0.7f}, {kM, kTop + 2.4f, kM + 0.7f}, 1.9f, {}, 28);
       }},
      {"seismic.thumper.dark",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 9.5f;
         for (const float x : {kM - 5.2f, kM + 5.2f}) b.tube({x, 3, kM}, {x, 40, kM}, 0.35f, {}, 10);
         // The winch.
         b.box({4, 4, -0.2f}, {15, 5, 3.4f}), b.box({4.4f, 5, 0.2f}, {7.6f, 9, 3}), b.tube({8.6f, 6.9f, 1.6f}, {14, 6.9f, 1.6f}, 1.4f, {}, 22);
         for (const float x : {8.3f, 14.0f}) b.tube({x, 6.9f, 1.6f}, {x + 0.4f, 6.9f, 1.6f}, 2, {}, 22);
       }},
      // `y` 0 at its lower side.
      {"seismic.thumper.weight",
       [](Builder& b, const PartDef&) {
         b.tube({0, 0, 0}, {0, 0.8f, 0}, 3.8f, 4.3f, 40), b.tube({0, 0.8f, 0}, {0, 6.4f, 0}, 4.3f, {}, 40), b.tube({0, 6.4f, 0}, {0, 7.2f, 0}, 4.3f, 3.5f, 40);
         b.tube({0, 7.2f, 0}, {0, 8.6f, 0}, 1.1f, 0.6f, 18);
         for (const float x : {-4.9f, 4.9f})
           for (const float y : {1.6f, 5.2f}) b.box({x - 0.6f, y - 0.5f, -0.7f}, {x + 0.6f, y + 0.5f, 0.7f});
       }},
      {"seismic.thumper.band", [](Builder& b, const PartDef&) { b.tube({0, 2.6f, 0}, {0, 4.4f, 0}, 4.36f, {}, 40); }},
      // What a water well presses its water into the pipes from.
      {"well.water.tank",
       [](Builder& b, const PartDef&) {
         b.tube({15.5f, 3, 9.5f}, {15.5f, 4.4f, 9.5f}, 2.1f, {}, 24), b.tube({15.5f, 4.4f, 9.5f}, {15.5f, 12.5f, 9.5f}, 1.8f, {}, 24);
         b.tube({15.5f, 12.5f, 9.5f}, {15.5f, 13.6f, 9.5f}, 1.8f, 0.7f, 24), b.tube({15.5f, 13.6f, 9.5f}, {15.5f, 14.4f, 9.5f}, 0.3f, {}, 10);
         for (const float y : {5.6f, 11.4f}) b.tube({15.5f, y, 9.5f}, {15.5f, y + 0.35f, 9.5f}, 1.95f, {}, 24);
         // From the hole, and out at the side.
         b.tube({11.5f, 6.6f, 9.5f}, {15.5f, 6.6f, 9.5f}, 0.45f, {}, 12), b.tube({15.5f, 5.5f, 9.5f}, {20, 5.5f, 9.5f}, 0.45f, {}, 12);
         b.tube({19.3f, 5.5f, 9.5f}, {20, 5.5f, 9.5f}, 0.75f, {}, 16);
       }},
      // These hang on the rope, `y` 0 where that holds them.
      {"drill.core.head",
       [](Builder& b, const PartDef&) {
         b.box({-1.3f, -1.6f, -0.7f}, {1.3f, 0, 0.7f}), b.tube({0, -5, 0}, {0, -1.6f, 0}, 1.5f, {}, 20), b.tube({0, -5.8f, 0}, {0, -5, 0}, 0.7f, 1.5f, 20);
         b.box({-2.1f, -4.4f, -0.4f}, {2.1f, -3.4f, 0.4f});
       }},
      {"drill.core.string",
       [](Builder& b, const PartDef&) {
         b.tube({0, -52, 0}, {0, -5, 0}, 0.36f, {}, 10);
         // Something to see it turn by.
         for (float y = -48; y < -8; y += 6) {
           b.tube({0, y - 0.7f, 0}, {0, y + 0.7f, 0}, 0.58f, {}, 12);
           for (int i = 0; i < 3; ++i) {
             const float turn = float(i) * 2.0944f;
             b.tube({std::cos(turn) * 0.6f, y - 0.6f, std::sin(turn) * 0.6f}, {std::cos(turn + 0.8f) * 0.6f, y + 0.6f, std::sin(turn + 0.8f) * 0.6f}, 0.16f, {}, 6);
           }
         }
       }},
      // As long as a cell, down from the wheel.
      {"drill.core.rope", [](Builder& b, const PartDef&) { b.tube({-0.5f, -1, 0}, {-0.5f, 0, 0}, 0.09f, {}, 6), b.tube({0.5f, -1, 0}, {0.5f, 0, 0}, 0.09f, {}, 6); }},
      // Valves one on the other over the hole, and an arm to each side.
      {"well.head",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 5;
         const auto up = [&](float lo, float hi, float wide) { b.tube({kM, lo, kM}, {kM, hi, kM}, wide, {}, 24); };
         up(0, 2.5f, 4.6f), up(2.5f, 3, 2.9f), up(2.6f, 5, 1.3f), up(5, 5.5f, 1.9f);
         b.box({kM - 1.7f, 5.5f, kM - 1.5f}, {kM + 1.7f, 8, kM + 1.5f});
         up(8, 8.5f, 1.9f), up(8.5f, 9.4f, 1.1f), up(9.4f, 12, 0.8f), up(12, 12.4f, 1.3f), up(12.4f, 13.4f, 0.9f);
         for (const float way : {-1.0f, 1.0f}) {
           b.tube({kM + way * 1.6f, 7, kM}, {kM + way * 4.2f, 7, kM}, 0.6f, {}, 18), b.tube({kM + way * 4.2f, 7, kM}, {kM + way * 5.5f, 7, kM}, Builder::kPipe, {}, 16), b.flange({kM + way * 5.5f, 7, kM}, {way, 0, 0}), b.tube({kM + way * 4, 7, kM}, {kM + way * 4.3f, 7, kM}, 1, {}, 18);
         }
       }},
      {"well.head.wheel",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 5;
         const auto wheel = [&](Vec3 middle, float wide, bool front) {
           const auto at = [&](float turn, float far) {
             const float c = std::cos(turn) * far, s = std::sin(turn) * far;
             return middle + (front ? Vec3{c, s, 0} : Vec3{c, 0, s});
           };
           for (int i = 0; i < 16; ++i) b.tube(at(float(i) * 0.3927f, wide), at(float(i + 1) * 0.3927f, wide), 0.16f, {}, 8);
           for (int i = 0; i < 4; ++i) b.tube(middle, at(float(i) * 1.5708f, wide), 0.12f, {}, 6);
         };
         b.tube({kM, 7.0f, kM + 1.4f}, {kM, 7.0f, kM + 3}, 0.3f, {}, 10), wheel({kM, 7.0f, kM + 3}, 1.7f, true);
         b.tube({kM, 10.6f, kM + 0.7f}, {kM, 10.6f, kM + 2}, 0.25f, {}, 10), wheel({kM, 10.6f, kM + 2}, 1.2f, true);
       }},
      // A drum on two feet: what comes from the well in at one end, oil out low at
      // the other, and the gas up a pipe to be burnt.
      {"oil.separator",
       [](Builder& b, const PartDef&) {
         constexpr float kY = 5, kZ = 3;
         b.box({-0.4f, 0, -0.4f}, {17.5f, 1.1f, 6.4f});
         for (const float x : {4.5f, 13.5f}) b.box({x - 0.7f, 1.1f, 1}, {x + 0.7f, 3.6f, 5});
         b.tube({3, kY, kZ}, {15, kY, kZ}, 2.5f, {}, 32), b.tube({1.9f, kY, kZ}, {3, kY, kZ}, 1.5f, 2.5f, 32), b.tube({15, kY, kZ}, {16.1f, kY, kZ}, 2.5f, 1.5f, 32);
         for (const float x : {3.4f, 9.0f, 14.6f}) b.tube({x - 0.15f, kY, kZ}, {x + 0.15f, kY, kZ}, 2.62f, {}, 32);
         b.pipe({-0.5f, kY, kZ}, {2, kY, kZ}, true, false);
         b.pipe({14, 3, kZ}, {14, 2, kZ}, false, false), b.pipe({14, 2, kZ}, {19.5f, 2, kZ}, false, true);
         b.pipe({9, 3, kZ}, {9, 2, kZ}, false, false), b.pipe({9, 2, kZ}, {9, 2, 6.5f}, false, true);
         b.tube({5, 7, kZ}, {5, 8.4f, kZ}, 0.8f, {}, 18), b.tube({5, 8.4f, kZ}, {5, 40, kZ}, 0.36f, {}, 14), b.tube({5, 40, kZ}, {5, 41, kZ}, 0.4f, 0.75f, 16);
         for (const float y : {18, 29}) b.tube({5, y, kZ}, {5, y + 0.3f, kZ}, 0.6f, {}, 14);
         b.tube({10.5f, 7.4f, kZ}, {10.5f, 9, kZ}, 0.3f, {}, 10), b.tube({10.5f, 9.2f, kZ - 0.25f}, {10.5f, 9.2f, kZ + 0.25f}, 0.75f, {}, 18);
       }},
      // Open tanks on a frame, a sieve over them, and a belt for the rock.
      {"drill.mud",
       [](Builder& b, const PartDef&) {
         for (const float z : {-0.4f, 8.0f}) b.box({-0.4f, 1, z}, {20.4f, 7.4f, z + 0.4f});
         for (const float x : {-0.4f, 9.8f, 20.0f}) b.box({x, 1, -0.4f}, {x + 0.4f, 7.4f, 8.4f});
         b.box({-0.4f, 1, -0.4f}, {20.4f, 1.4f, 8.4f});
         for (const float x : {3.0f, 6.4f, 13.4f, 16.8f})
           for (const float z : {-0.75f, 8.4f}) b.box({x, 1, z}, {x + 0.4f, 7.2f, z + 0.35f});
         b.pipe({-0.5f, 2, 4}, {0, 2, 4}, true, false);
       }},
      {"drill.mud.frame",
       [](Builder& b, const PartDef&) {
         for (const float z : {0.2f, 6.8f}) b.box({-0.8f, 0, z}, {21, 1, z + 1});
         // The sieve, which leans to the belt.
         for (const float x : {14.6f, 19.0f})
           for (const float z : {1.0f, 6.6f}) b.box({x, 7, z}, {x + 0.4f, 9.4f, z + 0.4f});
         b.tube({14, 10.4f, 4}, {20, 9.4f, 4}, 0.4f, {}, 4);
         for (const float z : {0.8f, 7.2f}) b.tube({14, 10.7f, z}, {20, 9.7f, z}, 0.45f, {}, 4);
         for (int i = 0; i < 6; ++i) b.tube({14.4f + float(i), 10.3f - float(i) / 6, 0.8f}, {14.4f + float(i), 10.3f - float(i) / 6, 7.2f}, 0.16f, {}, 8);
         // The belt, up to where it lets go of it.
         for (const float z : {2.6f, 5.4f}) b.tube({18, 7.8f, z}, {31, 11.6f, z}, 0.4f, {}, 4);
         for (int i = 0; i < 14; ++i) b.tube({18.2f + float(i) * 0.97f, 8 + float(i) * 0.283f, 2.6f}, {18.2f + float(i) * 0.97f, 8 + float(i) * 0.283f, 5.4f}, 0.36f, {}, 10);
         for (const float z : {2.6f, 5.4f}) b.tube({26, 10, z}, {23, 0, z}, 0.35f, {}, 4);
         // Pump and hose.
         b.tube({2, 8, 1.6f}, {2, 8, 4.4f}, 1, {}, 18), b.box({1.2f, 7.4f, 1.4f}, {2.8f, 8, 6.6f}), b.box({1.1f, 8, 4.4f}, {2.9f, 9.6f, 6.6f});
       }},
      {"drill.mud.full",
       [](Builder& b, const PartDef&) { b.box({0, 0, 0}, {9.8f, 0.05f, 8}), b.box({10.2f, 0, 0}, {20, 0.05f, 8}); }},
      {"pipe.tank.large",
       [](Builder& b, const PartDef&) {
         constexpr float kM = 9.5f, kWide = 9.4f, kTop = 17.5f;
         b.tube({kM, -0.5f, kM}, {kM, 0.1f, kM}, kWide + 0.4f, {}, 56), b.tube({kM, 0.1f, kM}, {kM, kTop, kM}, kWide, {}, 56);
         b.tube({kM, kTop, kM}, {kM, kTop + 1.7f, kM}, kWide, 0.9f, 56), b.tube({kM, kTop + 1.6f, kM}, {kM, kTop + 2, kM}, 0.9f, {}, 20);
         for (const float y : {5.8f, 11.6f, 17.3f}) b.tube({kM, y, kM}, {kM, y + 0.25f, kM}, kWide + 0.12f, {}, 56);
         // Where pipes go on, at the middle of cells.
         b.pipe({9, 1, 2}, {9, 1, -0.5f}, false, true), b.pipe({9, 1, 17}, {9, 1, 19.5f}, false, true);
         b.pipe({2, 1, 9}, {-0.5f, 1, 9}, false, true), b.pipe({17, 1, 9}, {19.5f, 1, 9}, false, true);
         // A ladder up its side.
         for (const float x : {12.4f, 14.0f}) b.tube({x, -0.3f, 0.75f}, {x, kTop + 0.8f, 0.75f}, 0.12f, {}, 6);
         for (float y = 0.8f; y < kTop; y += 1.2f) b.tube({12.4f, y, 0.75f}, {14, y, 0.75f}, 0.09f, {}, 6);
       }},
      // An engine and what it turns on one frame, with the cooler at the end.
      {"power.generator",
       [](Builder& b, const PartDef&) {
         b.tube({2.2f, 4, 3.5f}, {6.4f, 4, 3.5f}, 2.3f, {}, 28), b.tube({1.8f, 4, 3.5f}, {2.2f, 4, 3.5f}, 1.7f, 2.3f, 28), b.box({2.6f, 1.2f, 1.8f}, {6, 2.4f, 5.2f});
         b.box({7, 1.2f, 1.9f}, {14, 5.8f, 5.1f});
         b.box({2.8f, 6.1f, 2.4f}, {5.8f, 8.6f, 4.6f});
       }},
      {"power.generator.frame",
       [](Builder& b, const PartDef&) {
         b.box({-0.3f, 0.1f, 0.2f}, {17.3f, 1.2f, 6.8f});
         for (int i = 0; i < 4; ++i) {
           const float x = 8.1f + 1.6f * float(i);
           b.box({x - 0.65f, 5.8f, 2.5f}, {x + 0.65f, 6.7f, 4.5f});
           b.tube({x, 5.2f, 5}, {x, 5.2f, 5.7f}, 0.35f, {}, 12);
         }
         b.tube({7.6f, 5.2f, 5.7f}, {13.4f, 5.2f, 5.7f}, 0.32f, {}, 12), b.tube({12.9f, 5.2f, 5.7f}, {12.9f, 8.2f, 5.7f}, 0.32f, {}, 12);
         b.tube({12.9f, 8.2f, 5.7f}, {12.9f, 9.8f, 5.7f}, 0.7f, {}, 18), b.tube({12.9f, 9.8f, 5.7f}, {12.9f, 10.6f, 5.7f}, 0.32f, {}, 12);
         b.tube({8, 3, 5.1f}, {8, 3, 5.6f}, 0.55f, {}, 16), b.tube({9.6f, 3, 5.1f}, {9.6f, 3, 5.6f}, 0.55f, {}, 16), b.tube({6.3f, 4, 3.5f}, {7, 4, 3.5f}, 1.2f, {}, 20);
         b.box({15, 1.2f, 0.7f}, {16.2f, 7.6f, 1.2f}), b.box({15, 1.2f, 5.8f}, {16.2f, 7.6f, 6.3f}), b.box({15, 7, 0.7f}, {16.2f, 7.6f, 6.3f}), b.box({15, 1.2f, 0.7f}, {16.2f, 1.8f, 6.3f}), b.box({15, 1.8f, 1.2f}, {15.2f, 7, 5.8f});
         b.tube({14, 5.4f, 3.5f}, {15.1f, 5.4f, 3.5f}, 0.35f, {}, 12);
         b.box({3.1f, 6.7f, 4.6f}, {5.5f, 8.1f, 4.72f});
         b.pipe({-0.5f, 2, 3}, {2.2f, 2, 3}, true, false);
       }},
      // Round its own axle, which is along X.
      {"power.generator.fan",
       [](Builder& b, const PartDef&) {
         b.tube({-0.3f, 0, 0}, {0.35f, 0, 0}, 0.5f, {}, 16);
         for (int i = 0; i < 6; ++i) {
           const float a = float(i) * 1.0472f, c = std::cos(a), s = std::sin(a);
           b.tube({-0.1f, c * 0.4f, s * 0.4f}, {0.1f, c * 2.2f, s * 2.2f}, 0.2f, 0.42f, 8);
         }
       }},
      // A cabinet with two doors.
      {"power.battery",
       [](Builder& b, const PartDef&) {
         b.box({-0.35f, 0.75f, -0.3f}, {3.35f, 4.3f, 1.3f});
         b.box({-0.22f, 1.0f, 1.3f}, {1.12f, 4.1f, 1.37f}), b.box({1.88f, 1.0f, 1.3f}, {3.22f, 4.1f, 1.37f});
       }},
      {"power.battery.dark",
       [](Builder& b, const PartDef&) {
         b.box({-0.45f, 0, -0.4f}, {3.45f, 0.75f, 1.4f}), b.box({-0.42f, 4.3f, -0.37f}, {3.42f, 4.45f, 1.42f});
         b.box({1.22f, 0.95f, 1.28f}, {1.78f, 4.15f, 1.36f});
         for (int i = 0; i < 5; ++i)
           for (const float x : {0.08f, 2.18f}) b.box({x, 1.25f + 0.2f * float(i), 1.37f}, {x + 0.74f, 1.33f + 0.2f * float(i), 1.39f});
         for (const float x : {0.92f, 2.0f}) b.box({x, 2.6f, 1.37f}, {x + 0.08f, 3.2f, 1.46f});
       }},
      // Where its cables end: blue goes in, amber comes out.
      {"power.battery.end",
       [](Builder& b, const PartDef&) {
         b.tube({0, 0, 0}, {0, 0.14f, 0}, 0.36f, {}, 18), b.tube({0, 0.14f, 0}, {0, 0.55f, 0}, 0.2f, {}, 14);
         b.tube({0, 0.28f, 0}, {0, 0.36f, 0}, 0.3f, {}, 16), b.tube({0, 0.55f, 0}, {0, 0.72f, 0}, 0.13f, {}, 12);
       }},
      {"power.battery.bar", [](Builder& b, const PartDef&) { b.box({-0.18f, 0, 0}, {0.18f, 3, 0.05f}); }},
      // A foot, and a post for what turns on it.
      {"power.solar",
       [](Builder& b, const PartDef&) {
         b.box({5.6f, 0, 5.6f}, {12.4f, 2.1f, 12.4f});
         b.tube({9, 2.1f, 9}, {9, 2.5f, 9}, 1.3f, {}, 24), b.tube({9, 2.5f, 9}, {9, 8.4f, 9}, 0.72f, 0.55f, 24);
         for (const Vec3 at : {Vec3{8.0f, 0, 8.0f}, Vec3{10.0f, 0, 8.0f}, Vec3{8.0f, 0, 10.0f}, Vec3{10.0f, 0, 10.0f}}) b.tube({at.x, 2.1f, at.z}, {at.x, 2.35f, at.z}, 0.16f, {}, 6);
         b.box({10.6f, 2.1f, 10.6f}, {11.8f, 5.0f, 11.8f}), b.tube({11.2f, 5, 11.2f}, {11.2f, 5.35f, 11.2f}, 0.18f, {}, 12);
       }},
      // Both round the top of the post.
      {"power.solar.yoke",
       [](Builder& b, const PartDef&) {
         b.tube({0, -1.9f, 0}, {0, -0.9f, 0}, 0.95f, {}, 24), b.box({-1.6f, -1.1f, -0.45f}, {1.6f, -0.75f, 0.45f});
         for (const float x : {-1.6f, 1.25f}) b.box({x, -1.1f, -0.45f}, {x + 0.35f, 0.4f, 0.45f});
       }},
      {"power.solar.frame",
       [](Builder& b, const PartDef&) {
         b.tube({-7.4f, 0, 0}, {7.4f, 0, 0}, 0.3f, {}, 16);
         for (const float x : {-6.6f, -2.6f, 2.6f, 6.6f}) b.box({x - 0.14f, 0.1f, -4.7f}, {x + 0.14f, 0.5f, 4.7f});
         for (const float z : {-5.0f, -0.09f, 4.82f}) b.box({-8, 0.5f, z}, {8, 0.85f, z + 0.18f});
         for (int i = 0; i < 5; ++i) {
           const float x = -8 + 3.955f * float(i);
           b.box({x, 0.5f, -5}, {x + 0.18f, 0.85f, 5});
         }
         b.box({-8, 0.5f, -5}, {8, 0.6f, 5});
       }},
      {"power.solar.cells",
       [](Builder& b, const PartDef&) {
         for (int i = 0; i < 4; ++i)
           for (int k = 0; k < 2; ++k)
             for (int m = 0; m < 4; ++m)
               for (int n = 0; n < 5; ++n) {
                 const float x = -7.76f + 3.955f * float(i) + 0.93f * float(m), z = -4.76f + 4.91f * float(k) + 0.93f * float(n);
                 b.box({x, 0.6f, z}, {x + 0.87f, 0.78f, z + 0.87f});
               }
       }},
      // Bottles that hold the pressure to shut it with, and the lever.
      {"well.preventer",
       [](Builder& b, const PartDef&) {
         b.box({-0.4f, 0, -0.4f}, {7.4f, 1.2f, 4.4f});
         b.box({-0.3f, 1.2f, 3.6f}, {7.3f, 6.2f, 4.2f});
         for (int i = 0; i < 4; ++i) {
           const float x = 0.8f + 1.75f * float(i);
           b.tube({x, 1.2f, 1.6f}, {x, 6, 1.6f}, 0.78f, {}, 18), b.tube({x, 6, 1.6f}, {x, 6.7f, 1.6f}, 0.78f, 0.25f, 18), b.tube({x, 6.7f, 1.6f}, {x, 7.2f, 1.6f}, 0.2f, {}, 8);
         }
         b.tube({0.8f, 7, 1.6f}, {6.05f, 7, 1.6f}, 0.16f, {}, 8);
       }},
      {"well.preventer.lever", [](Builder& b, const PartDef&) { b.tube({0, 0, 0}, {0, 2.6f, 0.7f}, 0.14f, {}, 8), b.tube({0, 2.4f, 0.65f}, {0, 3.1f, 0.84f}, 0.32f, {}, 14), b.tube({-0.5f, 0, 0}, {0.5f, 0, 0}, 0.4f, {}, 14); }},
      // A rod with a ring that swims on it.
      {"logic.float",
       [](Builder& b, const PartDef&) {
         b.tube({0, 0.5f, 0}, {0, 0.7f, 0}, 0.42f, {}, 16), b.tube({0, 0.5f, 0}, {0, 6.2f, 0}, 0.07f, {}, 10);
         b.tube({0, 3.1f, 0}, {0, 3.7f, 0}, 0.36f, {}, 16), b.tube({0, 5.9f, 0}, {0, 6.45f, 0}, 0.2f, {}, 12);
       }},
      {"prop.gauge", [](Builder& b, const PartDef&) { b.tube({0, -0.5f, 0}, {0, -0.05f, 0}, 0.1f, {}, 10), b.tube({0, 0.14f, -0.12f}, {0, 0.14f, 0.12f}, 0.34f); }},
      {"prop.bracket",
       [](Builder& b, const PartDef&) {
         b.box({-0.38f, -0.5f, -0.3f}, {0.38f, -0.36f, 0.3f}), b.box({-0.12f, -0.36f, -0.12f}, {0.12f, 0.18f, 0.12f});
         b.box({-0.42f, 0.1f, -0.18f}, {0.42f, 0.24f, 0.18f});
       }},
  };
  return all;
}
}  // namespace

std::map<std::string, PartModel, std::less<>> partModels(const Parts& parts, const std::filesystem::path& models, std::vector<std::string>& wrong) {
  std::map<std::string, PartModel, std::less<>> out;
  std::ifstream in(parts.file, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  std::vector<lookfile::Part> looks;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (glz::read<kLoose>(looks, std::move(text).str())) {
    wrong.push_back(parts.file.string() + ": how parts look makes no sense");
    return out;
  }
  using Moves = ModelPiece::Moves;
  for (const lookfile::Part& look : looks) {
    const PartDef* def = parts.find(look.id);
    if (!def) continue;
    PartModel& model = out[look.id];
    const float grow = def->oil == PartDef::Oil::Rig ? DrillLook::kRig : 1;
    const auto add = [&](const lookfile::Source& from, Moves moves, const std::array<float, 4>& c, float metallic, float roughness, Vec3 pivot = {}) {
      if (from.procedural) {
        const auto shape = shapes().find(from.procedural->_0);
        if (shape == shapes().end()) return wrong.push_back(look.id + ": there is no shape " + from.procedural->_0);
        Builder b;
        b.grow = grow;
        // From the middle of the first cell, but for what hangs in the mast.
        if (moves < Moves::Hoist) b.off = (grow - 1) / 2;
        shape->second(b, *def);
        if (!b.m.indices.empty()) model.pieces.push_back({std::move(b.m), moves, pivot, {c[0], c[1], c[2]}, metallic, roughness, grow});
      } else if (from.model) {
        std::vector<ModelNode> nodes;
        std::string error;
        if (!readModel(models / from.model->_0, nodes, error)) return wrong.push_back(error);
        const Vec3 origin = def->origin() * kCell;
        for (ModelNode& n : nodes) {
          const Moves by = n.name.starts_with("rotor") ? Moves::Rotor : n.name.starts_with("glow") ? Moves::Glow : moves;
          ModelPiece piece{std::move(n.mesh), by, n.at + origin, n.color, n.metallic, n.roughness};
          model.pieces.push_back(std::move(piece));
        }
      }
    };
    // Walls, and the frame of a gate, are nothing but the cells they take.
    if (look.mesh.procedural && !shapes().contains(look.mesh.procedural->_0) && !def->solids.empty()) model.blocks = true;
    else add(look.mesh, Moves::No, look.defaultColor, look.metallic, look.roughness);
    if (look.panel) add(look.panel->mesh, Moves::Panel, look.panel->color, look.panel->metallic, look.panel->roughness);
    if (def->controller) add({.procedural = {{"logic.plc.led"}}, .model = {}}, Moves::Status, {0.15f, 0.15f, 0.18f, 1}, 0.1f, 0.2f);
    if (def->drill || def->oil == PartDef::Oil::Rig || def->oil == PartDef::Oil::Water) {
      const auto piece = [&](const char* name, Moves how, const std::array<float, 4>& color) {
        add({.procedural = {{name}}, .model = {}}, how, color, 0.6f, 0.4f, how == Moves::No ? Vec3{} : (Vec3{9.5f, DrillLook::kTop, 9.5f} * grow + Vec3{1, 1, 1} * ((grow - 1) / 2)) * kCell);
      };
      piece("drill.core.skid", Moves::No, {0.24f, 0.27f, 0.31f, 1}), piece("drill.core.rope", Moves::Rope, {0.12f, 0.12f, 0.13f, 1});
      piece("drill.core.head", Moves::Hoist, {0.95f, 0.75f, 0.12f, 1}), piece("drill.core.string", Moves::String, {0.55f, 0.57f, 0.6f, 1});
    }
    if (def->mast) {
      add({.procedural = {{"nav.vor.red"}}, .model = {}}, Moves::No, {0.8f, 0.1f, 0.07f, 1}, 0.2f, 0.5f);
      add({.procedural = {{"nav.vor.light"}}, .model = {}}, Moves::Blink, {0.35f, 0.04f, 0.03f, 1}, 0, 0.3f);
    }
    if (def->oil == PartDef::Oil::Thumper) {
      constexpr Vec3 kHook{9.5f, ThumperLook::kTop, 9.5f};
      add({.procedural = {{"seismic.thumper.dark"}}, .model = {}}, Moves::No, {0.16f, 0.17f, 0.19f, 1}, 0.6f, 0.4f);
      add({.procedural = {{"seismic.thumper.weight"}}, .model = {}}, Moves::Weight, {0.22f, 0.23f, 0.25f, 1}, 0.7f, 0.35f, kHook * kCell);
      add({.procedural = {{"seismic.thumper.band"}}, .model = {}}, Moves::Weight, {0.93f, 0.66f, 0.1f, 1}, 0.2f, 0.45f, kHook * kCell);
      add({.procedural = {{"drill.core.rope"}}, .model = {}}, Moves::Sling, {0.12f, 0.12f, 0.13f, 1}, 0.6f, 0.4f, kHook * kCell);
    }
    if (def->oil == PartDef::Oil::Water) add({.procedural = {{"well.water.tank"}}, .model = {}}, Moves::No, {0.82f, 0.86f, 0.9f, 1}, 0.55f, 0.35f);
    if (def->oil == PartDef::Oil::Separator) add({.procedural = {{"well.head.wheel"}}, .model = {}}, Moves::Flame, {1, 0.42f, 0.08f, 1}, 0, 1, Vec3{5, 40.6f, 3} * kCell);
    if (def->oil == PartDef::Oil::Generator) add({.procedural = {{"power.generator.frame"}}, .model = {}}, Moves::No, {0.1f, 0.11f, 0.125f, 1}, 0.5f, 0.45f);
    if (def->oil == PartDef::Oil::Generator) add({.procedural = {{"power.generator.fan"}}, .model = {}}, Moves::Fan, {0.5f, 0.52f, 0.55f, 1}, 0.4f, 0.5f, Vec3{15.7f, 4.4f, 3.5f} * kCell);
    if (def->battery) {
      add({.procedural = {{"power.battery.dark"}}, .model = {}}, Moves::No, {0.13f, 0.14f, 0.16f, 1}, 0.4f, 0.45f);
      add({.procedural = {{"power.battery.end"}}, .model = {}}, Moves::No, {0.08f, 0.36f, 0.85f, 1}, 0.1f, 0.35f, Vec3{0.3f, 4.45f, 0.5f} * kCell);
      add({.procedural = {{"power.battery.end"}}, .model = {}}, Moves::No, {0.95f, 0.5f, 0.05f, 1}, 0.1f, 0.35f, Vec3{2.7f, 4.45f, 0.5f} * kCell);
      add({.procedural = {{"power.battery.bar"}}, .model = {}}, Moves::Charge, {0.12f, 0.8f, 0.3f, 1}, 0, 0.4f, Vec3{1.5f, 1.05f, 1.36f} * kCell);
    }
    if (def->solar) {
      constexpr Vec3 kTop{9, 10, 9};
      add({.procedural = {{"power.solar.yoke"}}, .model = {}}, Moves::Yoke, {0.2f, 0.21f, 0.23f, 1}, 0.5f, 0.45f, kTop * kCell);
      add({.procedural = {{"power.solar.frame"}}, .model = {}}, Moves::Sunward, {0.72f, 0.74f, 0.76f, 1}, 0.7f, 0.35f, kTop * kCell);
      add({.procedural = {{"power.solar.cells"}}, .model = {}}, Moves::Sunward, {0.02f, 0.045f, 0.16f, 1}, 0.35f, 0.12f, kTop * kCell);
    }
    if (def->oil == PartDef::Oil::Injector) add({.procedural = {{"well.head.wheel"}}, .model = {}}, Moves::No, {0.85f, 0.85f, 0.82f, 1}, 0.3f, 0.4f);
    if (def->oil == PartDef::Oil::Mud) {
      add({.procedural = {{"drill.mud.frame"}}, .model = {}}, Moves::No, {0.2f, 0.21f, 0.22f, 1}, 0.5f, 0.5f);
      add({.procedural = {{"drill.mud.full"}}, .model = {}}, Moves::Mud, {0.21f, 0.15f, 0.09f, 1}, 0, 0.18f, Vec3{0, 1.5f, 0} * kCell);
    }
    if (def->oil == PartDef::Oil::Head) add({.procedural = {{"well.head.wheel"}}, .model = {}}, Moves::No, {0.75f, 0.1f, 0.08f, 1}, 0.3f, 0.4f);
    if (def->oil == PartDef::Oil::Preventer) add({.procedural = {{"well.preventer.lever"}}, .model = {}}, Moves::Lever, {0.95f, 0.8f, 0.1f, 1}, 0.2f, 0.4f, Vec3{3.5f, 4.5f, 4.5f} * kCell);
    if (def->board) add({.procedural = {{"prop.map_board.sheet"}}, .model = {}}, Moves::Screen, {0.1f, 0.2f, 0.36f, 1}, 0, 0.85f);
    if (look.id == "logic.hmi") add({.procedural = {{"logic.hmi.screen"}}, .model = {}}, Moves::Screen, {0.05f, 0.07f, 0.09f, 1}, 0, 0.25f);
  }
  return out;
}

bool readModel(const std::filesystem::path& file, std::vector<ModelNode>& out, std::string& error) {
  const auto glb = readGlb(file, error);
  if (!glb) return false;
  // Moved, turned and scaled, all the way down.
  struct Frame {
    Vec3 at{}, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
    Vec3 along(Vec3 v) const { return x * v.x + y * v.y + z * v.z; }
  };
  std::vector<Frame> frames;
  for (const Glb::Node& n : glb->nodes) {
    const Frame up = n.parent >= 0 ? frames[size_t(n.parent)] : Frame{};
    const Frame f{up.at + up.along(n.at), up.along(n.turn.turn({n.scale.x, 0, 0})), up.along(n.turn.turn({0, n.scale.y, 0})), up.along(n.turn.turn({0, 0, n.scale.z}))};
    frames.push_back(f);
    const bool mirrored = dot(cross(f.x, f.y), f.z) < 0;
    for (const uint32_t which : n.meshes) {
      const Glb::Mesh& m = glb->meshes[which];
      ModelNode& node = out.emplace_back();
      node.name = n.name, node.at = f.at, node.color = m.surface.color, node.metallic = m.surface.metallic, node.roughness = m.surface.roughness;
      for (size_t i = 0; i < m.at.size(); ++i) {
        const Vec3 p = f.along(m.at[i]), v = m.facing[i];
        // A normal is not scaled as what it stands on.
        Vec3 facing = (cross(f.y, f.z) * v.x + cross(f.z, f.x) * v.y + cross(f.x, f.y) * v.z) * (mirrored ? -1.0f : 1.0f);
        facing = length(facing) > 0 ? normalized(facing) : Vec3{0, 1, 0};
        node.mesh.vertices.push_back({{p.x, p.y, p.z}, {facing.x, facing.y, facing.z}, {m.uv[i][0], m.uv[i][1]}});
      }
      node.mesh.indices = m.indices;
      if (mirrored)
        for (size_t k = 0; k < node.mesh.indices.size(); k += 3) std::swap(node.mesh.indices[k + 1], node.mesh.indices[k + 2]);
    }
  }
  return true;
}

namespace {

/// One side of a box of cells, out along an axis.
void addSide(Mesh& to, const Grid& grid, const CellBox& cells, int axis, bool front) {
  const auto [middle, half] = metres(grid, cells);
  const std::array<float, 3> mid{middle.x, middle.y, middle.z}, by{half.x, half.y, half.z};
  // The next two axes in turn make a right-handed corner with it.
  const int u = (axis + 1) % 3, v = (axis + 2) % 3;
  const uint32_t first = uint32_t(to.vertices.size());
  constexpr float kCorners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
  for (const auto& corner : kCorners) {
    LFVertex& vertex = to.vertices.emplace_back();
    float *p = vertex.position, *n = vertex.normal;
    p[axis] = mid[axis] + (front ? by[axis] : -by[axis]);
    p[u] = mid[u] + corner[0] * by[u], p[v] = mid[v] + corner[1] * by[v];
    n[0] = n[1] = n[2] = 0, n[axis] = front ? 1 : -1;
    // A square metre of it lies the same way everywhere on the grid.
    vertex.uv[0] = axis == 0 ? -n[0] * p[2] : axis == 1 ? p[0] : n[2] * p[0];
    vertex.uv[1] = axis == 1 ? n[1] * p[2] : -p[1];
  }
  for (const uint32_t i : {0, 1, 2, 0, 2, 3}) to.indices.push_back(first + (front || !i ? i : 4 - i));
}

}  // namespace

void addBlocks(std::array<Mesh, kBlockMaterials>& to, const Grid& grid, std::span<const Block> blocks) {
  if (blocks.empty()) return;
  using Cell3 = std::array<int64_t, 3>;
  Cell3 lo, hi;
  lo.fill(std::numeric_limits<int64_t>::max()), hi.fill(std::numeric_limits<int64_t>::min());
  for (const Block& b : blocks)
    for (size_t i = 0; i < 3; ++i) lo[i] = std::min<int64_t>(lo[i], b.cells.lo[i]), hi[i] = std::max<int64_t>(hi[i], b.cells.hi[i]);
  // With nothing all round, so that each cell has a neighbour.
  Cell3 size;
  double volume = 1;
  for (size_t i = 0; i < 3; ++i) size[i] = hi[i] - lo[i] + 3, volume *= double(size[i]);
  // They are of one piece of a construct. If they are not, each is by itself.
  if (volume > double(1 << 24)) {
    for (const Block& b : blocks)
      for (int axis = 0; axis < 3; ++axis)
        for (const bool front : {false, true}) addSide(to[std::min(b.material, kBlockMaterials - 1)], grid, b.cells, axis, front);
    return;
  }
  const Cell3 stride{1, size[0], size[0] * size[1]};
  std::vector<uint8_t> all(size_t(volume), 0);
  for (const Block& b : blocks)
    for (int64_t z = b.cells.lo[2]; z <= b.cells.hi[2]; ++z)
      for (int64_t y = b.cells.lo[1]; y <= b.cells.hi[1]; ++y) {
        const size_t row = size_t((b.cells.lo[0] - lo[0] + 1) + (y - lo[1] + 1) * stride[1] + (z - lo[2] + 1) * stride[2]);
        std::fill_n(all.begin() + ptrdiff_t(row), b.cells.hi[0] - b.cells.lo[0] + 1, uint8_t(1 + std::min(b.material, kBlockMaterials - 1)));
      }

  std::vector<uint8_t> seen;
  for (size_t axis = 0; axis < 3; ++axis) {
    const size_t u = (axis + 1) % 3, v = (axis + 2) % 3;
    const int64_t wide = size[u] - 2, high = size[v] - 2;
    seen.resize(size_t(wide * high));
    for (int64_t deep = 1; deep <= size[axis] - 2; ++deep)
      for (const bool front : {false, true}) {
        const int64_t next = front ? stride[axis] : -stride[axis];
        for (int64_t j = 0; j < high; ++j)
          for (int64_t i = 0; i < wide; ++i) {
            const int64_t at = deep * stride[axis] + (i + 1) * stride[u] + (j + 1) * stride[v];
            seen[size_t(j * wide + i)] = all[size_t(at + next)] ? 0 : all[size_t(at)];
          }
        // As far along as it goes, then as many such rows as there are.
        for (int64_t j = 0; j < high; ++j)
          for (int64_t i = 0; i < wide;) {
            const uint8_t is = seen[size_t(j * wide + i)];
            if (!is) {
              ++i;
              continue;
            }
            int64_t w = 1, h = 1;
            while (i + w < wide && seen[size_t(j * wide + i + w)] == is) ++w;
            const auto same = [&](int64_t row) {
              const auto from = seen.begin() + ptrdiff_t(row * wide + i);
              return std::all_of(from, from + w, [is](uint8_t c) { return c == is; });
            };
            while (j + h < high && same(j + h)) ++h;
            for (int64_t row = j; row < j + h; ++row) std::fill_n(seen.begin() + ptrdiff_t(row * wide + i), w, uint8_t(0));
            CellBox cells;
            const auto set = [&](size_t a, int64_t from, int64_t count) {
              cells.lo[a] = decltype(+cells.lo[a])(lo[a] + from), cells.hi[a] = decltype(+cells.hi[a])(lo[a] + from + count - 1);
            };
            set(axis, deep - 1, 1), set(u, i, w), set(v, j, h);
            addSide(to[is - 1u], grid, cells, int(axis), front);
            i += w;
          }
      }
  }
}

Mesh wireMesh() {
  Builder b;
  b.scale = 1;
  b.tube({}, {0, 1, 0}, 1, {}, 6);
  return b.m;
}

Mesh crateMesh() {
  Builder b;
  b.scale = 1;
  constexpr float h = 0.5f, beam = 0.13f, back = 0.035f, gap = 0.012f, inner = h - back - 0.03f;
  // Dark between the boards.
  b.box({-inner, -inner, -inner}, {inner, inner, inner});
  for (int axis = 0; axis < 3; ++axis) {
    // Given with the way out along Z.
    const auto put = [&](Vec3 p, Vec3 q) {
      const auto turn = [&](Vec3 v) { return axis == 0 ? v : axis == 1 ? Vec3{v.z, v.x, v.y} : Vec3{v.y, v.z, v.x}; };
      p = turn(p), q = turn(q);
      b.box({std::min(p.x, q.x), std::min(p.y, q.y), std::min(p.z, q.z)}, {std::max(p.x, q.x), std::max(p.y, q.y), std::max(p.z, q.z)});
    };
    for (const float s : {-1.0f, 1.0f}) {
      for (const float t : {-1.0f, 1.0f}) put({s * h, t * h, -h}, {s * (h - beam), t * (h - beam), h});
      constexpr int kBoards = 4;
      constexpr float wide = (1 - 2 * beam) / kBoards;
      for (int k = 0; k < kBoards; ++k) {
        const float x = -h + beam + wide * float(k);
        put({x + gap / 2, -h + beam, s * (h - back)}, {x + wide - gap / 2, h - beam, s * (inner - 0.001f)});
      }
    }
  }
  return std::move(b.m);
}

BlockMaterial blockMaterial(size_t which) {
  constexpr int n = int(BlockMaterial::kSize);
  constexpr std::array<std::pair<float, float>, kBlockMaterials> kSurface{{{0, 0.9f}, {0, 0.86f}, {0.05f, 0.82f}, {0.65f, 0.42f}}};
  BlockMaterial out;
  std::tie(out.metallic, out.roughness) = kSurface.at(which);
  out.color.assign(size_t(n * n * 4), 255), out.normal.assign(size_t(n * n * 4), 255);
  std::vector<float> height(size_t(n * n));
  // Uneven, the same every time.
  const auto noise = [](int x, int y) {
    uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xffff) / 65535.0f - 0.5f;
  };
  const auto byte = [](float v) { return uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
  for (int y = 0; y < n; ++y)
    for (int x = 0; x < n; ++x) {
      const float u = float(x) / n, v = float(y) / n, grain = noise(x, y) * 0.06f, coarse = noise(x >> 2, y >> 2) * 0.05f;
      Vec3 c;
      float& up = height[size_t(y * n + x)];
      // Courses of so many bricks or stones, every other one half a stone on.
      struct Laid {
        int row, column;
        float across, along;
      };
      const auto laid = [&](float rows, float columns, bool evenFirst) {
        const int row = int(v * rows);
        const float at = std::fmod(u * columns + ((row % 2 == 0) == evenFirst ? 0.0f : 0.5f), columns);
        return Laid{row, int(at), v * rows - float(row), at - std::floor(at)};
      };
      if (which == 0) {
        // The seams of its forms, every half metre.
        const auto near = [](float t) { return std::min(std::fmod(t, 0.5f), 0.5f - std::fmod(t, 0.5f)) < 0.008f; };
        const float seam = near(u) || near(v) ? -0.07f : 0, base = 0.64f + grain + coarse + seam;
        c = {base * 1.02f, base, base * 0.96f}, up = 0.5f + grain * 1.2f + seam * 3;
      } else if (which == 1) {
        const Laid at = laid(8, 4, true);
        if (at.across < 0.11f || at.across > 0.956f || at.along < 0.055f || at.along > 0.978f) {
          const float m = 0.72f + grain * 0.8f;
          c = {m, m * 0.97f, m * 0.92f}, up = 0.18f + grain * 0.5f;
        } else {
          const float tint = noise(at.column + at.row * 17, at.row * 31 + 7) * 0.16f;
          c = {0.68f + tint + grain + coarse * 0.7f, 0.24f + tint * 0.45f + grain * 0.6f, 0.17f + tint * 0.35f + grain * 0.5f};
          up = 0.78f + grain * 1.4f + coarse;
        }
      } else if (which == 2) {
        const Laid at = laid(4, 2, true);
        if (at.across < 0.045f || at.along < 0.025f) {
          const float j = 0.22f + grain * 0.5f;
          c = {j, j, j * 1.04f}, up = 0.2f;
        } else {
          const float s = 0.37f + noise(at.column * 13 + at.row, at.row * 29) * 0.1f + grain + coarse;
          c = {s * 0.97f, s, s * 1.05f}, up = 0.72f + (grain + coarse) * 1.5f;
        }
      } else {
        const float a = std::fmod(u * 2, 1.0f), b = std::fmod(v * 2, 1.0f), brush = noise(x >> 3, y) * 0.04f;
        const bool seam = std::min(a, b) < 0.02f || std::max(a, b) > 0.98f;
        const float base = (seam ? 0.28f : 0.48f) + brush + grain * 0.4f;
        c = {base * 0.94f, base * 0.98f, base * 1.05f}, up = seam ? 0.25f : 0.72f + brush;
      }
      uint8_t* to = &out.color[size_t(y * n + x) * 4];
      to[0] = byte(c.x), to[1] = byte(c.y), to[2] = byte(c.z);
    }
  for (int y = 0; y < n; ++y)
    for (int x = 0; x < n; ++x) {
      const auto at = [&](int p, int q) { return height[size_t(((q + n) % n) * n + (p + n) % n)]; };
      const Vec3 up = normalized(Vec3{(at(x - 1, y) - at(x + 1, y)) * 2.6f, (at(x, y - 1) - at(x, y + 1)) * 2.6f, 1});
      uint8_t* to = &out.normal[size_t(y * n + x) * 4];
      to[0] = byte(up.x / 2 + 0.5f), to[1] = byte(up.y / 2 + 0.5f), to[2] = byte(up.z / 2 + 0.5f);
    }
  return out;
}

}  // namespace forge
