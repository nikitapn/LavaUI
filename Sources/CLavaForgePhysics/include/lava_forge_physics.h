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

/// The same, and which loose body it was: 0 for none, or something fixed. One
/// that is carried is looked through.
float lf_physics_ray_loose(LFPhysics *physics, const double origin[3], const float ray[3], uint64_t *body);

/// The same as the first, looking through one body, or none at 0.
float lf_physics_ray_past(LFPhysics *physics, const double origin[3], const float ray[3], uint64_t body);

/// Something that falls, is pushed about and floats, and sleeps once it lies
/// still. Made of convex hulls round `counts[i]` points each, in the body's own
/// space. `density` in kg/m3. Returns 0 for points with no room between them.
uint64_t lf_loose_add(LFPhysics *physics, const float *xyz, const uint32_t *counts, uint32_t hulls, float density, float friction,
                      const double position[3], const float rotation[4], uint32_t awake);
/// Puts it somewhere, still, and wakes it.
void lf_loose_place(LFPhysics *physics, uint64_t body, const double position[3], const float rotation[4]);
void lf_loose_set_velocity(LFPhysics *physics, uint64_t body, const float velocity[3]);
/// Velocities as they are, for one that is moved from one space to another.
void lf_loose_set_spin(LFPhysics *physics, uint64_t body, const float spin[3]);
void lf_loose_wake(LFPhysics *physics, uint64_t body);

typedef struct LFLoose {
  double   position[3];
  float    rotation[4];
  float    velocity[3];
  float    mass;     ///< kg
  float    reach;    ///< no part of it is further from its middle, m
  double   middle[3];
  uint32_t awake;
  float    spin[3];  ///< rad/s
} LFLoose;
/// Returns 0 for a body that is not there.
uint32_t lf_loose_get(LFPhysics *physics, uint64_t body, LFLoose *out);
/// What it turns about, in its own space. Returns 0 for a body that is not there.
uint32_t lf_loose_centre(LFPhysics *physics, uint64_t body, float centre[3]);
/// What lf_physics_moved gives back for it, 0 until set.
void lf_loose_set_tag(LFPhysics *physics, uint64_t body, uint64_t tag);
/// 0 for a body that is not there, too.
uint64_t lf_loose_tag(LFPhysics *physics, uint64_t body);

/// What acts on an awake body during a step.
typedef struct LFPull {
  uint64_t body;
  float    gravity[3];  ///< m/s2
  uint32_t wet;
  double   surface[3];  ///< a point of the water's surface over it
  float    flow[3];     ///< the water's velocity, m/s
  /// Held in the air at a place instead, by somebody.
  uint32_t carried;
  double   hands[3];
  float    turn[4];
  /// Flown instead: its engines bring it to a velocity, by so much of the
  /// difference a second, and to `turn`, whatever pulls at it.
  uint32_t driven;
  float    velocity[3];
  float    eager;
} LFPull;
/// One step, of no more than 1/30 s. Sleeping bodies cost nothing in it and are
/// not woken by their pull.
void lf_physics_step(LFPhysics *physics, const LFPull *pulls, uint32_t count, float seconds);

/// The tags of the loose bodies whose boxes touch one, asleep or not. Returns
/// how many there are, one of several hulls more than once; no more than
/// `capacity` of them are written.
uint32_t lf_loose_touching(LFPhysics *physics, const double lo[3], const double hi[3], uint64_t *tags, uint32_t capacity);

typedef struct LFMoved {
  uint64_t tag;
  LFLoose  state;  ///< not awake: it fell asleep in this step
} LFMoved;
/// The loose bodies the last step moved, and no others: whatever sleeps costs
/// nothing. Returns how many there are; no more than `capacity` are written.
/// Ask before anything is added or removed.
uint32_t lf_physics_moved(LFPhysics *physics, LFMoved *out, uint32_t capacity);

/// Somebody on foot: a capsule moved by hand, not a body, held up over the
/// ground by a spring so that it walks up steps. In deep water it swims.
typedef struct LFWalker {
  double   position[3]; ///< between the feet
  float    velocity[3];
  float    spring;      ///< the spring's own speed, along `up`
  uint32_t on_ground;
  uint32_t swimming;
  float    climb;       ///< seconds left to get out of the water over an edge
  uint64_t standing;    ///< the loose body underfoot, 0 for none
  float    carried[3];  ///< its velocity there, m/s
} LFWalker;

typedef struct LFWalkerInput {
  float    up[3];       ///< away from the ground, unit
  float    wish[3];     ///< where to, m/s; along `up` counts only under water
  uint32_t jump;
  /// How far the water's surface is above the feet, 0 or less for none.
  float    depth;
  float    flow[3];     ///< the water's velocity, m/s
  uint32_t rise, sink;  ///< held, for swimming up and down
  float    gravity;     ///< m/s2, against `up`
  /// Guessed ahead or gone through again: it moves, and neither pushes
  /// anything nor weighs on it.
  uint32_t ghost;
} LFWalkerInput;

/// The tallest step it walks up, its height and half its width, m.
#define LF_WALKER_STEP 0.4f
#define LF_WALKER_HEIGHT 1.8f
#define LF_WALKER_RADIUS 0.3f
/// It swims in water deeper than this, and floats with this much of it under.
#define LF_WALKER_FLOAT 1.4f

void lf_walker_step(LFPhysics *physics, LFWalker *walker, const LFWalkerInput *input, float seconds);

/// Boxes that stay where they are, and which of them are near something. In
/// float: they should be made a little larger than what is in them.
typedef struct LFBoxTree LFBoxTree;

LFBoxTree *lf_box_tree_create(void);
void lf_box_tree_destroy(LFBoxTree *tree);
/// `tag` is what the searches give back. Returns the box's id.
int32_t lf_box_tree_add(LFBoxTree *tree, const float lo[3], const float hi[3], uint64_t tag);
void lf_box_tree_remove(LFBoxTree *tree, int32_t box);
/// The tags of the boxes that touch one. Returns how many there are; no more
/// than `capacity` of them are written.
uint32_t lf_box_tree_touching(const LFBoxTree *tree, const float lo[3], const float hi[3], uint64_t *tags, uint32_t capacity);
/// The same for a cube, `radius` to each side, moved from `from` by `way`.
uint32_t lf_box_tree_along(const LFBoxTree *tree, const float from[3], const float way[3], float radius,
                           uint64_t *tags, uint32_t capacity);

#ifdef __cplusplus
}
#endif
