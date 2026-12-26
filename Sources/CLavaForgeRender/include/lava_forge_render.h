// LavaForge's renderer: a headless Vulkan device on the compositor's GPU,
// drawing into dma-bufs the compositor imports.
//
// Nothing here knows about a window, a socket or
// the compositor: it is handed a render node and a list of modifiers, makes
// buffers, draws into one when asked, and says when the drawing is done with
// a sync_file. Who gets the buffers and the fence is the caller's business.
#ifndef LAVA_FORGE_RENDER_H
#define LAVA_FORGE_RENDER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LFRenderer LFRenderer;

/// One exported buffer, described the way `AttachVideoBuffer` wants it.
/// `fd` is a new descriptor the caller owns and must close.
typedef struct {
  int32_t fd;
  uint32_t width;
  uint32_t height;
  uint32_t fourcc;
  uint64_t modifier;
  uint32_t offset;
  uint32_t stride;
} LFBufferInfo;

/// One vertex of a 3D overlay (transform gizmos): world position and sRGB RGBA.
typedef struct {
  float position[3];
  float color[4];
} LFOverlayVertex;

/// One vertex of a mesh, as the vertex shader reads it.
typedef struct {
  float position[3];
  float normal[3];
  float uv[2];
} LFVertex;

/// Shading models for `LFMaterial::shading_model`.
#define LF_SHADING_PBR     0u
#define LF_SHADING_GLASS   1u
#define LF_SHADING_WAX     2u
#define LF_SHADING_UNLIT   3u
#define LF_SHADING_VOXEL   4u

/// A material in the renderer's GPU material table.
typedef struct {
  /// sRGB base colour, alpha last.
  float color[4];
  /// PBR metallic (0…1) and perceptual roughness (0.04…1; <= 0 uses 0.45).
  float metallic;
  float roughness;
  /// 0…1 emissive share (HDR-capable).
  float emissive;
  /// Normal-map strength (0…1).
  float normal_strength;
  /// LF_SHADING_PBR, LF_SHADING_GLASS, LF_SHADING_WAX, or LF_SHADING_UNLIT.
  uint32_t shading_model;
  /// Glass: index of refraction and thickness in mesh-local units.
  float ior;
  float thickness;
  /// Squares per side on the top face, for a ground plane; 0 for none.
  float checker;
  /// Texture indices (-1 = none): albedo, normal, metallic-roughness, emissive.
  int32_t albedo_tex;
  int32_t normal_tex;
  int32_t mr_tex;
  int32_t emissive_tex;
} LFMaterial;

/// One mesh to draw, somewhere. Column-major, like everything Vulkan reads.
typedef struct {
  float model[16];
  /// sRGB, alpha last (used when `material == 0`).
  float color[4];
  /// What `lf_renderer_create_mesh` returned.
  uint32_t mesh;
  /// Squares per side on the top face, for a ground plane; 0 for none.
  float checker;
  uint32_t selected;
  /// Outline the edges of the unit cube: only right for a mesh whose local
  /// coordinates are that cube's.
  uint32_t cube_edges;
  /// 0…1, the share of the colour shown whatever the light. An alpha below
  /// one in `color` draws it see-through, after everything opaque.
  float emissive;
  /// Non-zero: glass, `color` its tint. What is behind it is seen along the
  /// view ray refracted at `ior` and carried `thickness` (world units) into
  /// it, with a reflection that grows at grazing angles.
  uint32_t glass;
  float ior;
  float thickness;
  /// PBR metallic (0 = dielectric, 1 = metal) and perceptual roughness (0…1;
  /// <= 0 uses the renderer's default 0.45).
  float metallic;
  float roughness;
  /// What `lf_renderer_create_material` returned, or 0 to build a transient
  /// material row from the inline fields above.
  uint32_t material;
  /// Offset from chunk-local to volume-local material coordinates. The
  /// voxel model matrix already includes this translation for geometry.
  float voxel_origin[3];
  /// A planet's datum radius in volume units, centred on the volume's
  /// origin, or 0. Rock beds then follow the height above it instead of
  /// the volume's y axis.
  float voxel_planet_radius;
  /// Non-zero when this voxel ground lies under the ocean set with
  /// lf_renderer_set_ocean, whose surface is `voxel_sea_level` above
  /// `voxel_planet_radius`.
  uint32_t voxel_ocean;
  float voxel_sea_level;
  /// Non-zero for ground without air over it: its dirt is grey dust.
  uint32_t voxel_airless;
} LFInstance;

