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
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <functional>
#include <vector>

#include <vulkan/vulkan.h>

#include "math.hpp"
#include "trace.hpp"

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
constexpr VkImageUsageFlags kColorUsage =
  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
// Descriptor sets: one per buffer, per render target.
constexpr uint32_t kMaxSets = 8;
// Simultaneous render targets: 0 = main editor viewport, 1 = camera preview,
// then the pictures for the sky.
constexpr uint32_t kMaxTargets = LF_TARGET_PICTURES + LF_MAX_PICTURES;
// Metaball volumes alive at once, each with a descriptor set of its own.
constexpr uint32_t kMaxVolumes = 32;
// Desired bindless texture table capacity (clamped to device limits).
constexpr uint32_t kMaxTextures = 1024;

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

/// A row of the instance table, as `mesh.vert` and `shadow.vert` read it (std430).
struct GpuInstance {
  float model[16];
  float normalColumns[12];
  uint32_t materialIndex;
  /// Bit 0: selected, bit 1: cube edges.
  uint32_t flags;
  /// Model uniform scale (for glass thickness in world units).
  float scale;
  float _pad;
  /// Wax per-instance params: x = box_min.y, y = box_max.y, z = bulb scale.
  float waxParams[4];
};
static_assert(sizeof(GpuInstance) == 144, "the shader's Instance");

/// One light in the Lights SSBO, matching `mesh.frag` and `glass.frag`.
struct GpuLight {
  float posKind[4];
  float dirRange[4];
  float colorInt[4];
  float spotRadius[4];
};
static_assert(sizeof(GpuLight) == 64, "the shader's Light");

/// The shaders' sky_fields.glsl.
struct GpuSky {
  float frame[4] = {};
  float air[4] = {};
  float sun[4] = {};
  float color[4] = {};
  float system[12] = {};
  float zenith[64] = {};
  float toward[64] = {};
  float away[64] = {};
  float bodies[16 * LF_MAX_SKY_BODIES] = {};
};
static_assert(sizeof(GpuSky) % 16 == 0 && LF_MAX_SKY_BODIES == 8, "sky_fields.glsl");
/// All zero, no sky, when it has no radius.
void fillSky(GpuSky &out, const LFSky &sky);

struct GpuLightsBuffer {
  uint32_t count;
  uint32_t frameIndex;
  int32_t envTexIndex;
  float envMaxLod;
  float shadowRanges[kMaxShadowCubes];
  // As the shaders' Lights header: see lf_renderer_set_ocean.
  float oceanSphere[4];
  float oceanParams[4];
  float oceanColor[4];
  float oceanMap[4];
  float oceanLocal[12];
  float oceanFlow[4];
  float floodOrigin[4];
  float floodCells[4];
  float floodEye[4];
  GpuSky sky;
  GpuLight lights[kMaxLights];
};
static_assert(offsetof(GpuLightsBuffer, lights) % 16 == 0, "std430 aligns Light to 16");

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

/// A buffer object and the VMA allocation under it.
struct Allocation {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  /// Mapped for the buffer's life when host-visible; null otherwise.
  void *mapped = nullptr;
  VkDeviceSize size = 0;
};

/// How many versions of a mesh there are at most, itself included.
constexpr uint32_t kMeshLevels = 5;

