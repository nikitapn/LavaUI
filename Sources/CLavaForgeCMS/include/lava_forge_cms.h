// C API over the Cubical Marching Squares (CMS) voxel terrain & CSG library.
// Exposes BrickField (octree of compact 8^3 Hermite bricks with CSG brushes,
// undo journal, raycasting, and binary save/load) and BrickMesher (incremental
// per-brick crack-free CMS meshing) to Swift without C++ interop friction.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LFCmsVolume LFCmsVolume;
/// A signed distance field baked from a triangle mesh, used as a sculpt brush.
typedef struct LFCmsStamp LFCmsStamp;

/// Analytic seed scenes matching `cms::Scene`.
typedef enum LFCmsScene {
  LF_CMS_SCENE_BOX = 0,
  LF_CMS_SCENE_SPHERE = 1,
  LF_CMS_SCENE_TORUS = 2,
  LF_CMS_SCENE_COMBO = 3,
  LF_CMS_SCENE_SMOOTH_UNION = 4,
  LF_CMS_SCENE_SADDLE = 5,
  LF_CMS_SCENE_HYPERBOLA = 6,
  LF_CMS_SCENE_TERRAIN = 7,
  LF_CMS_SCENE_RIDGED_MOUNTAINS = 8,
  LF_CMS_SCENE_PLANET = 9,
  /// A round one too, cratered, without air or water.
  LF_CMS_SCENE_MOON = 10,
} LFCmsScene;

/// Per-voxel terrain material IDs stored per corner in `BrickField`.
typedef enum LFCmsMaterial {
  LF_CMS_MAT_AUTO = 0, // procedural slope + elevation splatting
  LF_CMS_MAT_ROCK = 1,
  LF_CMS_MAT_DIRT = 2,
  LF_CMS_MAT_SNOW = 3,
  LF_CMS_MAT_ICE  = 4,
  LF_CMS_MAT_OIL  = 5, // soaked with it
  // Put there by somebody: looks as rock, or as LF_CMS_MAT_AUTO does, and has
  // no ore in it whatever vein goes through there. Rock painted or dug stays so.
  LF_CMS_MAT_FILLED_ROCK = 6,
  LF_CMS_MAT_FILLED = 7,
} LFCmsMaterial;

/// Interleaved mesh vertex matching `LFVertex` (32 bytes) byte-for-byte.
typedef struct LFCmsVertex {
  float position[3];
  float normal[3];
  float uv[2];
} LFCmsVertex;

/// Summary stats for the current field and mesh.
typedef struct LFCmsStats {
  uint32_t cells_per_side; // saturates at UINT32_MAX
  float cell_size;
  uint32_t live_bricks;
  uint32_t cached_bricks;
  uint32_t remeshed_bricks;
  uint32_t triangles;
  uint32_t open_loops;
  uint32_t edit_count;
  float last_remesh_ms;
  float last_assemble_ms;
  float last_gpu_ms;
  uint32_t using_gpu;
  /// Block counts per CutReason: [Coarsest, SecondCrossing, NormalAngle,
  /// ViewError, Balance, Fixed].
  uint32_t reason_counts[6];
} LFCmsStats;

LFCmsVolume *lf_cms_create(void);
void lf_cms_destroy(LFCmsVolume *vol);

/// Synchronous by default. With async enabled one worker owns meshing.
/// Poll on the owning thread to publish completed chunks. A busy volume
/// skips camera requests, so resubmit the current camera after publication.
/// Other field operations (including edits and saves) can wait for the worker.
/// A shared GPU queue must use the renderer's queue mutex or be exclusive.
void lf_cms_set_async(LFCmsVolume *vol, int32_t enabled);
/// 1 published, 0 idle, -1 in progress, -2 worker failed.
int32_t lf_cms_poll(LFCmsVolume *vol);

/// Generated CPU bricks only. The cut and its resident ring stay pinned even
/// if larger than the budget. Edited bricks are tracked separately.
typedef struct LFCmsCacheStats {
  size_t budget_bytes;
  size_t resident_bytes;
  size_t pinned_bytes;
  size_t edited_bytes;
  uint64_t evictions;
  size_t edit_budget_bytes;
  size_t pinned_edit_bytes;
  size_t decoded_page_bytes; // included in edited_bytes
  uint64_t page_reads;
  uint64_t page_evictions;
  uint64_t spill_writes;
  /// Reads of persisted coarse ancestors. A distant view of an edited file
  /// reads these instead of the fine pages counted in page_reads.
  uint64_t derived_page_reads;
  /// Edit and ancestor pages read ahead of a cut, and requests they served.
  uint64_t prefetch_reads;
  uint64_t prefetch_hits;
  /// Planet tiles: all disk reads (including the six roots and read-ahead),
  /// read-ahead alone, and requests served by read-ahead.
  uint64_t tile_reads;
  uint64_t tile_prefetch_reads;
  uint64_t tile_prefetch_hits;
} LFCmsCacheStats;

/// Default 64 MiB per volume. Zero retains only pinned and edited bricks.
/// The setting survives generation and snapshot loads.
void lf_cms_set_cache_budget(LFCmsVolume *vol, size_t bytes);
/// Default 128 MiB. Covers decoded edit pages and authored working bricks.
/// Active cut pins can exceed the limit. Zero keeps only those pins.
void lf_cms_set_edit_cache_budget(LFCmsVolume *vol, size_t bytes);
void lf_cms_cache_stats(const LFCmsVolume *vol, LFCmsCacheStats *out);
/// Compressed bytes of planet tiles and edit pages to read ahead, split
/// evenly. Each view refresh first reads its own pages on the I/O threads,
/// then queues the view the camera is heading for. Default 32 MiB; zero
/// reads only on demand. Read-ahead never changes what is meshed.
void lf_cms_set_read_ahead(LFCmsVolume *vol, size_t bytes);

/// Bakes an analytic seed scene into the brick octree and builds its mesh.
/// For reference and computation only: a baked field cannot be saved.
/// `extent` is the half-size of the cubic domain in world units (e.g. 64.0 for
/// terrain); `brick_depth` sets resolution (`8 << brick_depth` cells/side, e.g.
/// 2 = 32^3, 3 = 64^3, 4 = 128^3).
void lf_cms_bake(LFCmsVolume *vol, LFCmsScene scene, float extent,
                 int32_t brick_depth);

/// Attach an editable analytic field and mesh its initial view. Subsequent
/// lf_cms_refresh_view calls generate only newly needed bricks. pixel_error
/// is the target projected cell width. Stroke depth follows brush size.
/// A focal_px of zero or less keeps the volume's own lf_cms_set_lod settings
/// instead of starting at this view.
///
/// `edits` optionally names a v5 `.cms` overlay. Its source identity must
/// match the scene, extent and depth. On a mismatch or unreadable index the
/// call returns -1 with a message and leaves the volume and the file as they
/// were. Edit pages are read on demand from the open file.
int32_t lf_cms_generate(LFCmsVolume *vol, LFCmsScene scene, float extent,
                        int32_t max_depth, float eye_x, float eye_y, float eye_z,
                        float focal_px, float pixel_error, const char *edits,
                        char *error, size_t error_capacity);