/// Light kinds for `LFLight::kind`.
#define LF_LIGHT_DIRECTIONAL 0u
#define LF_LIGHT_POINT       1u
#define LF_LIGHT_SPOT        2u

/// One scene light, evaluated by the PBR surface and glass shaders.
typedef struct {
  /// World position (point / spot).
  float position[3];
  /// LF_LIGHT_DIRECTIONAL, LF_LIGHT_POINT, or LF_LIGHT_SPOT.
  uint32_t kind;
  /// World-space direction the light shines (directional / spot, normalized).
  float direction[3];
  /// Attenuation range in world units (0 = infinite inverse-square).
  float range;
  /// sRGB light colour.
  float color[3];
  /// Linear HDR intensity multiplier.
  float intensity;
  /// Spot inner/outer cone cosines (`cos(angle)`).
  float inner_cos;
  float outer_cos;
  /// Physical bulb/emitter radius in world units (softens specular & near-field).
  float radius;
  float _pad;
} LFLight;

/// One bone of a skeletal surface, in its volume's space: a point
/// (`end == start`) or a segment whose reach follows an outline. Its field
/// is (1 − q²)³ inside, with d the offset from the nearest point of the
/// segment, r the reach there — a smooth curve through `reach` at `start`,
/// `reach_middle` a third and two thirds along, and `reach_end` (Bone.radius
/// in wax.hpp) — and q² = (dx² + dz² + (dy / squash)²) / r².
typedef struct {
  float start[3];
  float reach;
  float end[3];
  float reach_end;
  /// Up and down over across: below 1 a lens, above an egg.
  float squash;
  /// 0…1, for the wax's glow where this bone dominates.
  float temperature;
  float reach_middle[2];
} LFBlob;

/// Live-tunable parameters for the GPU FLIP/PIC fluid simulation.
typedef struct {
  uint32_t steps;
  float heater_power;
  float glass_cooling;
  float room_temp;
  float buoyancy;
  float crossover_temp;
  float surface_tension;
  float hot_wax_drag;
  float viscosity_sensitivity;
  float liquid_drag;
  float wax_heat_diffusion;
  float cohesion;
} LFFluidParams;

#define LF_MAX_BLOBS 64

/// A surface the GPU makes this frame from blobs: their summed field's
/// crossing of `threshold` over the box, closed at its walls. Drawn with
/// `model`, like an instance, and shaded as wax: hottest, so brightest, at
/// the bottom of the box, where its lamp would be.
typedef struct {
  /// What `lf_renderer_create_volume` returned.
  uint32_t volume;
  float model[16];
  float color[4];
  float emissive;
  /// The intensity of the bulb under this wax (`MetaballVolume.bulbIntensity`):
  /// the wax's own glow is the bulb's light, so it scales with it, relative
  /// to 4.8. 0 means 4.8.
  float bulb;
  uint32_t selected;
  float box_min[3];
  float box_max[3];
  float threshold;
  /// Simulation time step in seconds (0 when paused).
  float dt;
  /// Non-zero to reinitialize the fluid particles to the bottom wax pool.
  uint32_t reset;
  /// Live physics knobs for the fluid simulation.
  LFFluidParams fluid;
  /// When non-empty, the surface is these metaballs' (the lamp model,
  /// LavaLampModel) and the fluid simulation does not run; at most
  /// LF_MAX_BLOBS are drawn.
  const LFBlob *blobs;
  uint32_t blob_count;
  /// What `lf_renderer_create_material` returned, or 0 to build a transient
  /// wax material row from `color` and `emissive`.
  uint32_t material;
} LFVolume;

typedef struct {
  float view_proj[16];
  /// Where the camera is, for the selection's rim light; `[3]` unused.
  float eye[4];
  float clear[4];
} LFCamera;

/// Opens a device on the GPU `render_node` names (render or primary node) and
/// keeps the modifiers of `modifiers` this device can also render into.
/// NULL with a reason in `error` when there is no such device, it cannot
/// export dma-bufs, or no modifier is common to both sides.
LFRenderer *lf_renderer_create(const char *render_node,
                               const uint64_t *modifiers, size_t modifier_count,
                               char *error, size_t error_capacity);

