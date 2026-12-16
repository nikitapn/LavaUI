// 7D: asynchronous reads and read-ahead (docs/forge-voxel-paging.md).
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <thread>
#include <unistd.h>

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/page_cache.hpp"
#include "voxel/cms/planet_asset.hpp"
#include "voxel/cms/snapshot.hpp"

using namespace cms;
using Clock = std::chrono::steady_clock;

namespace {

struct Latency {
  explicit Latency(std::chrono::microseconds us) { page::File::setTestLatency(us); }
  ~Latency() { page::File::setTestLatency({}); }
};

Stroke ball(bool add, vec3 c, float r, int depth) {
  Stroke s;
  s.add = add;
  s.sphere = {c, r};
  s.targetDepth = depth;
  return s;
}

// Triangles of every published chunk, in volume space.
ShadedMesh published(const LFCmsVolume* vol) {
  ShadedMesh m;
  const u32* ids;
  u32 count;
  lf_cms_chunk_ids(vol, &ids, &count);
  for (u32 j = 0; j < count; ++j) {
    float origin[3];
    lf_cms_chunk_origin(vol, ids[j], origin);
    const LFCmsVertex* v;
    const u32* ix;
    u32 nv, ni;
    lf_cms_chunk_mesh_data(vol, ids[j], &v, &nv, &ix, &ni);
    for (u32 i = 0; i < ni; ++i) {
      const auto& p = v[ix[i]];
      m.positions.push_back(vec3(p.position[0] + origin[0], p.position[1] + origin[1], p.position[2] + origin[2]));
      m.normals.push_back(vec3(p.normal[0], p.normal[1], p.normal[2]));
    }
  }
  return m;
}

// Chunk-local float storage rounds positions, so match within eps.
int unmatched(const ShadedMesh& a, const ShadedMesh& b, float eps) {
  const float cell = eps * 8;
  const auto key = [&](ivec3 q) { return (i64(q.x) * 73856093) ^ (i64(q.y) * 19349663) ^ (i64(q.z) * 83492791); };
  HashMap<i64, std::vector<u32>> grid;
  const auto centre = [](const ShadedMesh& m, size_t t) {
    return (m.positions[t * 3] + m.positions[t * 3 + 1] + m.positions[t * 3 + 2]) / 3.0f;
  };
  for (u32 t = 0; t < b.positions.size() / 3; ++t) grid[key(ivec3(hlslpp::floor(centre(b, t) / cell)))].push_back(t);
  std::vector<char> used(b.positions.size() / 3);
  int missing = 0;
  for (size_t t = 0; t < a.positions.size() / 3; ++t) {
    const ivec3 q(hlslpp::floor(centre(a, t) / cell));
    bool found = false;
    for (int k = 0; k < 27 && !found; ++k) {
      const auto it = grid.find(key(q + ivec3(k % 3 - 1, k / 3 % 3 - 1, k / 9 - 1)));
      if (it == grid.end()) continue;
      for (u32 u : it->second) {
        if (used[u]) continue;
        bool same = true;
        for (int v = 0; v < 3 && same; ++v)
          same = float(hlslpp::length(a.positions[t * 3 + v] - b.positions[u * 3 + v])) <= eps;
        if (same) {
          used[u] = 1;
          found = true;
          break;
        }
      }
    }
    missing += !found;
  }
  return missing + int(b.positions.size() / 3) - int(a.positions.size() / 3 - missing);
}

// A sphere world with fine edits spread over its surface, saved to a file.
struct EditedSphere {
  char path[64] = "/tmp/cms-streaming-XXXXXX";
  BrickField resident;
  EditedSphere() {
    const int fd = mkstemp(path);
    if (fd >= 0) close(fd);
    resident.generate(Scene::Sphere, 3, 9);
    // Strokes along the equator, where the flight passes low.
    for (int k = 0; k < 40; ++k) {
      const float a = 6.2831853f * float(k) / 40;
      auto s = ball(k % 3 == 0, vec3(2 * std::cos(a), 0.05f * float(k % 5 - 2), 2 * std::sin(a)), 0.2f, 7);
      s.material = u8(k % 5);
      resident.applyStroke(s);
    }
    std::ofstream out(path, std::ios::binary);
    resident.save(out);
  }
  ~EditedSphere() { std::remove(path); }
  ShadedMesh reference(const LodView& view) const {
    BrickMesher m;
    m.setView(view);
    m.rebuild(resident);
    return m.mesh();
  }
};

LodView orbitView(float t) {
  // Low over the edited equator, so each step needs other fine pages.
  return {vec3(2.12f * std::cos(t), 0.0f, 2.12f * std::sin(t)), 480, 24};
}

struct Flight {
  int publications = 0, mismatches = 0;
  double worstFrameMs = 0;
  LFCmsCacheStats cache{};
};

// Fly with one refresh and one poll per frame, as the engine does. Every
// publication must be the complete edited mesh of the view that started it.
Flight fly(const EditedSphere& world, size_t readAhead, int frames, bool check) {
  Flight f;
  auto* vol = lf_cms_create();
  lf_cms_set_read_ahead(vol, readAhead);
  const auto start = orbitView(0);
  char error[256]{};
  EXPECT_EQ(lf_cms_generate(vol, LF_CMS_SCENE_SPHERE, 3, 9, start.eye.x, start.eye.y, start.eye.z, start.focalPx,
                            start.pixelError, world.path, error, sizeof error), 0) << error;
  lf_cms_set_async(vol, 1);
  int last = 0;
  LodView job = start;
  for (int i = 1; i <= frames; ++i) {
    const auto view = orbitView(0.03f * float(i));
    const auto t0 = Clock::now();
    const bool idle = last != -1;
    lf_cms_refresh_view(vol, view.eye.x, view.eye.y, view.eye.z, view.focalPx, view.pixelError);
    if (idle) job = view;
    last = lf_cms_poll(vol);
    f.worstFrameMs = std::max(f.worstFrameMs, std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
    EXPECT_NE(last, -2);
    if (last == 1) {
      ++f.publications;
      if (check && unmatched(published(vol), world.reference(job), 1e-4f) != 0) ++f.mismatches;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
  }
  lf_cms_set_async(vol, 0);
  lf_cms_cache_stats(vol, &f.cache);
  lf_cms_destroy(vol);
  return f;
}

} // namespace

TEST(CmsPageCache, ConcurrentRequestsShareOneLoadAndFailuresRetry) {
  auto cache = std::make_shared<page::Cache<int>>();
  cache->setBudget(1 << 20);
  std::atomic<int> loads{0};
  const auto slow = [&](int value) {
    return [&, value] {
      ++loads;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      return std::pair{std::make_shared<const int>(value), size_t(4)};
    };
  };
  std::vector<std::thread> readers;
  std::atomic<int> sum{0};
  for (int i = 0; i < 8; ++i) readers.emplace_back([&] { sum += *cache->get(1, slow(7)); });
  for (auto& t : readers) t.join();
  EXPECT_EQ(loads, 1);
  EXPECT_EQ(sum, 56);

  cache->prefetch({{2, 4, slow(9)}}, 1 << 20);
  for (int i = 0; i < 100 && cache->stats().prefetchReads < 1; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_EQ(*cache->get(2, slow(-1)), 9);
  EXPECT_EQ(loads, 2);
  auto stats = cache->stats();
  EXPECT_EQ(stats.prefetchReads, 1u);
  EXPECT_EQ(stats.prefetchHits, 1u);

  // Only the latest plan survives, and only within its budget.
  cache->prefetch({{3, 4, slow(3)}, {4, 4, slow(4)}}, 4);
  for (int i = 0; i < 100 && cache->stats().prefetchReads < 2; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_EQ(cache->stats().prefetchReads, 2u);
  EXPECT_EQ(cache->size(), 3u);

  int attempts = 0;
  const auto flaky = [&] {
    if (++attempts == 1) throw std::runtime_error("bad page");
    return std::pair{std::make_shared<const int>(5), size_t(4)};
  };
  EXPECT_THROW(cache->get(5, flaky), std::runtime_error);
  EXPECT_EQ(*cache->get(5, flaky), 5);
}

TEST(CmsStreaming, FlightOverSlowDiskNeverBlocksOrShowsUneditedTerrain) {
  EditedSphere world;
  std::ifstream probe(world.path, std::ios::binary);
  const SnapshotIndex index(probe);
  ASSERT_GT(index.pages().size(), 10u);
  const Latency slow(std::chrono::milliseconds(4));
  const auto ahead = fly(world, 32u << 20, 60, true);
  const auto demand = fly(world, 0, 60, false);
  std::printf("%zu edits in %zu pages. Read-ahead: %d publications, %llu prefetched, %llu hits, %llu demand reads, "
              "worst frame %.2f ms. Demand only: %d publications, %llu reads, worst frame %.2f ms\n",
              index.edits().size(), index.pages().size(), ahead.publications,
              (unsigned long long)ahead.cache.prefetch_reads, (unsigned long long)ahead.cache.prefetch_hits,
              (unsigned long long)ahead.cache.page_reads, ahead.worstFrameMs, demand.publications,
              (unsigned long long)demand.cache.page_reads, demand.worstFrameMs);
  EXPECT_GT(ahead.publications, 3);
  EXPECT_EQ(ahead.mismatches, 0);
  EXPECT_GT(ahead.cache.prefetch_hits, 0u);
  EXPECT_EQ(demand.cache.prefetch_reads, 0u);
  // A frame only hands work to the mesh worker and polls it.
  EXPECT_LT(ahead.worstFrameMs, 4.0);
  EXPECT_LT(demand.worstFrameMs, 4.0);
}

TEST(CmsStreaming, CorruptEditPageKeepsTheLastMeshUntilRepaired) {
  EditedSphere world;
  std::ifstream probe(world.path, std::ios::binary);
  const SnapshotIndex index(probe);
  // Damage the page holding the edit nearest to +Z.
  const vec3 target(0, 0, 2);
  size_t page = 0;
  float best = 1e30f;
  for (const auto& e : index.edits()) {
    const float side = 6.0f / float(1 << e.depth);
    const vec3 c = (e.index.asFloat() + vec3(0.5f)) * side - vec3(3.0f);
    if (const float d = float(hlslpp::length(c - target)); d < best) {
      best = d;
      page = e.page;
    }
  }
  const u64 at = index.pages()[page].offset + index.pages()[page].storedBytes / 2;
  const auto flip = [&] {
    std::fstream file(world.path, std::ios::binary | std::ios::in | std::ios::out);
    file.seekg(std::streamoff(at));
    char c;
    file.get(c);
    file.seekp(std::streamoff(at));
    file.put(char(c ^ 0x40));
  };
  auto* vol = lf_cms_create();
  lf_cms_set_read_ahead(vol, 0);
  char error[256]{};
  ASSERT_EQ(lf_cms_generate(vol, LF_CMS_SCENE_SPHERE, 3, 9, 0, 0, 40, 480, 6, world.path, error, sizeof error), 0)
    << error;
  const auto before = published(vol);
  ASSERT_FALSE(before.positions.empty());
  // From afar, geometry and materials come from persisted ancestors only.
  LFCmsCacheStats cache{};
  lf_cms_cache_stats(vol, &cache);
  EXPECT_EQ(cache.page_reads, 0u);
  EXPECT_GT(cache.derived_page_reads, 0u);
  flip(); // the open descriptor sees the damage
  lf_cms_set_async(vol, 1);
  const LodView near{vec3(0, 0, 2.3f), 480, 6};
  for (int attempt = 0; attempt < 2; ++attempt) {
    lf_cms_refresh_view(vol, near.eye.x, near.eye.y, near.eye.z, near.focalPx, near.pixelError);
    int status;
    while ((status = lf_cms_poll(vol)) == -1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_EQ(status, -2) << attempt;
    EXPECT_EQ(unmatched(published(vol), before, 1e-4f), 0) << "a failed read changed the published mesh";
  }
  flip();
  lf_cms_refresh_view(vol, near.eye.x, near.eye.y, near.eye.z, near.focalPx, near.pixelError);
  int status;
  while ((status = lf_cms_poll(vol)) == -1) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_EQ(status, 1);
  EXPECT_EQ(unmatched(published(vol), world.reference(near), 1e-4f), 0);
  lf_cms_destroy(vol);
}


// Terrain tiles follow the same plan: read ahead of a descent, and the
// published meshes are those of a volume that only reads on demand.
TEST(CmsStreaming, DescentReadsTerrainTilesAhead) {
  char path[] = "/tmp/cms-streaming-planet-XXXXXX";
  const int fd = mkstemp(path);
  ASSERT_GE(fd, 0);
  close(fd);
  PlanetAsset::bake(path, 10000, 3, PlanetAsset::synthetic);
  const Latency slow(std::chrono::milliseconds(2));
  const auto descend = [&](size_t readAhead, LFCmsCacheStats& cache) {
    char error[256]{};
    auto* planet = lf_cms_planet_load(path, error, sizeof error);
    EXPECT_TRUE(planet) << error;
    auto* vol = lf_cms_create();
    lf_cms_set_read_ahead(vol, readAhead);
    EXPECT_EQ(lf_cms_generate_sources(vol, planet, nullptr, 16384, 13, 0, 30000, 0, 480, 32, nullptr, error,
                                      sizeof error), 0) << error;
    lf_cms_planet_destroy(planet); // the volume keeps the asset open
    lf_cms_set_async(vol, 1);
    float y = 30000;
    for (int i = 0; i < 80; ++i) {
      y = 10150 + (y - 10150) * 0.93f;
      lf_cms_refresh_view(vol, 0, y, 0, 480, 32);
      EXPECT_NE(lf_cms_poll(vol), -2);
      std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    lf_cms_set_async(vol, 0);
    lf_cms_refresh_view(vol, 0, 10200, 0, 480, 32); // the same final view for both
    lf_cms_cache_stats(vol, &cache);
    auto mesh = published(vol);
    lf_cms_destroy(vol);
    return mesh;
  };
  LFCmsCacheStats ahead{}, demand{};
  const auto a = descend(32u << 20, ahead);
  const auto b = descend(0, demand);
  std::remove(path);
  std::printf("tiles: read-ahead %llu reads, %llu ahead, %llu hits; demand only %llu reads\n",
              (unsigned long long)ahead.tile_reads, (unsigned long long)ahead.tile_prefetch_reads,
              (unsigned long long)ahead.tile_prefetch_hits, (unsigned long long)demand.tile_reads);
  EXPECT_GT(ahead.tile_prefetch_hits, 0u);
  EXPECT_EQ(demand.tile_prefetch_reads, 0u);
  ASSERT_FALSE(a.positions.empty());
  EXPECT_EQ(unmatched(a, b, 1e-3f), 0);
}