/// Load shared terrain and recipe assets before replacing the current scene.
/// Returns NULL and a diagnostic on failure. A volume keeps its own reference
/// to the compiled operations, including while the initial cut runs asynchronously.
typedef struct LFCmsPlanet LFCmsPlanet;
LFCmsPlanet *lf_cms_planet_load(const char *path, char *error, size_t error_capacity);
void lf_cms_planet_destroy(LFCmsPlanet *planet);
double lf_cms_planet_outer_radius(const LFCmsPlanet *planet);

/// The ground a planet's water stands on: its elevation on a lattice of
/// 64 << level cells per face edge (clamped to the asset's finest), and how
/// far voxel edits have moved each column since. Building it reads the
/// whole lattice, about half a second at level 4: call it off the render
/// thread. It keeps no reference to the planet.
typedef struct LFCmsGround LFCmsGround;
LFCmsGround *lf_cms_planet_ground(const LFCmsPlanet *planet, uint32_t level,
                                  char *error, size_t error_capacity);
LFCmsGround *lf_cms_ground_copy(const LFCmsGround *ground);
/// How many cells a face of its map has along an edge.
uint32_t lf_cms_ground_cells(const LFCmsGround *ground);
void lf_cms_ground_destroy(LFCmsGround *ground);
/// Brings the ground up to date with the volume's edits: every edit a newly
/// generated or loaded volume holds, then each edit and undo since. Call
/// it on the thread that edits the volume, every frame while it answers
/// -1: the columns are measured on a job of their own (seconds after a
/// large brush), during which edits and cuts of the volume wait for it,
/// and a later call sets the result on the ground. Returns 1 when the
/// ground changed, 0 when not, and -1 while that job runs or the volume
/// is busy generating or cutting.
int32_t lf_cms_ground_follow(LFCmsGround *ground, LFCmsVolume *volume);

/// Seed lakes up to their spill elevations on the original terrain, then
/// redistribute finite volumes over edits. Pass the last accepted snapshot
/// for the same planet, resolution and sea level to carry volumes forward.
/// Only the visual transition starts at the interpolated progress (0..1).
/// `flags` is 0 or LF_CMS_WATER_WET_AT_ONCE. `held_cells`/`held_volumes`
/// (may be NULL) are lf_cms_flood_held's last answer: m³ per map cell a
/// flood holds of its own in the lakes' depth. The levels count it, so a
/// pit dug at a shore and filled from the lake is not paid for twice.
/// Reads both handles without modifying them. Call off the render thread.
/// Returns NULL with a diagnostic in error on failure.
typedef struct LFCmsWater LFCmsWater;
/// Cells the change wets show their new level at once instead of rising
/// from their bed. Pass it while a flood (lf_cms_flood_set_water) trades
/// with these lakes: the flood fills such cells itself, as lake water, and
/// stops drawing its own water there, so a lake rising from the bed left
/// ground that stood under water looking dry for seconds.
#define LF_CMS_WATER_WET_AT_ONCE 1u
LFCmsWater *lf_cms_ground_water(const LFCmsGround *ground, double sea_level,
                                const LFCmsWater *previous, float progress, uint32_t flags,
                                const uint32_t *held_cells, const double *held_volumes, uint32_t held_count,
                                char *error, size_t error_capacity);
/// Experimental CPU surface solver. Carry volume and momentum forward from
/// the last accepted flow snapshot. One tick is 50 ms. Zero applies terrain
/// changes without advancing time. Shares the atlas, mesh and trim API.
LFCmsWater *lf_cms_ground_flow(const LFCmsGround *ground, double sea_level,
                               const LFCmsWater *previous, uint32_t ticks,
                               char *error, size_t error_capacity);
int32_t lf_cms_water_moving(const LFCmsWater *water);
/// Cubic metres since seeding. The fixed sea lies outside the balance.
/// Runoff collects spills on planets with no sea. Includes dry basins.
typedef struct LFCmsWaterStats {
  uint32_t basin_count;
  double initial, stored, ocean_in, ocean_out, runoff, error;
  /// Net m³ handed to the volumetric water (lf_cms_water_exchange), part of
  /// the balance: error is stored + volumetric + runoff + ocean_out -
  /// ocean_in - initial.
  double volumetric;
} LFCmsWaterStats;
LFCmsWaterStats lf_cms_water_stats(const LFCmsWater *water);
/// The level each cell of the map settles at, laid out as `cells` of
/// lf_cms_flood_exchange: what the lakes are elsewhere, once they are handed
/// to lf_cms_ground_water_at. Borrowed until the water is destroyed.
const float *lf_cms_water_levels(const LFCmsWater *water, uint32_t *out_count);
/// The lakes of the same ground as somebody else worked them out: to look at
/// and to ask lf_cms_water_at. It has no volumes, and is nobody's `previous`
/// but for this call, which goes on from what that shows once settled.
LFCmsWater *lf_cms_ground_water_at(const LFCmsGround *ground, double sea_level, const LFCmsWater *previous,
                                   const float *levels, uint32_t count, char *error, size_t error_capacity);
/// How long the change takes, for the caller to ease `progress` over (see
/// LFOcean::water_progress); 0 when nothing changed or without `previous`.
float lf_cms_water_seconds(const LFCmsWater *water);
/// Frees the atlas and lake mesh once uploaded. The water can still be the
/// next one's `previous`.
void lf_cms_water_trim(LFCmsWater *water);
void lf_cms_water_destroy(LFCmsWater *water);
/// The water levels as an RGBA8 atlas of 6 * cells x layers * cells
/// texels, faces side by side in PlanetAsset order: each texel the
/// little-endian bits of a float water level above the datum, -infinity
/// where dry. Layer 0 is where the water settles; while it changes, layer 1
/// is where it starts. A dry end of a cell whose other end is wet holds the
/// cell's bed less 1e6, the ground its water sinks into or rises from. The
/// last layer holds each cell's bed, the lowest ground at its corners:
/// ground well below it, a cave under a lake, is not in the water.
/// Borrowed: valid until the water is trimmed or destroyed.
const uint8_t *lf_cms_water_atlas(const LFCmsWater *water, uint32_t *out_cells,
                                  uint32_t *out_layers);
/// The lakes' flat surfaces, a quad per lake cell at its level, in planet
/// space (the centre at the origin, unscaled) with normals pointing up;
/// the sea is left to the ocean. While the water changes, every changing
/// cell has a quad, at its settled level or bed, with `uv[0]` how far above
/// that it starts. Borrowed like the atlas; empty without lakes.
void lf_cms_water_lakes(const LFCmsWater *water,
                        const LFCmsVertex **out_vertices, uint32_t *out_vertex_count,
                        const uint32_t **out_indices, uint32_t *out_index_count);

