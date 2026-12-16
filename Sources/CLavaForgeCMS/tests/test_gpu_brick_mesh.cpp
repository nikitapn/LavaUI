// GpuBrickMesher against BrickMesher, on a headless Vulkan device.
//
// The CPU mesher is the oracle: the same cut, the same stats, and the same
// triangles to within float noise. Skipped when no Vulkan device is present.
// The validation layer is enabled when installed and any error fails the test.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <mutex>
#include <vector>

#include <vulkan/vulkan.h>

#include "lava_forge_cms.h"
#include "voxel/cms/brick_mesh.hpp"
#include "voxel/cms/field.hpp"
#include "voxel/cms/gpu_brick_mesh.hpp"
#include "voxel/cms/planet_asset.hpp"
#include "voxel/cms/procedural.hpp"

using namespace cms;

namespace {

int gValidationErrors = 0;

VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                            VkDebugUtilsMessageTypeFlagsEXT,
                                            const VkDebugUtilsMessengerCallbackDataEXT* data,
                                            void*) {
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    ++gValidationErrors;
    std::fprintf(stderr, "validation: %s\n", data->pMessage);
  }
  return VK_FALSE;
}

// One device for the whole binary; created on first use.
struct Headless {
  VkInstance instance = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
  ComputeContext ctx;
  bool ok = false;

  Headless() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_4;

    u32 nLayers = 0;
    vkEnumerateInstanceLayerProperties(&nLayers, nullptr);
    std::vector<VkLayerProperties> layers(nLayers);
    vkEnumerateInstanceLayerProperties(&nLayers, layers.data());
    bool validation = false;
    for (const auto& l : layers)
      validation |= std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    const char* ext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;

    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    if (validation) {
      ii.enabledLayerCount = 1;
      ii.ppEnabledLayerNames = &layer;
      ii.enabledExtensionCount = 1;
      ii.ppEnabledExtensionNames = &ext;
    }
    if (vkCreateInstance(&ii, nullptr, &instance) != VK_SUCCESS) return;
    if (validation) {
      auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
      VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
      mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT
                         | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
      mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
                     | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
      mi.pfnUserCallback = onValidation;
      if (create) create(instance, &mi, nullptr, &messenger);
    }