/// Creates a renderer with an explicit ray tracing preference. GPUs without
/// ray query support use raster shadows.
LFRenderer *lf_renderer_create_with_ray_tracing(
    const char *render_node, const uint64_t *modifiers, size_t modifier_count,
    int ray_tracing, char *error, size_t error_capacity);

void lf_renderer_destroy(LFRenderer *renderer);

/// Samples for each pixel of the scene (MSAA) until it is told otherwise.
#define LF_DEFAULT_SAMPLES 4
/// Smoother edges against memory and time: 1 (none), 2, 4 or 8. The most the
/// GPU has up to `samples` is taken, and returned. 0 with a reason in `error`
/// when that failed, and it stays as it was.
uint32_t lf_renderer_set_samples(LFRenderer *renderer, uint32_t samples, char *error,
                                 size_t error_capacity);

/// Borrowed Vulkan handles owned by `renderer`, for external compute passes
/// (e.g. `CLavaForgeCMS`'s `GpuBrickMesher`) sharing the same device and queue.
typedef struct LFRenderVulkanContext {
  void *physical_device;
  void *device;
  void *queue;
  uint32_t queue_family;
  uint32_t graphics_family;
  void *queue_mutex; // borrowed by lf_cms_set_shared_gpu_context
  void *allocator;   // the renderer's VmaAllocator, likewise borrowed
} LFRenderVulkanContext;

void lf_renderer_get_vulkan_context(LFRenderer *renderer,
                                    LFRenderVulkanContext *out);

/// Replaces the buffer set of render target `target` (0 = main viewport,
/// 1 = camera preview) with `count` new ones at this size.
int lf_renderer_allocate_target(LFRenderer *renderer, uint32_t target,
                                uint32_t width, uint32_t height,
                                uint32_t count, LFBufferInfo *out,
                                char *error, size_t error_capacity);

/// Frees all GPU buffers owned by render target `target` (e.g. when closing
/// a camera preview window).
void lf_renderer_release_target(LFRenderer *renderer, uint32_t target);

/// Render targets from this one on are pictures, up to LF_MAX_PICTURES:
/// square, never exported, read by the sky of the frames after them.
#define LF_TARGET_PICTURES 2u
#define LF_MAX_PICTURES 3u
#define LF_PICTURE_BUFFERS 3u

/// Makes picture `picture` `size` pixels wide, unless it is, and returns its
/// texture, or -1. Draw it with lf_renderer_draw_target and a clear alpha of
/// 0, into buffers 0 to LF_PICTURE_BUFFERS - 1 in turn. Another size waits
/// for the GPU.
int32_t lf_renderer_allocate_picture(LFRenderer *renderer, uint32_t picture, uint32_t size,
                                     char *error, size_t error_capacity);

/// Convenience wrapper for `lf_renderer_allocate_target` on target 0.
int lf_renderer_allocate(LFRenderer *renderer, uint32_t width, uint32_t height,
                         uint32_t count, LFBufferInfo *out,
                         char *error, size_t error_capacity);

/// Uploads a mesh, once, into memory on the GPU. Returns its handle, never 0,
/// or 0 with a reason in `error`. Indices are triangles, counter-clockwise
/// seen from outside; each must name one of `vertex_count` vertices.
uint32_t lf_renderer_create_mesh(LFRenderer *renderer,
                                 const LFVertex *vertices, uint32_t vertex_count,
                                 const uint32_t *indices, uint32_t index_count,
                                 char *error, size_t error_capacity);
/// Gives a mesh simpler versions of itself, made from the same vertices it was
/// created with. It is drawn with the simplest one that looks the same at its
/// distance; they are freed with it. For meshes without textures: how a
/// texture lies on them is not kept.
void lf_renderer_add_mesh_levels(LFRenderer *renderer, uint32_t mesh,
                                 const LFVertex *vertices, uint32_t vertex_count,
                                 const uint32_t *indices, uint32_t index_count);
