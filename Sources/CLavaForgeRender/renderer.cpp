// See include/lava_forge_render.h: the C API over LFRenderer, and its
// teardown. The rest of it is in the files beside this one, by area;
// renderer_internal.hpp says which.

#include "renderer_internal.hpp"

#include <atomic>
#include "stb_image_write.h"

LFRenderer::~LFRenderer() {
  if (inotifyFd >= 0) {
    close(inotifyFd);
    inotifyFd = -1;
    shaderWatch = -1;
  }
  destroyCanvas();
  destroyBuffers();
  if (gpu.device) {
    for (VkPipeline p : {blendPipeline, glassPipeline, copyPipeline,
                         linePipeline, overlayTriPipeline, shadowPipeline,
                         waxPipeline, skyboxPipeline, voxelPipeline}) {
      if (p) vkDestroyPipeline(gpu.device, p, nullptr);
    }
    for (uint32_t f = 0; f < kMaxShadowCubes * 6; ++f) {
      if (shadowFaceViews[f]) vkDestroyImageView(gpu.device, shadowFaceViews[f], nullptr);
    }
    destroyTrackedImage(gpu, shadowCube);
    if (shadowSampler) vkDestroySampler(gpu.device, shadowSampler, nullptr);
    if (pipeline) vkDestroyPipeline(gpu.device, pipeline, nullptr);
    if (depthLinePipeline) vkDestroyPipeline(gpu.device, depthLinePipeline, nullptr);
    if (wirePipeline) vkDestroyPipeline(gpu.device, wirePipeline, nullptr);
    if (oceanPipeline) vkDestroyPipeline(gpu.device, oceanPipeline, nullptr);
    if (lakePipeline) vkDestroyPipeline(gpu.device, lakePipeline, nullptr);
    if (lakeWirePipeline) vkDestroyPipeline(gpu.device, lakeWirePipeline, nullptr);
    if (floodPipeline) vkDestroyPipeline(gpu.device, floodPipeline, nullptr);
    if (riverPipeline) vkDestroyPipeline(gpu.device, riverPipeline, nullptr);
    if (layout) vkDestroyPipelineLayout(gpu.device, layout, nullptr);
    if (descriptorPool) vkDestroyDescriptorPool(gpu.device, descriptorPool, nullptr);
    if (setLayout) vkDestroyDescriptorSetLayout(gpu.device, setLayout, nullptr);
    if (sampler) vkDestroySampler(gpu.device, sampler, nullptr);
    if (sceneSetLayout) vkDestroyDescriptorSetLayout(gpu.device, sceneSetLayout, nullptr);
  }
}