struct Mesh {
  // External flood publications own their combined allocation through a
  // deleter supplied by CMS. The renderer never frees it through VMA.
  std::shared_ptr<void> floodOwner;
  VkBuffer floodBuffer = VK_NULL_HANDLE;
  VkDeviceSize floodIndexOffset = 0;
  Allocation vertices;
  Allocation indices;
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  AABB bounds;
  VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
  Allocation blasBuffer;
  VkDeviceAddress blasAddress = 0;
  /// Its simpler versions, each simpler than the last (MeshStore::addLevels):
  /// meshes of their own, which go when it goes, and how far they are from
  /// its surface, as a share of its bounds' radius. With their own BLAS:
  /// against the full one's a simpler surface would shade itself.
  struct Level {
    uint32_t mesh;
    float error;
  };
  std::vector<Level> levels;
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
/// `addr` rounded up to a multiple of `align` (a power of two).
inline VkDeviceAddress alignUp(VkDeviceAddress addr, VkDeviceSize align) {
  if (align <= 1) return addr;
  return (addr + align - 1) & ~(align - 1);
}

/// A global memory barrier: everything `srcStage` wrote with `srcAccess` is
/// visible to `dstStage` reading with `dstAccess`.
inline void barrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage,
                    VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                    VkAccessFlags dstAccess) {
  VkMemoryBarrier memory{
    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
    .srcAccessMask = srcAccess,
    .dstAccessMask = dstAccess,
  };
  vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &memory, 0, nullptr, 0, nullptr);
}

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

/// One mesh's run of rows in the instance table.
struct Draw {
  const Mesh *mesh;
  uint32_t first;
  /// All its rows, for shadows, and how many of them, the first ones, the
  /// camera sees.
  uint32_t count;
  uint32_t seen;
};

/// What a frame draws, its rows already written.
struct Frame {
  /// Opaque meshes (PBR / unlit), one indirect draw each.
  std::vector<Draw> opaque;
  /// Meshes using the wax shading model, drawn with `waxPipeline`.
  std::vector<Draw> wax;
  /// Meshes using the voxel shading model, drawn with `voxelPipeline`.
  std::vector<Draw> voxel;
  /// Glass, one row each, farthest first.
  std::vector<Draw> glass;
  /// Non-overlapping screen-space batches of visible `glass` indices
  /// (farthest to nearest). Draws within one batch never overlap in screen
  /// space from the current camera, so a scene snapshot copy is only emitted
  /// between batches.
  struct GlassBatch {
    std::vector<uint32_t> indices;
  };
  std::vector<GlassBatch> glassBatches;
  /// See-through instances, one row each, farthest first.
  std::vector<Draw> seeThrough;
  struct VolumeDraw {
    Volume *volume;
    const LFVolume *in;
    uint32_t row;
  };
  std::vector<VolumeDraw> volumes;
  /// Everything that was to be drawn and where, seen or not.
  uint64_t scene = 0;
};

enum GraphicsShaderIndex : size_t {
  kMeshVert = 0,
  kMeshFrag,
  kMeshRtFrag,
  kWaxFrag,
  kWaxRtFrag,
  kGlassFrag,
  kGlassRtFrag,
  kFullscreenVert,
  kCopyFrag,
  kOverlayVert,
  kOverlayFrag,
  kShadowVert,
  kShadowFrag,
  kSkyboxVert,
  kSkyboxFrag,
  kVoxelFrag,
  kVoxelRtFrag,
  kOceanVert,
  kOceanFrag,
  kLakeVert,
  kLakeTessVert,
  kLakeTesc,
  kLakeTese,
  kLakeFrag,
  kFloodFrag,
  kRiverVert,
  kRiverFrag,
  kGraphicsShaderCount,
};

struct EmbeddedShader {
  const char *file;
  const uint32_t *code;
  size_t bytes;
};

/// What `buildGraphicsPipelines` makes; the last two (mesh wireframe and
/// lake wireframe) only where the device can draw polygons as lines.
constexpr uint32_t kGraphicsPipelines = 17;

/// The shaders the binary carries, in shaders.cpp: the only file that
/// includes their SPIR-V.
extern const EmbeddedShader kGraphicsShaders[kGraphicsShaderCount];
extern const EmbeddedShader kShadowShaders[3];
extern const EmbeddedShader kPostShaders[3];

/// Where shaders are watched from (hot_reload.cpp).
std::string defaultShaderDir();
bool compileShaderToSpv(const std::string &path, std::vector<uint32_t> &outSpv,
                        std::string &outError);

}  // namespace lf

