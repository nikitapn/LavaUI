// LavaForge's renderer, inside: the types every file of it shares and
// LFRenderer itself, whose member functions are defined by area — device
// bring-up, memory, ray-tracing structures, pipelines, denoised shadows,
// wax volumes, render targets, the frame, shader hot reload — in the .cpp
// files beside this one. The C API is renderer.cpp; see
// include/lava_forge_render.h.
//
// The export follows canvas's `DmabufImage` (canvas/src/render/dmabuf_image.cpp)
// and the hand-off matches what the compositor's importer expects of a
// producer (`ImportedDmabuf::recordAcquire`): the image is left in GENERAL and
// released to VK_QUEUE_FAMILY_EXTERNAL, since the reader is another VkDevice
// on the same GPU.

#pragma once

#include "lava_forge_render.h"

#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-private-field"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif
#include "vk_mem_alloc.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include "fluid_g2p.h"
#include "fluid_p2g.h"

namespace lf {

constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kHdrFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr uint32_t kBloomMips = 5;
constexpr uint32_t kMaxLights = 64;
constexpr uint32_t kMaxShadowCubes = 4;
constexpr uint32_t kShadowSize = 512;
// DRM_FORMAT_ABGR8888: the same bytes as R8G8B8A8, RGBA in memory.
constexpr uint32_t kFourcc = 0x34324241;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
/// The denoised shadows' images: one light a channel, the surface seen
/// (world position, eye distance; 16-bit is a few millimetres at this scale,
/// and history is matched to 1% of the eye distance), the normal.
constexpr VkFormat kShadowFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat kShadowLengthFormat = VK_FORMAT_R16_SFLOAT;
/// Samplers in each of the temporal and filter passes' sets.
constexpr uint32_t kShadowSamplers = 5;
/// TLAS instance masks: rays that must not see the wax (the wax's own
/// shading) trace with kRayMaskSolid alone.
/// The bulb intensity the wax's look was tuned under (`LFVolume::bulb`).
constexpr float kReferenceBulb = 4.8f;
constexpr uint8_t kRayMaskSolid = 0x01;
constexpr uint8_t kRayMaskWax = 0x02;
/// Glass, with its liquid's colour packed in the custom index: no shadow ray
/// sees it, only `lightFilter` (rt_shadow.glsl), which colours the light that
/// leaves a bottle.
constexpr uint8_t kRayMaskGlass = 0x04;
/// While a volume moves the wax, a shadow changes under surfaces that do
/// not: history that long would smear the wax's shadows behind it.
constexpr float kShadowMaxHistoryMoving = 10.0f;
/// The most frames the temporal pass averages: about half a second at 60 Hz
/// before an old frame's rays stop counting.
constexpr float kShadowMaxHistory = 32.0f;
constexpr VkImageUsageFlags kColorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
// Descriptor sets: one per buffer, per render target.
constexpr uint32_t kMaxSets = 8;
// Simultaneous render targets: 0 = main editor viewport, 1 = camera preview.
constexpr uint32_t kMaxTargets = 2;
// Metaball volumes alive at once, each with a descriptor set of its own.
constexpr uint32_t kMaxVolumes = 32;

const char *const kDeviceExtensions[] = {
  VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
  VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
  VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
  VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
};

struct PushConstants {
  float viewProj[16];
  float eye[4];
  /// x: LF_DEBUG_* flags; y: 1 while drawing the wireframe over the scene.
  float debug[4];
};
static_assert(sizeof(PushConstants) <= 128, "the guaranteed push size");

/// A row of the instance table, as `mesh.vert` reads it (std430).
struct GpuInstance {
  float model[16];
  float normalColumns[12];
  float color[4];
  float params[4];
  float material[4];
  float pbr[4];
};
static_assert(sizeof(GpuInstance) == 176, "the shader's Instance");

/// One light in the Lights SSBO, matching `mesh.frag` and `glass.frag`.
struct GpuLight {
  float posKind[4];
  float dirRange[4];
  float colorInt[4];
  float spotRadius[4];
};
static_assert(sizeof(GpuLight) == 64, "the shader's Light");

struct GpuLightsBuffer {
  uint32_t count;
  uint32_t pad[3];
  float shadowRanges[kMaxShadowCubes];
  GpuLight lights[kMaxLights];
};

/// Builds a 90-degree cubemap face view-projection matrix matching Vulkan's
/// cube face selection (+s right, +t down: no Y flip in projection).
inline void shadowFaceViewProj(uint32_t face, const float pos[3], float nearZ,
                        float farZ, float out[16]) {
  static const float kTargets[6][3] = {
    { 1,  0,  0}, {-1,  0,  0},
    { 0,  1,  0}, { 0, -1,  0},
    { 0,  0,  1}, { 0,  0, -1},
  };
  static const float kUps[6][3] = {
    { 0, -1,  0}, { 0, -1,  0},
    { 0,  0,  1}, { 0,  0, -1},
    { 0, -1,  0}, { 0, -1,  0},
  };
  const float fx = kTargets[face][0], fy = kTargets[face][1], fz = kTargets[face][2];
  const float ux = kUps[face][0], uy = kUps[face][1], uz = kUps[face][2];
  // Right-handed lookAt basis: z = -forward, x = normalize(up × z), y = z × x.
  const float zx = -fx, zy = -fy, zz = -fz;
  float xx = uy * zz - uz * zy;
  float xy = uz * zx - ux * zz;
  float xz = ux * zy - uy * zx;
  const float xlen = std::sqrt(xx * xx + xy * xy + xz * xz);
  xx /= xlen; xy /= xlen; xz /= xlen;
  const float yx = zy * xz - zz * xy;
  const float yy = zz * xx - zx * xz;
  const float yz = zx * xy - zy * xx;

  // Column-major view matrix V:
  const float tx = -(xx * pos[0] + xy * pos[1] + xz * pos[2]);
  const float ty = -(yx * pos[0] + yy * pos[1] + yz * pos[2]);
  const float tz = -(zx * pos[0] + zy * pos[1] + zz * pos[2]);
  const float V[16] = {
    xx, yx, zx, 0.0f,
    xy, yy, zy, 0.0f,
    xz, yz, zz, 0.0f,
    tx, ty, tz, 1.0f,
  };
  // Column-major 90-deg Vulkan [0, 1] perspective without Y flip (proj[5] = +1).
  const float A = farZ / (nearZ - farZ);
  const float B = (farZ * nearZ) / (nearZ - farZ);
  const float P[16] = {
    1.0f, 0.0f, 0.0f,  0.0f,
    0.0f, 1.0f, 0.0f,  0.0f,
    0.0f, 0.0f, A,    -1.0f,
    0.0f, 0.0f, B,     0.0f,
  };
  for (int c = 0; c < 4; ++c) {
    for (int r = 0; r < 4; ++r) {
      out[c * 4 + r] =
        P[0 * 4 + r] * V[c * 4 + 0] + P[1 * 4 + r] * V[c * 4 + 1] +
        P[2 * 4 + r] * V[c * 4 + 2] + P[3 * 4 + r] * V[c * 4 + 3];
    }
  }
}

struct PostPush {
  float params[4];
};

/// shadow_temporal.frag's push constants.
struct ShadowPush {
  float prevViewProj[16];
  float params[4];
};

inline float srgbToLinear(float c) {
  return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

/// `GpuInstance::material[0]`, as the shaders branch on it.
constexpr float kPaint = 0, kGlass = 1, kWax = 2;

/// A buffer object and the VMA allocation under it.
struct Allocation {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  /// Mapped for the buffer's life when host-visible; null otherwise.
  void *mapped = nullptr;
  VkDeviceSize size = 0;
};

struct Mesh {
  Allocation vertices;
  Allocation indices;
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
  Allocation blasBuffer;
  VkDeviceAddress blasAddress = 0;
};

/// Wax particles simulated on the GPU per fluid volume (FLIP/PIC hybrid) at
/// the lamp's 40x72x40 cells; a volume of another resolution scales this by
/// its cell count, so the wax keeps 4 particles a cell (kRestParticles).
constexpr uint32_t kFluidParticles = 32768;
constexpr uint32_t kFluidReferenceCells = 40 * 72 * 40;
/// Particles a neighbour bin holds; `kBinCapacity` in volume_common.glsl.
constexpr uint32_t kBinCapacity = 16;

/// A GPU FLIP/PIC fluid volume, simulated and meshed (surface nets) on the GPU
/// every frame — see shaders/volume_common.glsl and shaders/fluid_*.comp.
struct Volume {
  uint32_t res[3] = {0, 0, 0};
  Allocation particles;
  Allocation field;
  /// One vertex slot per cell, written only where the surface crosses it.
  Allocation vertices;
  Allocation indices;
  /// A VkDrawIndexedIndirectCommand whose index count the quad pass writes.
  Allocation command;
  /// Fixed-point P2G accumulation buffer (5 ints per cell: vx, vy, vz, T, w).
  Allocation accum;
  /// Cell-centered velocity (xyz) and temperature (w), current and pre-force.
  Allocation vel;
  Allocation velOld;
  /// Smoothed wax density ping-pong buffers (used for CSF surface tension and
  /// surface-nets isosurface extraction).
  Allocation density;
  Allocation densityTmp;
  /// Pressure Jacobi ping-pong buffers.
  Allocation pressure;
  Allocation pressureTmp;
  /// The density constraint's neighbour bins (a count and kBinCapacity
  /// particle indices per cell), each particle's lambda and density, its
  /// correction (then its surface normal), and its surface-tension
  /// acceleration.
  Allocation binCount;
  Allocation binItems;
  Allocation lambda;
  Allocation delta;
  Allocation accel;
  /// The lamp model's metaballs this frame (LF_MAX_BLOBS LFBlobs), when it
  /// rather than the fluid makes the surface.
  Allocation blobs;
  VkDescriptorSet set = VK_NULL_HANDLE;
  bool initialized = false;
  uint32_t frameCounter = 0;

  /// The wax's own BLAS (RT GPUs), rebuilt on every frame that steps it.
  /// No GPU here can build from an index count the GPU wrote
  /// (accelerationStructureIndirectBuild is false on NVIDIA), so it is built
  /// over `blasTriangles` — last frame's count, read back, plus a margin —
  /// from an index range zeroed before the quad pass: whatever the pass did
  /// not write this frame is the degenerate (0, 0, 0), which nothing hits.
  VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
  Allocation blasBuffer;
  Allocation blasScratch;
  VkDeviceAddress blasAddress = 0;
  /// Triangles `blasBuffer` and `blasScratch` were sized for.
  uint32_t blasCapacity = 0;
  /// Triangles the BLAS was last built over.
  uint32_t blasTriangles = 0;
  /// Host-visible copy of the quad pass's index count, a frame or so old.
  Allocation countReadback;

  uint32_t cells() const { return res[0] * res[1] * res[2]; }
  /// The wax at 4 particles a cell, a whole number of 128-wide groups.
  uint32_t particleCount() const {
    const uint64_t n = uint64_t(kFluidParticles) * cells() / kFluidReferenceCells;
    return uint32_t(std::max<uint64_t>((n + 127) / 128 * 128, 1024));
  }
  uint32_t points() const { return (res[0] + 1) * (res[1] + 1) * (res[2] + 1); }
  /// Every grid edge crossed is a quad, and a point has three edges: the
  /// most there could ever be, so the quad pass never runs out.
  uint32_t indexCapacity() const { return points() * 18; }
};

struct VolumePush {
  float boxMin[4];
  float boxMax[4];
  uint32_t res[4];
  uint32_t params[4];
  float fluid0[4];
  float fluid1[4];
  float fluid2[4];
};
static_assert(sizeof(VolumePush) <= 128, "the guaranteed push size");
static_assert(sizeof(LFBlob) == 48, "volume_blobs.comp reads an LFBlob as three vec4s");

struct Buffer {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSemaphore done = VK_NULL_HANDLE;
  bool submitted = false;
  // This frame's instance table and draw commands. Per buffer, not shared:
  // the GPU may still be reading the last frame's while this one is written,
  // and a buffer is only drawn into again once its own fence has signalled.
  Allocation instances;
  Allocation commands;
  Allocation lightsBuffer;
  /// Per-frame 3D overlay geometry (gizmo lines and triangles).
  Allocation overlayLines;
  Allocation overlayTris;
  /// Per-frame TLAS for hardware VK_KHR_ray_query shadows & RTAO.
  VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
  Allocation tlasBuffer;
  Allocation tlasScratch;
  Allocation tlasInstances;
  uint32_t tlasCapacity = 0;
  VkDescriptorSet set = VK_NULL_HANDLE;
};

inline void say(char *error, size_t capacity, const char *format, ...) {
  if (error == nullptr || capacity == 0) return;
  va_list args;
  va_start(args, format);
  vsnprintf(error, capacity, format, args);
  va_end(args);
}

inline bool hasExtension(const std::vector<VkExtensionProperties> &available,
                  const char *name) {
  return std::any_of(available.begin(), available.end(),
                     [name](const VkExtensionProperties &e) {
                       return std::strcmp(e.extensionName, name) == 0;
                     });
}

inline bool hasLayer(const std::vector<VkLayerProperties> &available,
              const char *name) {
  return std::any_of(available.begin(), available.end(),
                     [name](const VkLayerProperties &l) {
                       return std::strcmp(l.layerName, name) == 0;
                     });
}

inline VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT *data,
    void * /*userData*/) {
  const char *level = "INFO";
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    level = "ERROR";
  } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    level = "WARN";
  }
  fprintf(stderr, "LavaForgeRender [VK %s]: %s\n", level,
          data && data->pMessage ? data->pMessage : "(null)");
  return VK_FALSE;
}