extern "C" {

LFRenderer *lf_renderer_create(const char *render_node,
                               const uint64_t *modifiers, size_t modifier_count,
                               char *error, size_t error_capacity) {
  const char *disabled = std::getenv("LAVA_FORGE_NO_RT");
  return lf_renderer_create_with_ray_tracing(
      render_node, modifiers, modifier_count,
      !disabled || std::strcmp(disabled, "1") != 0, error, error_capacity);
}

LFRenderer *lf_renderer_create_with_ray_tracing(
    const char *render_node, const uint64_t *modifiers, size_t modifier_count,
    int ray_tracing, char *error, size_t error_capacity) {
  auto *r = new LFRenderer();
  VkApplicationInfo app{
    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
    .pApplicationName = "LavaForgeEngine",
    .apiVersion = VK_API_VERSION_1_4,
  };

  // LAVA_FORGE_VK_VALIDATION=1 enables VK_LAYER_KHRONOS_validation + debug
  // messenger; =sync (or =2) also enables synchronization validation.
  bool wantValidation = false;
  bool wantSyncValidation = false;
  if (const char *env = std::getenv("LAVA_FORGE_VK_VALIDATION")) {
    if (env[0] != '\0' && std::strcmp(env, "0") != 0 &&
        std::strcmp(env, "false") != 0) {
      wantValidation = true;
      wantSyncValidation = (std::strcmp(env, "sync") == 0 ||
                            std::strcmp(env, "2") == 0);
    }
  }

  std::vector<const char *> instanceLayers;
  std::vector<const char *> instanceExtensions;
  bool useDebugUtils = false;

  if (wantValidation) {
    uint32_t layerCount = 0;
    vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
    std::vector<VkLayerProperties> layers(layerCount);
    vkEnumerateInstanceLayerProperties(&layerCount, layers.data());

    uint32_t extCount = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &extCount, exts.data());

    constexpr const char *kValidationLayer = "VK_LAYER_KHRONOS_validation";
    if (hasLayer(layers, kValidationLayer)) {
      instanceLayers.push_back(kValidationLayer);
      if (hasExtension(exts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        instanceExtensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        useDebugUtils = true;
      }
      fprintf(stderr, "LavaForgeRender: Vulkan validation enabled%s\n",
              wantSyncValidation ? " (with synchronization validation)" : "");
    } else {
      fprintf(stderr,
              "LavaForgeRender: LAVA_FORGE_VK_VALIDATION set, but %s is not installed\n",
              kValidationLayer);
    }
  }

  VkDebugUtilsMessengerCreateInfoEXT debugInfo{
    .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
    .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
    .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                   VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                   VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
    .pfnUserCallback = debugCallback,
  };
  const VkValidationFeatureEnableEXT syncFeature =
    VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
  VkValidationFeaturesEXT validationFeatures{
    .sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
    .pNext = useDebugUtils ? static_cast<const void *>(&debugInfo) : nullptr,
    .enabledValidationFeatureCount = 1,
    .pEnabledValidationFeatures = &syncFeature,
  };

  const void *instanceNext = nullptr;
  if (!instanceLayers.empty() && wantSyncValidation) {
    instanceNext = &validationFeatures;
  } else if (useDebugUtils) {
    instanceNext = &debugInfo;
  }

  VkInstanceCreateInfo info{
    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
    .pNext = instanceNext,
    .pApplicationInfo = &app,
    .enabledLayerCount = uint32_t(instanceLayers.size()),
    .ppEnabledLayerNames = instanceLayers.empty() ? nullptr : instanceLayers.data(),
    .enabledExtensionCount = uint32_t(instanceExtensions.size()),
    .ppEnabledExtensionNames =
      instanceExtensions.empty() ? nullptr : instanceExtensions.data(),
  };
  if (vkCreateInstance(&info, nullptr, &r->gpu.instance) != VK_SUCCESS) {
    say(error, error_capacity, "vkCreateInstance failed");
    delete r;
    return nullptr;
  }
  if (useDebugUtils) {
    auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(r->gpu.instance, "vkCreateDebugUtilsMessengerEXT"));
    if (createMessenger) {
      createMessenger(r->gpu.instance, &debugInfo, nullptr, &r->gpu.debugMessenger);
    }
  }
  if (!r->gpu.pickDevice(render_node, error, error_capacity)) {
    delete r;
    return nullptr;
  }
  r->keepUsableModifiers(modifiers, modifier_count);
  if (r->modifiers.empty()) {
    say(error, error_capacity,
        "none of the compositor's %zu modifiers is one %s can render into",
        modifier_count, r->gpu.name.c_str());
    delete r;
    return nullptr;
  }
  if (!r->gpu.createDevice(ray_tracing != 0, error, error_capacity) ||
      !r->createPipeline(error, error_capacity)) {
    delete r;
    return nullptr;
  }
  const std::string shaders = defaultShaderDir();
  if (!shaders.empty()) r->watchShaders(shaders.c_str());
  return r;
}

void lf_renderer_destroy(LFRenderer *renderer) { delete renderer; }

uint32_t lf_renderer_set_samples(LFRenderer *r, uint32_t samples, char *error, size_t cap) {
  return r->setSamples(samples, error, cap) ? uint32_t(r->gpu.samples) : 0;
}

void lf_renderer_get_vulkan_context(LFRenderer *r, LFRenderVulkanContext *out) {
  if (!out) return;
  std::memset(out, 0, sizeof *out);
  if (!r) return;
  out->physical_device = reinterpret_cast<void *>(r->gpu.physical);
  out->device = reinterpret_cast<void *>(r->gpu.device);
  const bool dedicated = r->gpu.computeQueue && r->gpu.computeQueue != r->gpu.queue;
  out->queue = reinterpret_cast<void *>(dedicated ? r->gpu.computeQueue : r->gpu.queue);
  out->graphics_family = r->gpu.queueFamily;
  out->queue_family = dedicated ? r->gpu.computeQueueFamily : r->gpu.queueFamily;
  out->queue_mutex = dedicated ? &r->gpu.computeQueueMutex : &r->gpu.queueMutex;
  out->allocator = reinterpret_cast<void *>(r->gpu.allocator);
}

