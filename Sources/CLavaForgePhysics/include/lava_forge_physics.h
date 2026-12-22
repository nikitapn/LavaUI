#pragma once
// LavaForge's physics: Box3D (third-party/box3d) behind what the engine uses
// of it. World positions are doubles, so a planet's surface ten kilometres
// from the origin is as smooth as the origin; everything inside a mesh is
// float and near its own origin. No Box3D header reaches Swift, as its
// structs change size with BOX3D_DOUBLE_PRECISION.
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LFPhysics LFPhysics;
typedef struct LFPhysicsMesh LFPhysicsMesh;

LFPhysics *lf_physics_create(void);
void lf_physics_destroy(LFPhysics *physics);

/// Triangles to collide with from their front, counter-clockwise. Copies what
/// it is given. NULL when nothing is left of it without the slivers.
/// It must outlive the bodies made of it.
LFPhysicsMesh *lf_physics_mesh_create(const float *xyz, uint32_t stride_bytes, uint32_t vertex_count,
                                      const uint32_t *indices, uint32_t index_count);
void lf_physics_mesh_destroy(LFPhysicsMesh *mesh);

/// Something that does not move by itself. `rotation` is x, y, z, w.
/// Returns its id, never 0.
uint64_t lf_physics_add(LFPhysics *physics, const LFPhysicsMesh *mesh, const double position[3], const float rotation[4]);
void lf_physics_move(LFPhysics *physics, uint64_t body, const double position[3], const float rotation[4]);
void lf_physics_remove(LFPhysics *physics, uint64_t body);

/// How far along `ray` something is hit, 0...1; 1 when nothing is.
float lf_physics_ray(LFPhysics *physics, const double origin[3], const float ray[3]);

/// Somebody on foot: a capsule moved by hand, not a body, held up over the
/// ground by a spring so that it walks up steps.
typedef struct LFWalker {
  double   position[3]; ///< between the feet
  float    velocity[3];
  float    spring;      ///< the spring's own speed, along `up`
  uint32_t on_ground;
} LFWalker;

typedef struct LFWalkerInput {
  float    up[3];       ///< away from the ground, unit
  float    wish[3];     ///< where to, across `up`, m/s
  uint32_t jump;
} LFWalkerInput;

/// The tallest step it walks up, its height and half its width, m.
#define LF_WALKER_STEP 0.4f
#define LF_WALKER_HEIGHT 1.8f
#define LF_WALKER_RADIUS 0.3f

void lf_walker_step(LFPhysics *physics, LFWalker *walker, const LFWalkerInput *input, float seconds);

#ifdef __cplusplus
}
#endif
