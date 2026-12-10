// Denoised ray-traced shadows (RT GPUs only). Traced at one frame's budget
// (shadow_rt.frag), accumulated over frames (shadow_temporal.frag) and
// blurred within surfaces (shadow_filter.frag), into `ShadowTarget::filtered`,
// which mesh_rt.frag reads. A soft penumbra is an average over the emitter,
// and without this the average is one frame's rays: a light near its
// occluder (the lamp's bulb over its base) left a grain over everything it
// lit.
//
// The denoiser knows nothing of the renderer's buffers or targets. Each
// frame it is handed the scene's descriptor set (which it reads from and
// writes bindings 4 and 5 of), a hash that changes whenever the lights or
// an occluder moved, whether the wax moves, and a way to draw the opaque
// scene into its visibility pass.

#pragma once

// Included by renderer_internal.hpp, after gpu.hpp.

namespace lf {

struct ShadowImage {
  VkImage image = VK_NULL_HANDLE;
  VmaAllocation alloc = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
};

/// One render target's denoised shadows. Two of what the temporal pass reads
/// back a frame later — the surface each pixel saw, the accumulated
/// shadows, how many frames are in them — written and read on alternate
/// frames (`frame & 1`).
struct ShadowTarget {
  ShadowImage raw, pos[2], normal, accum[2], length[2], filtered, depth;
  VkFramebuffer visFb[2] = {};
  VkFramebuffer temporalFb[2] = {};
  VkFramebuffer filterFb = VK_NULL_HANDLE;
  VkDescriptorSet temporalSet[2] = {};
  VkDescriptorSet filterSet[2] = {};
  uint32_t width = 0, height = 0;
  uint32_t frame = 0;
  /// The images have been moved out of UNDEFINED once.
  bool ready = false;
  /// Last frame's camera and scene hash: history is only good while the
  /// lights and the occluders are where they were.
  bool hasPrevious = false;
  float prevViewProj[16] = {};
  uint64_t hash = 0;
};

struct ShadowDenoiser {
  explicit ShadowDenoiser(Gpu &gpu) : gpu(gpu) {}
  ShadowDenoiser(const ShadowDenoiser &) = delete;
  ShadowDenoiser &operator=(const ShadowDenoiser &) = delete;
  ~ShadowDenoiser();

  Gpu &gpu;
  VkRenderPass visPass = VK_NULL_HANDLE;
  VkRenderPass temporalPass = VK_NULL_HANDLE;
  VkRenderPass filterPass = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline visPipeline = VK_NULL_HANDLE;
  VkPipeline temporalPipeline = VK_NULL_HANDLE;
  VkPipeline filterPipeline = VK_NULL_HANDLE;
  /// Hot-reloaded SPIR-V for the three passes' fragment shaders; empty means
  /// the embedded copy.
  std::vector<uint32_t> spv[3];
  /// The renderer's, borrowed: the visibility pass draws with the scene's
  /// layout and set, and every image is sampled with its sampler.
  VkPipelineLayout sceneLayout = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;

  /// Built: `create` succeeded.
  bool built() const { return visPipeline != VK_NULL_HANDLE; }

  /// The passes, layouts and pipelines, and each target's descriptor sets
  /// from `pool`. `graphics` is the renderer's hot-reloaded SPIR-V: the
  /// visibility pass shares mesh.vert, the others fullscreen.vert.
  bool create(VkDescriptorPool pool, VkPipelineLayout scene, VkSampler imageSampler,
              const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
              ShadowTarget *const *targets, uint32_t count, char *error, size_t cap);
  /// The three pipelines from `graphics` and the passes' own SPIR-V (`own`),
  /// for `create` and for hot reload.
  bool buildPipelines(const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                      const std::vector<uint32_t> (&own)[3], VkPipeline made[3],
                      char *error, size_t cap);

  /// A target's images and framebuffers at its size, and its sets pointed at
  /// them. The scene's sets are the caller's: `bindScene` each.
  bool createTarget(ShadowTarget &s, uint32_t width, uint32_t height, char *error,
                    size_t cap);
  void destroyTarget(ShadowTarget &s);
  /// Points a scene set at a target's denoised shadows: binding 4 the
  /// filtered result, binding 5 the surface buffer (`record` moves it to
  /// the current frame's).
  void bindScene(const ShadowTarget &s, VkDescriptorSet set);

  /// Visibility, temporal and spatial passes into `s.filtered`, before the
  /// scene pass reads it. `sceneHash` names the lights and the occluders'
  /// transforms; history is dropped whenever it changes. `drawScene`
  /// records the opaque scene's draws, the pipeline already bound.
  void record(VkCommandBuffer cmd, ShadowTarget &s, const LFCamera &camera,
              uint64_t sceneHash, bool waxMoving, VkDescriptorSet sceneSet,
              const std::function<void()> &drawScene);

private:
  bool makeImage(ShadowImage &img, const ShadowTarget &s, VkFormat format, bool depth);
  void freeImage(ShadowImage &img);
  void bind(VkDescriptorSet set, uint32_t binding, VkImageView view);
};

}  // namespace lf