#include "gpu.hpp"
#include "image_sync.hpp"
#include "materials.hpp"
#include "meshes.hpp"
#include "groups.hpp"
#include "post.hpp"
#include "shadows.hpp"
#include "textures.hpp"
#include "volumes.hpp"

namespace lf {

struct Buffer {
  TrackedImage exported;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkSemaphore done = VK_NULL_HANDLE;
  bool submitted = false;
  // This frame's instance table, material table and draw commands. Per buffer,
  // not shared: the GPU may still be reading the last frame's while this one is
  // written, and a buffer is only drawn into again once its own fence signals.
  Allocation instances;
  Allocation materials;
  Allocation commands;
  Allocation lightsBuffer;
  /// Per-frame 3D overlay geometry (gizmo lines and triangles).
  Allocation overlayLines;
  Allocation overlayTris;
  /// Per-frame TLAS for hardware VK_KHR_ray_query shadows & RTAO (meshes.hpp).
  Tlas tlas;
  VkDescriptorSet set = VK_NULL_HANDLE;
};

struct RenderTarget {
  TrackedImage scene;
  VkDescriptorSet sceneSet = VK_NULL_HANDLE;

  TrackedImage depth;
  TrackedImage msaaColor;

  /// Single-sample linear HDR picture after glass + see-through, fed into
  /// bloom and the final AgX tonemap composite pass.
  TrackedImage hdrResolved;

  /// Bloom pyramid and post-processing descriptor sets (post.hpp).
  PostTarget post;

  /// Only used when the exported dma-buf modifier supports TRANSFER_DST but
  /// not COLOR_ATTACHMENT (e.g. NVIDIA DRM_FORMAT_MOD_LINEAR): the composite
  /// pass renders here and copies into the exported buffer.
  TrackedImage composite;

  /// Denoised ray-traced shadows (RT GPUs only; shadows.hpp).
  ShadowTarget shadow;

  std::vector<Buffer> buffers;
  uint32_t width = 0, height = 0;

  /// A picture for the sky: not exported, and its `hdrResolved` is what is
  /// wanted, in this slot of the texture table. The slot outlives the images.
  bool picture = false;
  int32_t slot = -1;
};

}  // namespace lf

// The renderer's own types, unqualified in every file of it, as they were
// when this was one file. Internal: nothing outside CLavaForgeRender
// includes this header.
using namespace lf;

namespace lf {
struct CanvasHost;
}

struct LFRenderer {
  /// The device and what it can do, its memory, and the entry points of
  /// its extensions (gpu.hpp).
  Gpu gpu;
  /// Denoised ray-traced shadows (shadows.hpp), on RT GPUs.
  ShadowDenoiser shadows{gpu};
  /// Bloom and AgX tonemap composite passes (post.hpp).
  PostProcess post{gpu};
  /// Wax volumes and the compute passes that mesh them (volumes.hpp).
  WaxVolumes wax{gpu};
  /// Uploaded meshes, their BLAS and per-buffer TLAS (meshes.hpp).
  MeshStore meshes{gpu};
  /// Instances that stand still, kept between frames (groups.hpp).
  GroupStore groups;
  /// Materials and the GPU material table (materials.hpp).
  MaterialStore materials{gpu};
  /// Bindless mipmapped textures at set = 2, binding = 0 (textures.hpp).
  TextureStore textures{gpu};
  /// Embedded Canvas 2D renderer sharing `gpu` (canvas_bridge.cpp).
  lf::CanvasHost *canvas = nullptr;
  void destroyCanvas();

  VkSampler sampler = VK_NULL_HANDLE;
  VkSampler shadowSampler = VK_NULL_HANDLE;

