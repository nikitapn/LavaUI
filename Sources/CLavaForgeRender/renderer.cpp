// See include/lava_forge_render.h: the C API over LFRenderer, and its
// teardown. The rest of it is in the files beside this one, by area;
// renderer_internal.hpp says which.

#include "renderer_internal.hpp"

LFRenderer::~LFRenderer() {
  if (inotifyFd >= 0) {
    close(inotifyFd);
    inotifyFd = -1;
    shaderWatch = -1;
  }
  destroyBuffers();
  if (device) {
    for (auto &[handle, mesh] : meshes) {
      destroyMeshBlas(mesh);
      release(mesh.vertices);
      release(mesh.indices);
    }
    meshes.clear();
    for (auto &[handle, volume] : volumes) releaseVolume(volume);
    volumes.clear();
    for (VkPipeline p : {volumeField, volumeCells, volumeQuads, fluidInit,
                         fluidClear, fluidP2G, fluidNormalize, fluidSmooth,
                         fluidForces, fluidPressure, fluidProject, fluidG2P,
                         fluidBin, fluidPbfLambda, fluidPbfDelta, fluidPbfApply,
                         fluidStNormal, fluidStForce, volumeBlobs,
                         blendPipeline, glassPipeline, copyPipeline,
                         linePipeline, overlayTriPipeline,
                         bloomDownPipeline, bloomUpPipeline,
                         tonemapPipeline, shadowPipeline, shadowVisPipeline,
                         shadowTemporalPipeline, shadowFilterPipeline}) {
      if (p) vkDestroyPipeline(device, p, nullptr);
    }
    if (shadowLayout) vkDestroyPipelineLayout(device, shadowLayout, nullptr);
    if (shadowSetLayout) vkDestroyDescriptorSetLayout(device, shadowSetLayout, nullptr);
    for (VkRenderPass rp : {shadowVisPass, shadowTemporalPass, shadowFilterPass}) {
      if (rp) vkDestroyRenderPass(device, rp, nullptr);
    }
    for (uint32_t f = 0; f < kMaxShadowCubes * 6; ++f) {
      if (shadowFramebuffers[f]) vkDestroyFramebuffer(device, shadowFramebuffers[f], nullptr);
      if (shadowFaceViews[f]) vkDestroyImageView(device, shadowFaceViews[f], nullptr);
    }
    if (shadowCubeView) vkDestroyImageView(device, shadowCubeView, nullptr);
    if (shadowCube) vmaDestroyImage(allocator, shadowCube, shadowCubeAlloc);
    if (shadowSampler) vkDestroySampler(device, shadowSampler, nullptr);
    if (shadowPass) vkDestroyRenderPass(device, shadowPass, nullptr);
    if (volumeLayout) vkDestroyPipelineLayout(device, volumeLayout, nullptr);
    if (volumePool) vkDestroyDescriptorPool(device, volumePool, nullptr);
    if (volumeSetLayout) vkDestroyDescriptorSetLayout(device, volumeSetLayout, nullptr);
    if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
    if (wirePipeline) vkDestroyPipeline(device, wirePipeline, nullptr);
    if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
    if (bloomLayout) vkDestroyPipelineLayout(device, bloomLayout, nullptr);
    if (tonemapLayout) vkDestroyPipelineLayout(device, tonemapLayout, nullptr);
    if (descriptorPool) vkDestroyDescriptorPool(device, descriptorPool, nullptr);
    if (setLayout) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    if (tonemapSetLayout) vkDestroyDescriptorSetLayout(device, tonemapSetLayout, nullptr);
    if (pass) vkDestroyRenderPass(device, pass, nullptr);
    if (presentPass) vkDestroyRenderPass(device, presentPass, nullptr);
    if (bloomDownPass) vkDestroyRenderPass(device, bloomDownPass, nullptr);
    if (bloomUpPass) vkDestroyRenderPass(device, bloomUpPass, nullptr);
    if (compositePass) vkDestroyRenderPass(device, compositePass, nullptr);
    if (sampler) vkDestroySampler(device, sampler, nullptr);
    if (sceneSetLayout) vkDestroyDescriptorSetLayout(device, sceneSetLayout, nullptr);
    if (pool) vkDestroyCommandPool(device, pool, nullptr);
    if (allocator) vmaDestroyAllocator(allocator);
    vkDestroyDevice(device, nullptr);
  }
  if (debugMessenger && instance) {
    auto destroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroyMessenger) destroyMessenger(instance, debugMessenger, nullptr);
    debugMessenger = VK_NULL_HANDLE;
  }
  if (instance) vkDestroyInstance(instance, nullptr);
}

