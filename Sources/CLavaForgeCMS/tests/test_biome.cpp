// Planet surface layers from climate and the stored flow channels.

#include <cmath>

#include <gtest/gtest.h>

#include "voxel/cms/biome.hpp"

using namespace cms;

namespace {

// A gentle, warm, dry, untouched slope at the equator.
BiomeSample ground() {
  BiomeSample s;
  s.height = 100;
  s.up = 0.95f;
  return s;
}

} // namespace

TEST(CmsBiome, LayersAreWeightsAndPairsNeverShareAVertex) {
  // The vertex carries dirt - ice and snow - grass, so a pair meeting on one
  // vertex would cancel instead of blending.
  int samples = 0;
  for (float height = -500; height <= 1600; height += 35)
    for (float latitude : {0.0f, 0.4f, 0.7f, 1.0f})
      for (float up : {0.0f, 0.4f, 0.6f, 0.75f, 0.9f, 1.0f})
        for (float logArea = -1; logArea <= 6.5f; logArea += 0.5f)
          for (float deposit : {-10.0f, -1.0f, -0.2f, 0.0f, 0.1f, 0.5f, 3.0f})
            for (float jitter : {-1.0f, 0.0f, 1.0f}) {
              BiomeSample s{height, latitude, up, logArea < 0 ? 0 : std::pow(10.0f, logArea), deposit, jitter};
              const SurfaceLayers l = planetLayers(s);
              const float sum = l.rock + l.dirt + l.grass + l.snow + l.ice;
              ASSERT_NEAR(sum, 1.0f, 1e-5f) << height << " " << up << " " << logArea;
              for (float w : {l.rock, l.dirt, l.grass, l.snow, l.ice}) ASSERT_GE(w, 0.0f);
              ASSERT_EQ(l.dirt * l.ice, 0.0f) << height << " " << logArea;
              ASSERT_EQ(l.snow * l.grass, 0.0f) << height << " " << latitude << " " << jitter;
              ++samples;
            }
  EXPECT_GT(samples, 100000);
}

TEST(CmsBiome, EachLayerHasItsPlace) {
  BiomeSample s = ground();
  s.up = 0.3f;
  EXPECT_GT(planetLayers(s).rock, 0.99f) << "cliff";

  s = ground();
  s.height = 1100;
  EXPECT_GT(planetLayers(s).snow, 0.99f) << "high ground";
  s.latitude = 1;
  s.height = 100;
  EXPECT_GT(planetLayers(s).snow, 0.99f) << "polar lowland";

  s = ground();
  s.area = 1e4f;
  s.deposit = 0.2f;
  const SurfaceLayers meadow = planetLayers(s);
  EXPECT_GT(meadow.grass, 0.8f) << "wet valley side";

  s = ground();
  s.area = 10;
  const SurfaceLayers dry = planetLayers(s);
  EXPECT_GT(dry.dirt, dry.grass) << "dry slope";
  EXPECT_GT(dry.grass, 0.1f) << "still a little grass";

  s = ground();
  s.area = 5e3f;
  s.deposit = -3;
  EXPECT_GT(planetLayers(s).rock, 0.99f) << "scoured channel";

  s = ground();
  s.area = 1e6f;
  EXPECT_GT(planetLayers(s).rock, 0.99f) << "trunk riverbed";

  s = ground();
  s.height = -200;
  s.area = 1e4f;
  s.deposit = 0.5f;
  const SurfaceLayers seabed = planetLayers(s);
  EXPECT_EQ(seabed.grass, 0.0f);
  EXPECT_GT(seabed.dirt, 0.99f) << "seabed";
}

TEST(CmsBiome, GlaciersReachBelowTheSnowlineWithTheirCatchment) {
  // 180 m below the 700 m equatorial snowline: no snow on open ground,
  // but a large valley still carries ice this far down.
  BiomeSample s = ground();
  s.height = 520;
  EXPECT_EQ(planetLayers(s).snow, 0.0f);
  EXPECT_EQ(planetLayers(s).ice, 0.0f);
  s.area = 1e6f;
  EXPECT_GT(planetLayers(s).ice, 0.99f) << "big catchment";
  s.area = 3e4f;
  EXPECT_EQ(planetLayers(s).ice, 0.0f) << "a small one melts higher up";
  s.height = 650;
  EXPECT_GT(planetLayers(s).ice, 0.5f) << "near the snowline it holds ice";
  s.area = 1e6f;
  s.height = 350;
  EXPECT_EQ(planetLayers(s).ice, 0.0f) << "never down among the grass";
}

TEST(CmsBiome, HollowsHoldSnowLowerThanOpenSlopes) {
  BiomeSample s = ground();
  s.height = 640;
  EXPECT_EQ(planetLayers(s).snow, 0.0f);
  s.deposit = 1;
  EXPECT_GT(planetLayers(s).snow, 0.5f);
}

TEST(CmsBiome, ALargerPlanetHasItsSnowHigher) {
  EXPECT_FLOAT_EQ(climateHeight(500, 10000), 500);
  EXPECT_FLOAT_EQ(climateHeight(500, 1500), 500) << "a small one is as it was";
  EXPECT_NEAR(climateHeight(1212, 30000), 700, 1);
  BiomeSample s = ground();
  s.height = climateHeight(1000, 10000);
  EXPECT_GT(planetLayers(s).snow, 0.9f);
  s.height = climateHeight(1000, 30000);
  EXPECT_EQ(planetLayers(s).snow, 0.0f);
}

TEST(CmsBiome, PackingKeepsEveryLayer) {
  SurfaceLayers l;
  l.dirt = 0.25f;
  l.snow = 0.5f;
  l.rock = 0.25f;
  vec2 p = packLayers(l);
  EXPECT_FLOAT_EQ(float(p.x), 0.25f);
  EXPECT_FLOAT_EQ(float(p.y), 0.5f);
  l = SurfaceLayers{};
  l.ice = 0.6f;
  l.grass = 0.3f;
  l.rock = 0.1f;
  p = packLayers(l);
  EXPECT_FLOAT_EQ(float(p.x), -0.6f);
  EXPECT_FLOAT_EQ(float(p.y), -0.3f);
}