/// A planet's rivers at rest, from the channels its bake stored: a surface
/// to draw, with nothing simulated (voxel/cms/rivers.hpp). Building reads
/// the asset's finest level, some seconds at level 5: call it off the render
/// thread. Empty for a planet baked without erosion; NULL on failure.
typedef struct LFCmsRivers LFCmsRivers;
typedef struct LFCmsFlood LFCmsFlood;
LFCmsRivers *lf_cms_planet_rivers(const LFCmsPlanet *planet, double sea_level,
                                  char *error, size_t error_capacity);
void lf_cms_rivers_destroy(LFCmsRivers *rivers);
/// The rivers within `reach` metres of `eye`, both in planet space. In each
/// vertex `normal` holds the water's velocity in m/s, `uv[0]` its depth
/// (negative under a bank) and `uv[1]` runs from -1 to 1 across the river.
/// The rivers whose water is changing come apart, with `waves` set: make both
/// meshes, that one second, and then it alone while they change. Borrowed
/// until the next call with the same `waves` or the rivers' end; one thread
/// at a time.
void lf_cms_rivers_mesh(LFCmsRivers *rivers, const float eye[3], float reach, int32_t waves,
                        const LFCmsVertex **out_vertices, uint32_t *out_vertex_count,
                        const uint32_t **out_indices, uint32_t *out_index_count);

/// Where the volume's terrain was edited at a river, a hybrid flood simulates
/// that stretch (voxel/cms/live_rivers.hpp) and lf_cms_rivers_mesh leaves it
/// out. All of these on one thread; the mesh may be made on another.
///
/// Follows the edits since the last call. 1 when they reach a river: keep
/// its flood awake and call lf_cms_rivers_run. 0 otherwise, -1 while the
/// volume is busy (ask again).
int32_t lf_cms_rivers_follow(LFCmsRivers *rivers, const LFCmsVolume *vol);
/// Runs the live stretches on `flood`: call before every lf_cms_flood_step.
/// Does nothing during a step, and before the flood has its lakes.
enum {
  LF_CMS_RIVERS_REDRAW = 1, ///< the rivers' meshes are to be made again
  LF_CMS_RIVERS_LIVE = 2,   ///< some stretch is live
  LF_CMS_RIVERS_STEADY = 4, ///< and settled: stepping on changes nothing
  LF_CMS_RIVERS_WAKE = 8,   ///< the flood is to run again
  LF_CMS_RIVERS_WAVES = 16, ///< only the mesh with `waves` is
};
uint32_t lf_cms_rivers_run(LFCmsRivers *rivers, LFCmsFlood *flood);
/// Boxes (three floats of its low corner, three of its high one) round where
/// the rivers rose or fell by `by` metres since they were last in here. How
/// many; borrowed until the next call.
uint32_t lf_cms_rivers_moved(LFCmsRivers* rivers, float by, const float** out_boxes);
/// The same of the lakes and the sea, by cells of their map, and where they
/// came to stand or stand no more. `told`, the caller's, has the levels gone
/// by: NaN for one to be taken as it is. Without it, how many floats that is.
/// The boxes are borrowed until the next call or the water's end.
uint32_t lf_cms_water_moved(LFCmsWater* water, float by, float* told, uint32_t count, const float** out_boxes);
/// What is live of the rivers and what is missing below, for a save: how many
/// words that takes, and up to `capacity` of them.
uint32_t lf_cms_rivers_save(const LFCmsRivers* rivers, uint32_t* out, uint32_t capacity);
/// From one, once the rivers have followed the volume and `flood` has its
/// saved water, which is not filled in again. 0: of other rivers. With no
/// words, from a save that has none of this: what is live is found anew.
int32_t lf_cms_rivers_load(LFCmsRivers* rivers, const LFCmsFlood* flood, const uint32_t* words, uint32_t count);
/// Runs the river below a dam dry, or full again, as a wave that takes its
/// time to the sea. Call every tick, also while the flood rests or is gone.
/// LF_CMS_RIVERS_REDRAW or _WAVES, and _WAKE.
uint32_t lf_cms_rivers_advance(LFCmsRivers *rivers, double seconds);
/// How the rivers differ from their resting selves, for others to show them so:
/// how many bytes that takes, and up to `capacity` of them.
uint32_t lf_cms_rivers_changes(LFCmsRivers *rivers, uint8_t *out, uint32_t capacity);
/// The other end, on rivers of the same planet that nothing runs. What is to
/// be drawn again, as lf_cms_rivers_advance says it; -1 when it makes no sense.
int32_t lf_cms_rivers_show(LFCmsRivers *rivers, const uint8_t *bytes, uint32_t count);
/// Something else disturbed the flood: it is not steady any more.
void lf_cms_rivers_wake(LFCmsRivers *rivers);

/// Water over a point: elevations in metres above the datum (a flat volume's
/// y), and how it runs, m/s in the volume's frame.
typedef struct LFCmsWaterAt {
  float surface, floor;
  float velocity[3];
} LFCmsWaterAt;
/// The resting river at `pos` (planet space); 0 for none there.
int32_t lf_cms_rivers_water_at(LFCmsRivers *rivers, const float pos[3], LFCmsWaterAt *out);
/// The settled lake or sea at `pos` (planet space); 0 for none. What the
/// lakes know of the ground is a cell's lowest corner.
int32_t lf_cms_water_at(const LFCmsWater *water, const float pos[3], LFCmsWaterAt *out);

/// Volumetric water in the volume's caves, tunnels and overhangs: W3's
/// sparse MAC/VOF solver on cells of `spacing` metres in the volume's own
/// frame, falling toward a planet's centre or down a flat volume's y. NULL
/// without terrain. Destroy it before its volume. With `use_gpu` its
/// substeps run on the device lf_cms_set_shared_gpu_context gave the volume,
/// if it has one (W6), else on the CPU.
LFCmsFlood *lf_cms_flood_create(LFCmsVolume *vol, double spacing, int32_t use_gpu);
/// Hybrid water, whatever the environment says. With `gpu` both its solvers
/// run there, or it is NULL with a reason in `error`: a world never goes on
/// with another solver than it began with.
LFCmsFlood *lf_cms_flood_create_hybrid(LFCmsVolume *vol, double spacing, int32_t gpu, char *error, size_t capacity);
/// Off, a hybrid flood's steps make nothing to look at: no mesh, no grid.
/// Set it between steps.
void lf_cms_flood_set_drawn(LFCmsFlood *flood, int32_t enabled);
/// How many meshes and grids its steps have made.
uint64_t lf_cms_flood_drawings(const LFCmsFlood *flood);
/// Waits for the step in flight, no longer than so many seconds. 1 when
/// there is none any more; lf_cms_flood_poll then says how it went.
int32_t lf_cms_flood_wait(LFCmsFlood *flood, double seconds);
/// Boxes round a hybrid flood's water that moves, six floats each (low
/// corner, high corner) in the volume's frame. Borrowed until the next step.
uint32_t lf_cms_flood_awake_boxes(const LFCmsFlood *flood, const float **out);
/// W7. The scene publishes the edit path, water path and returned end
/// offset together. Zero means the append failed. A previous root remains
/// readable even after a later append or interrupted scene publication.
typedef struct LFCmsCheckpoint LFCmsCheckpoint;
uint64_t lf_cms_checkpoint_save(const char *path, uint64_t previous_end, const char *edits,
    const LFCmsWater *water, LFCmsFlood *flood, const uint32_t *cells, const double *amounts,
    uint32_t count, char *error, size_t capacity);