/// Consumes a CMS flood publication, even on failure. The buffer contains
/// an indirect draw, vertices at byte 32, indices and a tiled RGBA grid.
uint32_t lf_renderer_import_flood(LFRenderer *renderer, void *owner, void (*release)(void *),
                                  void *buffer, void *ready, uint32_t index_offset,
                                  uint32_t grid_offset, uint32_t width, uint32_t height,
                                  int32_t *grid, char *error, size_t error_capacity);

/// Same as lf_renderer_create_mesh, without building a ray-tracing BLAS (for
/// raster-only surfaces such as lakes and volumetric water).
uint32_t lf_renderer_create_raster_mesh(LFRenderer *renderer,
                                        const LFVertex *vertices,
                                        uint32_t vertex_count,
                                        const uint32_t *indices,
                                        uint32_t index_count,
                                        char *error, size_t error_capacity);

/// Frees a mesh, after any frame drawing it. Unknown handles are ignored.
/// Never waits: the mesh is freed once the frames already submitted finish.
void lf_renderer_destroy_mesh(LFRenderer *renderer, uint32_t mesh);

/// Groups mesh creation: between these, lf_renderer_create_mesh records its
/// uploads and BLAS build, and the end submits them together and waits once,
/// instead of three submit-and-waits a mesh. Meshes made in a batch must not
/// be drawn before it ends. Returns 0 if the batch failed on the GPU, in
/// which case its meshes are gone and their handles name nothing.
void lf_renderer_begin_mesh_batch(LFRenderer *renderer);
int32_t lf_renderer_end_mesh_batch(LFRenderer *renderer);
/// Start a streaming batch if fewer than three uploads are in flight.
/// On zero, retry on the next tick. Pair with lf_renderer_submit_mesh_batch.
int32_t lf_renderer_try_begin_mesh_upload(LFRenderer *renderer);
/// Submit without waiting. Later draws on this renderer can use the handles.
/// Staging and BLAS scratch storage retire behind the submission fence.
int32_t lf_renderer_submit_mesh_batch(LFRenderer *renderer);

/// Room on the GPU for a metaball volume of this many cells along each axis
/// (2…256). Returns its handle, never 0, or 0 with a reason in `error`.
uint32_t lf_renderer_create_volume(LFRenderer *renderer, uint32_t x, uint32_t y,
                                   uint32_t z, char *error, size_t error_capacity);

/// Frees a volume, after any frame drawing it. Unknown handles are ignored.
/// Recreates a volume on the replacement renderer and copies its live fluid
/// particles. The surface and acceleration structures are generated on draw.
uint32_t lf_renderer_clone_volume(LFRenderer *destination, LFRenderer *source,
                                  uint32_t handle, char *error, size_t error_capacity);

void lf_renderer_destroy_volume(LFRenderer *renderer, uint32_t volume);

/// Adds a material to the GPU material table. Returns its handle, never 0,
/// or 0 with a reason in `error`.
uint32_t lf_renderer_create_material(LFRenderer *renderer,
                                     const LFMaterial *material,
                                     char *error, size_t error_capacity);

/// Updates an existing material handle in place. Unknown handles are ignored.
void lf_renderer_update_material(LFRenderer *renderer, uint32_t material,
                                 const LFMaterial *data);

/// Frees a material handle. Unknown handles are ignored.
void lf_renderer_destroy_material(LFRenderer *renderer, uint32_t material);

/// Decodes encoded image bytes (PNG, JPEG, etc.) and uploads a mipmapped
/// texture into the bindless texture table. Set `srgb` to non-zero for colour
/// maps (base colour, emissive) and 0 for linear data maps (normal,
/// metallic-roughness). Returns its 0-based bindless index (>= 0), or -1 on error.
int32_t lf_renderer_create_texture_encoded(LFRenderer *renderer,
                                           const uint8_t *bytes,
                                           size_t byte_count,
                                           uint32_t srgb,
                                           char *error,
                                           size_t error_capacity);

/// Uploads raw RGBA8 pixels with full mipmaps into the bindless texture table.
/// Returns its 0-based bindless index (>= 0), or -1 on error.
int32_t lf_renderer_create_texture_rgba8(LFRenderer *renderer,
                                         const uint8_t *rgba,
                                         uint32_t width, uint32_t height,
                                         uint32_t srgb,
                                         char *error,
                                         size_t error_capacity);