  /// Omnidirectional point-light shadow cubemap array (up to kMaxShadowCubes
  /// simultaneous shadow-casting point lights, shared across render targets).
  TrackedImage shadowCube;
  VkImageView shadowFaceViews[kMaxShadowCubes * 6] = {};
  bool shadowCubeInitialized = false;
  uint32_t activeShadowCount = 0;
  float activeShadowRange[kMaxShadowCubes] = {};
  float activeShadowPos[kMaxShadowCubes][3] = {};
  /// Set 1: `scene`, for the second pass (and reused by bloom single-sampler).
  VkDescriptorSetLayout sceneSetLayout = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  /// LF_DEBUG_* (`lf_renderer_set_debug_view`).
  uint32_t debugView = 0;
  /// The opaque pipeline's twin drawing edges: polygon mode LINE, tested
  /// against the scene's depth, pulled towards the eye so it wins there.
  VkPipeline depthLinePipeline = VK_NULL_HANDLE;
  VkPipeline wirePipeline = VK_NULL_HANDLE;
  /// The ocean surface (ocean.vert / ocean.frag), drawn in the glass pass.
  VkPipeline oceanPipeline = VK_NULL_HANDLE;
  /// Lake surfaces (lake_tess.vert / lake.tesc / lake.tese / lake.frag when
  /// tessellation is supported, else lake.vert / lake.frag), drawn after the ocean.
  VkPipeline lakePipeline = VK_NULL_HANDLE;
  /// Optional wireframe overlay for tessellated lakes (LF_DEBUG_WIREFRAME).
  VkPipeline lakeWirePipeline = VK_NULL_HANDLE;
  /// Volumetric water's surfaces (lake.vert / flood.frag), after the lakes.
  VkPipeline floodPipeline = VK_NULL_HANDLE;
  /// Rivers at rest (river.vert / river.frag), between the two.
  VkPipeline riverPipeline = VK_NULL_HANDLE;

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
  VkPipeline shadowPipeline = VK_NULL_HANDLE;
  /// Molten wax shading pipeline (wax.frag / wax_rt.frag), separate from the
  /// standard PBR/unlit mesh pipeline.
  VkPipeline waxPipeline = VK_NULL_HANDLE;
  /// Fullscreen cubemap skybox drawn at z = 1.0 at the end of Pass 1 so glass
  /// refracts the background naturally.
  VkPipeline skyboxPipeline = VK_NULL_HANDLE;
  /// Triplanar multi-material voxel shading pipeline (Rock/Dirt/Snow/Ice).
  VkPipeline voxelPipeline = VK_NULL_HANDLE;

  /// Active scene lights (uploaded into each frame's `lightsBuffer`).
  std::vector<GpuLight> lights;
  /// The instance and material tables `prepare` made last, as the buffer has
  /// them. What fills the ray tracing scene reads these: the buffer's own
  /// memory is made for writing, and reading it back took 3 µs a row.
  std::vector<GpuInstance> frameRows;
  std::vector<GpuMaterial> frameMaterials;
  /// The ocean, uploaded with the lights; `ocean.radius <= 0` is none.
  LFOcean ocean{};
  // A planet's frame for its water, or a flat volume's (LFOcean::flat),
  // which has no radius.
  bool oceanFramed() const { return ocean.radius > 0 || ocean.flat; }
  /// Side of each shadow cubemap face. On an RT GPU the cubemap is never
  /// drawn or sampled — every shadow is ray-traced — and it exists only so
  /// descriptor binding 2 names a valid image: 1x1, not 24 MiB at 512.
  uint32_t shadowSize = kShadowSize;
  /// Counts recorded frames, for the shadow rays' per-frame rotation.
  uint32_t frameCounter = 0;
  /// Last target-0 frame's drawn triangle and draw-call counts (for HUD stats).
  uint32_t lastTriangles = 0;
  uint32_t lastDrawCalls = 0;
  /// Active equirectangular HDRI bindless texture slot (-1 = procedural studio).
  int32_t envTexIndex = -1;
  float envMaxLod = 0.0f;
  GpuSky sky;

  bool warnedNoVolumes = false;

  bool hasMsaa() const { return gpu.samples != VK_SAMPLE_COUNT_1_BIT; }