enum GraphicsShaderIndex : size_t {
  kMeshVert = 0,
  kMeshFrag,
  kMeshRtFrag,
  kGlassFrag,
  kGlassRtFrag,
  kFullscreenVert,
  kCopyFrag,
  kOverlayVert,
  kOverlayFrag,
  kBloomDownFrag,
  kBloomUpFrag,
  kTonemapFrag,
  kShadowVert,
  kShadowFrag,
  kGraphicsShaderCount,
};

struct EmbeddedShader {
  const char *file;
  const uint32_t *code;
  size_t bytes;
};

/// What `buildGraphicsPipelines` makes; the last, the wireframe, only where
/// the device can draw polygons as lines.
constexpr uint32_t kGraphicsPipelines = 11;

/// The shaders the binary carries, in shaders.cpp: the only file that
/// includes their SPIR-V.
extern const EmbeddedShader kGraphicsShaders[kGraphicsShaderCount];
extern const EmbeddedShader kShadowShaders[3];

/// Where shaders are watched from (hot_reload.cpp).
std::string defaultShaderDir();
bool compileShaderToSpv(const std::string &path, std::vector<uint32_t> &outSpv,
                        std::string &outError);

struct RenderTarget {
  VkImage scene = VK_NULL_HANDLE;
  VmaAllocation sceneAlloc = VK_NULL_HANDLE;
  VkImageView sceneView = VK_NULL_HANDLE;
  VkFramebuffer sceneFramebuffer = VK_NULL_HANDLE;
  VkDescriptorSet sceneSet = VK_NULL_HANDLE;