LFCmsCheckpoint *lf_cms_checkpoint_open(const char *path, uint64_t end, const char *edits,
    const LFCmsPlanet *planet, double sea, int32_t surface, double spacing, double lifetime,
    int32_t gpu, char *error, size_t capacity);
void lf_cms_checkpoint_destroy(LFCmsCheckpoint *save);
/// Owner transfer. Use as the previous state for the first ground solve.
LFCmsWater *lf_cms_checkpoint_take_water(LFCmsCheckpoint *save);
int32_t lf_cms_checkpoint_has_flood(const LFCmsCheckpoint *save);
void lf_cms_checkpoint_attach(LFCmsCheckpoint *save, LFCmsFlood *flood);
/// How hard the planet pulls its water, m/s2 (9.81 until told), from the next
/// step on. Its pipes and turbines too.
void lf_cms_flood_set_gravity(LFCmsFlood *flood, double gravity);
/// Set before the first step. Zero disables removal of moving films.
void lf_cms_flood_set_lifetime(LFCmsFlood *flood, double seconds);
/// Applies at the next batch, including after wakeup. Safe while a worker runs.
void lf_cms_flood_set_aging(LFCmsFlood *flood, int32_t enabled);
/// Adaptive grid (docs/forge-water.md#adaptive-volumetric-grid): full,
/// settled water coarsens up to `max_level` (at most 3; 0 refines every
/// brick and stops). Past `brick_budget` bricks (0: none) it coarsens as far
/// as grading allows. Waits for a step in flight.
void lf_cms_flood_set_levels(LFCmsFlood *flood, uint32_t max_level, uint32_t brick_budget);
/// Release solver allocations between steps. The next step restores them.
/// A hybrid flood is paged out only once every tile sleeps and nothing
/// splashes; 0 until then. Its last surface stays the engine's to draw.
int32_t lf_cms_flood_sleep(LFCmsFlood *flood, char *error, size_t capacity);
/// Whether the volume's terrain edits since the last call reach the flood's
/// water: any within a brick of a brick holding it. Only those need a
/// sleeping flood woken; one that wakes later samples the terrain afresh.
/// 1 when unsure (a step or a sleep in flight).
int32_t lf_cms_flood_edits_reach_water(LFCmsFlood *flood);
/// Waits for a step in flight.
void lf_cms_flood_destroy(LFCmsFlood *flood);
/// Fill the open space of a ball with water at the next step. The water is
/// added to the balance as a source.
void lf_cms_flood_pour(LFCmsFlood *flood, float x, float y, float z, float radius);
/// Points that give a steady flow from the next step on, in the volume's
/// frame and m³/s. The list replaces the last one, and is the caller's to
/// keep: checkpoints do not hold it. A flood with springs never sleeps.
/// Only a hybrid flood has them: returns 0 for a volumetric one.
typedef struct LFCmsSpring {
  float x, y, z;
  float flow;
} LFCmsSpring;
int32_t lf_cms_flood_set_springs(LFCmsFlood *flood, const LFCmsSpring *springs, uint32_t count);
/// The radius in m of the ground a spring of `flow` m³/s wells up over.
float lf_cms_spring_radius(float flow);
/// Start advancing `ticks` of 0.05 s on a worker thread, first following
/// the volume's edits since the last step. 1 started; -1 busy (a step or a
/// terrain cut in flight: try next frame); 0 nothing to do (never wet, or
/// no terrain). Edits, saves and new fields wait for a step in flight.
/// `focus` (the eye, in the volume's frame) picks the part of widespread
/// water lf_cms_flood_grid sends.
int32_t lf_cms_flood_step(LFCmsFlood *flood, uint32_t ticks, float focus_x, float focus_y,
                          float focus_z);
/// Somebody or something is at each of `count` points (the volume's frame; 0:
/// nobody any more): each step from the next one copies the water around
/// them. A hybrid flood only.
/// 1 when the copy no longer reaches far enough and the flood rests: ask for
/// a step of 0 ticks. A flood that was paged out left a copy of everything.
int32_t lf_cms_flood_watch(LFCmsFlood *flood, const float *points, uint32_t count);
/// The flood's water at `pos` in the copy of the last step polled: 1 water, 0 the flood's own
/// ground but dry, -1 none of its ground: ask the lakes and rivers.
/// Never waits.
int32_t lf_cms_flood_water_at(LFCmsFlood *flood, const float pos[3], LFCmsWaterAt *out);
/// For others to see the same water elsewhere: each step from the next one
/// packs the flood's own water within `reach` metres of the points, tile by
/// tile (lf_cms_flood_shared). A hybrid flood only. 1 when the copy no longer
/// reaches far enough and the flood rests, as for lf_cms_flood_watch.
int32_t lf_cms_flood_share(LFCmsFlood *flood, const float *points, uint32_t count, float reach);
typedef struct LFCmsWaterTile {
  uint64_t name;
  float centre[3];
  /// Goes up when the bytes change.
  uint64_t version;
  /// 1000 at most. One that fell dry is in it, and says so, while it is near.
  const uint8_t *bytes;
  uint32_t size;
  int32_t wet;
} LFCmsWaterTile;
/// The tiles of the last step polled, borrowed until the next poll.
uint32_t lf_cms_flood_shared(const LFCmsFlood *flood, const LFCmsWaterTile **out);
/// The other end: a hybrid flood of the same ground that is never stepped
/// (only by 0 ticks, and from here on nothing in it runs) shows this tile from its next step on, going over to it
/// from what it showed before. No bytes: it is dry. 0 when they make no sense.
int32_t lf_cms_flood_put(LFCmsFlood *flood, uint64_t name, const uint8_t *bytes, uint32_t size);
/// Whether it is still on its way there, or tiles wait for a step.
int32_t lf_cms_flood_changing(const LFCmsFlood *flood);
/// 1 once a step has finished, the first time it is asked; its mesh, grid
/// and stats are then readable until the next step starts. 0 while a step
/// runs or after nothing; -1 when it failed, the reason in `error`.
int32_t lf_cms_flood_poll(LFCmsFlood *flood, char *error, size_t error_capacity);
/// The water's surface after the last step: a mesh in the volume's frame,
/// normals pointing out of the water. Borrowed until the next step.
void lf_cms_flood_mesh(const LFCmsFlood *flood, const LFCmsVertex **out_vertices,
                       uint32_t *out_vertex_count, const uint32_t **out_indices,
                       uint32_t *out_index_count);
