#include "forge/math.hpp"

#include <gtest/gtest.h>

namespace forge {
namespace {

static_assert(sizeof(Vec3) == 4 * sizeof(float) && alignof(Vec3) == alignof(hlslpp::float3));
static_assert(sizeof(DVec3) == 4 * sizeof(double) && alignof(DVec3) == alignof(hlslpp::double3));
static_assert(sizeof(PackedVec3) == 3 * sizeof(float) && alignof(PackedVec3) == alignof(float));
static_assert(sizeof(Quat) == 4 * sizeof(float));
static_assert(std::is_aggregate_v<Vec3> && std::is_aggregate_v<DVec3> && std::is_aggregate_v<Quat>);

template <class T>
consteval bool vectorConstants() {
  constexpr Vec<T> x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
  auto v = 3 * x;
  v += 4 * y;
  if (length(v) != 5 || dot(v, y) != 4 || cross(x, y) != z) return false;
  v -= 3 * x;
  return normalized(v) == y && v / 4 == y && normalized(x - x) == Vec<T>{};
}
static_assert(vectorConstants<float>() && vectorConstants<double>());
static_assert(Ray{{1e10, 0, 0}, {-1, 0, 0}}.at(0.25).x == 1e10 - 0.25);
static_assert(normalized(Quat{0, 0, 0, 0}) == Quat{});
static_assert(Vec3(packed({2, -3, 4, 99})) == Vec3{2, -3, 4});

template <class T>
void checkSpareLane() {
  using V = Vec<T>;
  const V a{3, 4, 0, 17}, b{0, 0, 2, -9};
  EXPECT_EQ(a, (V{3, 4, 0}));
  EXPECT_EQ(length(a), 5);
  EXPECT_EQ(dot(a, b), 0);
  EXPECT_EQ(cross(a, b), (V{8, -6, 0}));
  EXPECT_EQ(((a + b) * 2 - b) / 2, (V{3, 4, 1}));
}

TEST(Math, SpareLaneDoesNotAffectXYZ) {
  checkSpareLane<float>();
  checkSpareLane<double>();
  EXPECT_EQ(Quat{}.turn({1, 2, 3, 4}), (Vec3{1, 2, 3}));
}

TEST(Math, ConstantAndSimdRotationsAgree) {
  constexpr Vec3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
  constexpr Quat q = fromAxes(x, z, -y) * fromAxes(y, -x, z);
  static_assert(length(q.turn(x) - z) < 1e-6f);
  static_assert(length(q.inverse().turn(z) - x) < 1e-6f);
  static_assert(fromAxes(x, -y, -z).turn(y) == -y);
  static_assert(fromAxes(-x, y, -z).turn(z) == -z);
  static_assert(fromAxes(-x, -y, z).turn(x) == -x);
  const Vec3 v{2, -3, 4};
  constexpr Vec3 expected = q.turn({2, -3, 4});
  EXPECT_LT(length((fromAxes(x, z, -y) * fromAxes(y, -x, z)).turn(v) - expected), 2e-6f);
}

TEST(Math, VectorArithmetic) {
  const Vec3 a{2, -3, 4}, b{5, 6, 7};
  EXPECT_EQ(dot(a, b), 20);
  EXPECT_EQ(cross(a, b), (Vec3{-45, 6, 27}));
  EXPECT_EQ(cross(DVec3(a), DVec3(b)), (DVec3{-45, 6, 27}));
  EXPECT_EQ(dot(DVec3(a), DVec3(b)), 20);
  EXPECT_EQ(-DVec3(a), (DVec3{-2, 3, -4}));
  EXPECT_EQ(a / 2, (Vec3{1, -1.5f, 2}));
  EXPECT_EQ(DVec3(a) / 2, (DVec3{1, -1.5, 2}));
  EXPECT_EQ(normalized(Vec3{}), Vec3{});
  EXPECT_EQ(normalized(DVec3{}), DVec3{});
  EXPECT_NEAR(length(normalized(a)), 1, 1e-6f);
  EXPECT_NEAR(length(normalized(DVec3(a))), 1, 1e-14);
}

TEST(Math, AxesAndComposition) {
  const Vec3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
  const Quat aroundZ = fromAxes(y, -x, z), aroundX = fromAxes(x, z, -y);
  EXPECT_LT(length(aroundZ.turn(x) - y), 1e-6f);
  EXPECT_LT(length(aroundZ.inverse().turn(y) - x), 1e-6f);
  EXPECT_LT(length((aroundX * aroundZ).turn(x) - z), 1e-6f);
  EXPECT_EQ(normalized(Quat{0, 0, 0, 0}), Quat{});
  EXPECT_EQ(fromAxes(-x, -y, z).turn(x), -x);
}

TEST(Math, TiltedBasisRoundTrips) {
  const Vec3 up = normalized(Vec3{0.36f, 0.8f, -0.48f});
  const Vec3 right = normalized(cross(up, Vec3{0, 0, 1}));
  const Vec3 forward = cross(right, up);
  const Quat q = fromAxes(right, up, forward);
  EXPECT_LT(length(q.turn({1, 0, 0}) - right), 1e-6f);
  EXPECT_LT(length(q.turn({0, 1, 0}) - up), 1e-6f);
  EXPECT_LT(length(q.turn({0, 0, 1}) - forward), 1e-6f);
}

TEST(Ray, KeepsSmallOffsetsAtPlanetaryDistances) {
  const DVec3 centre{1e10, 0, 0};
  const Aabb box{centre - DVec3{0.25, 1, 1}, centre + DVec3{0.25, 1, 1}};
  const Ray segment{centre + DVec3{1, 0, 0}, {-2, 0, 0}};
  ASSERT_EQ(segment.hit(box, 1), 0.375);
  EXPECT_EQ(segment.at(0.375), (DVec3{1e10 + 0.25, 0, 0}));
  EXPECT_FALSE(segment.hit(box, 0.374));
  EXPECT_EQ(segment.hit(box, 0.375), 0.375);
}

TEST(Ray, ClipsParallelInsideAndBehind) {
  const Aabb box{{-1, -1, -1}, {1, 1, 1}};
  EXPECT_EQ((Ray{{}, {1, 0, 0}}.hit(box)), 0);
  EXPECT_EQ((Ray{{1, 3, 1}, {0, -1, 0}}.hit(box)), 2);
  EXPECT_FALSE((Ray{{2, 3, 1}, {0, -1, 0}}.hit(box)));
  EXPECT_FALSE((Ray{{0, 0, 2}, {0, 0, 1}}.hit(box)));
  EXPECT_FALSE((Ray{{-2, 0, 0}, {1, 2, 0}}.hit(box)));
  EXPECT_FALSE((Ray{{}, {0, 1, 0}}.hit(box, -1)));
  EXPECT_EQ((Ray{{0, 0, -2}, {0, 0, 1}}.hitUnitCube()), 1.5);
  EXPECT_FALSE((Ray{{}, {std::numeric_limits<double>::quiet_NaN(), 0, 0}}.hit(box)));
  EXPECT_FALSE((Ray{{}, {1, 0, 0}}.hit({box.hi, box.lo})));
}

}  // namespace
}  // namespace forge