  VkImage depth = VK_NULL_HANDLE;
  VmaAllocation depthAlloc = VK_NULL_HANDLE;
  VkImageView depthView = VK_NULL_HANDLE;

  VkImage msaaColor = VK_NULL_HANDLE;
  VmaAllocation msaaColorAlloc = VK_NULL_HANDLE;
  VkImageView msaaColorView = VK_NULL_HANDLE;

  /// Single-sample linear HDR picture after glass + see-through, fed into
  /// bloom and the final AgX tonemap composite pass.
  VkImage hdrResolved = VK_NULL_HANDLE;
  VmaAllocation hdrResolvedAlloc = VK_NULL_HANDLE;
  VkImageView hdrResolvedView = VK_NULL_HANDLE;
  VkFramebuffer hdrPresentFramebuffer = VK_NULL_HANDLE;
  VkDescriptorSet hdrResolvedSet = VK_NULL_HANDLE;

  /// 5-level HDR bloom mip pyramid.
  VkImage bloom[kBloomMips] = {};
  VmaAllocation bloomAlloc[kBloomMips] = {};
  VkImageView bloomView[kBloomMips] = {};
  VkFramebuffer bloomFb[kBloomMips] = {};
  VkDescriptorSet bloomSet[kBloomMips] = {};
  uint32_t bloomWidth[kBloomMips] = {};
  uint32_t bloomHeight[kBloomMips] = {};