/// Debug cell cube geometry: 0 = smooth Surface Nets (default), 1 = solver
/// water cells as inset cubes, 2 = solver water + reservoir boundary cubes.
void lf_cms_flood_set_debug_cubes(LFCmsFlood *flood, int32_t mode);
/// Where the water is, for asking whether a point lies in it: the liquid
/// fraction of each cell of a box of `cells` from cell `origin`, cell
/// (x, y, z) spanning [x, x + 1] * spacing. One byte per cell, 255 full, four
/// cells along x to an RGBA8 texel, the box's z slices tiled `tiles` to a
/// row of a `width` x `height` texture: at most 256 cells along an axis, the
/// part around the step's focus. NULL when nothing is wet. Borrowed until
/// the next step.
/// A hybrid flood sends a 2.5D map instead, marked by `tiles` 0 and
/// `cells[1]` 0: `cells[0]` x `cells[2]` cells from cell `origin` (x, z in
/// map metres / spacing), each four float texels (the floor and surface of
/// its top two water layers), under a header row. A planet's map is a
/// gnomonic projection; the renderer's water.glsl floodMap reads both.
typedef struct LFCmsFloodGrid {
  int32_t origin[3];
  uint32_t cells[3];
  uint32_t tiles, width, height;
  float spacing;
} LFCmsFloodGrid;
const uint8_t *lf_cms_flood_grid(const LFCmsFlood *flood, LFCmsFloodGrid *out);
/// Opt in to indirect drawing on the solver device. Call again after a
/// device switch while the old device is still alive.
void lf_cms_flood_bind_graphics(LFCmsFlood *flood, uint32_t family);
typedef struct LFCmsFloodDraw {
  void *owner, *buffer, *ready;
  uint32_t index_offset, grid_offset;
  LFCmsFloodGrid grid;
} LFCmsFloodDraw;
/// Take once after poll. On success the caller owns the buffer and semaphore
/// until release after graphics retirement. Otherwise use the CPU getters.
int32_t lf_cms_flood_take_draw(LFCmsFlood *flood, LFCmsFloodDraw *out);
void lf_cms_flood_release_draw(void *owner);
/// 0 when the last step left a hybrid flood's surface and optical map as
/// they were (every tile asleep, nothing splashing, the focus where it was):
/// keep what was drawn. 1 otherwise, and always for a volumetric flood.
int32_t lf_cms_flood_republished(const LFCmsFlood *flood);

typedef struct LFCmsFloodStats {
  /// m³: poured in, held in cells, displaced by edits with nowhere to go,
  /// and stored + pending + dispersed - added - exchanged, which should stay at
  /// rounding. `exchanged`: net m³ the lakes, the sea and the resting rivers
  /// (lf_cms_rivers_run) have given.
  double added, stored, pending, error;
  uint32_t bricks, liquid, substeps, iterations, limited;
  double residual, max_speed, rms_speed;
  float seconds; /// the last step's wall time
  double exchanged;
  double dispersed; /// m³ removed by the moving film lifetime
  uint32_t gpu; /// 1 when the substeps ran on the GPU
  uint32_t level_bricks[4]; /// bricks by level, 0 the finest
  /// Bricks' host memory, and the GPU solver's buffers (0 on the CPU).
  uint64_t host_bytes, device_bytes;
  /// Separate bodies of water, and the bricks of those asleep (GPU only):
  /// a calm island leaves the solve until water or an edit reaches it.
  uint32_t islands, sleeping_bricks;
  /// Where max_speed was found, in the volume's metres: the face on the
  /// CPU, the centre of its brick on the GPU.
  float fastest_at[3];
} LFCmsFloodStats;
LFCmsFloodStats lf_cms_flood_stats(const LFCmsFlood *flood);
/// The lakes and sea of `water` (its settled levels and beds, copied) as
/// reservoirs the volumetric water drains and feeds from the next step on,
/// where its cells meet them. NULL: none.
void lf_cms_flood_set_water(LFCmsFlood *flood, const LFCmsWater *water);
/// After an edit, whose box is `lo`..`hi` in the volume's frame: when water
/// stands over the box above its lowest point, the next step simulates the
/// space around it, so a lake bed opened from below drains. 1 when it will;
/// 0 for dry ground, or a box larger than 96 m along an axis.
int32_t lf_cms_flood_activate(LFCmsFlood *flood, const float lo[3], const float hi[3]);
/// What the last step traded with the lakes and sea: per map cell, m³ the
/// water there gave (negative: received). Pass each to
/// lf_cms_water_exchange. Borrowed until the next step; 0 for none.
uint32_t lf_cms_flood_exchange(const LFCmsFlood *flood, const uint32_t **out_cells,
                               const double **out_volumes);
/// The flood's own water standing in the lakes' depth, per map cell in m³:
/// between a lake cell's bed and its level, as in a pit dug at the shore
/// that the flood filled from the lake. Keep the latest answer and pass it
/// to lf_cms_ground_water and lf_cms_water_drift. Measured after new lakes
/// and about once a second; -1 when the last step did not measure (keep the
/// previous answer), else the count, possibly 0. Borrowed until the next step.
int32_t lf_cms_flood_held(const LFCmsFlood *flood, const uint32_t **out_cells, const double **out_volumes);

/// Hand `volume` m³ of the water standing over map cell `cell` (as
/// lf_cms_water_atlas lays cells out: (face * cells + j) * cells + i) to the
/// volumetric water, or take it back when negative: from or to the lake's
/// basin, drawn from the pool there, or the sea, counted as ocean in or
/// out. The map is not redrawn: solve again with this as `previous` for
/// the new levels. Surface flow water (W2) trades with the cells at the
/// map cell's corners instead, and can receive water on dry ground there,
/// made from `ground` (the ground the next job flows over; may be NULL).
/// 1 a lake or surface water, 2 the sea, 0 no water there (nothing moved).
int32_t lf_cms_water_exchange(LFCmsWater *water, const LFCmsGround *ground, uint32_t cell,
                              double volume);