int lf_renderer_allocate_target(LFRenderer *r, uint32_t target,
                                uint32_t width, uint32_t height,
                                uint32_t count, LFBufferInfo *out, char *error,
                                size_t error_capacity) {
  if (target >= kMaxTargets) {
    say(error, error_capacity, "invalid render target %u", target);
    return -1;
  }
  RenderTarget &t = r->targets[target];
  r->destroyTarget(t);
  t.width = std::max(1u, width);
  t.height = std::max(1u, height);
  if (!r->createDepth(t, error, error_capacity)) return -1;
  t.buffers.resize(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (!r->createBuffer(t, t.buffers[i], out[i], error, error_capacity)) {
      for (uint32_t j = 0; j < i; ++j) close(out[j].fd);
      r->destroyTarget(t);
      return -1;
    }
  }
  return 0;
}

int32_t lf_renderer_allocate_picture(LFRenderer *r, uint32_t picture, uint32_t size,
                                     char *error, size_t error_capacity) {
  if (picture >= LF_MAX_PICTURES || size == 0) {
    say(error, error_capacity, "invalid picture %u", picture);
    return -1;
  }
  RenderTarget &t = r->targets[LF_TARGET_PICTURES + picture];
  if (t.width == size && !t.buffers.empty()) return t.slot;
  r->destroyTarget(t);
  t.picture = true;
  t.width = t.height = size;
  bool ok = r->createDepth(t, error, error_capacity);
  t.buffers.resize(LF_PICTURE_BUFFERS);
  for (Buffer &b : t.buffers) ok = ok && r->createCommands(t, b, error, error_capacity);
  if (ok && t.slot < 0) {
    t.slot = r->textures.addExternalView(t.hdrResolved.view, size, size, error, error_capacity);
    ok = t.slot >= 0;
  } else if (ok) {
    ok = r->textures.updateExternalView(t.slot, t.hdrResolved.view, size, size);
  }
  if (!ok) {
    r->destroyTarget(t);
    return -1;
  }
  return t.slot;
}

void lf_renderer_release_target(LFRenderer *r, uint32_t target) {
  if (target >= kMaxTargets) return;
  r->destroyTarget(r->targets[target]);
}

int lf_renderer_allocate(LFRenderer *r, uint32_t width, uint32_t height,
                         uint32_t count, LFBufferInfo *out, char *error,
                         size_t error_capacity) {
  return lf_renderer_allocate_target(r, 0, width, height, count, out, error, error_capacity);
}

void lf_renderer_set_debug_view(LFRenderer *r, uint32_t flags) {
  if (r) r->debugView = flags;
}

void lf_renderer_set_ocean(LFRenderer *r, const LFOcean *ocean) {
  if (!r) return;
  r->ocean = ocean && (ocean->radius > 0 || ocean->flat) ? *ocean : LFOcean{};
}

void lf_renderer_set_lights(LFRenderer *r, const LFLight *lights,
                            uint32_t count) {
  if (!r) return;
  r->lights.clear();
  if (!lights || count == 0) return;
  const uint32_t n = std::min(count, kMaxLights);
  r->lights.reserve(n);
  for (uint32_t i = 0; i < n; ++i) {
    const LFLight &in = lights[i];
    GpuLight g{};
    g.posKind[0] = in.position[0];
    g.posKind[1] = in.position[1];
    g.posKind[2] = in.position[2];
    g.posKind[3] = float(in.kind);
    const float len = std::sqrt(in.direction[0] * in.direction[0] +
                                in.direction[1] * in.direction[1] +
                                in.direction[2] * in.direction[2]);
    if (len > 1e-6f) {
      g.dirRange[0] = in.direction[0] / len;
      g.dirRange[1] = in.direction[1] / len;
      g.dirRange[2] = in.direction[2] / len;
    } else {
      g.dirRange[1] = -1.0f;
    }
    g.dirRange[3] = in.range;
    g.colorInt[0] = srgbToLinear(in.color[0]);
    g.colorInt[1] = srgbToLinear(in.color[1]);
    g.colorInt[2] = srgbToLinear(in.color[2]);
    g.colorInt[3] = in.intensity;
    g.spotRadius[0] = in.inner_cos;
    g.spotRadius[1] = in.outer_cos;
    g.spotRadius[2] = in.radius;
    r->lights.push_back(g);
  }
}

