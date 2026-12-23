#include "lava_forge_physics.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <vector>

#include "box3d/box3d.h"
#include "box3d/math_functions.h"

static_assert(sizeof(b3Pos) == 3 * sizeof(double), "Box3D must be built for large worlds");

struct LFPhysics {
  b3WorldId world;
};

struct LFPhysicsMesh {
  b3MeshData* data;
};

static b3Pos pos(const double p[3]) { return {p[0], p[1], p[2]}; }
static b3Vec3 vec(const float v[3]) { return {v[0], v[1], v[2]}; }
static b3Quat quat(const float q[4]) { return b3NormalizeQuat({{q[0], q[1], q[2]}, q[3]}); }

LFPhysics* lf_physics_create(void) {
  b3WorldDef def = b3DefaultWorldDef();
  // Down is towards a planet's middle: whatever falls is pulled by itself.
  def.gravity = b3Vec3_zero;
  def.workerCount = 1;
  return new LFPhysics{b3CreateWorld(&def)};
}

void lf_physics_destroy(LFPhysics* physics) {
  if (!physics) return;
  b3DestroyWorld(physics->world);
  delete physics;
}

LFPhysicsMesh* lf_physics_mesh_create(const float* xyz, uint32_t stride, uint32_t vertices, const uint32_t* indices,
                                      uint32_t count) {
  std::vector<b3Vec3> points(vertices);
  for (uint32_t i = 0; i < vertices; ++i) {
    const float* p = reinterpret_cast<const float*>(reinterpret_cast<const char*>(xyz) + size_t(i) * stride);
    points[i] = {p[0], p[1], p[2]};
  }
  std::vector<int32_t> triangles;
  triangles.reserve(count);
  for (uint32_t i = 0; i + 2 < count; i += 3) {
    const uint32_t a = indices[i], b = indices[i + 1], c = indices[i + 2];
    if (a >= vertices || b >= vertices || c >= vertices) continue;
    const b3Vec3 n = b3Cross(b3Sub(points[b], points[a]), b3Sub(points[c], points[a]));
    if (b3Length(n) < 1e-7f) continue;
    triangles.insert(triangles.end(), {int32_t(a), int32_t(b), int32_t(c)});
  }
  if (triangles.empty()) return nullptr;
  b3MeshDef def{};
  def.vertices = points.data();
  def.indices = triangles.data();
  def.vertexCount = int(points.size());
  def.triangleCount = int(triangles.size() / 3);
  def.useMedianSplit = true;
  // Models have a vertex per normal: without the shared edges a foot would
  // catch on the seams of a flat floor.
  def.weldVertices = true;
  def.weldTolerance = 1e-4f;
  def.identifyEdges = true;
  b3MeshData* data = b3CreateMesh(&def, nullptr, 0);
  return data ? new LFPhysicsMesh{data} : nullptr;
}

void lf_physics_mesh_destroy(LFPhysicsMesh* mesh) {
  if (!mesh) return;
  b3DestroyMesh(mesh->data);
  delete mesh;
}

uint64_t lf_physics_add(LFPhysics* physics, const LFPhysicsMesh* mesh, const double position[3], const float rotation[4]) {
  b3BodyDef def = b3DefaultBodyDef();
  def.type = b3_staticBody;
  def.position = pos(position);
  def.rotation = quat(rotation);
  const b3BodyId body = b3CreateBody(physics->world, &def);
  const b3ShapeDef shape = b3DefaultShapeDef();
  b3CreateMeshShape(body, &shape, mesh->data, {1, 1, 1});
  return b3StoreBodyId(body);
}

void lf_physics_move(LFPhysics*, uint64_t body, const double position[3], const float rotation[4]) {
  const b3BodyId id = b3LoadBodyId(body);
  if (b3Body_IsValid(id)) b3Body_SetTransform(id, pos(position), quat(rotation));
}

void lf_physics_remove(LFPhysics*, uint64_t body) {
  const b3BodyId id = b3LoadBodyId(body);
  if (b3Body_IsValid(id)) b3DestroyBody(id);
}

float lf_physics_ray(LFPhysics* physics, const double origin[3], const float ray[3]) {
  const b3RayResult r = b3World_CastRayClosest(physics->world, pos(origin), vec(ray), b3DefaultQueryFilter());
  return r.hit ? r.fraction : 1.0f;
}