/// How far the trades handed to lf_cms_water_exchange since `water` was
/// solved have moved its lakes: the largest change in metres of any pool's
/// level, by the net volume it traded over the area it covers. Trades in
/// and out of one pool cancel, so a flood lapping at a shore asks for no
/// new solve while one draining a pond does. Water the flood came to hold
/// in a pool's depth since the solve (`held_*`, lf_cms_flood_held's latest
/// answer, may be NULL) counts as still in it. -1 for surface flow (W2),
/// which has no pools to measure.
float lf_cms_water_drift(LFCmsWater *water, const uint32_t *held_cells, const double *held_volumes,
                         uint32_t held_count);

typedef struct LFCmsRecipe LFCmsRecipe;
LFCmsRecipe *lf_cms_recipe_load(const char *path, char *error, size_t error_capacity);
void lf_cms_recipe_destroy(LFCmsRecipe *recipe);
/// Accepts terrain alone, terrain with a modifier, or a standalone recipe.
/// Validate during scene load to surface errors before the first frame.
int32_t lf_cms_validate_sources(const LFCmsPlanet *planet, const LFCmsRecipe *recipe,
                                float extent, char *error, size_t error_capacity);
/// As lf_cms_generate, including the optional `edits` overlay.
int32_t lf_cms_generate_sources(LFCmsVolume *vol, const LFCmsPlanet *planet, const LFCmsRecipe *recipe,
                                float extent, int32_t max_depth, float eye_x, float eye_y, float eye_z,
                                float focal_px, float pixel_error, const char *edits,
                                char *error, size_t error_capacity);
/// Read only the header and index of a `.cms` overlay and check it against
/// the sources a volume would generate: `planet` and `recipe` when either is
/// given, otherwise the built-in `scene`. Returns 0, or -1 with a message for
/// a missing, corrupt, unsupported or mismatched file.
int32_t lf_cms_check_edits(const char *path, LFCmsScene scene, const LFCmsPlanet *planet,
                           const LFCmsRecipe *recipe, float extent, int32_t max_depth,
                           char *error, size_t error_capacity);
/// True when a generated field owns authored bricks, independent of undo depth.
int32_t lf_cms_has_edits(const LFCmsVolume *vol);

/// True for a generated field, with or without sparse edits.
int32_t lf_cms_is_generated(const LFCmsVolume *vol);

/// The datum radius of a planet volume, in volume units, or 0 for a field
/// that is not radial. Known as soon as generate or load returns, without
/// waiting for the worker, so a renderer can read it every frame.
double lf_cms_planet_radius(const LFCmsVolume *vol);

/// Applies a spherical CSG or paint stroke (`add != 0` = union, `0` = subtract;
/// `paint_only != 0` paints `material` without changing geometry) and updates
/// the mesh incrementally.
void lf_cms_apply_sphere(LFCmsVolume *vol,
                         float cx, float cy, float cz, float radius,
                         int32_t add, uint8_t material, int32_t paint_only);

/// Applies an oriented box CSG or paint stroke (`rot3x3` column-major
/// local->world, or NULL for identity) and updates the mesh incrementally.
void lf_cms_apply_box(LFCmsVolume *vol,
                      float cx, float cy, float cz,
                      float hx, float hy, float hz,
                      const float *rot3x3, int32_t add,
                      uint8_t material, int32_t paint_only);

/// Undoes the last CSG stroke and incrementally remeshes the restored region.
/// Returns 1 if an edit was undone, 0 if the undo journal was empty.
int32_t lf_cms_undo(LFCmsVolume *vol);

/// Bakes a triangle mesh (`positions` xyz per vertex, three `indices` per
/// triangle) into a stamp brush, in the mesh's own units: its origin is the
/// brush's pivot and scale 1 its modelled size. `resolution` is samples along
/// the mesh's longest side (clamped to 8..512); 64-128 suits most models. The
/// mesh may have small holes: the inside is a majority vote of six rays.
/// Returns NULL and writes `err` when the mesh has no usable triangle.
LFCmsStamp *lf_cms_stamp_bake(const float *positions, uint32_t vertex_count,
                              const uint32_t *indices, uint32_t index_count,
                              int32_t resolution, char *err, size_t err_cap);
void lf_cms_stamp_destroy(LFCmsStamp *stamp);
/// The box the stamp's grid spans, in the mesh's units (mesh bounds plus a
/// few cells of padding).
void lf_cms_stamp_bounds(const LFCmsStamp *stamp, float out_lo[3], float out_hi[3]);

/// Applies a stamp as a CSG or paint stroke, like lf_cms_apply_box: placed at
/// (cx, cy, cz), rotated by `rot3x3` (column-major local->world, or NULL), and
/// scaled uniformly by `scale`. The stamp may be destroyed afterwards; undo
/// does not need it.
void lf_cms_apply_stamp(LFCmsVolume *vol, const LFCmsStamp *stamp,
                        float cx, float cy, float cz,
                        const float *rot3x3, float scale, int32_t add,
                        uint8_t material, int32_t paint_only);

/// Sphere-traces the stored brick field. Returns 1 and writes `out_hit[3]` on
/// hit, 0 on miss.
int32_t lf_cms_raycast(const LFCmsVolume *vol,
                       float ox, float oy, float oz,
                       float dx, float dy, float dz,
                       float tmax, float out_hit[3]);

/// The terrain as triangles to stand on, in blocks of its finest cells that
/// do not depend on the view. Neighbouring blocks fit without a gap.
typedef struct LFCmsCollisionMesh LFCmsCollisionMesh;
/// The side of a block, in the volume's units.
float lf_cms_collision_block_size(const LFCmsVolume *vol);
/// The block a point is in, and a block's least corner.
void lf_cms_collision_block_at(const LFCmsVolume *vol, const float point[3], int32_t out_block[3]);
void lf_cms_collision_block_corner(const LFCmsVolume *vol, const int32_t block[3], float out_corner[3]);
/// Makes a block's mesh, NULL for one with no surface in it. Returns 0 when
/// the volume's worker has the field and `wait` is 0, or there is no terrain.
int32_t lf_cms_collision_block(LFCmsVolume *vol, const int32_t block[3], int32_t wait, LFCmsCollisionMesh **out);
/// A sheet of ore in the rock, bent a little and of uneven thickness. The rock
/// itself knows nothing of it: who draws the volume is told, and where it is
/// natural or dug (LF_CMS_MAT_AUTO, LF_CMS_MAT_ROCK) it shows.
typedef struct LFCmsVein {
  double middle[3];
  float along[3], across[3]; ///< unit vectors, at a right angle
  float half_length, half_height, half_thick; ///< the last one goes `across`
  uint32_t seed;
  uint32_t kind; ///< 1 iron, 2 copper
} LFCmsVein;
/// How much of what is there is ore, 0 to 1, over a few decimetres.
float lf_cms_vein_share(const LFCmsVein *vein, const double point[3]);
/// Those that are drawn from now on, all of them.
void lf_cms_set_veins(LFCmsVolume *vol, const LFCmsVein *veins, uint32_t count);
/// What the ground there was painted or dug as (LFCmsMaterial).
uint8_t lf_cms_material_at(const LFCmsVolume *vol, const float point[3]);
/// Whether a point is in the ground; 0 while the volume's worker has it.
int32_t lf_cms_solid_at(const LFCmsVolume *vol, const float point[3]);
/// Positions are from the block's corner, triangles counter-clockwise.
void lf_cms_collision_mesh_data(const LFCmsCollisionMesh *mesh, const float **xyz, uint32_t *vertex_count,
                                const uint32_t **indices, uint32_t *index_count);