    u32 nDev = 0;
    vkEnumeratePhysicalDevices(instance, &nDev, nullptr);
    std::vector<VkPhysicalDevice> devs(nDev);
    vkEnumeratePhysicalDevices(instance, &nDev, devs.data());
    int best = -1;
    u32 family = 0;
    for (int i = 0; i < int(nDev); ++i) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(devs[size_t(i)], &p);
      u32 nq = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devs[size_t(i)], &nq, nullptr);
      std::vector<VkQueueFamilyProperties> qs(nq);
      vkGetPhysicalDeviceQueueFamilyProperties(devs[size_t(i)], &nq, qs.data());
      for (u32 q = 0; q < nq; ++q) {
        if (!(qs[q].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
        // Prefer a real GPU over a software rasteriser.
        if (best < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                     || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
          best = i;
          family = q;
        }
        break;
      }
    }
    if (best < 0) return;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    ctx.physical = devs[size_t(best)];
    VkPhysicalDeviceFeatures features{};
    features.shaderInt64 = VK_TRUE;
    di.pEnabledFeatures = &features;
    if (vkCreateDevice(ctx.physical, &di, nullptr, &ctx.device) != VK_SUCCESS) return;
    vkGetDeviceQueue(ctx.device, family, 0, &ctx.queue);
    ctx.queueFamily = family;
    ok = true;
  }

  ~Headless() {
    if (ctx.device) vkDestroyDevice(ctx.device, nullptr);
    if (messenger) {
      auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
      if (destroy) destroy(instance, messenger, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
  }
};

Headless& headless() {
  static Headless h;
  return h;
}

#define REQUIRE_GPU()                                         \
  if (!headless().ok) GTEST_SKIP() << "no Vulkan compute device"

// Triangles of `a` with no partner in `b`: every vertex within `eps` and every
// normal within ~2.5 degrees. Partners are used once, so this is a multiset
// comparison; the order the GPU appends triangles in is arbitrary.
int unmatchedTriangles(const ShadedMesh& a, const ShadedMesh& b, float eps,
                       const BrickField& field, const BrickCut& cut) {
  const float cell = eps * 8.0f;
  const auto key = [&](const vec3& p) {
    const ivec3 q(hlslpp::floor(p / cell));
    return (i64(q.x) * 73856093) ^ (i64(q.y) * 19349663) ^ (i64(q.z) * 83492791);
  };
  const size_t nb = b.positions.size() / 3;
  HashMap<i64, std::vector<u32>> grid;
  for (u32 t = 0; t < nb; ++t) {
    const vec3 c = (b.positions[t * 3] + b.positions[t * 3 + 1] + b.positions[t * 3 + 2]) / 3.0f;
    grid[key(c)].push_back(t);
  }
  std::vector<char> used(nb, 0);
  int missing = 0;
  for (size_t t = 0; t < a.positions.size() / 3; ++t) {
    const vec3 c = (a.positions[t * 3] + a.positions[t * 3 + 1] + a.positions[t * 3 + 2]) / 3.0f;
    // A sub-millimetre threshold is below one ULP at 10 km. Allow
    // roundoff in the QEF on large, distant triangles, keeping a tighter
    // bound near the eye. The grid must still cover the largest tolerance.
    float tolerance = eps;
    if (field.isPlanet()) {
      const auto depth = cut.levelOfCell(field.cellIndexOf(c));
      const float width = field.cellSize() * float(field.brickStride(depth));
      tolerance = std::clamp(width / 256, eps, cell);
    }
    const ivec3 q(hlslpp::floor(c / cell));
    bool found = false;
    for (int dz = -1; dz <= 1 && !found; ++dz)
      for (int dy = -1; dy <= 1 && !found; ++dy)
        for (int dx = -1; dx <= 1 && !found; ++dx) {
          const ivec3 k = q + ivec3(dx, dy, dz);
          const auto it = grid.find((i64(k.x) * 73856093) ^ (i64(k.y) * 19349663)
                                    ^ (i64(k.z) * 83492791));
          if (it == grid.end()) continue;
          for (u32 u : it->second) {
            if (used[u]) continue;
            bool same = true;
            for (int v = 0; v < 3 && same; ++v) {
              same = float(hlslpp::length(a.positions[t * 3 + size_t(v)] - b.positions[u * 3 + size_t(v)])) <= tolerance
                  && float(hlslpp::dot(a.normals[t * 3 + size_t(v)], b.normals[u * 3 + size_t(v)])) > 0.999f;
            }
            if (same) {
              used[u] = 1;
              found = true;
              break;
            }
          }
        }
    missing += !found;
  }
  return missing;
}

// `slack` triangles may differ: see BoxesOnTerrainMatchTheCpuMesher.
void expectSameMesh(const BrickMesher& cpu, GpuBrickMesher& gpu, const BrickField& f,
                    const char* what, int slack = 0) {
  const MeshStats& c = cpu.stats();
  const MeshStats& g = gpu.stats();
  EXPECT_EQ(g.cells, c.cells) << what;
  EXPECT_EQ(g.faces, c.faces) << what;
  EXPECT_EQ(g.segs, c.segs) << what;
  EXPECT_EQ(g.loops, c.loops) << what;
  EXPECT_EQ(g.openLoops, c.openLoops) << what;
  EXPECT_EQ(g.tris, c.tris) << what;
  ShadedMesh g3;
  gpu.readMesh(g3);
  ASSERT_EQ(g3.positions.size(), cpu.mesh().positions.size()) << what;
  // Float noise in the QEF solve is a small fraction of a cell.
  const float eps = f.isPlanet() ? std::ldexp(f.extent(), -21) : 1e-3f * f.cellSize();
  EXPECT_LE(unmatchedTriangles(g3, cpu.mesh(), eps, f, cpu.cut()), slack) << what << ": GPU not in CPU";
  EXPECT_LE(unmatchedTriangles(cpu.mesh(), g3, eps, f, cpu.cut()), slack) << what << ": CPU not in GPU";
}

Stroke ball(bool add, vec3 c, float r) {
  Stroke s;
  s.add = add;
  s.isBox = false;
  s.sphere.center = c;
  s.sphere.radius = r;
  return s;
}

} // namespace