  /// Samples `hdrResolved` (binding 0) and `bloom[0]` (binding 1).
  VkDescriptorSet tonemapSet = VK_NULL_HANDLE;

  /// Only used when the exported dma-buf modifier supports TRANSFER_DST but
  /// not COLOR_ATTACHMENT (e.g. NVIDIA DRM_FORMAT_MOD_LINEAR): compositePass
  /// renders here and copies into the exported buffer.
  VkImage composite = VK_NULL_HANDLE;
  VmaAllocation compositeAlloc = VK_NULL_HANDLE;
  VkImageView compositeView = VK_NULL_HANDLE;
  VkFramebuffer compositeFramebuffer = VK_NULL_HANDLE;

  /// Denoised ray-traced shadows (RT GPUs only; see `recordShadowDenoise`).
  /// Two of what the temporal pass reads back a frame later — the surface
  /// each pixel saw, the accumulated shadows, how many frames are in them —
  /// written and read on alternate frames (`shadowFrame & 1`).
  struct ShadowImage {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  ShadowImage shadowRaw, shadowPos[2], shadowNormal, shadowAccum[2],
    shadowLength[2], shadowFiltered, shadowDepth;
  VkFramebuffer shadowVisFb[2] = {};
  VkFramebuffer shadowTemporalFb[2] = {};
  VkFramebuffer shadowFilterFb = VK_NULL_HANDLE;
  VkDescriptorSet shadowTemporalSet[2] = {};
  VkDescriptorSet shadowFilterSet[2] = {};
  uint32_t shadowFrame = 0;
  /// The images have been moved out of UNDEFINED once.
  bool shadowReady = false;
  /// Last frame's camera, lights and transforms: history is only good while
  /// the lights and the occluders are where they were.
  bool shadowHasPrevious = false;
  float shadowPrevViewProj[16] = {};
  uint64_t shadowHash = 0;