/// Rewrites a texture made by `lf_renderer_create_texture_rgba8` (or
/// `_encoded`) in place, mips included: same slot, so materials naming it
/// need no update. `width` and `height` must match the texture's. Frames
/// already submitted finish with the old pixels; the call waits for the
/// upload. Returns 0, or -1 with a reason in `error`.
int lf_renderer_update_texture_rgba8(LFRenderer *renderer, int32_t texture,
                                     const uint8_t *rgba,
                                     uint32_t width, uint32_t height,
                                     char *error, size_t error_capacity);

/// Frees a bindless texture slot. Negative or unknown indices are ignored.
void lf_renderer_destroy_texture(LFRenderer *renderer, int32_t texture);

/// Loads an equirectangular Radiance `.hdr` environment map with full mipmaps
/// for roughness-based IBL and sets it as the active environment. Pass NULL or
/// 0 bytes to revert to the built-in procedural studio gradient.
/// Returns 0 on success, -1 with a reason in `error`.
int lf_renderer_set_environment_hdr(LFRenderer *renderer,
                                    const uint8_t *bytes,
                                    size_t byte_count,
                                    char *error,
                                    size_t error_capacity);

/// Loads a 6-face cubemap (PNG, JPEG, HDR, etc.) in Vulkan layer order:
/// [+X, -X, +Y, -Y, +Z, -Z], generates full mipmaps, and sets it as the active
/// skybox and environment cubemap. Pass NULL for `face_bytes` to clear the
/// skybox. All 6 faces must decode to the same square dimensions.
/// Returns 0 on success, -1 with a reason in `error`.
int lf_renderer_set_skybox_cubemap(LFRenderer *renderer,
                                   const uint8_t *const face_bytes[6],
                                   const size_t face_sizes[6],
                                   char *error,
                                   size_t error_capacity);

/// Reads back the last rendered frame of `target` (buffer `index`) from the GPU
/// and encodes it as PNG. Returns a heap buffer (free with `lf_free`) and sets
/// `*out_bytes`, `*out_width`, `*out_height`, or NULL with a reason in `error`.
uint8_t *lf_renderer_readback_png(LFRenderer *renderer, uint32_t target,
                                  uint32_t index, size_t *out_bytes,
                                  uint32_t *out_width, uint32_t *out_height,
                                  char *error, size_t error_capacity);

/// Frees memory returned by `lf_renderer_readback_png`.
void lf_free(void *ptr);

/// Sets the active scene lights for subsequent draws (up to 64). Passing
/// `count == 0` restores a default studio directional key light.
void lf_renderer_set_lights(LFRenderer *renderer, const LFLight *lights,
                            uint32_t count);