namespace {

struct Planes {
  std::array<b3CollisionPlane, 24> planes;
  int count = 0;
};

bool gather(b3ShapeId, const b3PlaneResult* found, int n, void* context) {
  auto& p = *static_cast<Planes*>(context);
  for (int i = 0; i < n && p.count < int(p.planes.size()); ++i)
    p.planes[p.count++] = {found[i].plane, FLT_MAX, 0.0f, true};
  return true;
}

} // namespace

// After Box3D's sample mover (samples/geometric_mover.cpp), with any
// direction for up.
void lf_walker_step(LFPhysics* physics, LFWalker* w, const LFWalkerInput* input, float dt) {
  if (dt <= 0) return;
  constexpr float kGravity = 9.81f, kJump = 4.4f, kSteepest = 0.64f; // 50 degrees
  const b3Vec3 up = b3Normalize(vec(input->up));
  const b3QueryFilter filter = b3DefaultQueryFilter();
  // The capsule stops a step's height over the ground and the spring's ray
  // goes the rest of the way.
  const float rest = LF_WALKER_STEP + LF_WALKER_RADIUS;
  const b3Capsule capsule = {b3MulSV(rest, up), b3MulSV(LF_WALKER_HEIGHT - LF_WALKER_RADIUS, up), LF_WALKER_RADIUS};

  b3Pos at = pos(w->position);
  b3Vec3 v = vec(w->velocity);
  const float depth = input->depth;
  const b3Vec3 flow = vec(input->flow);
  // Up to the chest it wades. It lets go of the bed a little deeper than it
  // finds it again, or it would do both at once on a gentle shore.
  if (depth > LF_WALKER_FLOAT + (w->swimming ? -0.1f : 0.1f)) {
    if (!w->swimming && w->on_ground) w->spring = 0;
    w->swimming = 1;
  } else {
    w->swimming = 0;
  }
  float rise = b3Dot(v, up);
  b3Vec3 across = b3MulSub(v, rise, up);

  // Quick to follow on the ground, slow to change its mind in the air.
  b3Vec3 wish = vec(input->wish);
  const float dive = b3Dot(wish, up);
  wish = b3MulSub(wish, dive, up);
  const float wished = b3Length(wish);
  const b3Vec3 ahead = wished > 0 ? b3MulSV(1 / wished, wish) : b3Vec3_zero;
  // The water carries a swimmer along, and leans on whoever stands in it,
  // though not on shins: nobody slides down a brook.
  const float wade = b3ClampFloat(depth / LF_WALKER_FLOAT, 0, 1);
  if (w->swimming) wish = b3Add(wish, flow);
  else if (depth > 0) wish = b3MulAdd(b3MulSV(1 - 0.6f * wade, wish), 0.6f * b3MaxFloat(0, wade - 0.3f), flow);
  const b3Vec3 change = b3Sub(wish, across);
  const float most = (w->swimming ? 6.0f : w->on_ground ? 30.0f : 5.0f) * dt, much = b3Length(change);
  across = b3MulAdd(across, much > most ? most / much : 1.0f, change);

  const auto reaches = [&](float height, float far) {
    return b3World_CastRayClosest(physics->world, b3OffsetPos(at, b3MulSV(height, up)), b3MulSV(far, ahead), filter).hit;
  };
  if (w->swimming || w->climb > 0) {
    // An edge no more than an arm's length up: pull up on it.
    if (w->swimming && w->climb <= 0 && input->rise && wished > 0 && depth < LF_WALKER_FLOAT + 0.3f &&
        reaches(depth - 0.2f, 0.9f) && !reaches(depth + 0.9f, 1.2f))
      w->climb = 1.6f;
  }
  if (w->climb > 0 && wished > 0) {
    w->climb -= dt;
    if (reaches(0.05f, 0.9f)) {
      across = b3MulSV(0.5f, ahead);
      rise = 2.0f;
    } else {
      across = b3MulSV(1.8f, ahead);
      rise = 0.5f;
      if (w->on_ground) w->climb = 0;
    }
  } else if (w->swimming) {
    w->climb = 0;
    // How fast it would come up from here; on the surface, not out of it.
    const float top = 3 * (depth - LF_WALKER_FLOAT);
    float want = b3ClampFloat(top, -1.0f, 0.8f);
    if (input->sink) want = -1.3f;
    else if (input->rise) want = b3MinFloat(top, 1.5f);
    else if (dive != 0) want = b3MinFloat(top, dive);
    // Falling in, it goes under some metres and is slowed.
    rise += (want - rise) * (1 - expf(-3.5f * dt));
  } else {
    w->climb = 0;
    if (w->on_ground) rise = input->jump ? kJump * (1 - 0.5f * wade) : 0.0f;
    rise -= kGravity * dt * (1 - 0.7f * wade);
  }
  v = b3MulAdd(across, rise, up);

  // Past its rest length too, to hold on to the ground going downhill.
  const float reach = rest + 0.3f;
  const b3RayResult below =
      b3World_CastRayClosest(physics->world, b3OffsetPos(at, capsule.center1), b3MulSV(-reach, up), filter);
  const bool steep = below.hit && b3Dot(below.normal, up) < kSteepest;
  // In the air it lands at the rest length; only standing does it hold on.
  const float length = below.fraction * reach;
  w->on_ground = !w->swimming && below.hit && !steep && rise <= 0 && length <= (w->on_ground ? reach : rest + 0.02f);
  if (w->on_ground) {
    w->spring = b3SpringDamper(6.0f, 1.0f, length - rest, w->spring, dt);
    rise = 0;
    v = across;
  } else {
    w->spring = 0;
  }

  const b3Pos target = b3OffsetPos(at, b3MulSV(dt, b3MulAdd(v, w->spring, up)));
  Planes planes;
  for (int i = 0; i < 5; ++i) {
    planes.count = 0;
    b3World_CollideMover(physics->world, at, &capsule, filter, gather, &planes);
    const b3PlaneSolverResult solved = b3SolvePlanes(b3SubPos(target, at), planes.planes.data(), planes.count);
    const float share = b3World_CastMover(physics->world, at, &capsule, solved.delta, filter, nullptr, nullptr);
    const b3Vec3 delta = b3MulSV(share, solved.delta);
    at = b3OffsetPos(at, delta);
    if (b3LengthSquared(delta) < 1e-6f) break;
  }
  v = b3ClipVector(v, planes.planes.data(), planes.count);

  w->position[0] = at.x, w->position[1] = at.y, w->position[2] = at.z;
  w->velocity[0] = v.x, w->velocity[1] = v.y, w->velocity[2] = v.z;
}