uint32_t lf_renderer_add_group(LFRenderer *r, const double origin[3],
                               const LFInstance *instances, uint32_t count) {
  return r->groups.add(origin, instances, count, r->meshes, r->materials);
}

void lf_renderer_remove_group(LFRenderer *r, uint32_t group) {
  r->groups.remove(group);
}

void lf_renderer_set_frame_origin(LFRenderer *r, const double origin[3]) {
  std::copy(origin, origin + 3, r->groups.frameOrigin);
}

int lf_renderer_draw_target(LFRenderer *r, uint32_t target, uint32_t index,
                            const LFCamera *camera,
                            const LFInstance *instances, uint32_t count,
                            const LFVolume *volumes, uint32_t volume_count,
                            uint32_t step_volumes,
                            const LFOverlayVertex *overlay_lines,
                            uint32_t overlay_line_vertices,
                            uint32_t depth_line_vertices,
                            const LFOverlayVertex *overlay_tris,
                            uint32_t overlay_tri_vertices) {
  LF_CPU_ZONE("lf_renderer_draw_target");
  if (target >= kMaxTargets) return -2;
  // Before this frame's submit: the fence it queues covers every frame that
  // could still draw a removed mesh, and none after.
  r->meshes.collectRetired();
  r->textures.collectRetired();
  RenderTarget &t = r->targets[target];
  if (index >= t.buffers.size()) return -2;
  Buffer &b = t.buffers[index];
  if (b.submitted) {
    LF_CPU_ZONE("wait_fence");
    vkWaitForFences(r->gpu.device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(r->gpu.device, 1, &b.fence);
    // Or a frame that fails below is waited for by the next one, for ever.
    b.submitted = false;
  }
  vkResetCommandBuffer(b.cmd, 0);
  uint32_t lineCount = 0, triCount = 0;
  r->uploadOverlay(b, overlay_lines, overlay_line_vertices, overlay_tris,
                   overlay_tri_vertices, lineCount, triCount);
  Frame frame;
  {
    LF_CPU_ZONE("prepare");
    frame = r->prepare(b, *camera, instances, count, volumes, volume_count, t.height);
  }
  if (target == 0) {
    uint64_t tris = 0;
    uint32_t calls = 0;
    auto tally = [&](const std::vector<Draw> &list) {
      for (const Draw &d : list) {
        if (d.seen == 0) continue;
        tris += uint64_t(d.mesh->indexCount / 3) * d.seen;
        calls += 1;
      }
    };
    tally(frame.opaque);
    tally(frame.wax);
    tally(frame.voxel);
    tally(frame.glass);
    tally(frame.seeThrough);
    if (r->oceanFramed()) {
      if (const Mesh *m = r->ocean.lakes ? r->meshes.find(r->ocean.lakes) : nullptr) {
        tris += m->indexCount / 3;
        calls += 1;
      }
      if (const Mesh *m = r->ocean.rivers ? r->meshes.find(r->ocean.rivers) : nullptr) {
        tris += m->indexCount / 3;
        calls += 1;
      }
      if (const Mesh *m = r->ocean.river_waves ? r->meshes.find(r->ocean.river_waves) : nullptr) {
        tris += m->indexCount / 3;
        calls += 1;
      }
      if (const Mesh *m = r->ocean.flood ? r->meshes.find(r->ocean.flood) : nullptr) {
        tris += m->indexCount / 3;
        calls += 1;
      }
    }
    r->lastTriangles = uint32_t(std::min<uint64_t>(tris, UINT32_MAX));
    r->lastDrawCalls = calls;
  }
  {
    LF_CPU_ZONE("record");
    const uint32_t depthLines = std::min(depth_line_vertices, lineCount);
    // What could not be recorded, for want of memory, must not reach the GPU.
    if (!r->record(t, b, *camera, frame, step_volumes != 0, lineCount, depthLines, triCount)) return -2;
  }

  VkSubmitInfo submit{
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1,
    .pCommandBuffers = &b.cmd,
    .signalSemaphoreCount = b.done ? 1u : 0u,
    .pSignalSemaphores = &b.done,
  };
  {
    LF_CPU_ZONE("vkQueueSubmit");
    if (r->gpu.submitQueue(1, &submit, b.fence) != VK_SUCCESS) return -2;
  }
  b.submitted = true;
  if (target == 0) LF_FRAME_MARK;
  // Read on this queue by a later submit, which its barriers order.
  if (t.picture) return -1;

  if (b.done) {
    VkSemaphoreGetFdInfoKHR get{
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
      .semaphore = b.done,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    int fd = -1;
    if (r->gpu.getSemaphoreFd(r->gpu.device, &get, &fd) == VK_SUCCESS && fd >= 0) {
      return fd;
    }
    vkWaitForFences(r->gpu.device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    r->gpu.waitForQueue();
    vkDestroySemaphore(r->gpu.device, b.done, nullptr);
    b.done = VK_NULL_HANDLE;
  }
  vkWaitForFences(r->gpu.device, 1, &b.fence, VK_TRUE, UINT64_MAX);
  return -1;
}

int lf_renderer_draw(LFRenderer *r, uint32_t index, const LFCamera *camera,
                     const LFInstance *instances, uint32_t count,
                     const LFVolume *volumes, uint32_t volume_count,
                     const LFOverlayVertex *overlay_lines,
                     uint32_t overlay_line_vertices,
                     const LFOverlayVertex *overlay_tris,
                     uint32_t overlay_tri_vertices) {
  return lf_renderer_draw_target(r, 0, index, camera, instances, count, volumes,
                                 volume_count, 1, overlay_lines,
                                 overlay_line_vertices, 0, overlay_tris,
                                 overlay_tri_vertices);
}

uint32_t lf_renderer_create_mesh(LFRenderer *r, const LFVertex *vertices,
                                 uint32_t vertex_count, const uint32_t *indices,
                                 uint32_t index_count, char *error,
                                 size_t error_capacity) {
  return r->meshes.add(vertices, vertex_count, indices, index_count,
                       error, error_capacity);
}

void lf_renderer_add_mesh_levels(LFRenderer *r, uint32_t mesh, const LFVertex *vertices,
                                 uint32_t vertex_count, const uint32_t *indices,
                                 uint32_t index_count) {
  r->meshes.addLevels(mesh, vertices, vertex_count, indices, index_count);
}

uint32_t lf_renderer_import_flood(LFRenderer *r, void *owner, void (*release)(void *),
                                  void *buffer, void *ready, uint32_t indexOffset,
                                  uint32_t gridOffset, uint32_t width, uint32_t height,
                                  int32_t *grid, char *error, size_t cap) {
  lf::Mesh mesh;
  mesh.floodOwner = std::shared_ptr<void>(owner, release);
  mesh.floodBuffer = static_cast<VkBuffer>(buffer);
  mesh.floodIndexOffset = indexOffset;
  // One queue wait covers both the texture copy and every subsequent
  // indirect draw. CMS created the buffer for both queue families.
  const VkSemaphore signal = static_cast<VkSemaphore>(ready);
  const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  VkSubmitInfo wait{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                    .pWaitSemaphores = &signal, .pWaitDstStageMask = &stages};
  if (r->gpu.submitQueue(1, &wait, VK_NULL_HANDLE) != VK_SUCCESS) {
    lf::say(error, cap, "water queue handoff failed");
    return 0;
  }
  const uint32_t handle = r->meshes.next++;
  r->meshes.meshes.emplace(handle, std::move(mesh));
  *grid = r->textures.addFloodGrid(static_cast<VkBuffer>(buffer), gridOffset, width, height, error, cap);
  if (*grid < 0) {
    r->meshes.remove(handle);
    return 0;
  }
  return handle;
}

uint32_t lf_renderer_create_raster_mesh(LFRenderer *r, const LFVertex *vertices,
                                        uint32_t vertex_count, const uint32_t *indices,
                                        uint32_t index_count, char *error,
                                        size_t error_capacity) {
  return r->meshes.add(vertices, vertex_count, indices, index_count,
                       error, error_capacity, false);
}

void lf_renderer_destroy_mesh(LFRenderer *r, uint32_t handle) {
  r->meshes.remove(handle);
}

void lf_renderer_begin_mesh_batch(LFRenderer *r) { r->meshes.beginBatch(); }

int32_t lf_renderer_try_begin_mesh_upload(LFRenderer *r) {
  return r->meshes.tryBeginUpload() ? 1 : 0;
}

int32_t lf_renderer_submit_mesh_batch(LFRenderer *r) {
  return r->meshes.endBatch(false) ? 1 : 0;
}

int32_t lf_renderer_end_mesh_batch(LFRenderer *r) { return r->meshes.endBatch() ? 1 : 0; }

uint32_t lf_renderer_create_volume(LFRenderer *r, uint32_t x, uint32_t y,
                                   uint32_t z, char *error, size_t error_capacity) {
  return r->wax.add(x, y, z, error, error_capacity);
}

uint32_t lf_renderer_clone_volume(LFRenderer *destination, LFRenderer *source,
                                  uint32_t handle, char *error, size_t error_capacity) {
  return destination->wax.clone(source->wax, handle, error, error_capacity);
}

void lf_renderer_destroy_volume(LFRenderer *r, uint32_t handle) {
  r->wax.remove(handle);
}

uint32_t lf_renderer_create_material(LFRenderer *r, const LFMaterial *material,
                                     char *error, size_t error_capacity) {
  if (!material) {
    say(error, error_capacity, "null material");
    return 0;
  }
  return r->materials.add(*material, error, error_capacity);
}

void lf_renderer_update_material(LFRenderer *r, uint32_t material,
                                 const LFMaterial *data) {
  if (!data) return;
  r->materials.update(material, *data);
}

void lf_renderer_destroy_material(LFRenderer *r, uint32_t material) {
  r->materials.remove(material);
}

int32_t lf_renderer_create_texture_encoded(LFRenderer *r,
                                           const uint8_t *bytes,
                                           size_t byte_count,
                                           uint32_t srgb,
                                           char *error,
                                           size_t error_capacity) {
  return r->textures.addEncoded(bytes, byte_count, srgb != 0, error, error_capacity);
}

int32_t lf_renderer_create_texture_rgba8(LFRenderer *r,
                                         const uint8_t *rgba,
                                         uint32_t width, uint32_t height,
                                         uint32_t srgb,
                                         char *error,
                                         size_t error_capacity) {
  return r->textures.addRgba8(rgba, width, height, srgb != 0, error, error_capacity);
}

int lf_renderer_update_texture_rgba8(LFRenderer *r, int32_t texture,
                                     const uint8_t *rgba,
                                     uint32_t width, uint32_t height,
                                     char *error, size_t error_capacity) {
  return r->textures.updateRgba8(texture, rgba, width, height, error,
                                 error_capacity) ? 0 : -1;
}

void lf_renderer_destroy_texture(LFRenderer *r, int32_t texture) {
  r->textures.remove(texture);
}

int lf_renderer_set_environment_hdr(LFRenderer *r,
                                    const uint8_t *bytes,
                                    size_t byte_count,
                                    char *error,
                                    size_t error_capacity) {
  if (!bytes || byte_count == 0) {
    if (r->envTexIndex >= 0) r->textures.remove(r->envTexIndex);
    r->textures.clearSkybox();
    r->envTexIndex = -1;
    r->envMaxLod = 0.0f;
    return 0;
  }
  float maxLod = 0.0f;
  const int32_t slot = r->textures.addHdr(bytes, byte_count, maxLod, error, error_capacity);
  if (slot < 0) return -1;
  if (r->envTexIndex >= 0) r->textures.remove(r->envTexIndex);
  r->textures.clearSkybox();
  r->envTexIndex = slot;
  r->envMaxLod = maxLod;
  return 0;
}

int lf_renderer_set_skybox_cubemap(LFRenderer *r,
                                   const uint8_t *const face_bytes[6],
                                   const size_t face_sizes[6],
                                   char *error,
                                   size_t error_capacity) {
  if (!face_bytes || !face_sizes) {
    r->textures.clearSkybox();
    if (r->envTexIndex == -2) {
      r->envTexIndex = -1;
      r->envMaxLod = 0.0f;
    }
    return 0;
  }
  float maxLod = 0.0f;
  if (!r->textures.setSkyboxCubemap(face_bytes, face_sizes, maxLod, error,
                                    error_capacity)) {
    return -1;
  }
  if (r->envTexIndex >= 0) r->textures.remove(r->envTexIndex);
  r->envTexIndex = -2;
  r->envMaxLod = maxLod;
  return 0;
}

uint8_t *lf_renderer_readback_png(LFRenderer *r, uint32_t target,
                                  uint32_t index, size_t *out_bytes,
                                  uint32_t *out_width, uint32_t *out_height,
                                  char *error, size_t error_capacity) {
  if (!r || target >= kMaxTargets) {
    say(error, error_capacity, "invalid render target %u", target);
    return nullptr;
  }
  RenderTarget &t = r->targets[target];
  if (index >= t.buffers.size()) {
    say(error, error_capacity, "invalid buffer index %u", index);
    return nullptr;
  }
  std::vector<uint8_t> rgba;
  if (!r->readbackTarget(t, t.buffers[index], rgba, error, error_capacity)) {
    return nullptr;
  }
  std::vector<uint8_t> png;
  auto writeCb = [](void *ctx, void *data, int size) {
    if (size <= 0) return;
    auto *vec = static_cast<std::vector<uint8_t> *>(ctx);
    const auto *bytes = static_cast<const uint8_t *>(data);
    vec->insert(vec->end(), bytes, bytes + size);
  };
  if (!stbi_write_png_to_func(writeCb, &png, int(t.width), int(t.height), 4,
                              rgba.data(), int(t.width * 4)) ||
      png.empty()) {
    say(error, error_capacity, "PNG encode failed");
    return nullptr;
  }
  auto *buf = static_cast<uint8_t *>(std::malloc(png.size()));
  if (!buf) {
    say(error, error_capacity, "out of memory for PNG buffer");
    return nullptr;
  }
  std::memcpy(buf, png.data(), png.size());
  if (out_bytes) *out_bytes = png.size();
  if (out_width) *out_width = t.width;
  if (out_height) *out_height = t.height;
  return buf;
}

void lf_free(void *ptr) { std::free(ptr); }

const char *lf_renderer_device_name(const LFRenderer *renderer) {
  return renderer->gpu.name.c_str();
}

void lf_renderer_stats(const LFRenderer *r, LFRendererStats *out) {
  if (!out) return;
  *out = LFRendererStats{};
  if (!r) return;
  out->triangles = r->lastTriangles;
  out->draw_calls = r->lastDrawCalls;
  out->width = r->targets[0].width;
  out->height = r->targets[0].height;
  out->ray_tracing = r->gpu.hasRayQuery ? 1u : 0u;
  out->samples = uint32_t(r->gpu.samples);
  if (r->gpu.allocator && r->gpu.physical) {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(r->gpu.physical, &memProps);
    // With VK_EXT_memory_budget, VMA re-reads the driver's per-process
    // usage only when the frame index moves.
    static std::atomic<uint32_t> statsFrame{0};
    vmaSetCurrentFrameIndex(r->gpu.allocator, ++statsFrame);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(r->gpu.allocator, budgets);
    uint64_t used = 0, budget = 0;
    for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
      if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
        used += budgets[i].usage;
        budget += budgets[i].budget;
      }
    }
    constexpr double kMiB = 1024.0 * 1024.0;
    out->vram_used_mb = float(double(used) / kMiB);
    out->vram_budget_mb = float(double(budget) / kMiB);
  }
}

int lf_renderer_watch_shaders(LFRenderer *renderer, const char *dir) {
  return renderer && renderer->watchShaders(dir) ? 1 : 0;
}

int lf_renderer_shader_watch_fd(const LFRenderer *renderer) {
  return renderer ? renderer->inotifyFd : -1;
}

int lf_renderer_poll_shaders(LFRenderer *renderer) {
  return renderer ? renderer->pollShaders() : 0;
}

int lf_die_with_parent(int parent, int signal) {
  prctl(PR_SET_PDEATHSIG, signal);
  // The parent may have gone before the line above: then nothing will ever
  // send the signal, and only this check notices.
  return getppid() == parent ? 1 : 0;
}

}  // extern "C"
