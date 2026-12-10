// See include/lava_forge_render.h.
//
// The export follows canvas's `DmabufImage` (canvas/src/render/dmabuf_image.cpp)
// and the hand-off matches what the compositor's importer expects of a
// producer (`ImportedDmabuf::recordAcquire`): the image is left in GENERAL and
// released to VK_QUEUE_FAMILY_EXTERNAL, since the reader is another VkDevice
// on the same GPU.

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

#include "bloom_down_frag.h"
#include "bloom_up_frag.h"
#include "copy_frag.h"
#include "fluid_clear.h"
#include "fluid_forces.h"
#include "fluid_g2p.h"
#include "fluid_init.h"
#include "fluid_normalize.h"
#include "fluid_p2g.h"
#include "fluid_pressure.h"
#include "fluid_project.h"
#include "fluid_smooth.h"
#include "fluid_bin.h"
#include "fluid_pbf_lambda.h"
#include "fluid_pbf_delta.h"
#include "fluid_pbf_apply.h"
#include "fluid_st_normal.h"
#include "fluid_st_force.h"
#include "volume_blobs.h"
#include "fullscreen_vert.h"
#include "glass_frag.h"
#include "mesh_frag.h"
#include "mesh_rt_frag.h"
#include "glass_rt_frag.h"
#include "shadow_rt_frag.h"
#include "shadow_temporal_frag.h"
#include "shadow_filter_frag.h"
#include "mesh_vert.h"
#include "overlay_frag.h"
#include "overlay_vert.h"
#include "shadow_frag.h"
#include "shadow_vert.h"
#include "tonemap_frag.h"
#include "volume_cells.h"
#include "volume_field.h"
#include "volume_quads.h"