void lf_cms_collision_mesh_destroy(LFCmsCollisionMesh *mesh);

/// Sets uniform LOD level (-1 = full detail, 0..brick_depth = coarser).
void lf_cms_set_uniform_level(LFCmsVolume *vol, int32_t level);

/// Configures uniform level (-1 = full detail), adaptive 2:1 cut (`adaptive`),
/// normal-angle threshold, and view-dependent LOD (`view_lod` / `pixel_error`).
/// While view LOD is on, its projected-error test alone picks the cut and
/// `adaptive` has no effect.
void lf_cms_set_lod(LFCmsVolume *vol, int32_t uniform_level,
                    int32_t adaptive, float normal_angle_deg,
                    int32_t view_lod, float pixel_error);

/// Updates view-dependent LOD for the current camera eye (in local field space)
/// and focal length in pixels. Returns 1 if any chunk's triangles changed (see
/// lf_cms_dirty_chunks), 0 otherwise. In async mode use lf_cms_poll instead.
int32_t lf_cms_refresh_view(LFCmsVolume *vol,
                            float eye_x, float eye_y, float eye_z,
                            float focal_px, float pixel_error);

/// Enables/disables CMS loop contour collection for debug rendering.
void lf_cms_set_collect_contours(LFCmsVolume *vol, int32_t on);

/// One debug wireframe segment in local field space with sRGB RGBA colour.
typedef struct LFCmsDebugLine {
  float a[3];
  float b[3];
  float color[4];
} LFCmsDebugLine;

/// Builds debug wireframe lines (cut bricks coloured by CutReason / 2:1 balance,
/// octree leaves, and/or CMS loop contours) and borrows the internal buffer
/// until the next call on `vol`.
void lf_cms_debug_lines(LFCmsVolume *vol,
                        int32_t show_bricks,
                        int32_t show_octree,
                        int32_t show_contours,
                        const LFCmsDebugLine **out_lines,
                        uint32_t *out_count);

/// A body of a hybrid flood's water: its wet tiles joined through their
/// neighbours and cube-face seams. Positions in the volume's metres.
/// `costly` tiles are awake and need, alone, as many substeps as the whole
/// tick takes: the water that makes a tick expensive.
typedef struct LFCmsWaterIsland {
  float centre[3];
  float lo[3], hi[3];
  double volume; /// m³
  uint32_t tiles, awake, costly;
} LFCmsWaterIsland;
/// The islands of the last step, largest first; borrowed until the next
/// step. 0 for a volumetric (v1) flood or while a step runs.
uint32_t lf_cms_flood_islands(const LFCmsFlood *flood, const LFCmsWaterIsland **out);
/// Whether each step also builds a wire box per wet tile of a hybrid flood
/// (lf_cms_flood_debug_lines): blue asleep, green awake, red costly.
void lf_cms_flood_set_debug_tiles(LFCmsFlood *flood, int32_t enabled);
/// Those boxes, in the volume's metres; borrowed until the next step.
uint32_t lf_cms_flood_debug_lines(const LFCmsFlood *flood, const LFCmsDebugLine **out);

/// Saves / loads a v5 `.cms` edit overlay. Returns 0 on success, -1 with a
/// message in `error`. Saving needs a generated field with identified
/// sources. Saving to the file the volume reads appends only the changed
/// pages and publishes them as a new generation; any other path, or a file
/// mostly made of obsolete pages, gets a complete file renamed into place.
/// An interrupted save leaves the previous generation readable. The volume
/// reads the saved file afterwards. Loading keeps the volume's sources when the file matches them
/// and otherwise accepts only a built-in preset; prefer the `edits` argument
/// of lf_cms_generate*, which checks the binding first. A volume loaded
/// without a camera or fixed level starts at an overview until
/// lf_cms_refresh_view.
int32_t lf_cms_save(LFCmsVolume *vol, const char *path,
                    char *error, size_t error_capacity);
int32_t lf_cms_load(LFCmsVolume *vol, const char *path,
                    char *error, size_t error_capacity);

/// Borrows the latest interleaved vertex and index buffers (valid until the
/// next mutating call on `vol`).
void lf_cms_mesh_data(const LFCmsVolume *vol,
                      const LFCmsVertex **out_vertices,
                      uint32_t *out_vertex_count,
                      const uint32_t **out_indices,
                      uint32_t *out_index_count);

/// Provides borrowed Vulkan handles so `vol` can run `GpuBrickMesher`.
/// Enable shaderInt64 at device creation when supported. `allocator` is a
/// VmaAllocator on that device: every CMS GPU buffer comes from it.
/// Returns 1 on success, 0 on failure (keeps CPU fallback).
int32_t lf_cms_set_gpu_context(LFCmsVolume *vol,
                               void *physical_device,
                               void *device,
                               void *queue,
                               uint32_t queue_family,
                               void *allocator);

/// As above, with the borrowed queue mutex and allocator from
/// LFRenderVulkanContext. The renderer must outlive the binding and any
/// work in flight.
int32_t lf_cms_set_shared_gpu_context(LFCmsVolume *vol, void *physical_device,
                                       void *device, void *queue, uint32_t queue_family,
                                       void *queue_mutex, void *allocator);

/// A device to run water on without a renderer. `name` (may be NULL) picks
/// the first whose name contains it, else a discrete GPU is preferred. NULL
/// with a reason in `error` when there is none, or only one in software.
/// It must outlive the volumes that use it.
typedef struct LFCmsDevice LFCmsDevice;
LFCmsDevice *lf_cms_device_create(const char *name, char *error, size_t error_capacity);
/// One of a renderer's, as lf_cms_set_shared_gpu_context takes it: all of it
/// is borrowed, and has to outlive this.
LFCmsDevice *lf_cms_device_borrow(void *physical_device, void *device, void *queue, uint32_t queue_family,
                                  void *queue_mutex, void *allocator, const char *name);
void lf_cms_device_destroy(LFCmsDevice *device);
const char *lf_cms_device_name(const LFCmsDevice *device);
/// For the volume's water only: its terrain is not meshed there.
void lf_cms_use_device(LFCmsVolume *vol, LFCmsDevice *device);
/// Off, the volume never makes a mesh to look at, whatever is generated or
/// edited. Call it before the volume has terrain.
void lf_cms_set_meshed(LFCmsVolume *vol, int32_t enabled);