  std::vector<Buffer> buffers;
  uint32_t width = 0, height = 0;
};

}  // namespace lf

// The renderer's own types, unqualified in every file of it, as they were
// when this was one file. Internal: nothing outside CLavaForgeRender
// includes this header.
using namespace lf;

struct LFRenderer {
  VkInstance instance = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT debugMessenger = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VmaAllocator allocator = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  // A frame is two passes. The first draws everything opaque into `scene`,
  // an image of our own; the second copies it into the buffer the
  // compositor gets and draws over it whatever has to see the opaque
  // picture behind it — glass, which samples `scene` where its refracted
  // ray lands, and then blended surfaces. The two passes are compatible
  // (one subpass, the same formats), so every pipeline works in either.
  VkRenderPass pass = VK_NULL_HANDLE;
  VkRenderPass presentPass = VK_NULL_HANDLE;
  VkRenderPass bloomDownPass = VK_NULL_HANDLE;
  VkRenderPass bloomUpPass = VK_NULL_HANDLE;
  VkRenderPass compositePass = VK_NULL_HANDLE;
  VkRenderPass shadowPass = VK_NULL_HANDLE;
  VkSampler sampler = VK_NULL_HANDLE;
  VkSampler shadowSampler = VK_NULL_HANDLE;

  /// Omnidirectional point-light shadow cubemap array (up to kMaxShadowCubes
  /// simultaneous shadow-casting point lights, shared across render targets).
  VkImage shadowCube = VK_NULL_HANDLE;
  VmaAllocation shadowCubeAlloc = VK_NULL_HANDLE;
  VkImageView shadowCubeView = VK_NULL_HANDLE;
  VkImageView shadowFaceViews[kMaxShadowCubes * 6] = {};
  VkFramebuffer shadowFramebuffers[kMaxShadowCubes * 6] = {};
  bool shadowCubeInitialized = false;
  uint32_t activeShadowCount = 0;
  float activeShadowRange[kMaxShadowCubes] = {};
  float activeShadowPos[kMaxShadowCubes][3] = {};
  /// Set 1: `scene`, for the second pass (and reused by bloom single-sampler).
  VkDescriptorSetLayout sceneSetLayout = VK_NULL_HANDLE;
  VkDescriptorSetLayout tonemapSetLayout = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipelineLayout bloomLayout = VK_NULL_HANDLE;
  VkPipelineLayout tonemapLayout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  /// Whether an indirect draw may start past instance 0. Without it each
  /// mesh is drawn directly instead, with the same arguments.
  bool indirectFirstInstance = false;
  bool wideLines = false;
  /// `fillModeNonSolid`: without it there is no wireframe.
  bool lineFill = false;
  /// LF_DEBUG_* (`lf_renderer_set_debug_view`).
  uint32_t debugView = 0;
  /// The opaque pipeline's twin drawing edges: polygon mode LINE, tested
  /// against the scene's depth, pulled towards the eye so it wins there.
  VkPipeline wirePipeline = VK_NULL_HANDLE;