/// A planet's ocean: a sphere of water drawn over everything opaque, with
/// the voxel terrain under it tinted by the water its light crosses.
typedef struct {
  /// The planet's centre in the world space of the frames that follow (the
  /// same space as instance models, so eye-relative when they are).
  float center[3];
  /// Sea level from the centre, in world units.
  float radius;
  /// Linear colour the water scatters, as sunlit deep water looks.
  float color[3];
  /// 1 for clear ocean water; higher sees deeper, lower is murkier.
  float clarity;
  /// Seconds, for the waves.
  float time;
  /// Where the planet holds water: a texture from
  /// lf_renderer_create_texture_rgba8 holding lf_cms_water_atlas's
  /// atlas, and its cells per face edge. With `water_map_cells` 0 all ground
  /// below `radius` is under water.
  int32_t water_map;
  uint32_t water_map_cells;
  /// The sea's height above the planet's datum radius, as the map stores it.
  float sea_level;
  /// Rows of the rotation from world to planet-local directions, the frame
  /// the map is in. All zero means identity.
  float to_local[9];
  /// World units per planet unit; 0 means 1.
  float scale;
  /// The lakes' surfaces: a mesh from lf_renderer_create_mesh in planet
  /// space (lf_cms_water_lakes), drawn shaded as the sea; 0 for none.
  uint32_t lakes;
  /// The rivers' surfaces (lf_cms_rivers_mesh, planet space), or 0, and how
  /// far from the eye the mesh reaches, in world units: they fade out there.
  uint32_t rivers;
  float river_reach;
  /// Those of them whose water is changing, apart from the rest; 0 for none.
  uint32_t river_waves;
  /// How far the water has changed from where it started to where it
  /// settles (lf_cms_ground_water with a previous water), eased, 0 to 1. At
  /// 1 or more only the map's first layer is read; below, `water_map` must
  /// hold two (lf_cms_water_atlas's layers).
  float water_progress;
  /// How many layers `water_map` holds (lf_cms_water_atlas's). One more than
  /// its levels need means the last holds each cell's bed, so ground well
  /// below a lake's bed, a cave, is not drawn under its water. 0: unknown,
  /// no bed.
  uint32_t water_layers;
  /// Volumetric water: the surface of lf_cms_flood_mesh, a mesh from
  /// lf_renderer_create_mesh in planet space with normals out of the water,
  /// drawn shaded as the lakes; 0 for none.
  uint32_t flood;
  /// Where that water is (lf_cms_flood_grid): a texture from
  /// lf_renderer_create_texture_rgba8 of the grid's bytes, and the grid's
  /// cells, first cell, z slices per texture row and metres per cell. Ground
  /// is drawn through the water between it and the eye. `flood_spacing` 0
  /// for none. `flood_tiles` 0 with `flood_cells[1]` 0 is a 2.5D map
  /// instead (a hybrid flood's): `flood_cells[0]` by `flood_cells[2]`
  /// cells of four float texels, the floor and surface of two water layers,
  /// under a header row (water.glsl's floodMap).
  int32_t flood_grid;
  int32_t flood_origin[3];
  uint32_t flood_cells[3];
  uint32_t flood_tiles;
  float flood_spacing;
  /// Non-zero for a planet without a sea: the ocean only carries its frame,
  /// centre, rotation and scale, for the volumetric water, and draws no sea
  /// and no lakes. `radius` is then the datum's.
  uint32_t no_sea;
  /// Non-zero for a flat volume's frame (radius 0, with `no_sea`): up is
  /// the frame's +y everywhere instead of away from its centre, as the flat
  /// volume's flood falls along -y.
  uint32_t flat;
  /// The planet's pull, m/s2, which sets how fast its waves run; 0 means 9.81.
  float gravity;
} LFOcean;

/// The ocean for the frames after this, or NULL for none. One ocean at a
/// time: voxel instances with `voxel_ocean` set are the ground beneath it.
void lf_renderer_set_ocean(LFRenderer *renderer, const LFOcean *ocean);

#define LF_MAX_SKY_BODIES 8u

/// A moon or a planet in the sky. Directions are unit, in world space.
typedef struct {
  float direction[3];
  /// Half its width in radians.
  float angular_radius;
  /// Linear, what it reflects.
  float color[3];
  /// How much of the sun's light reaches it, 0 in the planet's shadow.
  float sunlight;
  float towards_sun[3];
  /// Non-zero for one with air, seas and clouds.
  uint32_t living;
  /// A picture of it to show instead (lf_renderer_allocate_picture), drawn
  /// from the eye with the body's direction ahead: 1 and its texture, or 0
  /// for none. Then `right` is the picture's right, at right angles to
  /// `direction`, and `picture_half` the tangent of half its field of view.
  uint32_t picture;
  float right[3];
  float picture_half;
} LFSkyBody;

/// A planet's air and what is beyond it. It is drawn behind everything and
/// lights everything, in place of the environment map; directional lights
/// whose position is (1, 0, 0) are its sun and moons, which it colours and
/// lets set.
typedef struct {
  /// Non-zero without air: a black sky by day, and hard light.
  uint32_t airless;
  /// The planet's centre, in the instances' world space, and radius.
  float center[3];
  float radius;
  float sun_direction[3];
  float sun_angular_radius;
  /// Linear.
  float sun_color[3];
  /// How much of the sun is not covered by a moon.
  float sun_shown;
  /// Rows of the turn from the world's axes to those the stars stand still in.
  float to_system[9];
  /// Non-zero for the sky of a picture: only the air is drawn, and what is
  /// behind it is left to show through.
  uint32_t only_air;
  /// Farthest first.
  uint32_t body_count;
  LFSkyBody bodies[LF_MAX_SKY_BODIES];
} LFSky;