/// Switches between CPU `BrickMesher` (`0`) and Vulkan compute `GpuBrickMesher`
/// (`1`). Falls back to CPU if no Vulkan context has been provided.
void lf_cms_set_use_gpu(LFCmsVolume *vol, int32_t use_gpu);

/// Selects Cubical Marching Squares (`0`) or Dual Contouring (`1`) on
/// both CPU and GPU. Rebuilds when changed.
void lf_cms_set_dual_contour(LFCmsVolume *vol, int32_t enabled);

/// Borrowed live octree chunk IDs. IDs are sparse and can be recycled.
/// All chunk accessors read the last publication even while meshing.
/// Borrowed pointers expire on publication or a synchronous mutation.
void lf_cms_chunk_ids(const LFCmsVolume *vol, const uint32_t **ids, uint32_t *count);
/// Translate chunk-local positions by this offset before the volume transform.
void lf_cms_chunk_origin(const LFCmsVolume *vol, uint32_t id, float out[3]);

/// IDs changed or removed since the last lf_cms_clear_dirty_chunks.
void lf_cms_dirty_chunks(const LFCmsVolume *vol,
                         const uint32_t **out_chunk_ids,
                         uint32_t *out_count);

/// Borrows chunk-local vertices and indices for one spatial chunk.
/// Empty chunks return `vertex_count == 0` (destroy any old GPU mesh).
void lf_cms_chunk_mesh_data(const LFCmsVolume *vol,
                            uint32_t chunk_id,
                            const LFCmsVertex **out_vertices,
                            uint32_t *out_vertex_count,
                            const uint32_t **out_indices,
                            uint32_t *out_index_count);

/// Clears the dirty-chunk list after the caller has uploaded all dirty chunks.
void lf_cms_clear_dirty_chunks(LFCmsVolume *vol);

void lf_cms_stats(const LFCmsVolume *vol, LFCmsStats *out_stats);

// ── 1D Pressurized Pipe Network (Forge Build System Phase B4) ──────────────

typedef struct LFCmsPipeNode {
  uint32_t id;
  uint8_t  kind;          ///< 0 = Junction, 1 = Tank, 2 = Intake, 3 = Outlet
  float    pos[3];        ///< Host-local position (m)
  float    nozzle_dir[3]; ///< Outward unit nozzle direction (Outlet)
  double   tank_area;
  double   tank_base_elev;
  double   tank_top_elev;
  uint64_t cap_quanta;
  double   nozzle_diameter;
} LFCmsPipeNode;

typedef struct LFCmsPipeEdge {
  uint32_t id;
  uint32_t u;
  uint32_t v;
  uint8_t  kind;          ///< 0 = Pipe, 1 = Valve, 2 = Pump, 3 = Turbine
  double   length;
  double   diameter;
  double   roughness;
  double   minor_loss_k;
  double   open_fraction;
  uint8_t  check_valve;
  uint8_t  pump_enabled;
  double   pump_max_head;
  double   pump_max_flow;
  double   share;         ///< Turbine: how much of its bore this edge is, 0...1
} LFCmsPipeEdge;

/// A turbine edge as of the last step: what goes through it, and between
/// which levels it falls.
typedef struct LFCmsTurbine {
  uint32_t edge;
  float    flow;  ///< m^3/s
  float    head;  ///< m
} LFCmsTurbine;

typedef struct LFCmsPipeStats {
  uint32_t node_count;
  uint32_t edge_count;
  uint32_t active_streams;
  uint64_t stored_quanta;
  double   total_flow_m3s;
  double   max_head_meters;
} LFCmsPipeStats;

/// One box of a built structure, in the volume's space: its middle, its own
/// axes (unit, at right angles) and half its size along each.
typedef struct LFCmsSolid {
  double centre[3];
  float  axes[3][3];
  float  half[3];
} LFCmsSolid;

/// The structures standing on this volume, all of them, for its water: they
/// hold floods and dam rivers as terrain does, at any thickness and angle.
/// Returns 1 when that changed anything; the flood then has to be woken like
/// after a terrain edit (lf_cms_flood_edits_reach_water).
int32_t lf_cms_set_solids(LFCmsVolume *vol, const LFCmsSolid *solids, uint32_t count);

/// Syncs a compiled 1D pipe network topology onto a HybridWater flood instance.
void lf_cms_flood_set_pipes(LFCmsFlood *flood,
                            const LFCmsPipeNode *nodes, uint32_t node_count,
                            const LFCmsPipeEdge *edges, uint32_t edge_count);

/// Steps the flood's 1D pipe network by `dt` seconds, exchanging exact 2^-16 m^3
/// quanta with HybridWater and updating open-air ballistic outlet streams.
void lf_cms_flood_step_pipes(LFCmsFlood *flood, double dt);

/// Writes up to `max` of the flood's turbine edges and returns how many it has.
uint32_t lf_cms_flood_turbines(const LFCmsFlood *flood, LFCmsTurbine *out, uint32_t max);

/// The same for every edge there is, pumps and valves too; the head only of
/// turbines.
uint32_t lf_cms_flood_pipe_flows(const LFCmsFlood *flood, LFCmsTurbine *out, uint32_t max);

typedef struct LFCmsTank {
  uint32_t node;
  double   stored;    ///< m^3
  double   capacity;
} LFCmsTank;
/// What is in a tank runs out where it stands, with the next step. To be asked
/// before the pipes are set without it, or its water is gone with it.
void lf_cms_flood_empty_tank(LFCmsFlood *flood, uint32_t node);
/// Puts water into a tank of the pipes, or takes it out where `cubic_metres`
/// is less than 0, and returns how much that was. It came from, or went to,
/// somewhere that is none of the water's. How full it is then goes to `fill`,
/// 0 to 1, if it is given. Not while a step is out.
double lf_cms_flood_trade_tank(LFCmsFlood *flood, uint32_t node, double cubic_metres, float *fill);
/// Writes up to `max` of the pipes' tanks and returns how many there are.
uint32_t lf_cms_flood_tanks(const LFCmsFlood *flood, LFCmsTank *out, uint32_t max);

/// Reads live hydraulic telemetry from the flood's pipe network.
void lf_cms_flood_pipe_stats(const LFCmsFlood *flood, LFCmsPipeStats *out_stats);

/// Returns the number of active open-air ballistic water streams.
uint32_t lf_cms_flood_pipe_stream_count(const LFCmsFlood *flood);

/// Copies polyline points (xyz) and radii for ballistic stream `index`.
/// Returns number of points written (up to `max_points`).
uint32_t lf_cms_flood_pipe_stream_points(const LFCmsFlood *flood, uint32_t index,
                                         float *out_xyz, float *out_radii,
                                         uint32_t max_points);

#ifdef __cplusplus
}
#endif
