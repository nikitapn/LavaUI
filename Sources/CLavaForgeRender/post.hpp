// Post-processing: the 5-level HDR bloom mip pyramid (downsample + additive
// tent upsample) and the final AgX tonemap composite pass (which also hosts
// crisp sRGB 3D overlays before ending).

#pragma once

// Included by renderer_internal.hpp, after gpu.hpp.

namespace lf {

/// One render target's bloom pyramid and post-processing descriptor sets.
struct PostTarget {
  VkImage bloom[kBloomMips] = {};
  VmaAllocation bloomAlloc[kBloomMips] = {};
  VkImageView bloomView[kBloomMips] = {};
  VkFramebuffer bloomFb[kBloomMips] = {};
  /// Samples `hdrResolved` for bloom mip 0.
  VkDescriptorSet hdrSet = VK_NULL_HANDLE;
  VkDescriptorSet bloomSet[kBloomMips] = {};
  /// Samples `hdrResolved` (binding 0) and `bloom[0]` (binding 1).
  VkDescriptorSet tonemapSet = VK_NULL_HANDLE;
  uint32_t bloomWidth[kBloomMips] = {};
  uint32_t bloomHeight[kBloomMips] = {};
  uint32_t width = 0, height = 0;
};

struct PostProcess {
  explicit PostProcess(Gpu &gpu) : gpu(gpu) {}
  PostProcess(const PostProcess &) = delete;
  PostProcess &operator=(const PostProcess &) = delete;
  ~PostProcess();

  Gpu &gpu;
  VkRenderPass bloomDownPass = VK_NULL_HANDLE;
  VkRenderPass bloomUpPass = VK_NULL_HANDLE;
  /// Single-sample sRGB composite pass: tonemaps HDR + bloom, then hosts 3D
  /// overlays (the renderer builds its overlay pipelines and output
  /// framebuffers against this pass).
  VkRenderPass compositePass = VK_NULL_HANDLE;
  VkDescriptorSetLayout tonemapSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout bloomLayout = VK_NULL_HANDLE;
  VkPipelineLayout tonemapLayout = VK_NULL_HANDLE;
  VkPipeline bloomDownPipeline = VK_NULL_HANDLE;
  VkPipeline bloomUpPipeline = VK_NULL_HANDLE;
  VkPipeline tonemapPipeline = VK_NULL_HANDLE;
  /// Hot-reloaded SPIR-V for bloom_down, bloom_up and tonemap; empty means
  /// the embedded copy.
  std::vector<uint32_t> spv[3];
  /// The renderer's, borrowed: every image is sampled with its sampler.
  VkSampler sampler = VK_NULL_HANDLE;

  /// The passes, layouts and pipelines, and each target's descriptor sets
  /// from `pool`. `singleSamplerLayout` is the renderer's 1-sampler set layout
  /// (`sceneSetLayout`); `graphics` is the renderer's hot-reloaded SPIR-V
  /// (for fullscreen.vert).
  bool create(VkDescriptorPool pool, VkDescriptorSetLayout singleSamplerLayout,
              VkSampler imageSampler,
              const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
              PostTarget *const *targets, uint32_t count,
              char *error, size_t cap);

  /// The three pipelines from `graphics` (fullscreen.vert) and the passes'
  /// own SPIR-V (`own`), for `create` and for hot reload.
  bool buildPipelines(const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                      const std::vector<uint32_t> (&own)[3], VkPipeline made[3],
                      char *error, size_t cap);

  /// Recompiles any changed post-processing shaders (or rebuilds when
  /// fullscreen.vert changed) and swaps the pipelines atomically.
  int reload(const std::set<std::string> &changed, const std::string &shaderDir,
             const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount]);

  /// A target's bloom images and framebuffers at its size, and its sets
  /// pointed at `hdrView` and the bloom mips.
  bool createTarget(PostTarget &p, uint32_t width, uint32_t height,
                    VkImageView hdrView, char *error, size_t cap);
  void destroyTarget(PostTarget &p);

  /// Bloom downsample + additive tent upsample, then the composite pass
  /// (AgX tonemap into `targetFb`, followed by `drawOverlays` if provided).
  void record(VkCommandBuffer cmd, const PostTarget &p, VkFramebuffer targetFb,
              bool showNormals, const std::function<void()> &drawOverlays);
};

}  // namespace lf