TEST(CmsGpuBrickMesh, SparseWindowTracksDeepCarveAndUndo) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.bake(Scene::Sphere, 0.5f, 12);
  BrickMesher cpu;
  GpuBrickMesher gpu(headless().ctx);
  cpu.rebuild(f);
  gpu.rebuild(f);
  EXPECT_EQ(gpu.cut().leafCount(), 1u);
  EXPECT_EQ(gpu.stats().tris, 0u);
  const Stroke s = ball(false, vec3(0), 5.25f * f.cellSize());
  f.applyStroke(s);
  cpu.update(f, s.aabbLo(), s.aabbHi());
  gpu.update(f, s.aabbLo(), s.aabbHi());
  ASSERT_GT(cpu.stats().tris, 0u);
  expectSameMesh(cpu, gpu, f, "deep carve");
  cpu.setUniformLevel(0);
  gpu.setUniformLevel(0);
  cpu.rebuild(f);
  gpu.rebuild(f);
  expectSameMesh(cpu, gpu, f, "coarse stride through homogeneous neighbours");
  const auto bounds = f.undo();
  ASSERT_TRUE(bounds);
  gpu.update(f, bounds->lo, bounds->hi);
  EXPECT_EQ(gpu.stats().tris, 0u);
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, FullDetailMatchesTheCpuMesher) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  for (Scene scene : {Scene::Combo, Scene::Torus, Scene::SmoothUnion}) {
    BrickField f;
    f.bake(scene, 3.0f, 3);
    BrickMesher cpu;
    cpu.rebuild(f);
    GpuBrickMesher gpu(headless().ctx);
    gpu.rebuild(f);
    ASSERT_GT(cpu.stats().tris, 0u);
    expectSameMesh(cpu, gpu, f, sceneName(scene));
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, UniformLevelsMatchTheCpuMesher) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3);
  GpuBrickMesher gpu(headless().ctx); // one instance across levels: buffers get reused
  for (int level = 0; level <= 3; ++level) {
    BrickMesher cpu;
    cpu.setUniformLevel(level);
    cpu.rebuild(f);
    gpu.setUniformLevel(level);
    gpu.rebuild(f);
    expectSameMesh(cpu, gpu, f, ("level " + std::to_string(level)).c_str(),
                   int(cpu.stats().tris / 10000));
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, TerrainCoarseLevelsMatchTheCpuMesher) {
  // Strides up to 16: coarse cells span several bricks, so the occupancy walk
  // and the strided crossing scan cross brick boundaries.
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  GpuBrickMesher gpu(headless().ctx);
  for (int level = 0; level <= 2; ++level) {
    BrickMesher cpu;
    cpu.setUniformLevel(level);
    cpu.rebuild(f);
    gpu.setUniformLevel(level);
    gpu.rebuild(f);
    expectSameMesh(cpu, gpu, f, ("terrain level " + std::to_string(level)).c_str());
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, IncrementalUploadTracksSculptingAndUndo) {
  // update() sends only the bricks an edit reached. If it missed one, the GPU
  // would mesh a stale brick and drift from the CPU mesher.
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.bake(Scene::Combo, 3.0f, 3);
  BrickMesher cpu;
  cpu.rebuild(f);
  GpuBrickMesher gpu(headless().ctx);
  gpu.rebuild(f);
  std::mt19937 rng(77);
  std::uniform_real_distribution<float> U(-2.5f, 2.5f);
  for (int k = 0; k < 8; ++k) {
    const Stroke s = ball(k % 3 == 0, vec3(U(rng), U(rng), U(rng)), 0.5f);
    f.applyStroke(s);
    cpu.update(f, s.aabbLo(), s.aabbHi());
    gpu.update(f, s.aabbLo(), s.aabbHi());
    expectSameMesh(cpu, gpu, f, ("stroke " + std::to_string(k)).c_str());
  }
  for (int k = 0; k < 3; ++k) {
    const auto region = f.undo();
    ASSERT_TRUE(region.has_value());
    cpu.update(f, region->lo, region->hi);
    gpu.update(f, region->lo, region->hi);
    expectSameMesh(cpu, gpu, f, ("undo " + std::to_string(k)).c_str());
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, BoxesOnTerrainMatchTheCpuMesher) {
  // Axis-aligned walls on gentle ground: creases a hair off the lattice planes
  // and crossings that all sit on one box face, where feature placement is at
  // its most sensitive to rounding. The feature point takes discrete turns --
  // the QEF rank, which fan folds less -- and the GPU rounds differently, so a
  // near tie can go the other way in a cell or two. Topology must still match
  // exactly; a cell's worth of fan triangles per 10^4 may move.
  REQUIRE_GPU();
  gValidationErrors = 0;
  for (int level : {-1, 2}) {
    BrickField f;
    f.bake(Scene::Terrain, 256.0f, 4);
    BrickMesher cpu;
    cpu.setUniformLevel(level);
    cpu.rebuild(f);
    GpuBrickMesher gpu(headless().ctx);
    gpu.setUniformLevel(level);
    gpu.rebuild(f);
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> U(-150.0f, 150.0f);
    std::uniform_real_distribution<float> H(2.0f, 24.0f);
    for (int k = 0; k < 12; ++k) {
      const float x = U(rng), z = U(rng);
      float y = f.domainLo();
      while (y < -f.domainLo() && f.sample(vec3(x, y, z)) < 0.0f) y += 0.5f;
      Stroke s;
      s.add = k % 2 == 0;
      s.isBox = true;
      s.box.center = vec3(x, y, z);
      s.box.half = vec3(H(rng));
      f.applyStroke(s);
      cpu.update(f, s.aabbLo(), s.aabbHi());
      gpu.update(f, s.aabbLo(), s.aabbHi());
    }
    expectSameMesh(cpu, gpu, f, ("level " + std::to_string(level)).c_str(),
                   int(cpu.stats().tris / 10000));
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, AdaptiveCutMatchesTheCpuMesher) {
  // Mixed levels: jobs at their own strides, and faces shared with a finer
  // neighbour contoured as its 2x2 sub-faces.
  REQUIRE_GPU();
  gValidationErrors = 0;
  for (Scene sc : {Scene::Combo, Scene::Terrain}) {
    const float extent = sc == Scene::Terrain ? 256.0f : 3.0f;
    BrickField f;
    f.bake(sc, extent, 4);
    BrickMesher cpu;
    cpu.setLod(true, 70.0f);
    cpu.rebuild(f);
    ASSERT_LT(cpu.stats().minLevel, cpu.stats().maxLevel) << sceneName(sc) << ": cut is uniform";
    GpuBrickMesher gpu(headless().ctx);
    gpu.setLod(true, 70.0f);
    gpu.rebuild(f);
    expectSameMesh(cpu, gpu, f, sceneName(sc));

    std::mt19937 rng(3);
    std::uniform_real_distribution<float> U(-0.5f * extent, 0.5f * extent);
    for (int k = 0; k < 5; ++k) {
      vec3 c(U(rng), U(rng), U(rng));
      if (sc == Scene::Terrain) c.y = U(rng) * 0.05f;
      const Stroke s = ball(k % 3 == 0, c, 0.12f * extent);
      f.applyStroke(s);
      cpu.update(f, s.aabbLo(), s.aabbHi());
      gpu.update(f, s.aabbLo(), s.aabbHi());
      expectSameMesh(cpu, gpu, f, (std::string(sceneName(sc)) + " stroke " + std::to_string(k)).c_str());
    }
    const auto region = f.undo();
    ASSERT_TRUE(region.has_value());
    cpu.update(f, region->lo, region->hi);
    gpu.update(f, region->lo, region->hi);
    expectSameMesh(cpu, gpu, f, (std::string(sceneName(sc)) + " undo").c_str());
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, ViewCutMatchesTheCpuMesher) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.bake(Scene::Terrain, 256.0f, 4);
  LodView view{vec3(-200.0f, 10.0f, -180.0f), 1000.0f, 60.0f};
  BrickMesher cpu;
  cpu.setView(view);
  cpu.rebuild(f);
  ASSERT_LT(cpu.stats().minLevel + 1, cpu.stats().maxLevel) << "cut spans too few levels";
  GpuBrickMesher gpu(headless().ctx);
  gpu.setView(view);
  gpu.rebuild(f);
  expectSameMesh(cpu, gpu, f, "baked");
  for (int k = 1; k <= 3; ++k) {
    view.eye += vec3(90.0f, 0.0f, 80.0f);
    cpu.setView(view);
    gpu.setView(view);
    cpu.refreshView(f);
    gpu.refreshView(f);
    expectSameMesh(cpu, gpu, f, ("moved " + std::to_string(k)).c_str());
    // Only the blocks whose (neighbour's) level changed, the same ones the
    // CPU mesher redid: the GPU used to remesh the whole cut every move.
    EXPECT_EQ(gpu.stats().remeshed, cpu.stats().remeshed) << "moved " << k;
    std::vector<u32> gc = gpu.changedNodes(), cc = cpu.changedNodes();
    std::sort(gc.begin(), gc.end());
    std::sort(cc.begin(), cc.end());
    EXPECT_EQ(gc, cc) << "moved " << k;
  }
  const Stroke s = ball(true, vec3(30.0f, 2.0f, 20.0f), 20.0f);
  f.applyStroke(s);
  cpu.update(f, s.aabbLo(), s.aabbHi());
  gpu.update(f, s.aabbLo(), s.aabbHi());
  expectSameMesh(cpu, gpu, f, "stroke");
  EXPECT_EQ(gValidationErrors, 0);
}

// The C API on the GPU mesher: a camera move re-splits and marks dirty only
// the chunks the remeshed blocks reach, and the chunks together are still
// the mesh a fresh GPU mesher makes from the new eye.
TEST(CmsGpuBrickMesh, ViewRefreshThroughTheCApiRedoesOnlyChangedChunks) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  const ComputeContext& ctx = headless().ctx;
  LFCmsVolume* vol = lf_cms_create();
  ASSERT_EQ(lf_cms_set_gpu_context(vol, ctx.physical, ctx.device, ctx.queue, ctx.queueFamily), 1);
  lf_cms_set_use_gpu(vol, 1);
  lf_cms_bake(vol, LF_CMS_SCENE_TERRAIN, 256.0f, 4);
  lf_cms_set_lod(vol, -1, 0, 70.0f, 1, 4.0f);
  const float focal = 1303.0f;
  ASSERT_EQ(lf_cms_refresh_view(vol, -200.0f, 20.0f, -180.0f, focal, 4.0f), 1);
  lf_cms_clear_dirty_chunks(vol);

  const vec3 eye(-160.0f, 20.0f, -150.0f);
  ASSERT_EQ(lf_cms_refresh_view(vol, eye.x, eye.y, eye.z, focal, 4.0f), 1);
  LFCmsStats st{};
  lf_cms_stats(vol, &st);
  EXPECT_EQ(st.using_gpu, 1u);
  EXPECT_LT(st.remeshed_bricks, st.cached_bricks) << "a short move remeshed everything";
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
  GpuBrickMesher ref(ctx);
  ref.setLod(false, 70.0f);
  ref.setView(LodView{eye, focal, 4.0f});
  ref.rebuild(f);
  ASSERT_EQ(got.positions.size(), ref.mesh().positions.size());
  const float eps = 1e-4f * f.cellSize();
  EXPECT_EQ(unmatchedTriangles(got, ref.mesh(), eps, f, ref.cut()), 0);
  EXPECT_EQ(unmatchedTriangles(ref.mesh(), got, eps, f, ref.cut()), 0);
  lf_cms_destroy(vol);
  EXPECT_EQ(gValidationErrors, 0);
}
TEST(CmsGpuBrickMesh, AsyncSharedQueueAndDeviceRebind) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  const auto& ctx = headless().ctx;
  std::mutex queueMutex;
  LFCmsVolume* vol = lf_cms_create();
  const auto bind = [&] {
    return lf_cms_set_shared_gpu_context(vol, ctx.physical, ctx.device, ctx.queue,
                                         ctx.queueFamily, &queueMutex);
  };
  ASSERT_EQ(bind(), 1);
  lf_cms_set_use_gpu(vol, 1);
  lf_cms_set_async(vol, 1);
  lf_cms_generate(vol, LF_CMS_SCENE_TERRAIN, 128, 4, -100, 20, -80, 480, 12, nullptr, nullptr, 0);
  ASSERT_EQ(bind(), 1); // joins the first job before replacing its mesher
  uint32_t count = 0;
  lf_cms_chunk_ids(vol, nullptr, &count);
  EXPECT_GT(count, 0u);
  lf_cms_clear_dirty_chunks(vol);
  LFCmsStats stats{};
  lf_cms_stats(vol, &stats);
  EXPECT_EQ(stats.using_gpu, 1u);
  EXPECT_GT(stats.triangles, 0u);
  EXPECT_EQ(lf_cms_poll(vol), 1);
  lf_cms_dirty_chunks(vol, nullptr, &count);
  EXPECT_EQ(count, 0u);
  lf_cms_refresh_view(vol, 0, 1000, 0, 480, 12);
  lf_cms_destroy(vol);
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, GeneratedLevelsFollowViewAndUploadNewSlots) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  for (Scene scene : {Scene::Sphere, Scene::Terrain}) {
    BrickField f;
    const float extent = scene == Scene::Sphere ? 3.0f : 256.0f;
    f.generate(scene, extent, 5);
    f.setCacheBudget(0);
    BrickMesher cpu;
    GpuBrickMesher gpu(headless().ctx);
    for (const auto& eye : {vec3(0, 0, 100), vec3(-0.8f, 0.1f, -0.5f),
                           vec3(-0.65f, 0.1f, -0.5f), vec3(0, 0, 100)}) {
      const LodView view{eye * extent, 320, 12};
      cpu.setView(view);
      gpu.setView(view);
      cpu.refreshView(f);
      gpu.refreshView(f);
      expectSameMesh(cpu, gpu, f, sceneName(scene), int(cpu.stats().tris / 10000));
    }
    EXPECT_GT(f.cacheStats().evictions, 0u);
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, PlanetSurfaceMatchesCpu) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.generate(Scene::Planet, 16384, 13);
  BrickMesher cpu;
  GpuBrickMesher gpu(headless().ctx);
  for (const auto& eye : {vec3(0, 0, 30000), vec3(0, 10075, 0)}) {
    const LodView view{eye, 240, 30};
    cpu.setView(view);
    gpu.setView(view);
    cpu.refreshView(f);
    gpu.refreshView(f);
    expectSameMesh(cpu, gpu, f, "planet");
  }
  EXPECT_EQ(cpu.stats().maxLevel, 13u);
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, StreamedTerrainWithCavesMatchesCpuAcrossFaceSeam) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  PlanetAsset planet(FORGE_RECIPE_DIR "/../ForgeTerrain/Synthetic.planet");
  auto caves = ProceduralRecipe::load(FORGE_RECIPE_DIR "/Caves.procedural");
  for (bool dc : {false, true}) {
    BrickField f;
    f.generate(FieldSources{planet.source(), caves.source(16384)}, 16384, 13);
    BrickMesher cpu;
    GpuBrickMesher gpu(headless().ctx);
    cpu.setDualContour(dc);
    gpu.setDualContour(dc);
    for (const vec3& eye : {vec3(0, 0, 30000), vec3(7400, 0, 7200), vec3(7200, 0, 7400)}) {
      const LodView view{eye, 320, 32};
      cpu.setView(view);
      gpu.setView(view);
      cpu.refreshView(f);
      gpu.refreshView(f);
      expectSameMesh(cpu, gpu, f, dc ? "streamed DC" : "streamed CMS");
    }
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, GeneratedEditsAndUndoRefreshReusedSlots) {
  REQUIRE_GPU();
  gValidationErrors = 0;
  BrickField f;
  f.generate(Scene::Sphere, 3, 4);
  f.setEditCacheBudget(0);
  BrickMesher cpu;
  GpuBrickMesher gpu(headless().ctx);
  const LodView view{vec3(0.25f, 0, 2.1f), 200, 12};
  cpu.setView(view);
  gpu.setView(view);
  cpu.rebuild(f);
  gpu.rebuild(f);
  for (int depth : {2, 4, 2}) {
    Stroke s = ball(depth == 4, vec3(0, 0, 2), depth == 4 ? 0.2f : 0.48f);
    s.targetDepth = depth;
    f.applyStroke(s);
    cpu.update(f, s.aabbLo(), s.aabbHi());
    gpu.update(f, s.aabbLo(), s.aabbHi());
    expectSameMesh(cpu, gpu, f, "edit");
  }
  for (const auto& v : {LodView{vec3(0, 0, 100), 200, 12}, view}) {
    cpu.setView(v);
    gpu.setView(v);
    cpu.refreshView(f);
    gpu.refreshView(f);
    expectSameMesh(cpu, gpu, f, "paged");
  }
  EXPECT_GT(f.cacheStats().pageReads, 0u);
  while (const auto b = f.undo()) {
    cpu.update(f, b->lo, b->hi);
    gpu.update(f, b->lo, b->hi);
    expectSameMesh(cpu, gpu, f, "undo");
  }
  EXPECT_EQ(gValidationErrors, 0);
}