namespace {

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
void shadowFaceViewProj(uint32_t face, const float pos[3], float nearZ,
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

float srgbToLinear(float c) {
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

void say(char *error, size_t capacity, const char *format, ...) {
  if (error == nullptr || capacity == 0) return;
  va_list args;
  va_start(args, format);
  vsnprintf(error, capacity, format, args);
  va_end(args);
}

bool hasExtension(const std::vector<VkExtensionProperties> &available,
                  const char *name) {
  return std::any_of(available.begin(), available.end(),
                     [name](const VkExtensionProperties &e) {
                       return std::strcmp(e.extensionName, name) == 0;
                     });
}

bool hasLayer(const std::vector<VkLayerProperties> &available,
              const char *name) {
  return std::any_of(available.begin(), available.end(),
                     [name](const VkLayerProperties &l) {
                       return std::strcmp(l.layerName, name) == 0;
                     });
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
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

constexpr EmbeddedShader kGraphicsShaders[kGraphicsShaderCount] = {
  {"mesh.vert", mesh_vert_spv, sizeof mesh_vert_spv},
  {"mesh.frag", mesh_frag_spv, sizeof mesh_frag_spv},
  {"mesh_rt.frag", mesh_rt_frag_spv, sizeof mesh_rt_frag_spv},
  {"glass.frag", glass_frag_spv, sizeof glass_frag_spv},
  {"glass_rt.frag", glass_rt_frag_spv, sizeof glass_rt_frag_spv},
  {"fullscreen.vert", fullscreen_vert_spv, sizeof fullscreen_vert_spv},
  {"copy.frag", copy_frag_spv, sizeof copy_frag_spv},
  {"overlay.vert", overlay_vert_spv, sizeof overlay_vert_spv},
  {"overlay.frag", overlay_frag_spv, sizeof overlay_frag_spv},
  {"bloom_down.frag", bloom_down_frag_spv, sizeof bloom_down_frag_spv},
  {"bloom_up.frag", bloom_up_frag_spv, sizeof bloom_up_frag_spv},
  {"tonemap.frag", tonemap_frag_spv, sizeof tonemap_frag_spv},
  {"shadow.vert", shadow_vert_spv, sizeof shadow_vert_spv},
  {"shadow.frag", shadow_frag_spv, sizeof shadow_frag_spv},
};

std::string defaultShaderDir() {
  if (const char *env = std::getenv("LAVA_FORGE_SHADERS")) {
    if (env[0] == '\0' || std::strcmp(env, "0") == 0) return {};
    return env;
  }
  std::string here = __FILE__;
  const size_t slash = here.rfind('/');
  if (slash == std::string::npos) return {};
  return here.substr(0, slash) + "/shaders";
}

bool compileShaderToSpv(const std::string &path, std::vector<uint32_t> &outSpv,
                        std::string &outError) {
  char tmpTemplate[] = "/tmp/lavaforge-spv-XXXXXX";
  int tmpFd = mkstemp(tmpTemplate);
  if (tmpFd < 0) {
    outError = "mkstemp failed";
    return false;
  }
  close(tmpFd);

  int pipefd[2] = {-1, -1};
  if (pipe2(pipefd, O_CLOEXEC) != 0) {
    unlink(tmpTemplate);
    outError = "pipe2 failed";
    return false;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    unlink(tmpTemplate);
    outError = "fork failed";
    return false;
  }
  if (pid == 0) {
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[0]);
    close(pipefd[1]);
    char *const argv[] = {
      const_cast<char *>("glslangValidator"),
      const_cast<char *>("--target-env"),
      const_cast<char *>("vulkan1.2"),
      const_cast<char *>("-V"),
      const_cast<char *>("-o"),
      tmpTemplate,
      const_cast<char *>(path.c_str()),
      nullptr,
    };
    execvp("glslangValidator", argv);
    const char msg[] = "failed to exec glslangValidator\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(127);
  }

  close(pipefd[1]);
  std::string output;
  char buf[1024];
  for (;;) {
    ssize_t n = read(pipefd[0], buf, sizeof(buf));
    if (n > 0) {
      output.append(buf, size_t(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  close(pipefd[0]);

  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    unlink(tmpTemplate);
    outError = output.empty() ? "glslangValidator failed" : output;
    return false;
  }

  FILE *f = fopen(tmpTemplate, "rb");
  if (!f) {
    unlink(tmpTemplate);
    outError = "failed to open compiled SPIR-V";
    return false;
  }
  fseek(f, 0, SEEK_END);
  long bytes = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (bytes <= 0 || (bytes % 4) != 0) {
    fclose(f);
    unlink(tmpTemplate);
    outError = "invalid SPIR-V size";
    return false;
  }
  outSpv.resize(size_t(bytes) / 4);
  const size_t readCount = fread(outSpv.data(), 1, size_t(bytes), f);
  fclose(f);
  unlink(tmpTemplate);
  if (readCount != size_t(bytes)) {
    outSpv.clear();
    outError = "short read on compiled SPIR-V";
    return false;
  }
  return true;
}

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

}  // namespace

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

  static const std::vector<ComputeShaderDesc> &computeShaders() {
    static const std::vector<ComputeShaderDesc> table = {
      {"volume_field.comp", volume_field_spv, sizeof volume_field_spv, &LFRenderer::volumeField},
      {"volume_cells.comp", volume_cells_spv, sizeof volume_cells_spv, &LFRenderer::volumeCells},
      {"volume_quads.comp", volume_quads_spv, sizeof volume_quads_spv, &LFRenderer::volumeQuads},
      {"fluid_init.comp", fluid_init_spv, sizeof fluid_init_spv, &LFRenderer::fluidInit},
      {"fluid_clear.comp", fluid_clear_spv, sizeof fluid_clear_spv, &LFRenderer::fluidClear},
      {"fluid_p2g.comp", fluid_p2g_spv, sizeof fluid_p2g_spv, &LFRenderer::fluidP2G},
      {"fluid_normalize.comp", fluid_normalize_spv, sizeof fluid_normalize_spv, &LFRenderer::fluidNormalize},
      {"fluid_smooth.comp", fluid_smooth_spv, sizeof fluid_smooth_spv, &LFRenderer::fluidSmooth},
      {"fluid_forces.comp", fluid_forces_spv, sizeof fluid_forces_spv, &LFRenderer::fluidForces},
      {"fluid_pressure.comp", fluid_pressure_spv, sizeof fluid_pressure_spv, &LFRenderer::fluidPressure},
      {"fluid_project.comp", fluid_project_spv, sizeof fluid_project_spv, &LFRenderer::fluidProject},
      {"fluid_g2p.comp", fluid_g2p_spv, sizeof fluid_g2p_spv, &LFRenderer::fluidG2P},
      {"fluid_bin.comp", fluid_bin_spv, sizeof fluid_bin_spv, &LFRenderer::fluidBin},
      {"fluid_pbf_lambda.comp", fluid_pbf_lambda_spv, sizeof fluid_pbf_lambda_spv, &LFRenderer::fluidPbfLambda},
      {"fluid_pbf_delta.comp", fluid_pbf_delta_spv, sizeof fluid_pbf_delta_spv, &LFRenderer::fluidPbfDelta},
      {"fluid_pbf_apply.comp", fluid_pbf_apply_spv, sizeof fluid_pbf_apply_spv, &LFRenderer::fluidPbfApply},
      {"fluid_st_normal.comp", fluid_st_normal_spv, sizeof fluid_st_normal_spv, &LFRenderer::fluidStNormal},
      {"fluid_st_force.comp", fluid_st_force_spv, sizeof fluid_st_force_spv, &LFRenderer::fluidStForce},
      {"volume_blobs.comp", volume_blobs_spv, sizeof volume_blobs_spv, &LFRenderer::volumeBlobs},
    };
    return table;
  }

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

  VkDeviceAddress bufferAddress(VkBuffer buf) const {
    VkBufferDeviceAddressInfo info{
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
      .buffer = buf,
    };
    return vkGetBufferDeviceAddress(device, &info);
  }

  static VkDeviceAddress alignUp(VkDeviceAddress addr, VkDeviceSize align) {
    if (align <= 1) return addr;
    return (addr + align - 1) & ~(align - 1);
  }

  void destroyMeshBlas(Mesh &mesh) {
    if (mesh.blas && destroyAS) {
      destroyAS(device, mesh.blas, nullptr);
      mesh.blas = VK_NULL_HANDLE;
    }
    release(mesh.blasBuffer);
    mesh.blasAddress = 0;
  }

  bool buildBlas(Mesh &mesh) {
    if (!hasRayQuery) return true;
    const uint32_t triCount = mesh.indexCount / 3;
    if (triCount == 0 || mesh.vertexCount == 0) return true;

    VkAccelerationStructureGeometryTrianglesDataKHR triangles{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
      .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
      .vertexData = {.deviceAddress = bufferAddress(mesh.vertices.buffer)},
      .vertexStride = sizeof(LFVertex),
      .maxVertex = mesh.vertexCount - 1,
      .indexType = VK_INDEX_TYPE_UINT32,
      .indexData = {.deviceAddress = bufferAddress(mesh.indices.buffer)},
    };
    VkAccelerationStructureGeometryKHR geom{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
      .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
      .geometry = {.triangles = triangles},
      .flags = VK_GEOMETRY_OPAQUE_BIT_KHR,
    };
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
      .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      .geometryCount = 1,
      .pGeometries = &geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    getASBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                    &buildInfo, &triCount, &sizeInfo);

    if (!allocate(mesh.blasBuffer, sizeInfo.accelerationStructureSize,
                  VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      return false;
    }
    VkAccelerationStructureCreateInfoKHR createInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      .buffer = mesh.blasBuffer.buffer,
      .offset = 0,
      .size = sizeInfo.accelerationStructureSize,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
    };
    if (createAS(device, &createInfo, nullptr, &mesh.blas) != VK_SUCCESS) {
      release(mesh.blasBuffer);
      return false;
    }

    Allocation scratch;
    if (!allocate(scratch, sizeInfo.buildScratchSize + scratchAlign,
                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      destroyMeshBlas(mesh);
      return false;
    }

    buildInfo.dstAccelerationStructure = mesh.blas;
    buildInfo.scratchData.deviceAddress =
      alignUp(bufferAddress(scratch.buffer), scratchAlign);

    VkAccelerationStructureBuildRangeInfoKHR rangeInfo{
      .primitiveCount = triCount,
      .primitiveOffset = 0,
      .firstVertex = 0,
      .transformOffset = 0,
    };
    const VkAccelerationStructureBuildRangeInfoKHR *pRange = &rangeInfo;

    VkCommandBufferAllocateInfo cmdInfo{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    bool ok = vkAllocateCommandBuffers(device, &cmdInfo, &cmd) == VK_SUCCESS &&
              vkCreateFence(device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
    if (ok) {
      VkCommandBufferBeginInfo begin{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
      };
      vkBeginCommandBuffer(cmd, &begin);
      cmdBuildAS(cmd, 1, &buildInfo, &pRange);
      vkEndCommandBuffer(cmd);
      VkSubmitInfo submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
      };
      ok = vkQueueSubmit(queue, 1, &submit, fence) == VK_SUCCESS &&
           vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    }
    if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (fence) vkDestroyFence(device, fence, nullptr);
    release(scratch);

    if (!ok) {
      destroyMeshBlas(mesh);
      return false;
    }
    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
      .accelerationStructure = mesh.blas,
    };
    mesh.blasAddress = getASAddress(device, &addrInfo);
    return mesh.blasAddress != 0;
  }

  bool ensureTlas(Buffer &b, uint32_t instanceCount) {
    if (!hasRayQuery) return true;
    if (b.tlas != VK_NULL_HANDLE && instanceCount <= b.tlasCapacity) return true;

    const uint32_t newCap =
      std::max<uint32_t>(16u, std::max(instanceCount, b.tlasCapacity * 2u));

    if (b.tlas && destroyAS) {
      destroyAS(device, b.tlas, nullptr);
      b.tlas = VK_NULL_HANDLE;
    }
    release(b.tlasBuffer);
    release(b.tlasScratch);
    release(b.tlasInstances);
    b.tlasCapacity = 0;

    if (!allocateShared(
          b.tlasInstances,
          VkDeviceSize(newCap) * sizeof(VkAccelerationStructureInstanceKHR),
          VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)) {
      return false;
    }

    VkAccelerationStructureGeometryInstancesDataKHR instData{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
      .arrayOfPointers = VK_FALSE,
      .data = {.deviceAddress = bufferAddress(b.tlasInstances.buffer)},
    };
    VkAccelerationStructureGeometryKHR geom{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
      .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
      .geometry = {.instances = instData},
    };
    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
      .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
      .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      .geometryCount = 1,
      .pGeometries = &geom,
    };
    VkAccelerationStructureBuildSizesInfoKHR sizeInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
    };
    getASBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                    &buildInfo, &newCap, &sizeInfo);

    if (!allocate(b.tlasBuffer, sizeInfo.accelerationStructureSize,
                  VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
        !allocate(b.tlasScratch, sizeInfo.buildScratchSize + scratchAlign,
                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      release(b.tlasBuffer);
      release(b.tlasScratch);
      release(b.tlasInstances);
      return false;
    }

    VkAccelerationStructureCreateInfoKHR createInfo{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
      .buffer = b.tlasBuffer.buffer,
      .offset = 0,
      .size = sizeInfo.accelerationStructureSize,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
    };
    if (createAS(device, &createInfo, nullptr, &b.tlas) != VK_SUCCESS) {
      release(b.tlasBuffer);
      release(b.tlasScratch);
      release(b.tlasInstances);
      return false;
    }

    VkWriteDescriptorSetAccelerationStructureKHR asWrite{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
      .accelerationStructureCount = 1,
      .pAccelerationStructures = &b.tlas,
    };
    VkWriteDescriptorSet write{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .pNext = &asWrite,
      .dstSet = b.set,
      .dstBinding = 3,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
    };
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    b.tlasCapacity = newCap;
    return true;
  }

  uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted,
                      VkMemoryPropertyFlags forbidden = 0) const {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
      if ((bits & (1u << i)) &&
          (props.memoryTypes[i].propertyFlags & wanted) == wanted &&
          (props.memoryTypes[i].propertyFlags & forbidden) == 0) {
        return i;
      }
    }
    return UINT32_MAX;
  }

  void destroyTarget(RenderTarget &t) {
    if (device == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(device);
    for (Buffer &b : t.buffers) {
      if (b.cmd) vkFreeCommandBuffers(device, pool, 1, &b.cmd);
      if (b.fence) vkDestroyFence(device, b.fence, nullptr);
      if (b.done) vkDestroySemaphore(device, b.done, nullptr);
      if (b.framebuffer) vkDestroyFramebuffer(device, b.framebuffer, nullptr);
      if (b.view) vkDestroyImageView(device, b.view, nullptr);
      if (b.image) vkDestroyImage(device, b.image, nullptr);
      if (b.memory) vkFreeMemory(device, b.memory, nullptr);
      release(b.instances);
      release(b.commands);
      release(b.lightsBuffer);
      release(b.overlayLines);
      release(b.overlayTris);
      if (b.tlas && destroyAS) {
        destroyAS(device, b.tlas, nullptr);
        b.tlas = VK_NULL_HANDLE;
      }
      release(b.tlasBuffer);
      release(b.tlasScratch);
      release(b.tlasInstances);
      b.tlasCapacity = 0;
      if (b.set) vkFreeDescriptorSets(device, descriptorPool, 1, &b.set);
    }
    t.buffers.clear();
    destroyShadowTargets(t);
    for (uint32_t i = 0; i < kBloomMips; ++i) {
      if (t.bloomFb[i]) vkDestroyFramebuffer(device, t.bloomFb[i], nullptr);
      if (t.bloomView[i]) vkDestroyImageView(device, t.bloomView[i], nullptr);
      if (t.bloom[i]) vmaDestroyImage(allocator, t.bloom[i], t.bloomAlloc[i]);
      t.bloomFb[i] = VK_NULL_HANDLE;
      t.bloomView[i] = VK_NULL_HANDLE;
      t.bloom[i] = VK_NULL_HANDLE;
      t.bloomAlloc[i] = VK_NULL_HANDLE;
      t.bloomWidth[i] = 0;
      t.bloomHeight[i] = 0;
    }
    if (t.compositeFramebuffer) vkDestroyFramebuffer(device, t.compositeFramebuffer, nullptr);
    if (t.compositeView) vkDestroyImageView(device, t.compositeView, nullptr);
    if (t.composite) vmaDestroyImage(allocator, t.composite, t.compositeAlloc);
    t.compositeFramebuffer = VK_NULL_HANDLE;
    t.compositeView = VK_NULL_HANDLE;
    t.composite = VK_NULL_HANDLE;
    t.compositeAlloc = VK_NULL_HANDLE;
    if (t.hdrPresentFramebuffer) vkDestroyFramebuffer(device, t.hdrPresentFramebuffer, nullptr);
    if (t.hdrResolvedView) vkDestroyImageView(device, t.hdrResolvedView, nullptr);
    if (t.hdrResolved) vmaDestroyImage(allocator, t.hdrResolved, t.hdrResolvedAlloc);
    t.hdrPresentFramebuffer = VK_NULL_HANDLE;
    t.hdrResolvedView = VK_NULL_HANDLE;
    t.hdrResolved = VK_NULL_HANDLE;
    t.hdrResolvedAlloc = VK_NULL_HANDLE;
    if (t.sceneFramebuffer) vkDestroyFramebuffer(device, t.sceneFramebuffer, nullptr);
    if (t.sceneView) vkDestroyImageView(device, t.sceneView, nullptr);
    if (t.scene) vmaDestroyImage(allocator, t.scene, t.sceneAlloc);
    t.sceneFramebuffer = VK_NULL_HANDLE;
    t.sceneView = VK_NULL_HANDLE;
    t.scene = VK_NULL_HANDLE;
    t.sceneAlloc = VK_NULL_HANDLE;
    if (t.msaaColorView) vkDestroyImageView(device, t.msaaColorView, nullptr);
    if (t.msaaColor) vmaDestroyImage(allocator, t.msaaColor, t.msaaColorAlloc);
    t.msaaColorView = VK_NULL_HANDLE;
    t.msaaColor = VK_NULL_HANDLE;
    t.msaaColorAlloc = VK_NULL_HANDLE;
    if (t.depthView) vkDestroyImageView(device, t.depthView, nullptr);
    if (t.depth) vmaDestroyImage(allocator, t.depth, t.depthAlloc);
    t.depthView = VK_NULL_HANDLE;
    t.depth = VK_NULL_HANDLE;
    t.depthAlloc = VK_NULL_HANDLE;
    t.width = 0;
    t.height = 0;
  }

  void destroyBuffers() {
    for (uint32_t i = 0; i < kMaxTargets; ++i) destroyTarget(targets[i]);
  }

  ~LFRenderer() {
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

  // ─── Memory ────────────────────────────────────────────────────────────

  bool allocate(Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage,
                VkMemoryPropertyFlags properties) {
    if (allocator == VK_NULL_HANDLE) return false;
    VkBufferCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VmaAllocationCreateInfo allocInfo{};
    if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
      allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
      allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                        VMA_ALLOCATION_CREATE_MAPPED_BIT;
      if (properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
        allocInfo.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      }
    } else {
      allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    }
    VmaAllocationInfo resultInfo{};
    if (vmaCreateBuffer(allocator, &info, &allocInfo, &out.buffer,
                        &out.allocation, &resultInfo) != VK_SUCCESS) {
      out = Allocation{};
      return false;
    }
    out.mapped = resultInfo.pMappedData;
    out.size = size;
    return true;
  }

  void release(Allocation &a) {
    if (allocator == VK_NULL_HANDLE) return;
    if (a.buffer) vmaDestroyBuffer(allocator, a.buffer, a.allocation);
    a = Allocation{};
  }

  /// Host memory the CPU writes each frame and the GPU reads once.
  bool allocateShared(Allocation &out, VkDeviceSize size,
                      VkBufferUsageFlags usage) {
    return allocate(out, size, usage,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  }

  /// Copies `bytes` into a new device-local buffer through a staging one,
  /// and waits: a mesh is uploaded once, between frames.
  bool upload(Allocation &out, const void *bytes, VkDeviceSize size,
              VkBufferUsageFlags usage) {
    Allocation staging;
    if (!allocateShared(staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
      return false;
    }
    std::memcpy(staging.mapped, bytes, size);
    if (!allocate(out, size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      release(staging);
      return false;
    }
    VkCommandBufferAllocateInfo cmdInfo{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    bool ok = vkAllocateCommandBuffers(device, &cmdInfo, &cmd) == VK_SUCCESS &&
              vkCreateFence(device, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
    if (ok) {
      VkCommandBufferBeginInfo begin{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
      };
      vkBeginCommandBuffer(cmd, &begin);
      VkBufferCopy region{.size = size};
      vkCmdCopyBuffer(cmd, staging.buffer, out.buffer, 1, &region);
      vkEndCommandBuffer(cmd);
      VkSubmitInfo submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
      };
      // Fenced: the next frame's submit on the same queue would order the
      // copy before its reads anyway, but the staging buffer is freed below.
      ok = vkQueueSubmit(queue, 1, &submit, fence) == VK_SUCCESS &&
           vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    }
    if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (fence) vkDestroyFence(device, fence, nullptr);
    release(staging);
    if (!ok) release(out);
    return ok;
  }

  /// Grows buffer `b`'s instance table and command list to hold this many,
  /// pointing its descriptor at the new table. Only for a buffer whose last
  /// frame has finished.
  bool reserve(Buffer &b, uint32_t instanceCount, uint32_t commandCount) {
    const VkDeviceSize wantInstances =
      std::max<VkDeviceSize>(64, instanceCount) * sizeof(GpuInstance);
    if (b.instances.size < wantInstances) {
      release(b.instances);
      // Doubled, so a scene that grows one node at a time does not
      // reallocate every frame.
      if (!allocateShared(b.instances, wantInstances * 2,
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
        return false;
      }
      VkDescriptorBufferInfo bufferInfo{b.instances.buffer, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = b.set,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &bufferInfo,
      };
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    const VkDeviceSize wantCommands =
      std::max<VkDeviceSize>(16, commandCount) *
      sizeof(VkDrawIndexedIndirectCommand);
    if (b.commands.size < wantCommands) {
      release(b.commands);
      if (!allocateShared(b.commands, wantCommands * 2,
                          VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT)) {
        return false;
      }
    }
    return true;
  }

  /// Grows buffer `b`'s overlay vertex buffers as needed and uploads the
  /// frame's gizmo lines and triangles.
  void uploadOverlay(Buffer &b, const LFOverlayVertex *lines, uint32_t lineCount,
                     const LFOverlayVertex *tris, uint32_t triCount,
                     uint32_t &outLines, uint32_t &outTris) {
    outLines = 0;
    outTris = 0;
    auto copyInto = [&](Allocation &alloc, const LFOverlayVertex *src, uint32_t count) -> uint32_t {
      if (src == nullptr || count == 0) return 0;
      const VkDeviceSize bytes = VkDeviceSize(count) * sizeof(LFOverlayVertex);
      if (alloc.size < bytes) {
        release(alloc);
        if (!allocateShared(alloc, std::max<VkDeviceSize>(bytes * 2, 4096),
                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
          return 0;
        }
      }
      std::memcpy(alloc.mapped, src, bytes);
      return count;
    };
    outLines = copyInto(b.overlayLines, lines, lineCount);
    outTris = copyInto(b.overlayTris, tris, triCount);
  }

  // ─── Bring-up ──────────────────────────────────────────────────────────

  bool pickDevice(const char *node, char *error, size_t cap) {
    struct stat st {};
    if (stat(node, &st) != 0) {
      say(error, cap, "cannot stat %s", node);
      return false;
    }
    const unsigned wantMajor = major(st.st_rdev);
    const unsigned wantMinor = minor(st.st_rdev);

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());

    for (VkPhysicalDevice candidate : devices) {
      uint32_t n = 0;
      vkEnumerateDeviceExtensionProperties(candidate, nullptr, &n, nullptr);
      std::vector<VkExtensionProperties> available(n);
      vkEnumerateDeviceExtensionProperties(candidate, nullptr, &n,
                                           available.data());
      // Without this extension a device cannot say which node it is, and the
      // GPU is not ours to guess: a buffer from the other GPU of a hybrid
      // laptop is one the compositor cannot import at all.
      if (!hasExtension(available, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
        continue;
      }
      VkPhysicalDeviceDrmPropertiesEXT drm{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
      };
      VkPhysicalDeviceProperties2 props{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &drm,
      };
      vkGetPhysicalDeviceProperties2(candidate, &props);
      const bool render = drm.hasRender &&
                          unsigned(drm.renderMajor) == wantMajor &&
                          unsigned(drm.renderMinor) == wantMinor;
      const bool primary = drm.hasPrimary &&
                           unsigned(drm.primaryMajor) == wantMajor &&
                           unsigned(drm.primaryMinor) == wantMinor;
      if (!render && !primary) continue;

      for (const char *ext : kDeviceExtensions) {
        if (!hasExtension(available, ext)) {
          say(error, cap, "%s lacks %s", props.properties.deviceName, ext);
          return false;
        }
      }
      physical = candidate;
      name = props.properties.deviceName;
      VkSampleCountFlags counts =
        props.properties.limits.framebufferColorSampleCounts &
        props.properties.limits.framebufferDepthSampleCounts;
      VkImageFormatProperties colorProps{}, depthProps{};
      if (vkGetPhysicalDeviceImageFormatProperties(
            physical, kColorFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, &colorProps) == VK_SUCCESS) {
        counts &= colorProps.sampleCounts;
      }
      if (vkGetPhysicalDeviceImageFormatProperties(
            physical, kDepthFormat, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 0, &depthProps) ==
          VK_SUCCESS) {
        counts &= depthProps.sampleCounts;
      }
      if (counts & VK_SAMPLE_COUNT_8_BIT) samples = VK_SAMPLE_COUNT_8_BIT;
      else if (counts & VK_SAMPLE_COUNT_4_BIT) samples = VK_SAMPLE_COUNT_4_BIT;
      else if (counts & VK_SAMPLE_COUNT_2_BIT) samples = VK_SAMPLE_COUNT_2_BIT;
      else samples = VK_SAMPLE_COUNT_1_BIT;
      return true;
    }
    say(error, cap, "no Vulkan device is %s", node);
    return false;
  }

  /// The compositor's modifiers this device can render into and export.
  void keepUsableModifiers(const uint64_t *offered, size_t count) {
    VkDrmFormatModifierPropertiesListEXT list{
      .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
    };
    VkFormatProperties2 props{
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
      .pNext = &list,
    };
    vkGetPhysicalDeviceFormatProperties2(physical, kColorFormat, &props);
    std::vector<VkDrmFormatModifierPropertiesEXT> entries(
      list.drmFormatModifierCount);
    list.pDrmFormatModifierProperties = entries.data();
    vkGetPhysicalDeviceFormatProperties2(physical, kColorFormat, &props);

    auto probe = [&](VkFormatFeatureFlags feature, VkImageUsageFlags usage) {
      for (const auto &entry : entries) {
        if (entry.drmFormatModifierPlaneCount != 1) continue;
        if (!(entry.drmFormatModifierTilingFeatures & feature)) continue;
        if (std::find(offered, offered + count, entry.drmFormatModifier) ==
            offered + count) {
          continue;
        }
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierInfo{
          .sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
          .drmFormatModifier = entry.drmFormatModifier,
          .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        VkPhysicalDeviceExternalImageFormatInfo externalInfo{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
          .pNext = &modifierInfo,
          .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        };
        VkPhysicalDeviceImageFormatInfo2 formatInfo{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
          .pNext = &externalInfo,
          .format = kColorFormat,
          .type = VK_IMAGE_TYPE_2D,
          .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
          .usage = usage,
        };
        VkExternalImageFormatProperties externalProps{
          .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
        };
        VkImageFormatProperties2 imageProps{
          .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
          .pNext = &externalProps,
        };
        if (vkGetPhysicalDeviceImageFormatProperties2(physical, &formatInfo,
                                                      &imageProps) != VK_SUCCESS) {
          continue;
        }
        if (!(externalProps.externalMemoryProperties.externalMemoryFeatures &
              VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
          continue;
        }
        modifiers.push_back(entry.drmFormatModifier);
      }
    };

    exportViaCopy = false;
    probe(VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, kColorUsage);
    if (modifiers.empty()) {
      probe(VK_FORMAT_FEATURE_TRANSFER_DST_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      if (!modifiers.empty()) exportViaCopy = true;
    }
  }

  bool createDevice(char *error, size_t cap) {
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, families.data());
    queueFamily = UINT32_MAX;
    for (uint32_t i = 0; i < n; ++i) {
      if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        queueFamily = i;
        break;
      }
    }
    if (queueFamily == UINT32_MAX) {
      say(error, cap, "%s has no graphics queue", name.c_str());
      return false;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = queueFamily,
      .queueCount = 1,
      .pQueuePriorities = &priority,
    };
    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physical, &supported);
    VkPhysicalDeviceFeatures enabled{};
    enabled.drawIndirectFirstInstance = supported.drawIndirectFirstInstance;
    indirectFirstInstance = supported.drawIndirectFirstInstance == VK_TRUE;
    enabled.wideLines = supported.wideLines;
    wideLines = supported.wideLines == VK_TRUE;
    enabled.fillModeNonSolid = supported.fillModeNonSolid;
    lineFill = supported.fillModeNonSolid == VK_TRUE;
    enabled.imageCubeArray = supported.imageCubeArray;

    // Probe optional hardware ray tracing (VK_KHR_ray_query + BLAS/TLAS).
    std::vector<const char *> enabledExts(
      kDeviceExtensions,
      kDeviceExtensions + (sizeof kDeviceExtensions / sizeof kDeviceExtensions[0]));
    hasRayQuery = false;
    const bool disableRt =
      std::getenv("LAVA_FORGE_NO_RT") != nullptr &&
      std::strcmp(std::getenv("LAVA_FORGE_NO_RT"), "1") == 0;
    if (!disableRt) {
      uint32_t extCount = 0;
      vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
      std::vector<VkExtensionProperties> available(extCount);
      vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount,
                                           available.data());
      if (hasExtension(available, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
          hasExtension(available, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
          hasExtension(available, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) {
        VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
        };
        VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeat{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
          .pNext = &rqFeat,
        };
        VkPhysicalDeviceBufferDeviceAddressFeatures bdaFeat{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
          .pNext = &asFeat,
        };
        VkPhysicalDeviceFeatures2 feat2{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
          .pNext = &bdaFeat,
        };
        vkGetPhysicalDeviceFeatures2(physical, &feat2);
        if (bdaFeat.bufferDeviceAddress && asFeat.accelerationStructure &&
            rqFeat.rayQuery) {
          hasRayQuery = true;
          enabledExts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
          enabledExts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
          enabledExts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        }
      }
    }

    VkPhysicalDeviceRayQueryFeaturesKHR enableRq{
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
      .rayQuery = VK_TRUE,
    };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR enableAs{
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
      .pNext = &enableRq,
      .accelerationStructure = VK_TRUE,
    };
    VkPhysicalDeviceBufferDeviceAddressFeatures enableBda{
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
      .pNext = &enableAs,
      .bufferDeviceAddress = VK_TRUE,
    };

    VkDeviceCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = hasRayQuery ? static_cast<const void *>(&enableBda) : nullptr,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queueInfo,
      .enabledExtensionCount = uint32_t(enabledExts.size()),
      .ppEnabledExtensionNames = enabledExts.data(),
      .pEnabledFeatures = &enabled,
    };
    if (vkCreateDevice(physical, &info, nullptr, &device) != VK_SUCCESS) {
      say(error, cap, "vkCreateDevice failed on %s", name.c_str());
      return false;
    }
    VmaAllocatorCreateInfo vmaInfo{};
    vmaInfo.vulkanApiVersion = VK_API_VERSION_1_2;
    vmaInfo.physicalDevice = physical;
    vmaInfo.device = device;
    vmaInfo.instance = instance;
    if (hasRayQuery) {
      vmaInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    }
    if (vmaCreateAllocator(&vmaInfo, &allocator) != VK_SUCCESS) {
      say(error, cap, "vmaCreateAllocator failed on %s", name.c_str());
      return false;
    }
    vkGetDeviceQueue(device, queueFamily, 0, &queue);
    getMemoryFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
      vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
    getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
      vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR"));
    getModifier = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
      vkGetDeviceProcAddr(device, "vkGetImageDrmFormatModifierPropertiesEXT"));
    if (!getMemoryFd || !getModifier) {
      say(error, cap, "%s does not export dma-bufs", name.c_str());
      return false;
    }
    if (hasRayQuery) {
      createAS = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
        vkGetDeviceProcAddr(device, "vkCreateAccelerationStructureKHR"));
      destroyAS = reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
        vkGetDeviceProcAddr(device, "vkDestroyAccelerationStructureKHR"));
      getASBuildSizes = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
        vkGetDeviceProcAddr(device, "vkGetAccelerationStructureBuildSizesKHR"));
      cmdBuildAS = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
        vkGetDeviceProcAddr(device, "vkCmdBuildAccelerationStructuresKHR"));
      getASAddress = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
        vkGetDeviceProcAddr(device, "vkGetAccelerationStructureDeviceAddressKHR"));
      if (!createAS || !destroyAS || !getASBuildSizes || !cmdBuildAS || !getASAddress) {
        hasRayQuery = false;
      } else {
        VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR,
        };
        VkPhysicalDeviceProperties2 props2{
          .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
          .pNext = &asProps,
        };
        vkGetPhysicalDeviceProperties2(physical, &props2);
        scratchAlign = std::max<VkDeviceSize>(
          asProps.minAccelerationStructureScratchOffsetAlignment, 1);
        fprintf(stderr, "LavaForgeRender: hardware ray tracing enabled (VK_KHR_ray_query) on %s\n",
                name.c_str());
      }
    }

    // Exporting a sync_file is an extension being present *and* the handle
    // type being exportable; a driver can have the first without the second.
    VkPhysicalDeviceExternalSemaphoreInfo semInfo{
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    };
    VkExternalSemaphoreProperties semProps{
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
    };
    vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &semInfo,
                                                   &semProps);
    canExportFence = getSemaphoreFd != nullptr &&
                     (semProps.externalSemaphoreFeatures &
                      VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT);

    VkCommandPoolCreateInfo poolInfo{
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = queueFamily,
    };
    if (vkCreateCommandPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
      say(error, cap, "vkCreateCommandPool failed");
      return false;
    }
    return true;
  }

  bool createPipeline(char *error, size_t cap) {
    const bool msaa = hasMsaa();
    VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef{
      1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkAttachmentReference resolveRef{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &colorRef,
      .pResolveAttachments = msaa ? &resolveRef : nullptr,
      .pDepthStencilAttachment = &depthRef,
    };

    // The scene pass: cleared, kept, and left for sampling (or resolved into
    // `scene` when MSAA is on, keeping the multisampled colour for pass 2).
    VkAttachmentDescription sceneAttachments[3] = {
      {
        .format = kHdrFormat,
        .samples = samples,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      },
      {
        .format = kDepthFormat,
        .samples = samples,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      },
      {
        .format = kHdrFormat,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      },
    };
    // One scene image, one MSAA colour image, and one depth image serve every
    // buffer. In: after the last frame's present pass has finished reading/
    // writing them. Out: before this frame's present pass loads/samples them.
    VkSubpassDependency sceneDependencies[2] = {
      {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
      },
      {
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_SHADER_READ_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
      },
    };
    const uint32_t attachmentCount = msaa ? 3u : 2u;
    VkRenderPassCreateInfo sceneInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = attachmentCount,
      .pAttachments = sceneAttachments,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = sceneDependencies,
    };

    // The HDR present pass: draws glass + see-through geometry into linear HDR
    // and resolves into `hdrResolved` (SHADER_READ_ONLY_OPTIMAL) for bloom +
    // AgX tonemapping.
    VkAttachmentDescription presentAttachments[3] = {
      {
        .format = kHdrFormat,
        .samples = samples,
        .loadOp = msaa ? VK_ATTACHMENT_LOAD_OP_LOAD
                       : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE
                        : VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                              : VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      },
      {
        .format = kDepthFormat,
        .samples = samples,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      },
      {
        .format = kHdrFormat,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      },
    };
    VkRenderPassCreateInfo presentInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = attachmentCount,
      .pAttachments = presentAttachments,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = sceneDependencies,
    };

    // Single-attachment post-processing render passes (bloom down/up, final
    // AgX composite + 3D editor overlays).
    VkAttachmentReference postColorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription postSubpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &postColorRef,
    };
    VkSubpassDependency postDeps[2] = {
      {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_SHADER_READ_BIT,
      },
      {
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      },
    };
    VkAttachmentDescription bloomDownAtt{
      .format = kHdrFormat,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkAttachmentDescription bloomUpAtt = bloomDownAtt;
    bloomUpAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    bloomUpAtt.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentDescription compositeAtt{
      .format = kColorFormat,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkRenderPassCreateInfo bloomDownInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &bloomDownAtt,
      .subpassCount = 1,
      .pSubpasses = &postSubpass,
      .dependencyCount = 2,
      .pDependencies = postDeps,
    };
    VkRenderPassCreateInfo bloomUpInfo = bloomDownInfo;
    bloomUpInfo.pAttachments = &bloomUpAtt;
    VkRenderPassCreateInfo compositeInfo = bloomDownInfo;
    compositeInfo.pAttachments = &compositeAtt;

    // Depth-only render pass for the omnidirectional point-light shadow cubemap.
    VkAttachmentDescription shadowAtt{
      .format = kDepthFormat,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
    };
    VkAttachmentReference shadowDepthRef{
      0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    };
    VkSubpassDescription shadowSubpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .pDepthStencilAttachment = &shadowDepthRef,
    };
    VkSubpassDependency shadowDeps[2] = {
      {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      },
      {
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
      },
    };
    VkRenderPassCreateInfo shadowPassInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &shadowAtt,
      .subpassCount = 1,
      .pSubpasses = &shadowSubpass,
      .dependencyCount = 2,
      .pDependencies = shadowDeps,
    };

    if (vkCreateRenderPass(device, &sceneInfo, nullptr, &pass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &presentInfo, nullptr, &presentPass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &bloomDownInfo, nullptr, &bloomDownPass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &bloomUpInfo, nullptr, &bloomUpPass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &compositeInfo, nullptr, &compositePass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &shadowPassInfo, nullptr, &shadowPass) != VK_SUCCESS) {
      say(error, cap, "vkCreateRenderPass failed");
      return false;
    }

    // Create the omnidirectional shadow cubemap array (512x512 x 6*4 D32_SFLOAT) via VMA.
    shadowSize = hasRayQuery ? 1u : kShadowSize;
    constexpr uint32_t kShadowLayers = kMaxShadowCubes * 6;
    VkImageCreateInfo shadowImgInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kDepthFormat,
      .extent = {shadowSize, shadowSize, 1},
      .mipLevels = 1,
      .arrayLayers = kShadowLayers,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VmaAllocationCreateInfo shadowAllocInfo{};
    shadowAllocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    shadowAllocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (vmaCreateImage(allocator, &shadowImgInfo, &shadowAllocInfo, &shadowCube,
                       &shadowCubeAlloc, nullptr) != VK_SUCCESS) {
      say(error, cap, "shadow cubemap array image failed");
      return false;
    }
    VkImageViewCreateInfo cubeViewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = shadowCube,
      .viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
      .format = kDepthFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, kShadowLayers},
    };
    if (vkCreateImageView(device, &cubeViewInfo, nullptr, &shadowCubeView) != VK_SUCCESS) {
      say(error, cap, "shadow cubemap array view failed");
      return false;
    }
    for (uint32_t layer = 0; layer < kShadowLayers; ++layer) {
      VkImageViewCreateInfo faceViewInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = shadowCube,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = kDepthFormat,
        .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1},
      };
      if (vkCreateImageView(device, &faceViewInfo, nullptr, &shadowFaceViews[layer]) != VK_SUCCESS) {
        say(error, cap, "shadow face view failed");
        return false;
      }
      VkFramebufferCreateInfo faceFbInfo{
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = shadowPass,
        .attachmentCount = 1,
        .pAttachments = &shadowFaceViews[layer],
        .width = shadowSize,
        .height = shadowSize,
        .layers = 1,
      };
      if (vkCreateFramebuffer(device, &faceFbInfo, nullptr, &shadowFramebuffers[layer]) != VK_SUCCESS) {
        say(error, cap, "shadow face framebuffer failed");
        return false;
      }
    }

    VkSamplerCreateInfo samplerInfo{
      .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (vkCreateSampler(device, &samplerInfo, nullptr, &sampler) != VK_SUCCESS) {
      say(error, cap, "vkCreateSampler failed");
      return false;
    }
    VkSamplerCreateInfo shadowSamplerInfo = samplerInfo;
    shadowSamplerInfo.magFilter = VK_FILTER_NEAREST;
    shadowSamplerInfo.minFilter = VK_FILTER_NEAREST;
    shadowSamplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    if (vkCreateSampler(device, &shadowSamplerInfo, nullptr, &shadowSampler) != VK_SUCCESS) {
      say(error, cap, "shadow sampler failed");
      return false;
    }

    VkPushConstantRange range{
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
      .offset = 0,
      .size = sizeof(PushConstants),
    };
    // Binding 0: instance table (vertex). Binding 1: scene lights (fragment).
    // Binding 2: omnidirectional point-light shadow cubemap (fragment).
    // Binding 3 (RT GPUs): TLAS for hardware VK_KHR_ray_query shadows & RTAO.
    // Bindings 4, 5 (RT GPUs): the denoised shadows and the surface they are
    // for (`RenderTarget::shadowFiltered`, `shadowPos`).
    VkDescriptorSetLayoutBinding bindings[6] = {
      {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
      },
      {
        .binding = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
      {
        .binding = 2,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
      {
        .binding = 3,
        .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
      {
        .binding = 4,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
      {
        .binding = 5,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
    };
    VkDescriptorSetLayoutCreateInfo setInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = hasRayQuery ? 6u : 3u,
      .pBindings = bindings,
    };
    VkDescriptorSetLayoutBinding sceneBinding{
      .binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo sceneSetInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1,
      .pBindings = &sceneBinding,
    };
    VkDescriptorSetLayoutBinding tonemapBindings[2] = {
      {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
      {
        .binding = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      },
    };
    VkDescriptorSetLayoutCreateInfo tonemapSetInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 2,
      .pBindings = tonemapBindings,
    };
    if (vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &setLayout) !=
          VK_SUCCESS ||
        vkCreateDescriptorSetLayout(device, &sceneSetInfo, nullptr, &sceneSetLayout) !=
          VK_SUCCESS ||
        vkCreateDescriptorSetLayout(device, &tonemapSetInfo, nullptr, &tonemapSetLayout) !=
          VK_SUCCESS) {
      say(error, cap, "vkCreateDescriptorSetLayout failed");
      return false;
    }
    // Per buffer: 1 set (2 SSBOs). Per target: sceneSet + hdrResolvedSet +
    // kBloomMips bloomSets (1 sampler each) + tonemapSet (2 samplers).
    // Ray tracing adds two samplers to each buffer's set, and per target two
    // temporal and two filter sets of kShadowSamplers each.
    constexpr uint32_t kSamplersPerTarget =
      1 + 1 + kBloomMips + 2 + 4 * kShadowSamplers;
    constexpr uint32_t kImageSetsPerTarget = 1 + 1 + kBloomMips + 1 + 4;
    VkDescriptorPoolSize poolSizes[3] = {
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxSets * kMaxTargets * 2},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
       (kSamplersPerTarget + kMaxSets * 3) * kMaxTargets},
      {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kMaxSets * kMaxTargets},
    };
    VkDescriptorPoolCreateInfo poolInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
      .maxSets = (kMaxSets + kImageSetsPerTarget) * kMaxTargets,
      .poolSizeCount = hasRayQuery ? 3u : 2u,
      .pPoolSizes = poolSizes,
    };
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &descriptorPool) !=
        VK_SUCCESS) {
      say(error, cap, "vkCreateDescriptorPool failed");
      return false;
    }
    for (uint32_t i = 0; i < kMaxTargets; ++i) {
      VkDescriptorSetAllocateInfo sceneAlloc{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptorPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &sceneSetLayout,
      };
      if (vkAllocateDescriptorSets(device, &sceneAlloc, &targets[i].sceneSet) != VK_SUCCESS ||
          vkAllocateDescriptorSets(device, &sceneAlloc, &targets[i].hdrResolvedSet) != VK_SUCCESS) {
        say(error, cap, "scene descriptor set failed");
        return false;
      }
      for (uint32_t m = 0; m < kBloomMips; ++m) {
        if (vkAllocateDescriptorSets(device, &sceneAlloc, &targets[i].bloomSet[m]) != VK_SUCCESS) {
          say(error, cap, "bloom descriptor set failed");
          return false;
        }
      }
      VkDescriptorSetAllocateInfo tmAlloc{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptorPool,
        .descriptorSetCount = 1,
        .pSetLayouts = &tonemapSetLayout,
      };
      if (vkAllocateDescriptorSets(device, &tmAlloc, &targets[i].tonemapSet) != VK_SUCCESS) {
        say(error, cap, "tonemap descriptor set failed");
        return false;
      }
    }
    // Set 1 is bound for the present pass only; the scene pass's pipelines
    // never touch it while `scene` is the attachment being drawn.
    const VkDescriptorSetLayout setLayouts[2] = {setLayout, sceneSetLayout};
    VkPipelineLayoutCreateInfo layoutInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 2,
      .pSetLayouts = setLayouts,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
    };
    VkPushConstantRange postRange{
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      .offset = 0,
      .size = sizeof(PostPush),
    };
    VkPipelineLayoutCreateInfo bloomLayoutInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &sceneSetLayout,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &postRange,
    };
    VkPipelineLayoutCreateInfo tonemapLayoutInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &tonemapSetLayout,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &postRange,
    };
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &layout) != VK_SUCCESS ||
        vkCreatePipelineLayout(device, &bloomLayoutInfo, nullptr, &bloomLayout) != VK_SUCCESS ||
        vkCreatePipelineLayout(device, &tonemapLayoutInfo, nullptr, &tonemapLayout) != VK_SUCCESS) {
      say(error, cap, "vkCreatePipelineLayout failed");
      return false;
    }

    VkPipeline made[kGraphicsPipelines] = {};
    if (!buildGraphicsPipelines(graphicsSpv, made, error, cap)) return false;
    pipeline = made[0];
    blendPipeline = made[1];
    glassPipeline = made[2];
    copyPipeline = made[3];
    linePipeline = made[4];
    overlayTriPipeline = made[5];
    bloomDownPipeline = made[6];
    bloomUpPipeline = made[7];
    tonemapPipeline = made[8];
    shadowPipeline = made[9];
    wirePipeline = made[10];
    if (hasRayQuery && !createShadowDenoise(error, cap)) return false;
    return createVolumePipelines(error, cap);
  }

  // ─── Denoised ray-traced shadows ───────────────────────────────────────
  //
  // Traced at one frame's budget (shadow_rt.frag), accumulated over frames
  // (shadow_temporal.frag) and blurred within surfaces (shadow_filter.frag),
  // into `RenderTarget::shadowFiltered`, which mesh_rt.frag reads. A soft
  // penumbra is an average over the emitter, and without this the average is
  // one frame's rays: a light near its occluder (the lamp's bulb over its
  // base) left a grain over everything it lit.

  bool createShadowDenoise(char *error, size_t cap) {
    auto colorAtt = [](VkFormat format) {
      return VkAttachmentDescription{
        .format = format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      };
    };
    // Written as attachments, read by the next pass — or by this pass a
    // frame later, whose reads the next frame's writes must wait for.
    VkSubpassDependency deps[2] = {
      {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_SHADER_READ_BIT,
      },
      {
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
      },
    };
    VkAttachmentReference colorRefs[3] = {
      {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      {2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
    };
    VkAttachmentReference visDepthRef{3, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkAttachmentDescription visAtts[4] = {
      colorAtt(kShadowFormat), colorAtt(kShadowFormat), colorAtt(kShadowFormat),
      {
        .format = kDepthFormat,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      },
    };
    VkSubpassDescription visSubpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 3,
      .pColorAttachments = colorRefs,
      .pDepthStencilAttachment = &visDepthRef,
    };
    VkRenderPassCreateInfo visInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 4,
      .pAttachments = visAtts,
      .subpassCount = 1,
      .pSubpasses = &visSubpass,
      .dependencyCount = 2,
      .pDependencies = deps,
    };
    VkAttachmentDescription temporalAtts[2] = {colorAtt(kShadowFormat),
                                               colorAtt(kShadowLengthFormat)};
    VkSubpassDescription temporalSubpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 2,
      .pColorAttachments = colorRefs,
    };
    VkRenderPassCreateInfo temporalInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 2,
      .pAttachments = temporalAtts,
      .subpassCount = 1,
      .pSubpasses = &temporalSubpass,
      .dependencyCount = 2,
      .pDependencies = deps,
    };
    VkAttachmentDescription filterAtt = colorAtt(kShadowFormat);
    VkSubpassDescription filterSubpass{
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = colorRefs,
    };
    VkRenderPassCreateInfo filterInfo{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &filterAtt,
      .subpassCount = 1,
      .pSubpasses = &filterSubpass,
      .dependencyCount = 2,
      .pDependencies = deps,
    };
    if (vkCreateRenderPass(device, &visInfo, nullptr, &shadowVisPass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &temporalInfo, nullptr, &shadowTemporalPass) != VK_SUCCESS ||
        vkCreateRenderPass(device, &filterInfo, nullptr, &shadowFilterPass) != VK_SUCCESS) {
      say(error, cap, "shadow denoise render passes failed");
      return false;
    }

    VkDescriptorSetLayoutBinding samplers[kShadowSamplers];
    for (uint32_t i = 0; i < kShadowSamplers; ++i) {
      samplers[i] = {
        .binding = i,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      };
    }
    VkDescriptorSetLayoutCreateInfo setInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = kShadowSamplers,
      .pBindings = samplers,
    };
    VkPushConstantRange range{
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
      .offset = 0,
      .size = sizeof(ShadowPush),
    };
    if (vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &shadowSetLayout) != VK_SUCCESS) {
      say(error, cap, "shadow denoise set layout failed");
      return false;
    }
    VkPipelineLayoutCreateInfo layoutInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &shadowSetLayout,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
    };
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &shadowLayout) != VK_SUCCESS) {
      say(error, cap, "shadow denoise pipeline layout failed");
      return false;
    }
    for (uint32_t i = 0; i < kMaxTargets; ++i) {
      VkDescriptorSetLayout layouts[4] = {shadowSetLayout, shadowSetLayout,
                                          shadowSetLayout, shadowSetLayout};
      VkDescriptorSetAllocateInfo alloc{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptorPool,
        .descriptorSetCount = 4,
        .pSetLayouts = layouts,
      };
      VkDescriptorSet sets[4] = {};
      if (vkAllocateDescriptorSets(device, &alloc, sets) != VK_SUCCESS) {
        say(error, cap, "shadow denoise descriptor sets failed");
        return false;
      }
      targets[i].shadowTemporalSet[0] = sets[0];
      targets[i].shadowTemporalSet[1] = sets[1];
      targets[i].shadowFilterSet[0] = sets[2];
      targets[i].shadowFilterSet[1] = sets[3];
    }
    VkPipeline made[3] = {};
    if (!buildShadowPipelines(graphicsSpv, shadowSpv, made, error, cap)) return false;
    shadowVisPipeline = made[0];
    shadowTemporalPipeline = made[1];
    shadowFilterPipeline = made[2];
    return true;
  }

  bool buildShadowPipelines(const std::vector<uint32_t> (&graphics)[kGraphicsShaderCount],
                            const std::vector<uint32_t> (&own)[3], VkPipeline made[3],
                            char *error, size_t cap) {
    auto module = [this](const std::vector<uint32_t> &spv, const uint32_t *code,
                         size_t bytes) {
      VkShaderModuleCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv.empty() ? bytes : spv.size() * 4,
        .pCode = spv.empty() ? code : spv.data(),
      };
      VkShaderModule created = VK_NULL_HANDLE;
      vkCreateShaderModule(device, &info, nullptr, &created);
      return created;
    };
    VkShaderModule modules[5] = {
      module(graphics[kMeshVert], kGraphicsShaders[kMeshVert].code,
             kGraphicsShaders[kMeshVert].bytes),
      module(graphics[kFullscreenVert], kGraphicsShaders[kFullscreenVert].code,
             kGraphicsShaders[kFullscreenVert].bytes),
      module(own[0], shadow_rt_frag_spv, sizeof shadow_rt_frag_spv),
      module(own[1], shadow_temporal_frag_spv, sizeof shadow_temporal_frag_spv),
      module(own[2], shadow_filter_frag_spv, sizeof shadow_filter_frag_spv),
    };
    auto destroyModules = [&] {
      for (VkShaderModule m : modules) {
        if (m) vkDestroyShaderModule(device, m, nullptr);
      }
    };
    for (VkShaderModule m : modules) {
      if (!m) {
        destroyModules();
        say(error, cap, "shadow denoise shader module failed");
        return false;
      }
    }
    auto stage = [](VkShaderStageFlagBits s, VkShaderModule m) {
      return VkPipelineShaderStageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = s,
        .module = m,
        .pName = "main",
      };
    };
    VkPipelineShaderStageCreateInfo visStages[2] = {
      stage(VK_SHADER_STAGE_VERTEX_BIT, modules[0]),
      stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[2]),
    };
    VkPipelineShaderStageCreateInfo temporalStages[2] = {
      stage(VK_SHADER_STAGE_VERTEX_BIT, modules[1]),
      stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[3]),
    };
    VkPipelineShaderStageCreateInfo filterStages[2] = {
      stage(VK_SHADER_STAGE_VERTEX_BIT, modules[1]),
      stage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[4]),
    };
    // The scene pass's vertex layout, culling and depth test, single-sampled.
    VkVertexInputBindingDescription vertexBinding{
      .binding = 0,
      .stride = sizeof(LFVertex),
      .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkVertexInputAttributeDescription vertexAttributes[3] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFVertex, position))},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFVertex, normal))},
      {2, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(LFVertex, uv))},
    };
    VkPipelineVertexInputStateCreateInfo meshInput{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &vertexBinding,
      .vertexAttributeDescriptionCount = 3,
      .pVertexAttributeDescriptions = vertexAttributes,
    };
    VkPipelineVertexInputStateCreateInfo noVertices{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo assembly{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo viewport{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo meshRaster{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_BACK_BIT,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .lineWidth = 1.0f,
    };
    VkPipelineRasterizationStateCreateInfo screenRaster = meshRaster;
    screenRaster.cullMode = VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo multisample{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineDepthStencilStateCreateInfo depthState{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = VK_TRUE,
      .depthWriteEnable = VK_TRUE,
      .depthCompareOp = VK_COMPARE_OP_LESS,
    };
    VkPipelineDepthStencilStateCreateInfo noDepth{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    };
    VkPipelineColorBlendAttachmentState writeAll[3] = {};
    for (auto &a : writeAll) {
      a.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }
    VkPipelineColorBlendStateCreateInfo blend3{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 3,
      .pAttachments = writeAll,
    };
    VkPipelineColorBlendStateCreateInfo blend2 = blend3;
    blend2.attachmentCount = 2;
    VkPipelineColorBlendStateCreateInfo blend1 = blend3;
    blend1.attachmentCount = 1;
    VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2,
      .pDynamicStates = dynamics,
    };
    VkGraphicsPipelineCreateInfo infos[3] = {};
    for (auto &info : infos) {
      info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pVertexInputState = &noVertices,
        .pInputAssemblyState = &assembly,
        .pViewportState = &viewport,
        .pRasterizationState = &screenRaster,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &noDepth,
        .pDynamicState = &dynamic,
        .layout = shadowLayout,
      };
    }
    infos[0].pStages = visStages;
    infos[0].pVertexInputState = &meshInput;
    infos[0].pRasterizationState = &meshRaster;
    infos[0].pDepthStencilState = &depthState;
    infos[0].pColorBlendState = &blend3;
    infos[0].layout = layout;  // the scene's: instances, lights, TLAS
    infos[0].renderPass = shadowVisPass;
    infos[1].pStages = temporalStages;
    infos[1].pColorBlendState = &blend2;
    infos[1].renderPass = shadowTemporalPass;
    infos[2].pStages = filterStages;
    infos[2].pColorBlendState = &blend1;
    infos[2].renderPass = shadowFilterPass;
    const VkResult result =
      vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 3, infos, nullptr, made);
    destroyModules();
    if (result != VK_SUCCESS) {
      say(error, cap, "shadow denoise pipelines failed");
      return false;
    }
    return true;
  }

  bool buildGraphicsPipelines(
      const std::vector<uint32_t> (&spv)[kGraphicsShaderCount],
      VkPipeline made[kGraphicsPipelines], char *error, size_t cap) {
    auto module = [this, &spv](GraphicsShaderIndex idx) {
      const uint32_t *code =
        spv[idx].empty() ? kGraphicsShaders[idx].code : spv[idx].data();
      const size_t bytes =
        spv[idx].empty() ? kGraphicsShaders[idx].bytes : spv[idx].size() * 4;
      VkShaderModuleCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = bytes,
        .pCode = code,
      };
      VkShaderModule created = VK_NULL_HANDLE;
      vkCreateShaderModule(device, &info, nullptr, &created);
      return created;
    };
    VkShaderModule vert = module(kMeshVert);
    VkShaderModule frag = module(hasRayQuery ? kMeshRtFrag : kMeshFrag);
    VkShaderModule glassFrag = module(hasRayQuery ? kGlassRtFrag : kGlassFrag);
    VkShaderModule screenVert = module(kFullscreenVert);
    VkShaderModule copyFrag = module(kCopyFrag);
    VkShaderModule overlayVert = module(kOverlayVert);
    VkShaderModule overlayFrag = module(kOverlayFrag);
    VkShaderModule bloomDownFrag = module(kBloomDownFrag);
    VkShaderModule bloomUpFrag = module(kBloomUpFrag);
    VkShaderModule tonemapFrag = module(kTonemapFrag);
    VkShaderModule shadowVert = module(kShadowVert);
    VkShaderModule shadowFrag = module(kShadowFrag);
    if (!vert || !frag || !glassFrag || !screenVert || !copyFrag ||
        !overlayVert || !overlayFrag || !bloomDownFrag || !bloomUpFrag ||
        !tonemapFrag || !shadowVert || !shadowFrag) {
      for (VkShaderModule m : {vert, frag, glassFrag, screenVert, copyFrag,
                               overlayVert, overlayFrag, bloomDownFrag,
                               bloomUpFrag, tonemapFrag, shadowVert,
                               shadowFrag}) {
        if (m) vkDestroyShaderModule(device, m, nullptr);
      }
      say(error, cap, "vkCreateShaderModule failed");
      return false;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
      {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = vert,
        .pName = "main",
      },
      {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
        .module = frag,
        .pName = "main",
      },
    };
    VkVertexInputBindingDescription vertexBinding{
      .binding = 0,
      .stride = sizeof(LFVertex),
      .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkVertexInputAttributeDescription vertexAttributes[3] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFVertex, position))},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFVertex, normal))},
      {2, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(LFVertex, uv))},
    };
    VkPipelineVertexInputStateCreateInfo vertexInput{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &vertexBinding,
      .vertexAttributeDescriptionCount = 3,
      .pVertexAttributeDescriptions = vertexAttributes,
    };
    VkPipelineInputAssemblyStateCreateInfo assembly{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo viewport{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo raster{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_BACK_BIT,
      // Counter-clockwise from outside, as meshes are wound. The
      // projection's Y flip puts the picture upright in Vulkan's y-down
      // framebuffer, and the winding as seen stays counter-clockwise.
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo multisample{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = samples,
    };
    VkPipelineDepthStencilStateCreateInfo depthState{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = VK_TRUE,
      .depthWriteEnable = VK_TRUE,
      .depthCompareOp = VK_COMPARE_OP_LESS,
    };
    VkPipelineColorBlendAttachmentState blendAttachment{
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    // Over what is there, in sRGB like the compositor; preserves compositable
    // alpha when the target was cleared transparent (clear.a = 0).
    VkPipelineColorBlendAttachmentState overAttachment{
      .blendEnable = VK_TRUE,
      .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
      .colorBlendOp = VK_BLEND_OP_ADD,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
      .alphaBlendOp = VK_BLEND_OP_ADD,
      .colorWriteMask = blendAttachment.colorWriteMask,
    };
    VkPipelineColorBlendStateCreateInfo over{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &overAttachment,
    };
    // Tested against what is opaque, never hiding what is behind it.
    VkPipelineDepthStencilStateCreateInfo seeThroughDepth{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = VK_TRUE,
      .depthWriteEnable = VK_FALSE,
      .depthCompareOp = VK_COMPARE_OP_LESS,
    };
    VkPipelineColorBlendStateCreateInfo blend{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &blendAttachment,
    };
    VkDynamicState dynamics[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                 VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2,
      .pDynamicStates = dynamics,
    };
    VkGraphicsPipelineCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vertexInput,
      .pInputAssemblyState = &assembly,
      .pViewportState = &viewport,
      .pRasterizationState = &raster,
      .pMultisampleState = &multisample,
      .pDepthStencilState = &depthState,
      .pColorBlendState = &blend,
      .pDynamicState = &dynamic,
      .layout = layout,
      .renderPass = pass,
    };
    // Glass: the mesh's vertices, its own fragment shader, which writes the
    // whole colour itself — no blending — over the opaque depth.
    VkPipelineShaderStageCreateInfo glassStages[2] = {stages[0], stages[1]};
    glassStages[1].module = glassFrag;
    // The copy: no vertices, no depth, both faces of its one triangle.
    VkPipelineShaderStageCreateInfo copyStages[2] = {stages[0], stages[1]};
    copyStages[0].module = screenVert;
    copyStages[1].module = copyFrag;
    VkPipelineVertexInputStateCreateInfo noVertices{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineRasterizationStateCreateInfo bothFaces = raster;
    bothFaces.cullMode = VK_CULL_MODE_NONE;
    VkPipelineDepthStencilStateCreateInfo noDepth{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
    };

    // Overlays (transform gizmos): unlit position + RGBA, alpha-blended, no
    // depth test, both faces, line list (2px when wideLines is supported) and
    // triangle list.
    VkPipelineShaderStageCreateInfo overlayStages[2] = {stages[0], stages[1]};
    overlayStages[0].module = overlayVert;
    overlayStages[1].module = overlayFrag;
    VkVertexInputBindingDescription overlayBinding{
      .binding = 0,
      .stride = sizeof(LFOverlayVertex),
      .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkVertexInputAttributeDescription overlayAttributes[2] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(LFOverlayVertex, position))},
      {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, uint32_t(offsetof(LFOverlayVertex, color))},
    };
    VkPipelineVertexInputStateCreateInfo overlayVertexInput{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &overlayBinding,
      .vertexAttributeDescriptionCount = 2,
      .pVertexAttributeDescriptions = overlayAttributes,
    };
    VkPipelineInputAssemblyStateCreateInfo lineAssembly{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
    };
    VkPipelineRasterizationStateCreateInfo lineRaster = bothFaces;
    lineRaster.lineWidth = wideLines ? 2.5f : 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample1x{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState additiveAttachment{
      .blendEnable = VK_TRUE,
      .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .colorBlendOp = VK_BLEND_OP_ADD,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .alphaBlendOp = VK_BLEND_OP_ADD,
      .colorWriteMask = blendAttachment.colorWriteMask,
    };
    VkPipelineColorBlendStateCreateInfo additive{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &additiveAttachment,
    };
    VkPipelineShaderStageCreateInfo bloomDownStages[2] = {stages[0], stages[1]};
    bloomDownStages[0].module = screenVert;
    bloomDownStages[1].module = bloomDownFrag;
    VkPipelineShaderStageCreateInfo bloomUpStages[2] = {stages[0], stages[1]};
    bloomUpStages[0].module = screenVert;
    bloomUpStages[1].module = bloomUpFrag;
    VkPipelineShaderStageCreateInfo tonemapStages[2] = {stages[0], stages[1]};
    tonemapStages[0].module = screenVert;
    tonemapStages[1].module = tonemapFrag;
    VkPipelineShaderStageCreateInfo shadowStages[2] = {stages[0], stages[1]};
    shadowStages[0].module = shadowVert;
    shadowStages[1].module = shadowFrag;
    VkPipelineRasterizationStateCreateInfo shadowRaster = bothFaces;
    shadowRaster.depthBiasEnable = VK_TRUE;
    shadowRaster.depthBiasConstantFactor = 1.5f;
    shadowRaster.depthBiasSlopeFactor = 2.0f;
    VkPipelineColorBlendStateCreateInfo noColorBlend{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 0,
    };

    VkGraphicsPipelineCreateInfo infos[kGraphicsPipelines] = {
      info, info, info, info, info, info, info, info, info, info, info,
    };
    infos[1].pDepthStencilState = &seeThroughDepth;
    infos[1].pColorBlendState = &over;
    infos[2].pStages = glassStages;
    infos[2].pDepthStencilState = &seeThroughDepth;
    infos[3].pStages = copyStages;
    infos[3].pVertexInputState = &noVertices;
    infos[3].pRasterizationState = &bothFaces;
    infos[3].pDepthStencilState = &noDepth;
    // Overlays draw in `compositePass` (single-sample sRGB, after tonemapping).
    infos[4].pStages = overlayStages;
    infos[4].pVertexInputState = &overlayVertexInput;
    infos[4].pInputAssemblyState = &lineAssembly;
    infos[4].pRasterizationState = &lineRaster;
    infos[4].pMultisampleState = &multisample1x;
    infos[4].pDepthStencilState = &noDepth;
    infos[4].pColorBlendState = &over;
    infos[4].renderPass = compositePass;
    infos[5].pStages = overlayStages;
    infos[5].pVertexInputState = &overlayVertexInput;
    infos[5].pRasterizationState = &bothFaces;
    infos[5].pMultisampleState = &multisample1x;
    infos[5].pDepthStencilState = &noDepth;
    infos[5].pColorBlendState = &over;
    infos[5].renderPass = compositePass;
    // Bloom downsample (single-sample HDR).
    infos[6].pStages = bloomDownStages;
    infos[6].pVertexInputState = &noVertices;
    infos[6].pRasterizationState = &bothFaces;
    infos[6].pMultisampleState = &multisample1x;
    infos[6].pDepthStencilState = &noDepth;
    infos[6].layout = bloomLayout;
    infos[6].renderPass = bloomDownPass;
    // Bloom upsample (single-sample HDR, additive).
    infos[7] = infos[6];
    infos[7].pStages = bloomUpStages;
    infos[7].pColorBlendState = &additive;
    infos[7].renderPass = bloomUpPass;
    // Final AgX tonemap + bloom composite (single-sample sRGB).
    infos[8] = infos[6];
    infos[8].pStages = tonemapStages;
    infos[8].layout = tonemapLayout;
    infos[8].renderPass = compositePass;
    // Omnidirectional point-light shadow cubemap pass (depth-only, 1x).
    infos[9].pStages = shadowStages;
    infos[9].pRasterizationState = &shadowRaster;
    infos[9].pMultisampleState = &multisample1x;
    infos[9].pColorBlendState = &noColorBlend;
    infos[9].renderPass = shadowPass;
    // Wireframe (debug view): the mesh's own shaders, which answer with the
    // line's colour while `debug.y` is set. Both faces, so the far side of
    // the wax shows through where nothing opaque hides it; the bias pulls
    // the edges in front of the faces they bound, or half would z-fight.
    VkPipelineRasterizationStateCreateInfo wireRaster = bothFaces;
    wireRaster.polygonMode = VK_POLYGON_MODE_LINE;
    wireRaster.depthBiasEnable = VK_TRUE;
    wireRaster.depthBiasConstantFactor = -2.0f;
    wireRaster.depthBiasSlopeFactor = -1.5f;
    VkPipelineDepthStencilStateCreateInfo wireDepth = seeThroughDepth;
    wireDepth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    infos[10].pRasterizationState = &wireRaster;
    infos[10].pDepthStencilState = &wireDepth;
    infos[10].pColorBlendState = &over;
    const uint32_t count = lineFill ? kGraphicsPipelines : kGraphicsPipelines - 1;

    const VkResult result = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, count,
                                                      infos, nullptr, made);
    for (VkShaderModule m : {vert, frag, glassFrag, screenVert, copyFrag,
                             overlayVert, overlayFrag, bloomDownFrag,
                             bloomUpFrag, tonemapFrag, shadowVert,
                             shadowFrag}) {
      vkDestroyShaderModule(device, m, nullptr);
    }
    if (result != VK_SUCCESS) {
      say(error, cap, "vkCreateGraphicsPipelines failed");
      return false;
    }
    return true;
  }

  bool createComputePipeline(const uint32_t *code, size_t bytes, VkPipeline &out) {
    VkShaderModuleCreateInfo moduleInfo{
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = bytes,
      .pCode = code,
    };
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &moduleInfo, nullptr, &module) != VK_SUCCESS) {
      return false;
    }
    VkComputePipelineCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
        .module = module,
        .pName = "main",
      },
      .layout = volumeLayout,
    };
    const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info,
                                             nullptr, &out) == VK_SUCCESS;
    vkDestroyShaderModule(device, module, nullptr);
    return ok;
  }

  bool createVolumePipelines(char *error, size_t cap) {
    constexpr uint32_t kBindings = 18;
    VkDescriptorSetLayoutBinding bindings[kBindings];
    for (uint32_t i = 0; i < kBindings; ++i) {
      bindings[i] = VkDescriptorSetLayoutBinding{
        .binding = i,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      };
    }
    VkDescriptorSetLayoutCreateInfo setInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = kBindings,
      .pBindings = bindings,
    };
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                  kBindings * kMaxVolumes};
    VkDescriptorPoolCreateInfo poolInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
      .maxSets = kMaxVolumes,
      .poolSizeCount = 1,
      .pPoolSizes = &poolSize,
    };
    VkPushConstantRange range{
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
      .offset = 0,
      .size = sizeof(VolumePush),
    };
    if (vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &volumeSetLayout) != VK_SUCCESS ||
        vkCreateDescriptorPool(device, &poolInfo, nullptr, &volumePool) != VK_SUCCESS) {
      say(error, cap, "volume descriptors failed");
      return false;
    }
    VkPipelineLayoutCreateInfo layoutInfo{
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &volumeSetLayout,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
    };
    if (vkCreatePipelineLayout(device, &layoutInfo, nullptr, &volumeLayout) != VK_SUCCESS) {
      say(error, cap, "volume pipeline layout failed");
      return false;
    }
    for (const ComputeShaderDesc &desc : computeShaders()) {
      if (!createComputePipeline(desc.code, desc.bytes, this->*desc.pipeline)) {
        say(error, cap, "volume compute pipeline failed (%s)", desc.file);
        return false;
      }
    }
    return true;
  }

  // ─── Shader hot reload (inotify) ───────────────────────────────────────

  bool watchShaders(const char *dir) {
    if (inotifyFd >= 0) {
      close(inotifyFd);
      inotifyFd = -1;
      shaderWatch = -1;
    }
    shaderDir.clear();
    if (!dir || dir[0] == '\0') return false;
    struct stat st{};
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return false;
    constexpr uint32_t kMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE;
    int wd = inotify_add_watch(fd, dir, kMask);
    if (wd < 0) {
      close(fd);
      return false;
    }
    inotifyFd = fd;
    shaderWatch = wd;
    shaderDir = dir;
    fprintf(stderr, "LavaForgeRender: watching shaders in %s\n", dir);
    return true;
  }

  int pollShaders() {
    if (inotifyFd < 0 || device == VK_NULL_HANDLE) return 0;
    std::set<std::string> changed;
    alignas(inotify_event) char buf[4096];
    for (;;) {
      ssize_t n = read(inotifyFd, buf, sizeof(buf));
      if (n <= 0) {
        if (n < 0 && errno == EINTR) continue;
        break;
      }
      ssize_t offset = 0;
      while (offset < n) {
        const auto *ev = reinterpret_cast<const inotify_event *>(buf + offset);
        if (ev->len > 0 && ev->name[0] != '\0') {
          changed.emplace(ev->name);
        }
        offset += ssize_t(sizeof(inotify_event) + ev->len);
      }
    }
    if (changed.empty()) return 0;
    // Includes: whatever includes a changed file is changed too.
    if (changed.count("rt_shadow.glsl")) {
      changed.emplace("mesh_rt.frag");
      changed.emplace("shadow_rt.frag");
      changed.emplace("glass_rt.frag");
    }
    if (changed.count("glass_body.glsl")) {
      changed.emplace("glass.frag");
      changed.emplace("glass_rt.frag");
    }

    int reloaded = 0;

    // 1. Graphics shaders (7 stages -> 6 pipelines, swapped atomically).
    bool anyGraphics = false;
    for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
      if (changed.count(kGraphicsShaders[i].file)) {
        anyGraphics = true;
        break;
      }
    }
    if (anyGraphics) {
      std::vector<uint32_t> candidate[kGraphicsShaderCount];
      for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
        candidate[i] = graphicsSpv[i];
      }
      bool compiledAll = true;
      for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
        if (!changed.count(kGraphicsShaders[i].file)) continue;
        std::string err;
        const std::string path = shaderDir + "/" + kGraphicsShaders[i].file;
        if (!compileShaderToSpv(path, candidate[i], err)) {
          fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                  kGraphicsShaders[i].file, err.c_str());
          compiledAll = false;
        }
      }
      if (compiledAll) {
        VkPipeline made[kGraphicsPipelines] = {};
        char err[256] = {};
        if (buildGraphicsPipelines(candidate, made, err, sizeof(err))) {
          vkDeviceWaitIdle(device);
          for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
            graphicsSpv[i] = std::move(candidate[i]);
          }
          for (VkPipeline p : {pipeline, blendPipeline, glassPipeline,
                               copyPipeline, linePipeline, overlayTriPipeline,
                               bloomDownPipeline, bloomUpPipeline,
                               tonemapPipeline, shadowPipeline, wirePipeline}) {
            if (p) vkDestroyPipeline(device, p, nullptr);
          }
          pipeline = made[0];
          blendPipeline = made[1];
          glassPipeline = made[2];
          copyPipeline = made[3];
          linePipeline = made[4];
          overlayTriPipeline = made[5];
          bloomDownPipeline = made[6];
          bloomUpPipeline = made[7];
          tonemapPipeline = made[8];
          shadowPipeline = made[9];
          wirePipeline = made[10];
          reloaded += 10;
          fprintf(stderr, "LavaForgeRender: hot-reloaded graphics pipelines\n");
        } else {
          fprintf(stderr, "LavaForgeRender: graphics pipeline rebuild failed: %s\n",
                  err);
        }
      }
    }

    // 1b. The shadow denoiser's passes: their own fragment shaders, and the
    //     vertex shaders they share with the scene (already reloaded above).
    static constexpr const char *kShadowFiles[3] = {
      "shadow_rt.frag", "shadow_temporal.frag", "shadow_filter.frag"};
    bool anyShadow = changed.count("mesh.vert") || changed.count("fullscreen.vert");
    for (const char *file : kShadowFiles) anyShadow = anyShadow || changed.count(file);
    if (anyShadow && shadowVisPipeline) {
      std::vector<uint32_t> candidate[3] = {shadowSpv[0], shadowSpv[1], shadowSpv[2]};
      bool compiledAll = true;
      for (size_t i = 0; i < 3; ++i) {
        if (!changed.count(kShadowFiles[i])) continue;
        std::string err;
        if (!compileShaderToSpv(shaderDir + "/" + kShadowFiles[i], candidate[i], err)) {
          fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                  kShadowFiles[i], err.c_str());
          compiledAll = false;
        }
      }
      VkPipeline made[3] = {};
      char err[256] = {};
      if (compiledAll && buildShadowPipelines(graphicsSpv, candidate, made, err, sizeof err)) {
        vkDeviceWaitIdle(device);
        for (size_t i = 0; i < 3; ++i) shadowSpv[i] = std::move(candidate[i]);
        for (VkPipeline p : {shadowVisPipeline, shadowTemporalPipeline, shadowFilterPipeline}) {
          vkDestroyPipeline(device, p, nullptr);
        }
        shadowVisPipeline = made[0];
        shadowTemporalPipeline = made[1];
        shadowFilterPipeline = made[2];
        reloaded += 3;
        fprintf(stderr, "LavaForgeRender: hot-reloaded shadow denoise pipelines\n");
      } else if (compiledAll) {
        fprintf(stderr, "LavaForgeRender: shadow denoise rebuild failed: %s\n", err);
      }
    }

    // 2. Compute shaders (volume_common.glsl triggers an atomic rebuild of all
    //    19 compute passes; a single .comp file rebuilds just that pass).
    const auto &computes = computeShaders();
    if (changed.count("volume_common.glsl")) {
      std::vector<VkPipeline> made(computes.size(), VK_NULL_HANDLE);
      bool allOk = true;
      for (size_t i = 0; i < computes.size(); ++i) {
        std::vector<uint32_t> spv;
        std::string err;
        const std::string path = shaderDir + "/" + computes[i].file;
        if (!compileShaderToSpv(path, spv, err)) {
          fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                  computes[i].file, err.c_str());
          allOk = false;
          break;
        }
        if (!createComputePipeline(spv.data(), spv.size() * 4, made[i])) {
          fprintf(stderr, "LavaForgeRender: compute pipeline rebuild failed (%s)\n",
                  computes[i].file);
          allOk = false;
          break;
        }
      }
      if (allOk) {
        vkDeviceWaitIdle(device);
        for (size_t i = 0; i < computes.size(); ++i) {
          VkPipeline &slot = this->*computes[i].pipeline;
          if (slot) vkDestroyPipeline(device, slot, nullptr);
          slot = made[i];
        }
        reloaded += int(computes.size());
        fprintf(stderr,
                "LavaForgeRender: hot-reloaded volume_common.glsl (%zu compute pipelines)\n",
                computes.size());
      } else {
        for (VkPipeline p : made) {
          if (p) vkDestroyPipeline(device, p, nullptr);
        }
      }
    } else {
      for (const ComputeShaderDesc &desc : computes) {
        if (!changed.count(desc.file)) continue;
        std::vector<uint32_t> spv;
        std::string err;
        const std::string path = shaderDir + "/" + desc.file;
        if (!compileShaderToSpv(path, spv, err)) {
          fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                  desc.file, err.c_str());
          continue;
        }
        VkPipeline made = VK_NULL_HANDLE;
        if (!createComputePipeline(spv.data(), spv.size() * 4, made)) {
          fprintf(stderr, "LavaForgeRender: compute pipeline rebuild failed (%s)\n",
                  desc.file);
          continue;
        }
        vkDeviceWaitIdle(device);
        VkPipeline &slot = this->*desc.pipeline;
        if (slot) vkDestroyPipeline(device, slot, nullptr);
        slot = made;
        reloaded += 1;
        fprintf(stderr, "LavaForgeRender: hot-reloaded %s\n", desc.file);
      }
    }

    return reloaded;
  }

  // ─── Volumes ───────────────────────────────────────────────────────────

  bool makeVolume(Volume &v, char *error, size_t cap) {
    const auto local = [&](Allocation &out, VkDeviceSize size, VkBufferUsageFlags usage) {
      return allocate(out, size, usage | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    };
    const VkDeviceSize nCells = VkDeviceSize(v.cells());
    // The surface is also a BLAS's input on RT GPUs.
    const VkBufferUsageFlags rtInput =
      hasRayQuery ? VkBufferUsageFlags(
                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR)
                  : 0;
    if (!local(v.particles, VkDeviceSize(v.particleCount()) * 8 * sizeof(float), 0) ||
        !local(v.field, VkDeviceSize(v.points()) * sizeof(float), 0) ||
        !local(v.vertices, nCells * sizeof(LFVertex),
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | rtInput) ||
        !local(v.indices, VkDeviceSize(v.indexCapacity()) * sizeof(uint32_t),
               VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 rtInput) ||
        !local(v.command, sizeof(VkDrawIndexedIndirectCommand),
               VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        (hasRayQuery &&
         !allocateShared(v.countReadback, sizeof(uint32_t),
                         VK_BUFFER_USAGE_TRANSFER_DST_BIT)) ||
        !local(v.accum, nCells * 5 * sizeof(int32_t), 0) ||
        !local(v.vel, nCells * 4 * sizeof(float), 0) ||
        !local(v.velOld, nCells * 4 * sizeof(float), 0) ||
        !local(v.density, nCells * sizeof(float), 0) ||
        !local(v.densityTmp, nCells * sizeof(float), 0) ||
        !local(v.pressure, nCells * sizeof(float), 0) ||
        !local(v.pressureTmp, nCells * sizeof(float), 0) ||
        !local(v.binCount, nCells * sizeof(uint32_t), 0) ||
        !local(v.binItems, nCells * kBinCapacity * sizeof(uint32_t), 0) ||
        !local(v.lambda, VkDeviceSize(v.particleCount()) * 2 * sizeof(float), 0) ||
        !local(v.delta, VkDeviceSize(v.particleCount()) * 4 * sizeof(float), 0) ||
        !local(v.accel, VkDeviceSize(v.particleCount()) * 4 * sizeof(float), 0) ||
        !local(v.blobs, LF_MAX_BLOBS * sizeof(LFBlob), VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
      say(error, cap, "a %ux%ux%u fluid volume's buffers failed", v.res[0], v.res[1], v.res[2]);
      return false;
    }
    if (v.countReadback.mapped) *static_cast<uint32_t *>(v.countReadback.mapped) = 0;
    VkDescriptorSetAllocateInfo alloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = volumePool,
      .descriptorSetCount = 1,
      .pSetLayouts = &volumeSetLayout,
    };
    if (vkAllocateDescriptorSets(device, &alloc, &v.set) != VK_SUCCESS) {
      v.set = VK_NULL_HANDLE;
      say(error, cap, "no descriptor set left for another volume");
      return false;
    }
    constexpr uint32_t kBindings = 18;
    const Allocation *buffers[kBindings] = {
      &v.particles, &v.field, &v.vertices, &v.indices, &v.command, &v.accum,
      &v.vel, &v.velOld, &v.density, &v.densityTmp, &v.pressure, &v.pressureTmp,
      &v.binCount, &v.binItems, &v.lambda, &v.delta, &v.accel, &v.blobs,
    };
    VkDescriptorBufferInfo infos[kBindings];
    VkWriteDescriptorSet writes[kBindings];
    for (uint32_t i = 0; i < kBindings; ++i) {
      infos[i] = {buffers[i]->buffer, 0, VK_WHOLE_SIZE};
      writes[i] = VkWriteDescriptorSet{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = v.set,
        .dstBinding = i,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &infos[i],
      };
    }
    vkUpdateDescriptorSets(device, kBindings, writes, 0, nullptr);
    return true;
  }

  /// Sizes this frame's wax BLAS from the last index count read back, grows
  /// its buffers if that needs more, and zeroes the indices it will read.
  void planVolumeBlas(VkCommandBuffer cmd, Volume &v) {
    const uint32_t capacity = v.indexCapacity() / 3;
    const uint32_t counted =
      v.countReadback.mapped ? *static_cast<const uint32_t *>(v.countReadback.mapped) / 3 : 0;
    // A margin, so a surface that grew since the count was taken is still
    // all in; what falls past it is missing from the shadows for a frame.
    const uint32_t want = std::min(capacity, counted + counted / 4 + 4096);
    if (want > v.blasCapacity) {
      vkDeviceWaitIdle(device);  // rare: growth only, and older frames use it
      if (v.blas && destroyAS) destroyAS(device, v.blas, nullptr);
      v.blas = VK_NULL_HANDLE;
      v.blasAddress = 0;
      release(v.blasBuffer);
      release(v.blasScratch);
      const uint32_t grown = std::min(capacity, want + want / 2);
      VkAccelerationStructureGeometryKHR geom = volumeGeometry(v);
      VkAccelerationStructureBuildGeometryInfoKHR info = volumeBuildInfo(geom);
      VkAccelerationStructureBuildSizesInfoKHR sizes{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR,
      };
      getASBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info,
                      &grown, &sizes);
      VkAccelerationStructureCreateInfoKHR createInfo{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .size = sizes.accelerationStructureSize,
        .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      };
      const bool ok =
        allocate(v.blasBuffer, sizes.accelerationStructureSize,
                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
        allocate(v.blasScratch, sizes.buildScratchSize + scratchAlign,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
        (createInfo.buffer = v.blasBuffer.buffer,
         createAS(device, &createInfo, nullptr, &v.blas) == VK_SUCCESS);
      if (!ok) {
        release(v.blasBuffer);
        release(v.blasScratch);
        v.blas = VK_NULL_HANDLE;
        v.blasCapacity = 0;
        v.blasTriangles = 0;
        return;
      }
      VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
        .accelerationStructure = v.blas,
      };
      v.blasAddress = getASAddress(device, &addrInfo);
      v.blasCapacity = grown;
    }
    v.blasTriangles = want;
    vkCmdFillBuffer(cmd, v.indices.buffer, 0, VkDeviceSize(want) * 3 * sizeof(uint32_t), 0);
  }

  VkAccelerationStructureGeometryKHR volumeGeometry(const Volume &v) const {
    VkAccelerationStructureGeometryTrianglesDataKHR triangles{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
      .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT,
      .vertexData = {.deviceAddress = bufferAddress(v.vertices.buffer)},
      .vertexStride = sizeof(LFVertex),
      .maxVertex = v.cells() - 1,
      .indexType = VK_INDEX_TYPE_UINT32,
      .indexData = {.deviceAddress = bufferAddress(v.indices.buffer)},
    };
    return VkAccelerationStructureGeometryKHR{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
      .geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR,
      .geometry = {.triangles = triangles},
    };
  }

  static VkAccelerationStructureBuildGeometryInfoKHR volumeBuildInfo(
      const VkAccelerationStructureGeometryKHR &geom) {
    return VkAccelerationStructureBuildGeometryInfoKHR{
      .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
      .type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
      .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
      .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
      .geometryCount = 1,
      .pGeometries = &geom,
    };
  }

  /// Rebuilds the wax BLAS over this frame's surface, and copies the index
  /// count the quad pass wrote back for the next frame's sizing.
  void buildVolumeBlas(VkCommandBuffer cmd, Volume &v) {
    if (v.countReadback.buffer) {
      VkBufferCopy copy{offsetof(VkDrawIndexedIndirectCommand, indexCount), 0,
                        sizeof(uint32_t)};
      vkCmdCopyBuffer(cmd, v.command.buffer, v.countReadback.buffer, 1, &copy);
    }
    if (!v.blas || v.blasTriangles == 0) return;
    VkAccelerationStructureGeometryKHR geom = volumeGeometry(v);
    VkAccelerationStructureBuildGeometryInfoKHR info = volumeBuildInfo(geom);
    info.dstAccelerationStructure = v.blas;
    info.scratchData.deviceAddress = alignUp(bufferAddress(v.blasScratch.buffer), scratchAlign);
    VkAccelerationStructureBuildRangeInfoKHR range{.primitiveCount = v.blasTriangles};
    const VkAccelerationStructureBuildRangeInfoKHR *pRange = &range;
    cmdBuildAS(cmd, 1, &info, &pRange);
  }

  void releaseVolume(Volume &v) {
    if (v.blas && destroyAS) destroyAS(device, v.blas, nullptr);
    v.blas = VK_NULL_HANDLE;
    v.blasAddress = 0;
    v.blasCapacity = 0;
    v.blasTriangles = 0;
    for (Allocation *a : {&v.blasBuffer, &v.blasScratch, &v.countReadback}) release(*a);
    for (Allocation *a : {&v.particles, &v.field, &v.vertices, &v.indices, &v.command,
                          &v.accum, &v.vel, &v.velOld, &v.density, &v.densityTmp,
                          &v.pressure, &v.pressureTmp, &v.binCount, &v.binItems,
                          &v.lambda, &v.delta, &v.accel, &v.blobs}) {
      release(*a);
    }
    if (v.set) vkFreeDescriptorSets(device, volumePool, 1, &v.set);
    v.set = VK_NULL_HANDLE;
  }

  /// Steps the GPU FLIP/PIC fluid simulation for `v` and extracts its
  /// surface-nets mesh before the render pass.
  void recordVolume(VkCommandBuffer cmd, Volume &v, const LFVolume &in,
                    uint32_t row) {
    const VkDrawIndexedIndirectCommand start{
      .indexCount = 0, .instanceCount = 1, .firstIndex = 0, .vertexOffset = 0,
      .firstInstance = row,
    };
    vkCmdUpdateBuffer(cmd, v.command.buffer, 0, sizeof start, &start);
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    const uint32_t steps = in.dt > 0.0f ? std::clamp(in.fluid.steps, 1u, 8u) : 1u;
    const float subDt = in.dt > 0.0f ? in.dt : 0.0f;

    VolumePush push{};
    std::memcpy(push.boxMin, in.box_min, 3 * sizeof(float));
    std::memcpy(push.boxMax, in.box_max, 3 * sizeof(float));
    push.boxMin[3] = in.threshold;
    push.boxMax[3] = subDt;
    push.res[0] = v.res[0];
    push.res[1] = v.res[1];
    push.res[2] = v.res[2];
    push.res[3] = v.particleCount();
    push.params[0] = 0;
    push.params[1] = v.frameCounter;
    push.fluid0[0] = in.fluid.heater_power;
    push.fluid0[1] = in.fluid.glass_cooling;
    push.fluid0[2] = in.fluid.room_temp;
    push.fluid0[3] = in.fluid.buoyancy;
    push.fluid1[0] = in.fluid.crossover_temp;
    push.fluid1[1] = in.fluid.surface_tension;
    push.fluid1[2] = in.fluid.hot_wax_drag;
    push.fluid1[3] = in.fluid.viscosity_sensitivity;
    push.fluid2[0] = in.fluid.liquid_drag;
    push.fluid2[1] = in.fluid.wax_heat_diffusion;
    push.fluid2[2] = in.fluid.cohesion;
    push.fluid2[3] = 0.0f;

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeLayout, 0, 1,
                            &v.set, 0, nullptr);
    auto pushNow = [&](uint32_t passParam) {
      push.params[0] = passParam;
      push.params[1] = v.frameCounter;
      vkCmdPushConstants(cmd, volumeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                         sizeof push, &push);
    };
    auto computeBarrier = [&]() {
      barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    };

    const auto groups = [](uint32_t n) { return (n + 3) / 4; };
    const uint32_t cx = groups(v.res[0]), cy = groups(v.res[1]), cz = groups(v.res[2]);
    const uint32_t px = groups(v.res[0] + 1), py = groups(v.res[1] + 1), pz = groups(v.res[2] + 1);
    const uint32_t pGroups = (v.particleCount() + 127) / 128;
    const uint32_t cellGroups = (v.cells() + 127) / 128;

    // The lamp model (LavaLampModel): its metaballs make the surface, and
    // there is nothing to simulate here.
    if (in.blob_count > 0 && in.blobs != nullptr) {
      const uint32_t count = std::min<uint32_t>(in.blob_count, LF_MAX_BLOBS);
      vkCmdUpdateBuffer(cmd, v.blobs.buffer, 0, count * sizeof(LFBlob), in.blobs);
      barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      push.params[2] = count;
      pushNow(0);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeBlobs);
      vkCmdDispatch(cmd, px, py, pz);
      computeBarrier();
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeCells);
      vkCmdDispatch(cmd, cx, cy, cz);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeQuads);
      vkCmdDispatch(cmd, px, py, pz);
      return;
    }

    pushNow(0);
    if (!v.initialized || in.reset != 0) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidInit);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();
      v.initialized = true;
    }

    auto scatterAndSmooth = [&]() {
      pushNow(0);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidClear);
      vkCmdDispatch(cmd, cx, cy, cz);
      computeBarrier();
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidP2G);
      vkCmdDispatch(cmd, pGroups, 1, 1);
      computeBarrier();
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidNormalize);
      vkCmdDispatch(cmd, cx, cy, cz);
      computeBarrier();
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidSmooth);
      pushNow(0);
      vkCmdDispatch(cmd, cx, cy, cz);
      computeBarrier();
      pushNow(1);
      vkCmdDispatch(cmd, cx, cy, cz);
      computeBarrier();
    };

    if (in.dt > 0.0f) {
      for (uint32_t step = 0; step < steps; ++step) {
        ++v.frameCounter;
        scatterAndSmooth();

        pushNow(0);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidForces);
        vkCmdDispatch(cmd, cx, cy, cz);
        computeBarrier();

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPressure);
        // Jacobi carries pressure about a cell an iteration, so a finer grid
        // needs more of them to settle the same distance: 16 at 72 cells tall.
        const uint32_t pressureIterations = std::clamp(v.res[1] * 16 / 72, 16u, 64u);
        for (uint32_t k = 0; k < pressureIterations; ++k) {
          pushNow(k & 1u);
          vkCmdDispatch(cmd, cx, cy, cz);
          computeBarrier();
        }

        pushNow(0);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidProject);
        vkCmdDispatch(cmd, cx, cy, cz);
        computeBarrier();

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidG2P);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();

        // Wax as a fluid of its own: the particles are moved toward their
        // rest density (shaders/fluid_pbf_*). Binned once per step; within
        // the iterations particles move a fraction of a cell, which the
        // 3x3x3 search absorbs.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidBin);
        pushNow(0);
        vkCmdDispatch(cmd, cellGroups, 1, 1);
        computeBarrier();
        pushNow(1);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
        pushNow(0);
        constexpr uint32_t kDensityIterations = 3;
        for (uint32_t k = 0; k < kDensityIterations; ++k) {
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfLambda);
          vkCmdDispatch(cmd, pGroups, 1, 1);
          computeBarrier();
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfDelta);
          vkCmdDispatch(cmd, pGroups, 1, 1);
          computeBarrier();
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfApply);
          vkCmdDispatch(cmd, pGroups, 1, 1);
          computeBarrier();
        }

        // Surface tension between the particles (shaders/fluid_st_*), from
        // the densities the last lambda pass measured.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidStNormal);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidStForce);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
        pushNow(1);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fluidPbfApply);
        vkCmdDispatch(cmd, pGroups, 1, 1);
        computeBarrier();
        pushNow(0);
      }
    } else {
      scatterAndSmooth();
    }

    // 4. Extract smooth surface-nets mesh from the smoothed density field.
    pushNow(0);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeField);
    vkCmdDispatch(cmd, px, py, pz);
    computeBarrier();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeCells);
    vkCmdDispatch(cmd, cx, cy, cz);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, volumeQuads);
    vkCmdDispatch(cmd, px, py, pz);
  }

  static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags srcStage,
                      VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                      VkAccessFlags dstAccess) {
    VkMemoryBarrier memory{
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = srcAccess,
      .dstAccessMask = dstAccess,
    };
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &memory, 0, nullptr, 0, nullptr);
  }

  // ─── Buffers ───────────────────────────────────────────────────────────

  bool createDepth(RenderTarget &t, char *error, size_t cap) {
    VkImageCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kDepthFormat,
      .extent = {t.width, t.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (vmaCreateImage(allocator, &info, &allocInfo, &t.depth, &t.depthAlloc,
                       nullptr) != VK_SUCCESS) {
      say(error, cap, "depth image failed");
      return false;
    }
    VkImageViewCreateInfo viewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = t.depth,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kDepthFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(device, &viewInfo, nullptr, &t.depthView) !=
        VK_SUCCESS) {
      say(error, cap, "depth view failed");
      return false;
    }
    return createScene(t, error, cap);
  }

  /// The scene pass's HDR picture, resolved HDR target, and 5-level bloom mip
  /// pyramid. Recreated on every target resize.
  bool createScene(RenderTarget &t, char *error, size_t cap) {
    VkImageCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kHdrFormat,
      .extent = {t.width, t.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (vmaCreateImage(allocator, &info, &allocInfo, &t.scene, &t.sceneAlloc,
                       nullptr) != VK_SUCCESS) {
      say(error, cap, "scene image failed");
      return false;
    }
    VkImageViewCreateInfo viewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = t.scene,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = kHdrFormat,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(device, &viewInfo, nullptr, &t.sceneView) != VK_SUCCESS) {
      say(error, cap, "scene view failed");
      return false;
    }
    if (vmaCreateImage(allocator, &info, &allocInfo, &t.hdrResolved,
                       &t.hdrResolvedAlloc, nullptr) != VK_SUCCESS) {
      say(error, cap, "HDR resolved image failed");
      return false;
    }
    viewInfo.image = t.hdrResolved;
    if (vkCreateImageView(device, &viewInfo, nullptr, &t.hdrResolvedView) != VK_SUCCESS) {
      say(error, cap, "HDR resolved view failed");
      return false;
    }
    if (hasMsaa()) {
      VkImageCreateInfo msaaInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = kHdrFormat,
        .extent = {t.width, t.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      };
      if (vmaCreateImage(allocator, &msaaInfo, &allocInfo, &t.msaaColor,
                         &t.msaaColorAlloc, nullptr) != VK_SUCCESS) {
        say(error, cap, "MSAA color image failed");
        return false;
      }
      VkImageViewCreateInfo msaaViewInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = t.msaaColor,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = kHdrFormat,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      if (vkCreateImageView(device, &msaaViewInfo, nullptr, &t.msaaColorView) != VK_SUCCESS) {
        say(error, cap, "MSAA color view failed");
        return false;
      }
    }
    VkImageView views[3] = {
      hasMsaa() ? t.msaaColorView : t.sceneView,
      t.depthView,
      t.sceneView,
    };
    VkFramebufferCreateInfo fbInfo{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = hasMsaa() ? 3u : 2u,
      .pAttachments = views,
      .width = t.width,
      .height = t.height,
      .layers = 1,
    };
    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &t.sceneFramebuffer) != VK_SUCCESS) {
      say(error, cap, "scene framebuffer failed");
      return false;
    }
    VkImageView hdrViews[3] = {
      hasMsaa() ? t.msaaColorView : t.hdrResolvedView,
      t.depthView,
      t.hdrResolvedView,
    };
    VkFramebufferCreateInfo hdrFbInfo{
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = presentPass,
      .attachmentCount = hasMsaa() ? 3u : 2u,
      .pAttachments = hdrViews,
      .width = t.width,
      .height = t.height,
      .layers = 1,
    };
    if (vkCreateFramebuffer(device, &hdrFbInfo, nullptr, &t.hdrPresentFramebuffer) != VK_SUCCESS) {
      say(error, cap, "HDR present framebuffer failed");
      return false;
    }

    // 5-level HDR bloom mip chain (half-res down to 1/32).
    VmaAllocationCreateInfo bloomAllocInfo{};
    bloomAllocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    uint32_t bw = t.width, bh = t.height;
    for (uint32_t i = 0; i < kBloomMips; ++i) {
      bw = std::max(1u, bw / 2);
      bh = std::max(1u, bh / 2);
      t.bloomWidth[i] = bw;
      t.bloomHeight[i] = bh;
      VkImageCreateInfo bi = info;
      bi.extent = {bw, bh, 1};
      if (vmaCreateImage(allocator, &bi, &bloomAllocInfo, &t.bloom[i],
                         &t.bloomAlloc[i], nullptr) != VK_SUCCESS) {
        say(error, cap, "bloom image failed");
        return false;
      }
      VkImageViewCreateInfo bvi = viewInfo;
      bvi.image = t.bloom[i];
      if (vkCreateImageView(device, &bvi, nullptr, &t.bloomView[i]) != VK_SUCCESS) {
        say(error, cap, "bloom view failed");
        return false;
      }
      VkFramebufferCreateInfo bfb{
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = bloomDownPass,
        .attachmentCount = 1,
        .pAttachments = &t.bloomView[i],
        .width = bw,
        .height = bh,
        .layers = 1,
      };
      if (vkCreateFramebuffer(device, &bfb, nullptr, &t.bloomFb[i]) != VK_SUCCESS) {
        say(error, cap, "bloom framebuffer failed");
        return false;
      }
    }

    // Update all per-target sampler descriptor sets.
    auto updateSampler = [this](VkDescriptorSet set, uint32_t binding, VkImageView view) {
      VkDescriptorImageInfo img{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet w{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set,
        .dstBinding = binding,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &img,
      };
      vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    };
    updateSampler(t.sceneSet, 0, t.sceneView);
    updateSampler(t.hdrResolvedSet, 0, t.hdrResolvedView);
    for (uint32_t i = 0; i < kBloomMips; ++i) {
      updateSampler(t.bloomSet[i], 0, t.bloomView[i]);
    }
    updateSampler(t.tonemapSet, 0, t.hdrResolvedView);
    updateSampler(t.tonemapSet, 1, t.bloomView[0]);
    if (hasRayQuery && !createShadowTargets(t, error, cap)) return false;

    if (exportViaCopy) {
      VkImageCreateInfo compImgInfo = info;
      compImgInfo.format = kColorFormat;
      compImgInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      if (vmaCreateImage(allocator, &compImgInfo, &allocInfo, &t.composite,
                         &t.compositeAlloc, nullptr) != VK_SUCCESS) {
        say(error, cap, "composite image failed");
        return false;
      }
      VkImageViewCreateInfo compViewInfo = viewInfo;
      compViewInfo.image = t.composite;
      compViewInfo.format = kColorFormat;
      if (vkCreateImageView(device, &compViewInfo, nullptr, &t.compositeView) != VK_SUCCESS) {
        say(error, cap, "composite view failed");
        return false;
      }
      VkFramebufferCreateInfo compFbInfo{
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = compositePass,
        .attachmentCount = 1,
        .pAttachments = &t.compositeView,
        .width = t.width,
        .height = t.height,
        .layers = 1,
      };
      if (vkCreateFramebuffer(device, &compFbInfo, nullptr, &t.compositeFramebuffer) != VK_SUCCESS) {
        say(error, cap, "composite framebuffer failed");
        return false;
      }
    }
    return true;
  }

  bool makeShadowImage(RenderTarget::ShadowImage &img, const RenderTarget &t,
                       VkFormat format, bool depth) {
    VkImageCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = {t.width, t.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = depth ? VkImageUsageFlags(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                     : VkImageUsageFlags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_SAMPLED_BIT),
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(allocator, &info, &allocInfo, &img.image, &img.alloc,
                       nullptr) != VK_SUCCESS) {
      return false;
    }
    VkImageViewCreateInfo viewInfo{
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = img.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                                 : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                           0, 1, 0, 1},
    };
    return vkCreateImageView(device, &viewInfo, nullptr, &img.view) == VK_SUCCESS;
  }

  void freeShadowImage(RenderTarget::ShadowImage &img) {
    if (img.view) vkDestroyImageView(device, img.view, nullptr);
    if (img.image) vmaDestroyImage(allocator, img.image, img.alloc);
    img = {};
  }

  void writeSampler(VkDescriptorSet set, uint32_t binding, VkImageView view) {
    VkDescriptorImageInfo img{sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = set,
      .dstBinding = binding,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &img,
    };
    vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
  }

  /// Points a buffer's set at its target's denoised shadows. Binding 5 is
  /// rewritten every frame (`record`): the surface buffer alternates.
  void writeShadowBindings(const RenderTarget &t, VkDescriptorSet set) {
    if (!hasRayQuery || !t.shadowFiltered.view) return;
    writeSampler(set, 4, t.shadowFiltered.view);
    writeSampler(set, 5, t.shadowPos[0].view);
  }

  bool createShadowTargets(RenderTarget &t, char *error, size_t cap) {
    bool ok = makeShadowImage(t.shadowRaw, t, kShadowFormat, false) &&
              makeShadowImage(t.shadowNormal, t, kShadowFormat, false) &&
              makeShadowImage(t.shadowFiltered, t, kShadowFormat, false) &&
              makeShadowImage(t.shadowDepth, t, kDepthFormat, true);
    for (uint32_t c = 0; ok && c < 2; ++c) {
      ok = makeShadowImage(t.shadowPos[c], t, kShadowFormat, false) &&
           makeShadowImage(t.shadowAccum[c], t, kShadowFormat, false) &&
           makeShadowImage(t.shadowLength[c], t, kShadowLengthFormat, false);
    }
    if (!ok) {
      say(error, cap, "shadow denoise images failed");
      return false;
    }
    auto framebuffer = [&](VkRenderPass pass, const VkImageView *views, uint32_t n,
                           VkFramebuffer &out) {
      VkFramebufferCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = pass,
        .attachmentCount = n,
        .pAttachments = views,
        .width = t.width,
        .height = t.height,
        .layers = 1,
      };
      return vkCreateFramebuffer(device, &info, nullptr, &out) == VK_SUCCESS;
    };
    for (uint32_t c = 0; c < 2; ++c) {
      const VkImageView vis[4] = {t.shadowRaw.view, t.shadowPos[c].view,
                                  t.shadowNormal.view, t.shadowDepth.view};
      const VkImageView temporal[2] = {t.shadowAccum[c].view, t.shadowLength[c].view};
      if (!framebuffer(shadowVisPass, vis, 4, t.shadowVisFb[c]) ||
          !framebuffer(shadowTemporalPass, temporal, 2, t.shadowTemporalFb[c])) {
        say(error, cap, "shadow denoise framebuffers failed");
        return false;
      }
      const uint32_t p = c ^ 1u;
      writeSampler(t.shadowTemporalSet[c], 0, t.shadowRaw.view);
      writeSampler(t.shadowTemporalSet[c], 1, t.shadowPos[c].view);
      writeSampler(t.shadowTemporalSet[c], 2, t.shadowPos[p].view);
      writeSampler(t.shadowTemporalSet[c], 3, t.shadowAccum[p].view);
      writeSampler(t.shadowTemporalSet[c], 4, t.shadowLength[p].view);
      writeSampler(t.shadowFilterSet[c], 0, t.shadowAccum[c].view);
      writeSampler(t.shadowFilterSet[c], 1, t.shadowLength[c].view);
      writeSampler(t.shadowFilterSet[c], 2, t.shadowPos[c].view);
      writeSampler(t.shadowFilterSet[c], 3, t.shadowNormal.view);
      writeSampler(t.shadowFilterSet[c], 4, t.shadowNormal.view);
    }
    if (!framebuffer(shadowFilterPass, &t.shadowFiltered.view, 1, t.shadowFilterFb)) {
      say(error, cap, "shadow denoise framebuffers failed");
      return false;
    }
    for (Buffer &b : t.buffers) writeShadowBindings(t, b.set);
    t.shadowFrame = 0;
    t.shadowReady = false;
    t.shadowHasPrevious = false;
    return true;
  }

  void destroyShadowTargets(RenderTarget &t) {
    for (uint32_t c = 0; c < 2; ++c) {
      if (t.shadowVisFb[c]) vkDestroyFramebuffer(device, t.shadowVisFb[c], nullptr);
      if (t.shadowTemporalFb[c]) vkDestroyFramebuffer(device, t.shadowTemporalFb[c], nullptr);
      t.shadowVisFb[c] = VK_NULL_HANDLE;
      t.shadowTemporalFb[c] = VK_NULL_HANDLE;
      freeShadowImage(t.shadowPos[c]);
      freeShadowImage(t.shadowAccum[c]);
      freeShadowImage(t.shadowLength[c]);
    }
    if (t.shadowFilterFb) vkDestroyFramebuffer(device, t.shadowFilterFb, nullptr);
    t.shadowFilterFb = VK_NULL_HANDLE;
    freeShadowImage(t.shadowRaw);
    freeShadowImage(t.shadowNormal);
    freeShadowImage(t.shadowFiltered);
    freeShadowImage(t.shadowDepth);
    t.shadowReady = false;
    t.shadowHasPrevious = false;
  }

  bool createBuffer(RenderTarget &t, Buffer &b, LFBufferInfo &out, char *error, size_t cap) {
    // When exporting a linear dma-buf cross-GPU (e.g. NVIDIA -> AMD RADV),
    // NVIDIA aligns linear rowPitch to 128 bytes while AMD RADV requires
    // 256-byte alignment. Passing an explicit 256-byte aligned rowPitch lets
    // both GPUs agree on the exact stride for every viewport width.
    const bool useExplicitLinear =
      exportViaCopy && modifiers.size() == 1 && modifiers[0] == 0;
    VkSubresourceLayout explicitPlane{
      .offset = 0,
      .size = 0,
      .rowPitch = (VkDeviceSize(t.width) * 4u + 255u) & ~VkDeviceSize(255u),
      .arrayPitch = 0,
      .depthPitch = 0,
    };
    VkImageDrmFormatModifierExplicitCreateInfoEXT explicitMod{
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
      .drmFormatModifier = 0,
      .drmFormatModifierPlaneCount = 1,
      .pPlaneLayouts = &explicitPlane,
    };
    VkImageDrmFormatModifierListCreateInfoEXT modifierList{
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
      .drmFormatModifierCount = uint32_t(modifiers.size()),
      .pDrmFormatModifiers = modifiers.data(),
    };
    VkExternalMemoryImageCreateInfo external{
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = useExplicitLinear ? static_cast<const void *>(&explicitMod)
                                 : static_cast<const void *>(&modifierList),
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo info{
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &external,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = kColorFormat,
      .extent = {t.width, t.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = exportViaCopy ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : kColorUsage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(device, &info, nullptr, &b.image) != VK_SUCCESS) {
      say(error, cap, "vkCreateImage (exportable) failed");
      return false;
    }
    VkMemoryRequirements reqs{};
    vkGetImageMemoryRequirements(device, b.image, &reqs);
    // Dedicated: the memory leaves the process, and a suballocated block
    // would export the whole block.
    VkMemoryDedicatedAllocateInfo dedicated{
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = b.image,
    };
    VkExportMemoryAllocateInfo exportInfo{
      .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
      .pNext = &dedicated,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    // Cross-GPU PRIME export (e.g. NVIDIA dGPU -> AMD iGPU compositor): the
    // exported linear dma-buf must live in shared system RAM (HOST_VISIBLE,
    // not DEVICE_LOCAL discrete VRAM), otherwise `amdgpu` fails command
    // submission with ENOMEM when trying to pin discrete VRAM into GTT.
    uint32_t memType = UINT32_MAX;
    if (exportViaCopy) {
      memType = memoryType(
        reqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (memType == UINT32_MAX) {
      memType = memoryType(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    VkMemoryAllocateInfo alloc{
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &exportInfo,
      .allocationSize = reqs.size,
      .memoryTypeIndex = memType,
    };
    if (alloc.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(device, &alloc, nullptr, &b.memory) != VK_SUCCESS ||
        vkBindImageMemory(device, b.image, b.memory, 0) != VK_SUCCESS) {
      say(error, cap, "exportable memory failed");
      return false;
    }

    // The driver picked from the list; which one is only known now.
    VkImageDrmFormatModifierPropertiesEXT chosen{
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
    };
    if (getModifier(device, b.image, &chosen) != VK_SUCCESS) {
      say(error, cap, "could not read back the modifier");
      return false;
    }
    VkImageSubresource plane{.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT};
    VkSubresourceLayout planeLayout{};
    vkGetImageSubresourceLayout(device, b.image, &plane, &planeLayout);

    VkMemoryGetFdInfoKHR fdInfo{
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
      .memory = b.memory,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    int fd = -1;
    if (getMemoryFd(device, &fdInfo, &fd) != VK_SUCCESS || fd < 0) {
      say(error, cap, "vkGetMemoryFdKHR failed");
      return false;
    }
    out = LFBufferInfo{
      .fd = fd,
      .width = t.width,
      .height = t.height,
      .fourcc = kFourcc,
      .modifier = chosen.drmFormatModifier,
      .offset = uint32_t(planeLayout.offset),
      .stride = uint32_t(planeLayout.rowPitch),
    };

    if (!exportViaCopy) {
      VkImageViewCreateInfo viewInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = b.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = kColorFormat,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      if (vkCreateImageView(device, &viewInfo, nullptr, &b.view) != VK_SUCCESS) {
        say(error, cap, "image view failed");
        return false;
      }
      VkFramebufferCreateInfo fbInfo{
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = compositePass,
        .attachmentCount = 1,
        .pAttachments = &b.view,
        .width = t.width,
        .height = t.height,
        .layers = 1,
      };
      if (vkCreateFramebuffer(device, &fbInfo, nullptr, &b.framebuffer) !=
          VK_SUCCESS) {
        say(error, cap, "framebuffer failed");
        return false;
      }
    }

    VkCommandBufferAllocateInfo cmdInfo{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
    };
    VkFenceCreateInfo fenceInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkAllocateCommandBuffers(device, &cmdInfo, &b.cmd) != VK_SUCCESS ||
        vkCreateFence(device, &fenceInfo, nullptr, &b.fence) != VK_SUCCESS) {
      say(error, cap, "command buffer or fence failed");
      return false;
    }
    VkDescriptorSetAllocateInfo setAlloc{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = descriptorPool,
      .descriptorSetCount = 1,
      .pSetLayouts = &setLayout,
    };
    if (vkAllocateDescriptorSets(device, &setAlloc, &b.set) != VK_SUCCESS ||
        !allocateShared(b.lightsBuffer, sizeof(GpuLightsBuffer),
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
        !reserve(b, 0, 0)) {
      say(error, cap, "instance table failed");
      return false;
    }
    VkDescriptorBufferInfo lightsInfo{b.lightsBuffer.buffer, 0, sizeof(GpuLightsBuffer)};
    VkDescriptorImageInfo shadowInfo{
      shadowSampler, shadowCubeView, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet bufferWrites[2] = {
      {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = b.set,
        .dstBinding = 1,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &lightsInfo,
      },
      {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = b.set,
        .dstBinding = 2,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &shadowInfo,
      },
    };
    vkUpdateDescriptorSets(device, 2, bufferWrites, 0, nullptr);
    writeShadowBindings(t, b.set);
    if (canExportFence) {
      VkExportSemaphoreCreateInfo exportable{
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
      };
      VkSemaphoreCreateInfo semInfo{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &exportable,
      };
      // Losing this costs the fence, not the buffer: draw falls back to a
      // CPU wait.
      if (vkCreateSemaphore(device, &semInfo, nullptr, &b.done) != VK_SUCCESS) {
        b.done = VK_NULL_HANDLE;
      }
    }
    return true;
  }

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
                uint32_t count, const LFVolume *passed, uint32_t volumeCount) {
    std::map<uint32_t, std::vector<uint32_t>> byMesh;
    std::vector<std::pair<float, uint32_t>> glass, clear;  // distance², instance
    for (uint32_t i = 0; i < count; ++i) {
      const LFInstance &in = instances[i];
      if (!meshes.count(in.mesh)) continue;
      if (in.glass || in.color[3] < 0.999f) {
        float d2 = 0;
        for (int k = 0; k < 3; ++k) {
          const float d = in.model[12 + k] - camera.eye[k];
          d2 += d * d;
        }
        (in.glass ? glass : clear).emplace_back(d2, i);
      } else {
        byMesh[in.mesh].push_back(i);
      }
    }
    // Back to front: each goes over what is behind it.
    const auto farthestFirst = [](const auto &a, const auto &b) { return a.first > b.first; };
    std::sort(glass.begin(), glass.end(), farthestFirst);
    std::sort(clear.begin(), clear.end(), farthestFirst);
    std::vector<uint32_t> drawable;
    for (uint32_t i = 0; i < volumeCount; ++i) {
      if (volumes.count(passed[i].volume)) drawable.push_back(i);
    }

    Frame frame;
    uint32_t total = uint32_t(glass.size() + clear.size() + drawable.size());
    for (auto &[mesh, list] : byMesh) total += uint32_t(list.size());
    if (!reserve(b, total, uint32_t(byMesh.size()))) return frame;

    auto *rows = static_cast<GpuInstance *>(b.instances.mapped);
    auto *commands = static_cast<VkDrawIndexedIndirectCommand *>(b.commands.mapped);
    uint32_t row = 0;
    for (auto &[handle, list] : byMesh) {
      const Mesh &mesh = meshes.at(handle);
      commands[frame.opaque.size()] = VkDrawIndexedIndirectCommand{
        .indexCount = mesh.indexCount,
        .instanceCount = uint32_t(list.size()),
        .firstIndex = 0,
        .vertexOffset = 0,
        .firstInstance = row,
      };
      frame.opaque.push_back({&mesh, row, uint32_t(list.size())});
      for (uint32_t i : list) write(rows[row++], instances[i]);
    }
    for (auto &[distance, i] : glass) {
      frame.glass.push_back({&meshes.at(instances[i].mesh), row, 1});
      write(rows[row++], instances[i]);
    }
    for (auto &[distance, i] : clear) {
      frame.seeThrough.push_back({&meshes.at(instances[i].mesh), row, 1});
      write(rows[row++], instances[i]);
    }
    for (uint32_t i : drawable) {
      const LFVolume &in = passed[i];
      LFInstance as{};
      std::memcpy(as.model, in.model, sizeof as.model);
      std::memcpy(as.color, in.color, sizeof as.color);
      as.selected = in.selected;
      as.emissive = in.emissive;
      frame.volumes.push_back({&volumes.at(in.volume), &in, row});
      write(rows[row], as);
      // Wax: its heat runs from the bottom of the box to the top.
      rows[row].material[0] = kWax;
      rows[row].material[1] = in.box_min[1];
      rows[row].material[2] = in.box_max[1];
      // How brightly its bulb lights it, 1 at the bulb the wax was tuned under.
      rows[row].material[3] = in.bulb > 0.0f ? in.bulb / kReferenceBulb : 1.0f;
      ++row;
    }
    return frame;
  }

  static void write(GpuInstance &out, const LFInstance &in) {
    std::memcpy(out.model, in.model, sizeof out.model);
    // The normal matrix: the upper 3x3's inverse transpose, which is its
    // cofactor matrix over its determinant. M(r, c) reads column-major.
    const auto M = [&](int r, int c) { return in.model[c * 4 + r]; };
    float C[3][3];
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 3; ++c) {
        const int r1 = (r + 1) % 3, r2 = (r + 2) % 3;
        const int c1 = (c + 1) % 3, c2 = (c + 2) % 3;
        // Cyclic indices carry the cofactor's sign with them.
        C[r][c] = M(r1, c1) * M(r2, c2) - M(r1, c2) * M(r2, c1);
      }
    }
    const float det = M(0, 0) * C[0][0] + M(0, 1) * C[0][1] + M(0, 2) * C[0][2];
    const float inv = std::abs(det) > 1e-20f ? 1.0f / det : 0.0f;
    for (int c = 0; c < 3; ++c) {
      for (int r = 0; r < 3; ++r) out.normalColumns[c * 4 + r] = C[r][c] * inv;
      out.normalColumns[c * 4 + 3] = 0;
    }
    std::memcpy(out.color, in.color, sizeof out.color);
    out.params[0] = in.checker;
    out.params[1] = in.selected ? 1.0f : 0.0f;
    out.params[2] = in.cube_edges ? 1.0f : 0.0f;
    out.params[3] = std::clamp(in.emissive, 0.0f, 1.0f);
    out.material[0] = in.glass ? kGlass : kPaint;
    // Thickness is in the mesh's own units; the shader walks it in world
    // units, so it grows with the model's scale.
    const float scale = std::sqrt(M(0, 0) * M(0, 0) + M(1, 0) * M(1, 0) + M(2, 0) * M(2, 0));
    out.material[1] = in.ior;
    out.material[2] = in.thickness * scale;
    out.material[3] = 0;
    out.pbr[0] = std::clamp(in.metallic, 0.0f, 1.0f);
    out.pbr[1] = in.roughness > 0.0f ? std::clamp(in.roughness, 0.04f, 1.0f) : 0.45f;
    out.pbr[2] = 0;
    out.pbr[3] = 0;
  }

  void uploadLights(Buffer &b) {
    if (!b.lightsBuffer.mapped) return;
    auto *dst = static_cast<GpuLightsBuffer *>(b.lightsBuffer.mapped);
    dst->pad[0] = frameCounter++;
    activeShadowCount = 0;
    for (uint32_t s = 0; s < kMaxShadowCubes; ++s) {
      dst->shadowRanges[s] = 0.0f;
      activeShadowRange[s] = 0.0f;
    }
    if (lights.empty()) {
      dst->count = 1;
      GpuLight &key = dst->lights[0];
      key = GpuLight{};
      const float len = std::sqrt(0.45f * 0.45f + 0.85f * 0.85f + 0.35f * 0.35f);
      key.posKind[3] = float(LF_LIGHT_DIRECTIONAL);
      key.dirRange[0] = -0.45f / len;
      key.dirRange[1] = -0.85f / len;
      key.dirRange[2] = -0.35f / len;
      key.colorInt[0] = 1.0f;
      key.colorInt[1] = 0.98f;
      key.colorInt[2] = 0.95f;
      key.colorInt[3] = 2.4f;
      key.spotRadius[2] = 0.1f;
      key.spotRadius[3] = -1.0f;
    } else {
      const uint32_t n = uint32_t(std::min<size_t>(lights.size(), kMaxLights));
      dst->count = n;
      std::memcpy(dst->lights, lights.data(), n * sizeof(GpuLight));
      // Pick up to kMaxShadowCubes brightest active point lights as shadow casters.
      std::vector<uint32_t> pointIndices;
      for (uint32_t i = 0; i < n; ++i) {
        dst->lights[i].spotRadius[3] = -1.0f;
        if (int(dst->lights[i].posKind[3] + 0.5f) == int(LF_LIGHT_POINT) &&
            dst->lights[i].colorInt[3] > 0.0f) {
          pointIndices.push_back(i);
        }
      }
      std::sort(pointIndices.begin(), pointIndices.end(), [&](uint32_t a, uint32_t b) {
        return dst->lights[a].colorInt[3] > dst->lights[b].colorInt[3];
      });
      const uint32_t casters = uint32_t(std::min<size_t>(pointIndices.size(), kMaxShadowCubes));
      activeShadowCount = casters;
      for (uint32_t slot = 0; slot < casters; ++slot) {
        GpuLight &l = dst->lights[pointIndices[slot]];
        const float range = l.dirRange[3] > 0.1f ? l.dirRange[3] : 20.0f;
        l.spotRadius[3] = float(slot);
        dst->shadowRanges[slot] = range;
        activeShadowRange[slot] = range;
        activeShadowPos[slot][0] = l.posKind[0];
        activeShadowPos[slot][1] = l.posKind[1];
        activeShadowPos[slot][2] = l.posKind[2];
      }
    }
  }

  /// The opaque scene as the scene pass draws it, for the shadow pass.
  void drawOpaque(VkCommandBuffer cmd, const Buffer &b, const Frame &frame,
                  bool volumesDrawn) {
    const VkDeviceSize zero = 0;
    for (size_t i = 0; i < frame.opaque.size(); ++i) {
      const Draw &draw = frame.opaque[i];
      vkCmdBindVertexBuffers(cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
      vkCmdBindIndexBuffer(cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
      if (indirectFirstInstance) {
        vkCmdDrawIndexedIndirect(cmd, b.commands.buffer,
                                 i * sizeof(VkDrawIndexedIndirectCommand), 1,
                                 sizeof(VkDrawIndexedIndirectCommand));
      } else {
        vkCmdDrawIndexed(cmd, draw.mesh->indexCount, draw.count, 0, 0, draw.first);
      }
    }
    if (volumesDrawn) {
      for (const auto &v : frame.volumes) {
        vkCmdBindVertexBuffers(cmd, 0, 1, &v.volume->vertices.buffer, &zero);
        vkCmdBindIndexBuffer(cmd, v.volume->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexedIndirect(cmd, v.volume->command.buffer, 0, 1,
                                 sizeof(VkDrawIndexedIndirectCommand));
      }
    }
  }

  /// Traces, accumulates and filters the first kDenoisedLights lights'
  /// shadows into `t.shadowFiltered`, before the scene pass reads them.
  void recordShadowDenoise(RenderTarget &t, Buffer &b, const LFCamera &camera,
                           const Frame &frame, bool volumesDrawn) {
    VkCommandBuffer cmd = b.cmd;
    const uint32_t cur = t.shadowFrame & 1u;

    // Everything the temporal pass may read as last frame's is in a defined
    // layout before there was a last frame.
    if (!t.shadowReady) {
      const VkImage images[] = {
        t.shadowRaw.image, t.shadowNormal.image, t.shadowFiltered.image,
        t.shadowPos[0].image, t.shadowPos[1].image, t.shadowAccum[0].image,
        t.shadowAccum[1].image, t.shadowLength[0].image, t.shadowLength[1].image,
      };
      VkImageMemoryBarrier barriers[std::size(images)];
      for (size_t i = 0; i < std::size(images); ++i) {
        barriers[i] = {
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .srcAccessMask = 0,
          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
          .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = images[i],
          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
      }
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                           nullptr, uint32_t(std::size(images)), barriers);
      t.shadowReady = true;
      t.shadowHasPrevious = false;
    }

    // A shadow can change with no surface moving — a light or an occluder
    // moved — and reprojection cannot see that. So the history is only kept
    // while the lights and every opaque transform are exactly last frame's.
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](const void *data, size_t bytes) {
      const auto *p = static_cast<const unsigned char *>(data);
      for (size_t i = 0; i < bytes; ++i) {
        hash ^= p[i];
        hash *= 1099511628211ull;
      }
    };
    if (const auto *l = static_cast<const GpuLightsBuffer *>(b.lightsBuffer.mapped)) {
      mix(&l->count, sizeof l->count);
      mix(l->lights, std::min<uint32_t>(l->count, kMaxLights) * sizeof(GpuLight));
    }
    if (const auto *rows = static_cast<const GpuInstance *>(b.instances.mapped)) {
      for (const Draw &draw : frame.opaque) {
        mix(&draw.mesh, sizeof draw.mesh);
        for (uint32_t j = 0; j < draw.count; ++j) {
          mix(rows[draw.first + j].model, sizeof rows[draw.first + j].model);
        }
      }
    }
    const bool history = t.shadowHasPrevious && hash == t.shadowHash;

    // The scene pass reads this frame's surface buffer.
    writeSampler(b.set, 5, t.shadowPos[cur].view);

    VkViewport viewport{0, 0, float(t.width), float(t.height), 0, 1};
    VkRect2D scissor{{0, 0}, {t.width, t.height}};

    // 1. Visibility: this frame's rays, and the surface they were traced from.
    VkClearValue visClears[4] = {};
    for (float &c : visClears[0].color.float32) c = 1.0f;
    visClears[3].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo visBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = shadowVisPass,
      .framebuffer = t.shadowVisFb[cur],
      .renderArea = scissor,
      .clearValueCount = 4,
      .pClearValues = visClears,
    };
    PushConstants push{};
    std::memcpy(push.viewProj, camera.view_proj, sizeof push.viewProj);
    std::memcpy(push.eye, camera.eye, sizeof push.eye);
    vkCmdBeginRenderPass(cmd, &visBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowVisPipeline);
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                            &b.set, 0, nullptr);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof push, &push);
    drawOpaque(cmd, b, frame, volumesDrawn);
    vkCmdEndRenderPass(cmd);

    // 2. Temporal: into accum[cur] from accum[prev] where the surface held.
    ShadowPush shadowPush{};
    std::memcpy(shadowPush.prevViewProj, t.shadowPrevViewProj,
                sizeof shadowPush.prevViewProj);
    shadowPush.params[0] = history ? 1.0f : 0.0f;
    shadowPush.params[1] = frame.volumes.empty() ? kShadowMaxHistory
                                                 : kShadowMaxHistoryMoving;
    VkClearValue twoClears[2] = {};
    VkRenderPassBeginInfo temporalBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = shadowTemporalPass,
      .framebuffer = t.shadowTemporalFb[cur],
      .renderArea = scissor,
      .clearValueCount = 2,
      .pClearValues = twoClears,
    };
    vkCmdBeginRenderPass(cmd, &temporalBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowTemporalPipeline);
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowLayout, 0, 1,
                            &t.shadowTemporalSet[cur], 0, nullptr);
    vkCmdPushConstants(cmd, shadowLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof shadowPush, &shadowPush);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);

    // 3. Spatial: what the scene pass reads.
    VkRenderPassBeginInfo filterBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = shadowFilterPass,
      .framebuffer = t.shadowFilterFb,
      .renderArea = scissor,
      .clearValueCount = 1,
      .pClearValues = twoClears,
    };
    vkCmdBeginRenderPass(cmd, &filterBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowFilterPipeline);
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowLayout, 0, 1,
                            &t.shadowFilterSet[cur], 0, nullptr);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);

    std::memcpy(t.shadowPrevViewProj, camera.view_proj, sizeof t.shadowPrevViewProj);
    t.shadowHasPrevious = true;
    t.shadowHash = hash;
    ++t.shadowFrame;
  }

  void record(RenderTarget &t, Buffer &b, const LFCamera &camera, const Frame &frame,
              bool stepVolumes, uint32_t overlayLineVertices, uint32_t overlayTriVertices) {
    VkCommandBufferBeginInfo begin{
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(b.cmd, &begin);

    // Volumes first, outside the render pass. Secondary targets (camera preview)
    // reuse the mesh already extracted by the main target without re-stepping.
    const bool volumesDrawn = !frame.volumes.empty() && indirectFirstInstance;
    if (!frame.volumes.empty() && !indirectFirstInstance && !warnedNoVolumes) {
      warnedNoVolumes = true;
      fprintf(stderr, "LavaForge renderer: %s cannot start an indirect draw past "
                      "instance 0; metaball volumes are not drawn\n", name.c_str());
    }
    if (volumesDrawn && stepVolumes) {
      // Last frame's BLAS build read the surface too.
      const VkPipelineStageFlags rtStage =
        hasRayQuery ? VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR : 0;
      barrier(b.cmd,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | rtStage,
              VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                VK_ACCESS_SHADER_WRITE_BIT);
      for (const auto &v : frame.volumes) {
        // Zero the range the BLAS will read; recordVolume's first barrier
        // (after its own transfer write) orders this before the quad pass.
        if (hasRayQuery) planVolumeBlas(b.cmd, *v.volume);
        recordVolume(b.cmd, *v.volume, *v.in, v.row);
      }
      barrier(b.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                (hasRayQuery ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0) | rtStage,
              VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                VK_ACCESS_INDEX_READ_BIT |
                (hasRayQuery ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT : 0));
      if (hasRayQuery) {
        // The BLAS is about to be rebuilt in place: last frame's ray queries
        // and build are done with it first.
        barrier(b.cmd,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | rtStage,
                VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                rtStage,
                VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                  VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        for (const auto &v : frame.volumes) buildVolumeBlas(b.cmd, *v.volume);
        barrier(b.cmd, rtStage, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR, rtStage,
                VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
      }
    } else if (volumesDrawn) {
      // Update each volume's firstInstance to match this target's instance table row.
      for (const auto &v : frame.volumes) {
        vkCmdUpdateBuffer(b.cmd, v.volume->command.buffer,
                          offsetof(VkDrawIndexedIndirectCommand, firstInstance),
                          sizeof(uint32_t), &v.row);
      }
      barrier(b.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
    }

    uploadLights(b);

    // ── Build per-frame TLAS for hardware ray tracing (VK_KHR_ray_query) ──
    if (hasRayQuery) {
      uint32_t rtCount = 0;
      for (const Draw &draw : frame.opaque) {
        if (draw.mesh->blasAddress != 0) rtCount += draw.count;
      }
      if (volumesDrawn) {
        for (const auto &v : frame.volumes) {
          if (v.volume->blasAddress != 0) ++rtCount;
        }
      }
      for (const Draw &draw : frame.glass) {
        if (draw.mesh->blasAddress != 0) ++rtCount;
      }
      if (ensureTlas(b, rtCount)) {
        auto *dstInst =
          static_cast<VkAccelerationStructureInstanceKHR *>(b.tlasInstances.mapped);
        const auto *rows = static_cast<const GpuInstance *>(b.instances.mapped);
        uint32_t outIdx = 0;
        for (const Draw &draw : frame.opaque) {
          if (draw.mesh->blasAddress == 0) continue;
          for (uint32_t j = 0; j < draw.count; ++j) {
            const uint32_t rowIdx = draw.first + j;
            const float *m = rows[rowIdx].model;
            VkAccelerationStructureInstanceKHR inst{};
            for (int r = 0; r < 3; ++r) {
              for (int c = 0; c < 4; ++c) {
                inst.transform.matrix[r][c] = m[c * 4 + r];
              }
            }
            inst.instanceCustomIndex = rowIdx & 0xFFFFFFu;
            inst.mask = kRayMaskSolid;
            inst.instanceShaderBindingTableRecordOffset = 0;
            inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            inst.accelerationStructureReference = draw.mesh->blasAddress;
            dstInst[outIdx++] = inst;
          }
        }
        // The wax: not opaque, so a shadow ray is told about each of its
        // surfaces and lets some light through (rt_shadow.glsl), and under a
        // mask of its own, so the wax's own shading can look past it.
        if (volumesDrawn) {
          for (const auto &v : frame.volumes) {
            if (v.volume->blasAddress == 0) continue;
            const float *m = rows[v.row].model;
            VkAccelerationStructureInstanceKHR inst{};
            for (int r = 0; r < 3; ++r) {
              for (int c = 0; c < 4; ++c) inst.transform.matrix[r][c] = m[c * 4 + r];
            }
            inst.instanceCustomIndex = v.row & 0xFFFFFFu;
            inst.mask = kRayMaskWax;
            inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                         VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
            inst.accelerationStructureReference = v.volume->blasAddress;
            dstInst[outIdx++] = inst;
          }
        }
        // Glass: the instance's colour (sRGB, as the shaders take it) in the
        // custom index, 8 bits a channel.
        for (const Draw &draw : frame.glass) {
          if (draw.mesh->blasAddress == 0) continue;
          const GpuInstance &row = rows[draw.first];
          VkAccelerationStructureInstanceKHR inst{};
          for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) inst.transform.matrix[r][c] = row.model[c * 4 + r];
          }
          auto channel = [](float v) {
            return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
          };
          inst.instanceCustomIndex = channel(row.color[0]) | (channel(row.color[1]) << 8) |
                                     (channel(row.color[2]) << 16);
          inst.mask = kRayMaskGlass;
          inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                       VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
          inst.accelerationStructureReference = draw.mesh->blasAddress;
          dstInst[outIdx++] = inst;
        }
        VkAccelerationStructureGeometryInstancesDataKHR instData{
          .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
          .arrayOfPointers = VK_FALSE,
          .data = {.deviceAddress = bufferAddress(b.tlasInstances.buffer)},
        };
        VkAccelerationStructureGeometryKHR geom{
          .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
          .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
          .geometry = {.instances = instData},
        };
        VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
          .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
          .type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
          .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR,
          .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
          .dstAccelerationStructure = b.tlas,
          .geometryCount = 1,
          .pGeometries = &geom,
          .scratchData = {
            .deviceAddress = alignUp(bufferAddress(b.tlasScratch.buffer), scratchAlign),
          },
        };
        VkAccelerationStructureBuildRangeInfoKHR rangeInfo{
          .primitiveCount = outIdx,
          .primitiveOffset = 0,
          .firstVertex = 0,
          .transformOffset = 0,
        };
        const VkAccelerationStructureBuildRangeInfoKHR *pRange = &rangeInfo;
        cmdBuildAS(b.cmd, 1, &buildInfo, &pRange);

        VkMemoryBarrier tlasBarrier{
          .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
          .srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
          .dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR,
        };
        vkCmdPipelineBarrier(
          b.cmd,
          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          0, 1, &tlasBarrier, 0, nullptr, 0, nullptr);
      }
    }

    if (hasRayQuery && shadowVisPipeline && t.shadowFiltered.view && b.tlas) {
      recordShadowDenoise(t, b, camera, frame, volumesDrawn);
    }

    const VkDeviceSize zero = 0;

    // ── Pass 0: omnidirectional point-light shadow cubemap array (up to 4 lights × 6 faces) ──
    // On RT GPUs, hardware ray_query replaces the 24-pass cubemap; we still clear once on
    // frame 0 so `shadowCube` is in READ_ONLY layout for descriptor binding 2.
    const bool runShadowPass = !hasRayQuery && stepVolumes && activeShadowCount > 0;
    if (runShadowPass || !shadowCubeInitialized) {
      VkClearValue shadowClear{};
      shadowClear.depthStencil = {1.0f, 0};
      VkViewport svp{0, 0, float(shadowSize), float(shadowSize), 0, 1};
      VkRect2D ssc{{0, 0}, {shadowSize, shadowSize}};
      const uint32_t slotsToVisit = shadowCubeInitialized ? activeShadowCount : kMaxShadowCubes;
      for (uint32_t slot = 0; slot < slotsToVisit; ++slot) {
        const bool drawSlot = runShadowPass && (slot < activeShadowCount);
        for (uint32_t face = 0; face < 6; ++face) {
          const uint32_t layer = slot * 6 + face;
          VkRenderPassBeginInfo shadowBegin{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = shadowPass,
            .framebuffer = shadowFramebuffers[layer],
            .renderArea = {{0, 0}, {shadowSize, shadowSize}},
            .clearValueCount = 1,
            .pClearValues = &shadowClear,
          };
          vkCmdBeginRenderPass(b.cmd, &shadowBegin, VK_SUBPASS_CONTENTS_INLINE);
          if (drawSlot) {
            vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline);
            vkCmdSetViewport(b.cmd, 0, 1, &svp);
            vkCmdSetScissor(b.cmd, 0, 1, &ssc);
            vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout,
                                    0, 1, &b.set, 0, nullptr);
            PushConstants sp{};
            shadowFaceViewProj(face, activeShadowPos[slot], 0.05f,
                               activeShadowRange[slot], sp.viewProj);
            sp.eye[0] = activeShadowPos[slot][0];
            sp.eye[1] = activeShadowPos[slot][1];
            sp.eye[2] = activeShadowPos[slot][2];
            sp.eye[3] = activeShadowRange[slot];
            vkCmdPushConstants(b.cmd, layout,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof sp, &sp);
            for (size_t i = 0; i < frame.opaque.size(); ++i) {
              const Draw &draw = frame.opaque[i];
              vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
              vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
              if (indirectFirstInstance) {
                vkCmdDrawIndexedIndirect(
                  b.cmd, b.commands.buffer, i * sizeof(VkDrawIndexedIndirectCommand),
                  1, sizeof(VkDrawIndexedIndirectCommand));
              } else {
                vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, draw.count, 0, 0, draw.first);
              }
            }
            if (volumesDrawn) {
              for (const auto &v : frame.volumes) {
                vkCmdBindVertexBuffers(b.cmd, 0, 1, &v.volume->vertices.buffer, &zero);
                vkCmdBindIndexBuffer(b.cmd, v.volume->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
                vkCmdDrawIndexedIndirect(b.cmd, v.volume->command.buffer, 0, 1,
                                         sizeof(VkDrawIndexedIndirectCommand));
              }
            }
          }
          vkCmdEndRenderPass(b.cmd);
        }
      }
      shadowCubeInitialized = true;
    }

    VkClearValue clears[2];
    // Convert sRGB clear colour into linear HDR so AgX + sRGB lands accurately.
    clears[0].color.float32[0] = srgbToLinear(camera.clear[0]);
    clears[0].color.float32[1] = srgbToLinear(camera.clear[1]);
    clears[0].color.float32[2] = srgbToLinear(camera.clear[2]);
    clears[0].color.float32[3] = camera.clear[3];
    clears[1].depthStencil = {1.0f, 0};
    VkRenderPassBeginInfo sceneBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass,
      .framebuffer = t.sceneFramebuffer,
      .renderArea = {{0, 0}, {t.width, t.height}},
      .clearValueCount = 2,
      .pClearValues = clears,
    };
    VkViewport viewport{0, 0, float(t.width), float(t.height), 0, 1};
    VkRect2D scissor{{0, 0}, {t.width, t.height}};
    PushConstants push{};
    std::memcpy(push.viewProj, camera.view_proj, sizeof push.viewProj);
    std::memcpy(push.eye, camera.eye, sizeof push.eye);
    push.debug[0] = float(debugView);
    const bool showNormals = (debugView & LF_DEBUG_NORMALS) != 0;
    const bool showWire = (debugView & LF_DEBUG_WIREFRAME) != 0 && wirePipeline;

    // ── The scene: everything opaque ──
    vkCmdBeginRenderPass(b.cmd, &sceneBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdSetViewport(b.cmd, 0, 1, &viewport);
    vkCmdSetScissor(b.cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                            1, &b.set, 0, nullptr);
    vkCmdPushConstants(b.cmd, layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof push, &push);
    auto drawOpaque = [&] {
      // A mesh at a time, its instances as one draw whose arguments are read
      // from `commands`.
      for (size_t i = 0; i < frame.opaque.size(); ++i) {
        const Draw &draw = frame.opaque[i];
        vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
        vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        if (indirectFirstInstance) {
          vkCmdDrawIndexedIndirect(
            b.cmd, b.commands.buffer, i * sizeof(VkDrawIndexedIndirectCommand),
            1, sizeof(VkDrawIndexedIndirectCommand));
        } else {
          vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, draw.count, 0, 0, draw.first);
        }
      }
      // Volumes: the arguments the quad pass wrote, index count and all.
      if (volumesDrawn) {
        for (const auto &v : frame.volumes) {
          vkCmdBindVertexBuffers(b.cmd, 0, 1, &v.volume->vertices.buffer, &zero);
          vkCmdBindIndexBuffer(b.cmd, v.volume->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
          vkCmdDrawIndexedIndirect(b.cmd, v.volume->command.buffer, 0, 1,
                                   sizeof(VkDrawIndexedIndirectCommand));
        }
      }
    };
    drawOpaque();
    // The same triangles again as edges (debug view), then the push put back:
    // the see-through pass draws with the mesh shaders too.
    if (showWire) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, wirePipeline);
      push.debug[1] = 1.0f;
      vkCmdPushConstants(b.cmd, layout,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof push, &push);
      drawOpaque();
      push.debug[1] = 0.0f;
      vkCmdPushConstants(b.cmd, layout,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof push, &push);
    }
    // Overlays last (transform gizmos): drawn with no depth test so they stay
    // crisp and clickable over the selected object.
    if (overlayTriVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayTriPipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayTris.buffer, &zero);
      vkCmdDraw(b.cmd, overlayTriVertices, 1, 0, 0);
    }
    if (overlayLineVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linePipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayLines.buffer, &zero);
      vkCmdDraw(b.cmd, overlayLineVertices, 1, 0, 0);
    }
    vkCmdEndRenderPass(b.cmd);

    // ── The compositor's buffer: the scene, then what looks through it ──
    // ── Pass 2: glass and see-through geometry into linear HDR (`hdrResolved`) ──
    VkRenderPassBeginInfo presentBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = presentPass,
      .framebuffer = t.hdrPresentFramebuffer,
      .renderArea = {{0, 0}, {t.width, t.height}},
    };
    vkCmdBeginRenderPass(b.cmd, &presentBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1,
                            1, &t.sceneSet, 0, nullptr);
    if (!hasMsaa()) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copyPipeline);
      vkCmdDraw(b.cmd, 3, 1, 0, 0);
    }
    // Normals hide the glass: what is under it is what the view is for.
    if (!frame.glass.empty() && !showNormals) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, glassPipeline);
      for (const Draw &draw : frame.glass) {
        vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
        vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, 1, 0, 0, draw.first);
      }
    }
    if (!frame.seeThrough.empty()) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, blendPipeline);
      for (const Draw &draw : frame.seeThrough) {
        vkCmdBindVertexBuffers(b.cmd, 0, 1, &draw.mesh->vertices.buffer, &zero);
        vkCmdBindIndexBuffer(b.cmd, draw.mesh->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(b.cmd, draw.mesh->indexCount, 1, 0, 0, draw.first);
      }
    }
    vkCmdEndRenderPass(b.cmd);

    // ── Pass 3: 5-level HDR bloom downsample + additive tent upsample ──
    for (uint32_t i = 0; i < kBloomMips; ++i) {
      const uint32_t srcW = (i == 0) ? t.width : t.bloomWidth[i - 1];
      const uint32_t srcH = (i == 0) ? t.height : t.bloomHeight[i - 1];
      VkDescriptorSet srcSet = (i == 0) ? t.hdrResolvedSet : t.bloomSet[i - 1];
      VkRenderPassBeginInfo downBegin{
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = bloomDownPass,
        .framebuffer = t.bloomFb[i],
        .renderArea = {{0, 0}, {t.bloomWidth[i], t.bloomHeight[i]}},
      };
      VkViewport bvp{0, 0, float(t.bloomWidth[i]), float(t.bloomHeight[i]), 0, 1};
      VkRect2D bsc{{0, 0}, {t.bloomWidth[i], t.bloomHeight[i]}};
      PostPush bp{{1.0f / float(srcW), 1.0f / float(srcH), i == 0 ? 1.0f : 0.0f, 0.95f}};
      vkCmdBeginRenderPass(b.cmd, &downBegin, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomDownPipeline);
      vkCmdSetViewport(b.cmd, 0, 1, &bvp);
      vkCmdSetScissor(b.cmd, 0, 1, &bsc);
      vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomLayout,
                              0, 1, &srcSet, 0, nullptr);
      vkCmdPushConstants(b.cmd, bloomLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof bp, &bp);
      vkCmdDraw(b.cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(b.cmd);
    }
    for (int i = int(kBloomMips) - 2; i >= 0; --i) {
      const uint32_t srcW = t.bloomWidth[i + 1];
      const uint32_t srcH = t.bloomHeight[i + 1];
      VkRenderPassBeginInfo upBegin{
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = bloomUpPass,
        .framebuffer = t.bloomFb[i],
        .renderArea = {{0, 0}, {t.bloomWidth[i], t.bloomHeight[i]}},
      };
      VkViewport bvp{0, 0, float(t.bloomWidth[i]), float(t.bloomHeight[i]), 0, 1};
      VkRect2D bsc{{0, 0}, {t.bloomWidth[i], t.bloomHeight[i]}};
      PostPush bp{{1.5f / float(srcW), 1.5f / float(srcH), 0.0f, 0.0f}};
      vkCmdBeginRenderPass(b.cmd, &upBegin, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomUpPipeline);
      vkCmdSetViewport(b.cmd, 0, 1, &bvp);
      vkCmdSetScissor(b.cmd, 0, 1, &bsc);
      vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bloomLayout,
                              0, 1, &t.bloomSet[i + 1], 0, nullptr);
      vkCmdPushConstants(b.cmd, bloomLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof bp, &bp);
      vkCmdDraw(b.cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(b.cmd);
    }

    // ── Pass 4: AgX tonemap + bloom composite + crisp sRGB 3D overlays ──
    VkRenderPassBeginInfo compBegin{
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = compositePass,
      .framebuffer = exportViaCopy ? t.compositeFramebuffer : b.framebuffer,
      .renderArea = {{0, 0}, {t.width, t.height}},
    };
    // Normals are colours to read, not light: no bloom, no tone curve.
    PostPush tmPush{{1.0f, 0.22f, showNormals ? 1.0f : 0.0f, 0.0f}};
    vkCmdBeginRenderPass(b.cmd, &compBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemapPipeline);
    vkCmdSetViewport(b.cmd, 0, 1, &viewport);
    vkCmdSetScissor(b.cmd, 0, 1, &scissor);
    vkCmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemapLayout,
                            0, 1, &t.tonemapSet, 0, nullptr);
    vkCmdPushConstants(b.cmd, tonemapLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof tmPush, &tmPush);
    vkCmdDraw(b.cmd, 3, 1, 0, 0);

    // Overlays last (transform gizmos): drawn in crisp sRGB after tonemapping.
    if (overlayTriVertices > 0 || overlayLineVertices > 0) {
      vkCmdPushConstants(b.cmd, layout,
                         VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         0, sizeof push, &push);
    }
    if (overlayTriVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, overlayTriPipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayTris.buffer, &zero);
      vkCmdDraw(b.cmd, overlayTriVertices, 1, 0, 0);
    }
    if (overlayLineVertices > 0) {
      vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, linePipeline);
      vkCmdBindVertexBuffers(b.cmd, 0, 1, &b.overlayLines.buffer, &zero);
      vkCmdDraw(b.cmd, overlayLineVertices, 1, 0, 0);
    }
    vkCmdEndRenderPass(b.cmd);

    // Handed to the compositor's device: GENERAL, released to EXTERNAL —
    // the pair its importer acquires from.
    if (exportViaCopy) {
      VkImageMemoryBarrier preCopy[2] = {
        {
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = t.composite,
          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        },
        {
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .srcAccessMask = 0,
          .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
          .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = b.image,
          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        },
      };
      vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 2, preCopy);
      VkImageCopy region{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .extent = {t.width, t.height, 1},
      };
      vkCmdCopyImage(b.cmd, t.composite, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     b.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      VkImageMemoryBarrier release{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = 0,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = queueFamily,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .image = b.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &release);
    } else {
      VkImageMemoryBarrier release{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = 0,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = queueFamily,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
        .image = b.image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      vkCmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &release);
    }
    vkEndCommandBuffer(b.cmd);
  }
};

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