/// The sky for the frames after this, or NULL for none.
void lf_renderer_set_sky(LFRenderer *renderer, const LFSky *sky);
/// The intensity its sun's light should have, over the air.
float lf_sky_sun_strength(void);

/// Debug views, for `lf_renderer_set_debug_view`: surfaces coloured by their
/// interpolated normal (world space, xyz → rgb, unlit, no glass), and every
/// opaque triangle's edges over whatever is drawn.
#define LF_DEBUG_NORMALS   1u
#define LF_DEBUG_WIREFRAME 2u

/// LF_DEBUG_* flags for the frames after this; 0 is the scene as lit. A
/// device without `fillModeNonSolid` draws no wireframe.
void lf_renderer_set_debug_view(LFRenderer *renderer, uint32_t flags);

/// Instances that stand still, kept by the renderer and drawn in every frame
/// until removed: nothing is passed or worked out again for them, and those
/// out of view cost next to nothing. Their models are relative to `origin`,
/// a point of the world in doubles, near them. They must be opaque and have
/// no `material` of their own; keep things that are seen together in one
/// group, some tens of metres across. Returns a handle, or 0 when none of
/// the meshes exists.
uint32_t lf_renderer_add_group(LFRenderer *renderer, const double origin[3],
                               const LFInstance *instances, uint32_t count);
void lf_renderer_remove_group(LFRenderer *renderer, uint32_t group);
/// Which point of the world is 0 in the cameras and instances of the draws
/// that follow; 0 until it is set.
void lf_renderer_set_frame_origin(LFRenderer *renderer, const double origin[3]);

/// Draws into buffer `index` of render target `target` (0 = main, 1 = camera
/// preview). Set `step_volumes` to 0 on secondary targets so the fluid
/// simulation does not advance twice per frame.
/// `depth_line_vertices` is the prefix of `overlay_lines` drawn with depth
/// testing in the scene pass (debug wireframes, sculpt brush preview); the
/// remaining line vertices draw on top in the composite pass (transform gizmos).
int lf_renderer_draw_target(LFRenderer *renderer, uint32_t target, uint32_t index,
                            const LFCamera *camera,
                            const LFInstance *instances, uint32_t instance_count,
                            const LFVolume *volumes, uint32_t volume_count,
                            uint32_t step_volumes,
                            const LFOverlayVertex *overlay_lines,
                            uint32_t overlay_line_vertices,
                            uint32_t depth_line_vertices,
                            const LFOverlayVertex *overlay_tris,
                            uint32_t overlay_tri_vertices);

/// Convenience wrapper for `lf_renderer_draw_target` on target 0 with `step_volumes = 1`.
int lf_renderer_draw(LFRenderer *renderer, uint32_t index,
                     const LFCamera *camera,
                     const LFInstance *instances, uint32_t instance_count,
                     const LFVolume *volumes, uint32_t volume_count,
                     const LFOverlayVertex *overlay_lines,
                     uint32_t overlay_line_vertices,
                     const LFOverlayVertex *overlay_tris,
                     uint32_t overlay_tri_vertices);

/// The device's name, for the log.
const char *lf_renderer_device_name(const LFRenderer *renderer);

/// Live renderer diagnostics for target 0 (main viewport).
typedef struct LFRendererStats {
  uint32_t triangles;
  uint32_t draw_calls;
  uint32_t width;
  uint32_t height;
  uint32_t ray_tracing;
  uint32_t samples;
  float vram_used_mb;
  float vram_budget_mb;
} LFRendererStats;

void lf_renderer_stats(const LFRenderer *renderer, LFRendererStats *out_stats);

/// Watches `dir` with inotify for GLSL edits (`.vert`, `.frag`, `.comp`,
/// `.glsl`). Passing NULL or "" disables watching. By default `lf_renderer_create`
/// watches `LAVA_FORGE_SHADERS` if set, otherwise the source tree's shaders
/// folder when present. Returns 1 when a watch is active, 0 otherwise.
int lf_renderer_watch_shaders(LFRenderer *renderer, const char *dir);

/// Non-blocking inotify file descriptor for polling alongside the engine loop,
/// or -1 when shader watching is inactive.
int lf_renderer_shader_watch_fd(const LFRenderer *renderer);

