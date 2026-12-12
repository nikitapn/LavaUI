// C API over the Cubical Marching Squares (CMS) voxel terrain & CSG library.
// Exposes BrickField (octree of dense 8^3 Hermite bricks with CSG brushes,
// undo journal, raycasting, and binary save/load) and BrickMesher (incremental
// per-brick crack-free CMS meshing) to Swift without C++ interop friction.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LFCmsVolume LFCmsVolume;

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
} LFCmsScene;

/// Interleaved mesh vertex matching `LFVertex` (32 bytes) byte-for-byte.
typedef struct LFCmsVertex {
  float position[3];
  float normal[3];
  float uv[2];
} LFCmsVertex;

/// Summary stats for the current field and mesh.
typedef struct LFCmsStats {
  uint32_t live_bricks;
  uint32_t cached_bricks;
  uint32_t remeshed_bricks;
  uint32_t triangles;
  uint32_t open_loops;
  uint32_t edit_count;
  float last_remesh_ms;
} LFCmsStats;

LFCmsVolume *lf_cms_create(void);
void lf_cms_destroy(LFCmsVolume *vol);

/// Bakes an analytic seed scene into the brick octree and builds its mesh.
/// `extent` is the half-size of the cubic domain in world units (e.g. 64.0 for
/// terrain); `brick_depth` sets resolution (`8 << brick_depth` cells/side, e.g.
/// 2 = 32^3, 3 = 64^3, 4 = 128^3).
void lf_cms_bake(LFCmsVolume *vol, LFCmsScene scene, float extent,
                 int32_t brick_depth);

/// Applies a spherical CSG stroke (`add != 0` = union, `0` = subtract) and
/// incrementally remeshes only the touched bricks.
void lf_cms_apply_sphere(LFCmsVolume *vol,
                         float cx, float cy, float cz, float radius,
                         int32_t add);

/// Applies an oriented box CSG stroke (`rot3x3` column-major local->world, or
/// NULL for identity) and incrementally remeshes touched bricks.
void lf_cms_apply_box(LFCmsVolume *vol,
                      float cx, float cy, float cz,
                      float hx, float hy, float hz,
                      const float *rot3x3, int32_t add);

/// Undoes the last CSG stroke and incrementally remeshes the restored region.
/// Returns 1 if an edit was undone, 0 if the undo journal was empty.
int32_t lf_cms_undo(LFCmsVolume *vol);

/// Sphere-traces the stored brick field. Returns 1 and writes `out_hit[3]` on
/// hit, 0 on miss.
int32_t lf_cms_raycast(const LFCmsVolume *vol,
                       float ox, float oy, float oz,
                       float dx, float dy, float dz,
                       float tmax, float out_hit[3]);

/// Sets uniform LOD level (-1 = full detail, 0..brick_depth = coarser).
void lf_cms_set_uniform_level(LFCmsVolume *vol, int32_t level);

/// Saves / loads a binary `.cms` snapshot of the field. Returns 0 on success,
/// -1 with a message in `error`.
int32_t lf_cms_save(const LFCmsVolume *vol, const char *path,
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

void lf_cms_stats(const LFCmsVolume *vol, LFCmsStats *out_stats);

#ifdef __cplusplus
}
#endif