  /// The same, blending and not writing depth: anything see-through,
  /// drawn after everything opaque and back to front.
  VkPipeline blendPipeline = VK_NULL_HANDLE;
  VkPipeline glassPipeline = VK_NULL_HANDLE;
  /// `scene` into the compositor's buffer: a triangle over the screen.
  VkPipeline copyPipeline = VK_NULL_HANDLE;
  /// Unlit 3D overlays (transform gizmos): lines and triangles, drawn last
  /// with no depth test so they stay visible over the selected object.
  VkPipeline linePipeline = VK_NULL_HANDLE;
  VkPipeline overlayTriPipeline = VK_NULL_HANDLE;
  VkPipeline bloomDownPipeline = VK_NULL_HANDLE;
  VkPipeline bloomUpPipeline = VK_NULL_HANDLE;
  VkPipeline tonemapPipeline = VK_NULL_HANDLE;
  VkPipeline shadowPipeline = VK_NULL_HANDLE;

  /// Active scene lights (uploaded into each frame's `lightsBuffer`).
  std::vector<GpuLight> lights;
  /// Side of each shadow cubemap face. On an RT GPU the cubemap is never
  /// drawn or sampled — every shadow is ray-traced — and it exists only so
  /// descriptor binding 2 names a valid image: 1x1, not 24 MiB at 512.
  uint32_t shadowSize = kShadowSize;
  /// Counts recorded frames, for the shadow rays' per-frame rotation.
  uint32_t frameCounter = 0;

  // Denoised ray-traced shadows: visibility pass (shadow_rt.frag), temporal
  // accumulation, spatial filter. Built only when `hasRayQuery`.
  VkRenderPass shadowVisPass = VK_NULL_HANDLE;
  VkRenderPass shadowTemporalPass = VK_NULL_HANDLE;
  VkRenderPass shadowFilterPass = VK_NULL_HANDLE;
  VkDescriptorSetLayout shadowSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout shadowLayout = VK_NULL_HANDLE;
  VkPipeline shadowVisPipeline = VK_NULL_HANDLE;
  VkPipeline shadowTemporalPipeline = VK_NULL_HANDLE;
  VkPipeline shadowFilterPipeline = VK_NULL_HANDLE;
  /// Hot-reloaded SPIR-V for the three passes' fragment shaders; empty means
  /// the embedded copy.
  std::vector<uint32_t> shadowSpv[3];

  std::map<uint32_t, Mesh> meshes;
  uint32_t nextMesh = 1;

  VkDescriptorSetLayout volumeSetLayout = VK_NULL_HANDLE;
  VkDescriptorPool volumePool = VK_NULL_HANDLE;
  VkPipelineLayout volumeLayout = VK_NULL_HANDLE;
  VkPipeline volumeField = VK_NULL_HANDLE;
  VkPipeline volumeCells = VK_NULL_HANDLE;
  VkPipeline volumeQuads = VK_NULL_HANDLE;
  VkPipeline fluidInit = VK_NULL_HANDLE;
  VkPipeline fluidClear = VK_NULL_HANDLE;
  VkPipeline fluidP2G = VK_NULL_HANDLE;
  VkPipeline fluidNormalize = VK_NULL_HANDLE;
  VkPipeline fluidSmooth = VK_NULL_HANDLE;
  VkPipeline fluidForces = VK_NULL_HANDLE;
  VkPipeline fluidPressure = VK_NULL_HANDLE;
  VkPipeline fluidProject = VK_NULL_HANDLE;
  VkPipeline fluidG2P = VK_NULL_HANDLE;
  VkPipeline fluidBin = VK_NULL_HANDLE;
  VkPipeline fluidPbfLambda = VK_NULL_HANDLE;
  VkPipeline fluidPbfDelta = VK_NULL_HANDLE;
  VkPipeline fluidPbfApply = VK_NULL_HANDLE;
  VkPipeline fluidStNormal = VK_NULL_HANDLE;
  VkPipeline fluidStForce = VK_NULL_HANDLE;
  VkPipeline volumeBlobs = VK_NULL_HANDLE;
  std::map<uint32_t, Volume> volumes;
  uint32_t nextVolume = 1;
  bool warnedNoVolumes = false;

  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  bool hasMsaa() const { return samples != VK_SAMPLE_COUNT_1_BIT; }

  std::vector<uint64_t> modifiers;
  /// True when exported dma-bufs cannot be rendered into directly (e.g. NVIDIA
  /// DRM_FORMAT_MOD_LINEAR) and instead receive a GPU copy from `t.composite`.
  bool exportViaCopy = false;
  RenderTarget targets[kMaxTargets];
  bool canExportFence = false;
  std::string name;