extern "C" {

LFRenderer *lf_renderer_create(const char *render_node,
                               const uint64_t *modifiers, size_t modifier_count,
                               char *error, size_t error_capacity) {
  auto *r = new LFRenderer();
  VkApplicationInfo app{
    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
    .pApplicationName = "LavaForgeEngine",
    .apiVersion = VK_API_VERSION_1_2,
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
  if (vkCreateInstance(&info, nullptr, &r->instance) != VK_SUCCESS) {
    say(error, error_capacity, "vkCreateInstance failed");
    delete r;
    return nullptr;
  }
  if (useDebugUtils) {
    auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
      vkGetInstanceProcAddr(r->instance, "vkCreateDebugUtilsMessengerEXT"));
    if (createMessenger) {
      createMessenger(r->instance, &debugInfo, nullptr, &r->debugMessenger);
    }
  }
  if (!r->pickDevice(render_node, error, error_capacity)) {
    delete r;
    return nullptr;
  }
  r->keepUsableModifiers(modifiers, modifier_count);
  if (r->modifiers.empty()) {
    say(error, error_capacity,
        "none of the compositor's %zu modifiers is one %s can render into",
        modifier_count, r->name.c_str());
    delete r;
    return nullptr;
  }
  if (!r->createDevice(error, error_capacity) ||
      !r->createPipeline(error, error_capacity)) {
    delete r;
    return nullptr;
  }
  const std::string shaders = defaultShaderDir();
  if (!shaders.empty()) r->watchShaders(shaders.c_str());
  return r;
}

void lf_renderer_destroy(LFRenderer *renderer) { delete renderer; }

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

int lf_renderer_draw_target(LFRenderer *r, uint32_t target, uint32_t index,
                            const LFCamera *camera,
                            const LFInstance *instances, uint32_t count,
                            const LFVolume *volumes, uint32_t volume_count,
                            uint32_t step_volumes,
                            const LFOverlayVertex *overlay_lines,
                            uint32_t overlay_line_vertices,
                            const LFOverlayVertex *overlay_tris,
                            uint32_t overlay_tri_vertices) {
  if (target >= kMaxTargets) return -2;
  RenderTarget &t = r->targets[target];
  if (index >= t.buffers.size()) return -2;
  Buffer &b = t.buffers[index];
  if (b.submitted) {
    vkWaitForFences(r->device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(r->device, 1, &b.fence);
  }
  vkResetCommandBuffer(b.cmd, 0);
  uint32_t lineCount = 0, triCount = 0;
  r->uploadOverlay(b, overlay_lines, overlay_line_vertices, overlay_tris,
                   overlay_tri_vertices, lineCount, triCount);
  r->record(t, b, *camera, r->prepare(b, *camera, instances, count, volumes, volume_count),
            step_volumes != 0, lineCount, triCount);

  VkSubmitInfo submit{
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1,
    .pCommandBuffers = &b.cmd,
    .signalSemaphoreCount = b.done ? 1u : 0u,
    .pSignalSemaphores = &b.done,
  };
  if (vkQueueSubmit(r->queue, 1, &submit, b.fence) != VK_SUCCESS) return -2;
  b.submitted = true;

  if (b.done) {
    VkSemaphoreGetFdInfoKHR get{
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
      .semaphore = b.done,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    int fd = -1;
    if (r->getSemaphoreFd(r->device, &get, &fd) == VK_SUCCESS && fd >= 0) {
      return fd;
    }
    vkWaitForFences(r->device, 1, &b.fence, VK_TRUE, UINT64_MAX);
    vkQueueWaitIdle(r->queue);
    vkDestroySemaphore(r->device, b.done, nullptr);
    b.done = VK_NULL_HANDLE;
  }
  vkWaitForFences(r->device, 1, &b.fence, VK_TRUE, UINT64_MAX);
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
                                 overlay_line_vertices, overlay_tris,
                                 overlay_tri_vertices);
}

uint32_t lf_renderer_create_mesh(LFRenderer *r, const LFVertex *vertices,
                                 uint32_t vertex_count, const uint32_t *indices,
                                 uint32_t index_count, char *error,
                                 size_t error_capacity) {
  if (vertex_count == 0 || index_count == 0 || index_count % 3 != 0) {
    say(error, error_capacity, "a mesh needs vertices and whole triangles");
    return 0;
  }
  // An index past the end reads memory the mesh does not own, on the GPU,
  // where nothing reports it.
  for (uint32_t i = 0; i < index_count; ++i) {
    if (indices[i] >= vertex_count) {
      say(error, error_capacity, "index %u names vertex %u of %u", i,
          indices[i], vertex_count);
      return 0;
    }
  }
  Mesh mesh;
  const VkBufferUsageFlags rtFlags =
    r->hasRayQuery
      ? (VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
      : 0;
  if (!r->upload(mesh.vertices, vertices, VkDeviceSize(vertex_count) * sizeof(LFVertex),
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | rtFlags) ||
      !r->upload(mesh.indices, indices, VkDeviceSize(index_count) * sizeof(uint32_t),
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | rtFlags)) {
    r->release(mesh.vertices);
    say(error, error_capacity, "could not upload %u vertices", vertex_count);
    return 0;
  }
  mesh.vertexCount = vertex_count;
  mesh.indexCount = index_count;
  if (!r->buildBlas(mesh)) {
    r->release(mesh.vertices);
    r->release(mesh.indices);
    say(error, error_capacity, "could not build BLAS for %u vertices", vertex_count);
    return 0;
  }
  const uint32_t handle = r->nextMesh++;
  r->meshes[handle] = mesh;
  return handle;
}

void lf_renderer_destroy_mesh(LFRenderer *r, uint32_t handle) {
  auto it = r->meshes.find(handle);
  if (it == r->meshes.end()) return;
  // Rare — a mesh nothing will name again — so the simple wait, rather than
  // a queue of meshes freed once their frames retire.
  vkDeviceWaitIdle(r->device);
  r->destroyMeshBlas(it->second);
  r->release(it->second.vertices);
  r->release(it->second.indices);
  r->meshes.erase(it);
}

uint32_t lf_renderer_create_volume(LFRenderer *r, uint32_t x, uint32_t y,
                                   uint32_t z, char *error, size_t error_capacity) {
  if (x < 2 || y < 2 || z < 2 || x > 256 || y > 256 || z > 256) {
    say(error, error_capacity, "a volume is 2 to 256 cells along each axis, not %ux%ux%u", x, y, z);
    return 0;
  }
  Volume volume;
  volume.res[0] = x;
  volume.res[1] = y;
  volume.res[2] = z;
  if (!r->makeVolume(volume, error, error_capacity)) {
    r->releaseVolume(volume);
    return 0;
  }
  const uint32_t handle = r->nextVolume++;
  r->volumes[handle] = volume;
  return handle;
}

void lf_renderer_destroy_volume(LFRenderer *r, uint32_t handle) {
  auto it = r->volumes.find(handle);
  if (it == r->volumes.end()) return;
  vkDeviceWaitIdle(r->device);
  r->releaseVolume(it->second);
  r->volumes.erase(it);
}

const char *lf_renderer_device_name(const LFRenderer *renderer) {
  return renderer->name.c_str();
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