TEST(CmsGpuBrickMesh, DualContourMatchesCpuOnBoxAndPlanet) {
  REQUIRE_GPU();
  gValidationErrors = 0;

  // Uniform baked box
  {
    BrickField f;
    f.bake(Scene::Box, 3.0f, 2);
    BrickMesher cpu;
    GpuBrickMesher gpu(headless().ctx);
    cpu.setDualContour(true);
    gpu.setDualContour(true);
    cpu.rebuild(f);
    gpu.rebuild(f);
    expectSameMesh(cpu, gpu, f, "dc box");
  }

  // Adaptive 2:1 view-LOD planet
  {
    BrickField f;
    f.generate(Scene::Planet, 16384.0f, 13);
    BrickMesher cpu;
    GpuBrickMesher gpu(headless().ctx);
    cpu.setDualContour(true);
    gpu.setDualContour(true);
    const LodView view{vec3(0, 11200, 0), 600, 32};
    cpu.setView(view);
    gpu.setView(view);
    cpu.rebuild(f);
    gpu.rebuild(f);
    expectSameMesh(cpu, gpu, f, "dc planet", 16);
    ShadedMesh g3;
    gpu.readMesh(g3);
    auto quant = [](float v) { return int64_t(std::llround(double(v) * 1024.0)); };
    struct Key {
      int64_t x, y, z;
      auto operator<=>(const Key&) const = default;
    };
    std::map<std::pair<Key, Key>, int> edges;
    for (size_t i = 0; i + 2 < g3.indices.size(); i += 3) {
      Key k[3];
      for (int j = 0; j < 3; ++j) {
        const vec3 p = g3.positions[g3.indices[i + j]];
        k[j] = {quant(p.x), quant(p.y), quant(p.z)};
      }
      for (int j = 0; j < 3; ++j) {
        Key a = k[j], b = k[(j + 1) % 3];
        if (a == b) continue;
        if (a < b) edges[{a, b}] += 1;
        else       edges[{b, a}] -= 1;
      }
    }
    int bad = 0;
    for (const auto& [_, c] : edges) if (c != 0) ++bad;
    EXPECT_EQ(bad, 0) << "GPU DC planet has cracks";
  }
  EXPECT_EQ(gValidationErrors, 0);
}