/// Drains queued shader inotify events, recompiles changed shaders with
/// `glslangValidator`, and atomically swaps their pipelines. Failed compiles
/// log to stderr and keep the previous pipelines live. Returns the number of
/// pipelines reloaded (0 when nothing changed or compilation failed).
int lf_renderer_poll_shaders(LFRenderer *renderer);

/// Has the kernel send `signal` to this process when its parent exits, and
/// reports whether the parent is still `parent`. Here rather than in Swift
/// because `prctl` is variadic, and variadic C does not import.
int lf_die_with_parent(int parent, int signal);

// ─── Embedded Canvas 2D GPU Renderer (shared VkDevice) ───────────────────────

/// Initializes Canvas (`RenderDevice::initBorrowed`) on this renderer's existing
/// `VkDevice`, `VmaAllocator`, and graphics queue mutex. Idempotent; returns 1 on
/// success, 0 on error.
int lf_renderer_canvas_init(LFRenderer *renderer, char *error, size_t error_capacity);

/// Registers a TrueType/OpenType font at `pixel_size` into the shared Canvas
/// glyph atlas (FreeType/HarfBuzz). Returns a non-negative `fontId`, or -1 on error.
int32_t lf_renderer_canvas_register_font(LFRenderer *renderer, const char *path,
                                         float pixel_size);

/// Creates an offscreen GPU-sampled Canvas surface (e.g. for a 3D HMI screen or
/// in-engine HUD overlay) and binds its resolved `VkImageView` directly into the
/// renderer's bindless texture table (`*out_texture_slot`) with zero CPU copies.
/// Returns a 1-based `surface_id`, or -1 on error.
int32_t lf_renderer_canvas_create_surface(LFRenderer *renderer,
                                          uint32_t width, uint32_t height,
                                          int transparent,
                                          int32_t *out_texture_slot,
                                          char *error, size_t error_capacity);

/// Replays a Canvas `DrawList` (32-byte `DrawCommand` array, 16-byte `GlyphInstance`
/// array, 8-byte `MeshVertex` array, 16-byte `GradientDesc` array) into `surface_id`
/// on the shared `VkDevice` and transitions the resolved texture to
/// `SHADER_READ_ONLY_OPTIMAL`. Returns 1 on success, 0 on error.
int lf_renderer_canvas_render_drawlist(LFRenderer *renderer,
                                       int32_t surface_id,
                                       const void *commands, uint32_t command_count,
                                       const void *glyphs, uint32_t glyph_count,
                                       const void *mesh_vertices, uint32_t mesh_vertex_count,
                                       const void *gradients, uint32_t gradient_count);

/// Resizes an offscreen Canvas surface and rebinds its bindless texture slot.
/// Returns 1 on success, 0 on error.
int lf_renderer_canvas_resize_surface(LFRenderer *renderer, int32_t surface_id,
                                      uint32_t width, uint32_t height, float scale);

/// Destroys an offscreen Canvas surface and releases its bindless texture slot.
void lf_renderer_canvas_destroy_surface(LFRenderer *renderer, int32_t surface_id);

/// High-level 2D item for `lf_renderer_canvas_draw_items` (shapes UTF-8 text
/// with HarfBuzz + FreeType on the C++ side and renders via Canvas on the GPU).
typedef struct LFCanvasItem {
  /// 0 = filled rect, 1 = rounded rect, 2 = border rect, 3 = UTF-8 text,
  /// 4 = line from (x, y) to (w, h), `aux` wide.
  uint32_t kind;
  float x;
  float y;
  float w;
  float h;
  /// sRGB RGBA8 little-endian (R in low byte, A in high byte).
  uint32_t color;
  /// Corner radius (kind 1/2), or font pixel size (kind 3).
  float aux;
  /// Border thickness (kind 2), or text align: 0 = left, 1 = center, 2 = right (kind 3).
  uint32_t param;
  /// NUL-terminated UTF-8 string (kind 3; ignored for other kinds).
  const char *text;
} LFCanvasItem;

/// Shapes any text items with FreeType/HarfBuzz and renders `items` into
/// `surface_id` on the shared Vulkan device. Returns 1 on success, 0 on error.
int lf_renderer_canvas_draw_items(LFRenderer *renderer, int32_t surface_id,
                                  const LFCanvasItem *items, uint32_t count);

#ifdef __cplusplus
}
#endif

#endif