  std::vector<uint64_t> modifiers;
  /// True when exported dma-bufs cannot be rendered into directly (e.g. NVIDIA
  /// DRM_FORMAT_MOD_LINEAR) and instead receive a GPU copy from `t.composite`.
  bool exportViaCopy = false;
  RenderTarget targets[kMaxTargets];

  // Shader hot-reload state (inotify watch on GLSL directory + active SPIR-V).
  std::string shaderDir;
  int inotifyFd = -1;
  int shaderWatch = -1;
  std::vector<uint32_t> graphicsSpv[kGraphicsShaderCount];

  void destroyTarget(RenderTarget &t);

  void destroyBuffers();

  ~LFRenderer();

  // ─── Memory ────────────────────────────────────────────────────────────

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

  /// The compositor's modifiers this device can render into and export.
  void keepUsableModifiers(const uint64_t *offered, size_t count);

  bool createPipeline(char *error, size_t cap);

  /// Another number of samples, up to `wanted`; as it was when that fails.
  bool setSamples(uint32_t wanted, char *error, size_t cap);
  /// Takes the place of those in use, which no frame may still need.
  void adoptGraphicsPipelines(const VkPipeline (&made)[kGraphicsPipelines]);
  bool buildGraphicsPipelines(
      const std::vector<uint32_t> (&spv)[kGraphicsShaderCount],
      VkPipeline made[kGraphicsPipelines], char *error, size_t cap);

  // ─── Shader hot reload (inotify) ───────────────────────────────────────

  bool watchShaders(const char *dir);

  int pollShaders();

  // ─── Buffers ───────────────────────────────────────────────────────────

  bool createSampled(RenderTarget &t, char *error, size_t cap);
  bool createDepth(RenderTarget &t, char *error, size_t cap);

  /// The scene pass's HDR picture, resolved HDR target, and per-target
  /// post-processing and shadow targets. Recreated on every target resize.
  bool createScene(RenderTarget &t, char *error, size_t cap);

  /// The image a frame is shown from and what draws it; a picture only has
  /// the latter.
  bool createBuffer(RenderTarget &t, Buffer &b, LFBufferInfo &out, char *error, size_t cap);
  bool createExport(RenderTarget &t, Buffer &b, LFBufferInfo &out, char *error, size_t cap);
  bool createCommands(RenderTarget &t, Buffer &b, char *error, size_t cap);

  /// Copies the rendered RGBA8 pixels of `t` (buffer `b`) to `outRgba`.
  bool readbackTarget(RenderTarget &t, Buffer &b, std::vector<uint8_t> &outRgba,
                      char *error, size_t cap);

  // ─── Drawing ───────────────────────────────────────────────────────────

  /// Writes buffer `b`'s instance table and draw commands for this frame.
  /// Instances of a mesh the renderer does not have are left out, and so
  /// are volumes it does not have.
  Frame prepare(Buffer &b, const LFCamera &camera, const LFInstance *instances,
                uint32_t count, const LFVolume *passed, uint32_t volumeCount,
                uint32_t height);

  static void writeInstance(GpuInstance &out, const float model[16],
                            uint32_t materialIndex, uint32_t flags);

  void uploadLights(Buffer &b, const LFCamera &camera);

  /// The opaque scene as the scene pass draws it, for the shadow pass.
  /// The lights and every opaque transform, as the shadow denoiser's
  /// history key (ShadowDenoiser::record).
  uint64_t shadowSceneHash(const Frame &frame) const;

  /// What the camera sees, or with `all` also what only casts shadows.
  void drawOpaque(VkCommandBuffer cmd, const Buffer &b, const Frame &frame,
                  bool volumesDrawn, bool all);

  /// Whether there is anything whole to submit.
  bool record(RenderTarget &t, Buffer &b, const LFCamera &camera, const Frame &frame,
              bool stepVolumes, uint32_t overlayLineVertices, uint32_t depthLineVertices,
              uint32_t overlayTriVertices);
};