  // Shader hot-reload state (inotify watch on GLSL directory + active SPIR-V).
  std::string shaderDir;
  int inotifyFd = -1;
  int shaderWatch = -1;
  std::vector<uint32_t> graphicsSpv[kGraphicsShaderCount];

  struct ComputeShaderDesc {
    const char *file;
    const uint32_t *code;
    size_t bytes;
    VkPipeline LFRenderer::*pipeline;
  };

  static const std::vector<ComputeShaderDesc> &computeShaders();

  PFN_vkGetMemoryFdKHR getMemoryFd = nullptr;
  PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
  PFN_vkGetImageDrmFormatModifierPropertiesEXT getModifier = nullptr;

  // Hardware ray tracing (VK_KHR_ray_query + VK_KHR_acceleration_structure).
  bool hasRayQuery = false;
  VkDeviceSize scratchAlign = 256;
  PFN_vkCreateAccelerationStructureKHR createAS = nullptr;
  PFN_vkDestroyAccelerationStructureKHR destroyAS = nullptr;
  PFN_vkGetAccelerationStructureBuildSizesKHR getASBuildSizes = nullptr;
  PFN_vkCmdBuildAccelerationStructuresKHR cmdBuildAS = nullptr;
  PFN_vkGetAccelerationStructureDeviceAddressKHR getASAddress = nullptr;

  VkDeviceAddress bufferAddress(VkBuffer buf) const;

  static VkDeviceAddress alignUp(VkDeviceAddress addr, VkDeviceSize align) {
    if (align <= 1) return addr;
    return (addr + align - 1) & ~(align - 1);
  }

  void destroyMeshBlas(Mesh &mesh);

  bool buildBlas(Mesh &mesh);