struct LFBoxTree {
  b3DynamicTree tree;
};

namespace {
struct Found {
  uint64_t* tags;
  uint32_t capacity, count = 0;
  void add(uint64_t tag) {
    if (count < capacity) tags[count] = tag;
    ++count;
  }
};
}  // namespace

LFBoxTree* lf_box_tree_create(void) { return new LFBoxTree{b3DynamicTree_Create(16)}; }

void lf_box_tree_destroy(LFBoxTree* tree) {
  if (!tree) return;
  b3DynamicTree_Destroy(&tree->tree);
  delete tree;
}

int32_t lf_box_tree_add(LFBoxTree* tree, const float lo[3], const float hi[3], uint64_t tag) {
  return b3DynamicTree_CreateProxy(&tree->tree, {vec(lo), vec(hi)}, 1, tag);
}

void lf_box_tree_remove(LFBoxTree* tree, int32_t box) { b3DynamicTree_DestroyProxy(&tree->tree, box); }

uint32_t lf_box_tree_touching(const LFBoxTree* tree, const float lo[3], const float hi[3], uint64_t* tags,
                              uint32_t capacity) {
  Found found{tags, capacity};
  b3DynamicTree_Query(
      &tree->tree, {vec(lo), vec(hi)}, 1, false,
      [](int, uint64_t tag, void* context) {
        static_cast<Found*>(context)->add(tag);
        return true;
      },
      &found);
  return found.count;
}

uint32_t lf_box_tree_along(const LFBoxTree* tree, const float from[3], const float way[3], float radius,
                           uint64_t* tags, uint32_t capacity) {
  Found found{tags, capacity};
  const b3Vec3 at = vec(from), out = {radius, radius, radius};
  const b3BoxCastInput input{{b3Sub(at, out), b3Add(at, out)}, vec(way), 1.0f};
  b3DynamicTree_BoxCast(
      &tree->tree, &input, 1, false,
      [](const b3BoxCastInput* cast, int, uint64_t tag, void* context) {
        static_cast<Found*>(context)->add(tag);
        return cast->maxFraction;
      },
      &found);
  return found.count;
}