  bool ensureTlas(Buffer &b, uint32_t instanceCount);

  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted,
                      VkMemoryPropertyFlags forbidden = 0) const;

  void destroyTarget(RenderTarget &t);

  void destroyBuffers();

  ~LFRenderer();

  // ─── Memory ────────────────────────────────────────────────────────────

  bool allocate(Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage,
                VkMemoryPropertyFlags properties);

  void release(Allocation &a);

  /// Host memory the CPU writes each frame and the GPU reads once.
  bool allocateShared(Allocation &out, VkDeviceSize size,
                      VkBufferUsageFlags usage);

  /// Copies `bytes` into a new device-local buffer through a staging one,
  /// and waits: a mesh is uploaded once, between frames.
  bool upload(Allocation &out, const void *bytes, VkDeviceSize size,
              VkBufferUsageFlags usage);

  /// Grows buffer `b`'s instance table and command list to hold this many,
  /// pointing its descriptor at the new table. Only for a buffer whose last
  /// frame has finished.
  bool reserve(Buffer &b, uint32_t instanceCount, uint32_t commandCount);

  /// Grows buffer `b`'s overlay vertex buffers as needed and uploads the
  /// frame's gizmo lines and triangles.
  void uploadOverlay(Buffer &b, const LFOverlayVertex *lines, uint32_t lineCount,
                     const LFOverlayVertex *tris, uint32_t triCount,
                     uint32_t &outLines, uint32_t &outTris);

  // ─── Bring-up ──────────────────────────────────────────────────────────

  bool pickDevice(const char *node, char *error, size_t cap);

  /// The compositor's modifiers this device can render into and export.
  void keepUsableModifiers(const uint64_t *offered, size_t count);

  bool createDevice(char *error, size_t cap);

  bool createPipeline(char *error, size_t cap);

  // ─── Denoised ray-traced shadows ───────────────────────────────────────
  //
  // Traced at one frame's budget (shadow_rt.frag), accumulated over frames
  // (shadow_temporal.frag) and blurred within surfaces (shadow_filter.frag),
  // into `RenderTarget::shadowFiltered`, which mesh_rt.frag reads. A soft
  // penumbra is an average over the emitter, and without this the average is
  // one frame's rays: a light near its occluder (the lamp's bulb over its
  // base) left a grain over everything it lit.

  bool createShadowDenoise(char *error, size_t cap);

  bool buildShadowPipelines(const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                            const std::vector<uint32_t> (&own)[3], VkPipeline made[3],
                            char *error, size_t cap);

  bool buildGraphicsPipelines(
      const std::vector<uint32_t> (&spv)[kGraphicsShaderCount],
      VkPipeline made[kGraphicsPipelines], char *error, size_t cap);

  bool createComputePipeline(const uint32_t *code, size_t bytes, VkPipeline &out);

  bool createVolumePipelines(char *error, size_t cap);

  // ─── Shader hot reload (inotify) ───────────────────────────────────────

  bool watchShaders(const char *dir);

  int pollShaders();

  // ─── Volumes ───────────────────────────────────────────────────────────

  bool makeVolume(Volume &v, char *error, size_t cap);

  /// Sizes this frame's wax BLAS from the last index count read back, grows
  /// its buffers if that needs more, and zeroes the indices it will read.
  void planVolumeBlas(VkCommandBuffer cmd, Volume &v);

  VkAccelerationStructureGeometryKHR volumeGeometry(const Volume &v) const;

  static VkAccelerationStructureBuildGeometryInfoKHR volumeBuildInfo(
      const VkAccelerationStructureGeometryKHR &geom);

  /// Rebuilds the wax BLAS over this frame's surface, and copies the index
  /// count the quad pass wrote back for the next frame's sizing.
  void buildVolumeBlas(VkCommandBuffer cmd, Volume &v);

  void releaseVolume(Volume &v);

  /// Steps the GPU FLIP/PIC fluid simulation for `v` and extracts its
  /// surface-nets mesh before the render pass.
  void recordVolume(VkCommandBuffer cmd, Volume &v, const LFVolume &in,
                    uint32_t row);

  static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage,
                      VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                      VkAccessFlags dstAccess);

  // ─── Buffers ───────────────────────────────────────────────────────────

  bool createDepth(RenderTarget &t, char *error, size_t cap);

  /// The scene pass's HDR picture, resolved HDR target, and 5-level bloom mip
  /// pyramid. Recreated on every target resize.
  bool createScene(RenderTarget &t, char *error, size_t cap);

  bool makeShadowImage(RenderTarget::ShadowImage &img, const RenderTarget &t,
                       VkFormat format, bool depth);

  void freeShadowImage(RenderTarget::ShadowImage &img);

  void writeSampler(VkDescriptorSet set, uint32_t binding, VkImageView view);

  /// Points a buffer's set at its target's denoised shadows. Binding 5 is
  /// rewritten every frame (`record`): the surface buffer alternates.
  void writeShadowBindings(const RenderTarget &t, VkDescriptorSet set);

  bool createShadowTargets(RenderTarget &t, char *error, size_t cap);

  void destroyShadowTargets(RenderTarget &t);

  bool createBuffer(RenderTarget &t, Buffer &b, LFBufferInfo &out, char *error, size_t cap);

  // ─── Drawing ───────────────────────────────────────────────────────────

  /// One mesh's run of rows in the instance table.
  struct Draw {
    const Mesh *mesh;
    uint32_t first;
    uint32_t count;
  };

  /// What a frame draws, its rows already written.
  struct Frame {
    /// Opaque meshes, one indirect draw each.
    std::vector<Draw> opaque;
    /// Glass, one row each, farthest first.
    std::vector<Draw> glass;
    /// See-through instances, one row each, farthest first.
    std::vector<Draw> seeThrough;
    struct VolumeDraw {
      Volume *volume;
      const LFVolume *in;
      uint32_t row;
    };
    std::vector<VolumeDraw> volumes;
  };

  /// Writes buffer `b`'s instance table and draw commands for this frame.
  /// Instances of a mesh the renderer does not have are left out, and so
  /// are volumes it does not have.
  Frame prepare(Buffer &b, const LFCamera &camera, const LFInstance *instances,
                uint32_t count, const LFVolume *passed, uint32_t volumeCount);

  static void write(GpuInstance &out, const LFInstance &in);

  void uploadLights(Buffer &b);

  /// The opaque scene as the scene pass draws it, for the shadow pass.
  void drawOpaque(VkCommandBuffer cmd, const Buffer &b, const Frame &frame,
                  bool volumesDrawn);

  /// Traces, accumulates and filters the first kDenoisedLights lights'
  /// shadows into `t.shadowFiltered`, before the scene pass reads them.
  void recordShadowDenoise(RenderTarget &t, Buffer &b, const LFCamera &camera,
                           const Frame &frame, bool volumesDrawn);

  void record(RenderTarget &t, Buffer &b, const LFCamera &camera, const Frame &frame,
              bool stepVolumes, uint32_t overlayLineVertices, uint32_t overlayTriVertices);
};
