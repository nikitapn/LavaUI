#include "lava_forge_physics.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <unordered_map>
#include <vector>

#include "box3d/box3d.h"
#include "box3d/math_functions.h"

static_assert(sizeof(b3Pos) == 3 * sizeof(double), "Box3D must be built for large worlds");

// What is carried has this category instead, for the walker and his camera to
// look through.
constexpr uint64_t kCarried = 1ull << 62;

struct LFPhysics {
  b3WorldId world;
  struct Loose {
    // The box round it in its own space, for how deep it is in water.
    b3Vec3 middle, half;
    float volume;
    bool carried = false;
  };
  std::unordered_map<uint64_t, Loose> loose{};
};

static b3QueryFilter notCarried() {
  b3QueryFilter filter = b3DefaultQueryFilter();
  filter.maskBits &= ~kCarried;
  return filter;
}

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
  // A ship between worlds is far faster than anything near the ground.
  def.maximumLinearSpeed = 20000;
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

void lf_physics_remove(LFPhysics* physics, uint64_t body) {
  const b3BodyId id = b3LoadBodyId(body);
  physics->loose.erase(body);
  if (b3Body_IsValid(id)) b3DestroyBody(id);
}

float lf_physics_ray(LFPhysics* physics, const double origin[3], const float ray[3]) {
  return lf_physics_ray_loose(physics, origin, ray, nullptr);
}

float lf_physics_ray_loose(LFPhysics* physics, const double origin[3], const float ray[3], uint64_t* body) {
  const b3RayResult r = b3World_CastRayClosest(physics->world, pos(origin), vec(ray), notCarried());
  if (body) {
    *body = 0;
    if (r.hit) {
      const b3BodyId id = b3Shape_GetBody(r.shapeId);
      if (b3Body_GetType(id) == b3_dynamicBody) *body = b3StoreBodyId(id);
    }
  }
  return r.hit ? r.fraction : 1.0f;
}

float lf_physics_ray_past(LFPhysics* physics, const double origin[3], const float ray[3], uint64_t body) {
  struct Seen {
    uint64_t past;
    float far = 1;
  } seen{body};
  b3World_CastRay(
      physics->world, pos(origin), vec(ray), notCarried(),
      [](b3ShapeId shape, b3Pos, b3Vec3, float fraction, uint64_t, int, int, void* context) {
        Seen& s = *static_cast<Seen*>(context);
        if (s.past && b3StoreBodyId(b3Shape_GetBody(shape)) == s.past) return -1.0f;
        return s.far = fraction;
      },
      &seen);
  return seen.far;
}

uint64_t lf_loose_add(LFPhysics* physics, const float* xyz, const uint32_t* counts, uint32_t hulls, float density, float friction,
                      const double position[3], const float rotation[4], uint32_t awake) {
  std::vector<b3HullData*> made;
  b3Vec3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
  for (uint32_t h = 0; h < hulls; xyz += size_t(counts[h]) * 3, ++h) {
    std::vector<b3Vec3> points(counts[h]);
    for (uint32_t i = 0; i < counts[h]; ++i) points[i] = {xyz[i * 3], xyz[i * 3 + 1], xyz[i * 3 + 2]};
    b3HullData* hull = points.size() < 4 ? nullptr : b3CreateHull(points.data(), int(points.size()), 32);
    if (!hull) continue;
    made.push_back(hull);
    for (const b3Vec3& p : points) lo = b3Min(lo, p), hi = b3Max(hi, p);
  }
  if (made.empty()) return 0;
  b3BodyDef def = b3DefaultBodyDef();
  def.type = b3_dynamicBody;
  def.position = pos(position);
  def.rotation = quat(rotation);
  def.isAwake = awake != 0;
  def.angularDamping = 0.1f;
  const b3BodyId body = b3CreateBody(physics->world, &def);
  b3ShapeDef shape = b3DefaultShapeDef();
  shape.density = density;
  shape.baseMaterial.friction = friction;
  shape.baseMaterial.restitution = 0.1f;
  for (b3HullData* hull : made) {
    b3CreateHullShape(body, &shape, hull);
    b3DestroyHull(hull);
  }
  const uint64_t id = b3StoreBodyId(body);
  physics->loose[id] = {b3MulSV(0.5f, b3Add(lo, hi)), b3MulSV(0.5f, b3Sub(hi, lo)), b3Body_GetMass(body) / density};
  return id;
}

void lf_loose_place(LFPhysics*, uint64_t body, const double position[3], const float rotation[4]) {
  const b3BodyId id = b3LoadBodyId(body);
  if (!b3Body_IsValid(id)) return;
  b3Body_SetTransform(id, pos(position), quat(rotation));
  b3Body_SetAwake(id, true);
  b3Body_SetLinearVelocity(id, b3Vec3_zero);
  b3Body_SetAngularVelocity(id, b3Vec3_zero);
}

void lf_loose_set_velocity(LFPhysics*, uint64_t body, const float velocity[3]) {
  const b3BodyId id = b3LoadBodyId(body);
  if (!b3Body_IsValid(id)) return;
  b3Body_SetAwake(id, true);
  b3Body_SetLinearVelocity(id, vec(velocity));
}

void lf_loose_set_spin(LFPhysics*, uint64_t body, const float spin[3]) {
  const b3BodyId id = b3LoadBodyId(body);
  if (b3Body_IsValid(id)) b3Body_SetAngularVelocity(id, vec(spin));
}

void lf_loose_wake(LFPhysics*, uint64_t body) {
  const b3BodyId id = b3LoadBodyId(body);
  if (b3Body_IsValid(id)) b3Body_SetAwake(id, true);
}

void lf_loose_set_tag(LFPhysics*, uint64_t body, uint64_t tag) {
  const b3BodyId id = b3LoadBodyId(body);
  if (b3Body_IsValid(id)) b3Body_SetUserData(id, reinterpret_cast<void*>(uintptr_t(tag)));
}

uint64_t lf_loose_tag(LFPhysics*, uint64_t body) {
  const b3BodyId id = b3LoadBodyId(body);
  return body && b3Body_IsValid(id) ? uint64_t(reinterpret_cast<uintptr_t>(b3Body_GetUserData(id))) : 0;
}

uint32_t lf_loose_touching(LFPhysics* physics, const double lo[3], const double hi[3], uint64_t* tags, uint32_t capacity) {
  struct Found {
    uint64_t* tags;
    uint32_t capacity, n = 0;
  } found{tags, capacity};
  const b3AABB box = {{float(lo[0]), float(lo[1]), float(lo[2])}, {float(hi[0]), float(hi[1]), float(hi[2])}};
  b3World_OverlapAABB(physics->world, box, b3DefaultQueryFilter(), [](b3ShapeId shape, void* context) {
    auto& f = *static_cast<Found*>(context);
    const b3BodyId body = b3Shape_GetBody(shape);
    if (b3Body_GetType(body) != b3_dynamicBody) return true;
    if (f.n < f.capacity) f.tags[f.n] = uint64_t(reinterpret_cast<uintptr_t>(b3Body_GetUserData(body)));
    ++f.n;
    return true;
  }, &found);
  return found.n;
}

uint32_t lf_physics_moved(LFPhysics* physics, LFMoved* out, uint32_t capacity) {
  const b3BodyEvents events = b3World_GetBodyEvents(physics->world);
  uint32_t n = 0;
  for (int i = 0; i < events.moveCount; ++i) {
    const b3BodyMoveEvent& e = events.moveEvents[i];
    LFLoose state;
    if (!lf_loose_get(physics, b3StoreBodyId(e.bodyId), &state)) continue;
    if (n < capacity) {
      state.awake = e.fellAsleep ? 0 : 1;
      out[n] = {uint64_t(reinterpret_cast<uintptr_t>(e.userData)), state};
    }
    ++n;
  }
  return n;
}

uint32_t lf_loose_centre(LFPhysics* physics, uint64_t body, float centre[3]) {
  const b3BodyId id = b3LoadBodyId(body);
  if (!physics->loose.contains(body) || !b3Body_IsValid(id)) return 0;
  const b3Vec3 c = b3Body_GetLocalCenter(id);
  centre[0] = c.x, centre[1] = c.y, centre[2] = c.z;
  return 1;
}

uint32_t lf_loose_get(LFPhysics* physics, uint64_t body, LFLoose* out) {
  const b3BodyId id = b3LoadBodyId(body);
  const auto known = physics->loose.find(body);
  if (known == physics->loose.end() || !b3Body_IsValid(id)) return 0;
  const b3WorldTransform at = b3Body_GetTransform(id);
  const b3Vec3 v = b3Body_GetLinearVelocity(id), w = b3Body_GetAngularVelocity(id);
  const b3Pos middle = b3OffsetPos(at.p, b3RotateVector(at.q, known->second.middle));
  *out = {{at.p.x, at.p.y, at.p.z},
          {at.q.v.x, at.q.v.y, at.q.v.z, at.q.s},
          {v.x, v.y, v.z},
          b3Body_GetMass(id),
          b3Length(known->second.half),
          {middle.x, middle.y, middle.z},
          b3Body_IsAwake(id) ? 1u : 0u,
          {w.x, w.y, w.z}};
  return 1;
}

namespace {

// Each eighth of the box round it is pushed up by the water it is in and
// dragged along by it, so that it rights itself and turns with the stream.
void buoy(b3BodyId id, const LFPhysics::Loose& it, const LFPull& pull, float dt) {
  constexpr float kWater = 1000.0f;
  const b3Vec3 g = vec(pull.gravity), flow = vec(pull.flow);
  const float pulls = b3Length(g);
  if (pulls <= 0) return;
  const b3Vec3 up = b3MulSV(-1 / pulls, g);
  const b3WorldTransform at = b3Body_GetTransform(id);
  const float mass = b3Body_GetMass(id), share = it.volume / 8;
  // How far an eighth reaches up and down, as it is turned.
  const b3Vec3 axes[3] = {b3RotateVector(at.q, {1, 0, 0}), b3RotateVector(at.q, {0, 1, 0}), b3RotateVector(at.q, {0, 0, 1})};
  const float tall = 0.5f * (it.half.x * fabsf(b3Dot(axes[0], up)) + it.half.y * fabsf(b3Dot(axes[1], up)) +
                             it.half.z * fabsf(b3Dot(axes[2], up)));
  const float width = 2 * cbrtf(it.half.x * it.half.y * it.half.z);
  for (int i = 0; i < 8; ++i) {
    const b3Vec3 off = {it.half.x * (i & 1 ? 0.5f : -0.5f), it.half.y * (i & 2 ? 0.5f : -0.5f), it.half.z * (i & 4 ? 0.5f : -0.5f)};
    const b3Pos p = b3OffsetPos(at.p, b3RotateVector(at.q, b3Add(it.middle, off)));
    const float under = b3Dot(b3SubPos(pos(pull.surface), p), up);
    const float wet = b3ClampFloat(0.5f + 0.5f * under / b3MaxFloat(tall, 1e-3f), 0, 1);
    if (wet <= 0) continue;
    const b3Vec3 slip = b3Sub(flow, b3Body_GetWorldPointVelocity(id, p));
    // Skin and waves, and the shape's own drag; never so much that a step
    // would turn it round.
    const float drag = b3MinFloat(kWater * share * wet * 1.2f + 0.5f * kWater * 0.9f * width * width / 8 * wet * b3Length(slip),
                                  0.3f * mass / 8 / dt);
    b3Body_ApplyForce(id, b3MulAdd(b3MulSV(kWater * share * wet * pulls, up), drag, slip), p, false);
  }
}

void carry(b3BodyId id, const LFPhysics::Loose& it, const LFPull& pull) {
  const b3WorldTransform at = b3Body_GetTransform(id);
  const b3Vec3 way = b3SubPos(pos(pull.hands), b3OffsetPos(at.p, b3RotateVector(at.q, it.middle)));
  b3Vec3 v = b3MulSV(12.0f, way);
  const float fast = b3Length(v);
  if (fast > 9.0f) v = b3MulSV(9.0f / fast, v);
  b3Quat q = b3MulQuat(quat(pull.turn), b3Conjugate(at.q));
  if (q.s < 0) q = {b3Neg(q.v), -q.s};
  b3Body_SetAwake(id, true);
  b3Body_SetLinearVelocity(id, v);
  b3Body_SetAngularVelocity(id, b3MulSV(2 * 10.0f, q.v));
}

// The same as its engines would, without working out what each of them does.
void drive(b3BodyId id, const LFPull& pull, float dt) {
  b3Body_SetAwake(id, true);
  const b3Vec3 v = b3Body_GetLinearVelocity(id), w = b3Body_GetAngularVelocity(id);
  const float share = 1 - expf(-pull.eager * dt);
  b3Body_SetLinearVelocity(id, b3MulAdd(v, share, b3Sub(vec(pull.velocity), v)));
  b3Quat q = b3MulQuat(quat(pull.turn), b3Conjugate(b3Body_GetTransform(id).q));
  if (q.s < 0) q = {b3Neg(q.v), -q.s};
  b3Body_SetAngularVelocity(id, b3MulAdd(w, 1 - expf(-10 * dt), b3Sub(b3MulSV(2 * 5.0f, q.v), w)));
}

} // namespace

void lf_physics_step(LFPhysics* physics, const LFPull* pulls, uint32_t count, float dt) {
  if (dt <= 0) return;
  for (uint32_t i = 0; i < count; ++i) {
    const LFPull& pull = pulls[i];
    const b3BodyId id = b3LoadBodyId(pull.body);
    const auto known = physics->loose.find(pull.body);
    if (known == physics->loose.end() || !b3Body_IsValid(id)) continue;
    auto& it = known->second;
    if (it.carried != (pull.carried != 0)) {
      it.carried = pull.carried != 0;
      b3ShapeId shapes[16];
      const int n = b3Body_GetShapes(id, shapes, 16);
      for (int s = 0; s < n; ++s) {
        b3Filter filter = b3DefaultShapeDef().filter;
        if (it.carried) filter.categoryBits = kCarried;
        b3Shape_SetFilter(shapes[s], filter, true);
      }
    }
    if (it.carried) {
      carry(id, it, pull);
    } else if (pull.driven) {
      drive(id, pull, dt);
    } else if (b3Body_IsAwake(id)) {
      b3Body_ApplyForceToCenter(id, b3MulSV(b3Body_GetMass(id), vec(pull.gravity)), false);
      if (pull.wet) buoy(id, it, pull, dt);
    }
  }
  b3World_Step(physics->world, dt, 4);
}

namespace {

struct Planes {
  std::array<b3CollisionPlane, 24> planes;
  int count = 0;
  // The loose things among them, over the whole step.
  struct Touch {
    b3BodyId body;
    b3Vec3 normal;
    b3Pos point;
  };
  std::array<Touch, 8> touches;
  int touched = 0;
  b3Pos at;
};

bool gather(b3ShapeId shape, const b3PlaneResult* found, int n, void* context) {
  auto& p = *static_cast<Planes*>(context);
  for (int i = 0; i < n && p.count < int(p.planes.size()); ++i)
    p.planes[p.count++] = {found[i].plane, FLT_MAX, 0.0f, true};
  const b3BodyId body = b3Shape_GetBody(shape);
  if (n > 0 && p.touched < int(p.touches.size()) && b3Body_GetType(body) == b3_dynamicBody) {
    for (int i = 0; i < p.touched; ++i)
      if (B3_ID_EQUALS(p.touches[i].body, body)) return true;
    p.touches[p.touched++] = {body, found[0].plane.normal, b3OffsetPos(p.at, found[0].point)};
  }
  return true;
}

} // namespace

// After Box3D's sample mover (samples/geometric_mover.cpp), with any
// direction for up.
void lf_walker_step(LFPhysics* physics, LFWalker* w, const LFWalkerInput* input, float dt) {
  if (dt <= 0) return;
  constexpr float kJump = 4.4f, kSteepest = 0.64f, // 50 degrees
                  kWeight = 80.0f, kPush = 420.0f;
  const float gravity = b3MaxFloat(input->gravity, 0);
  const b3Vec3 up = b3Normalize(vec(input->up));
  const b3QueryFilter filter = notCarried();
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
  const b3Vec3 leans = wish; // before what it stands on takes it along
  if (w->on_ground && w->standing) {
    const b3Vec3 under = vec(w->carried);
    wish = b3Add(wish, b3MulSub(under, b3Dot(under, up), up));
  }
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
    rise -= gravity * dt * (1 - 0.7f * wade);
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
  // Its weight is on what it stands on, which may give or drift away.
  const uint64_t stood = w->standing;
  w->standing = 0;
  w->carried[0] = w->carried[1] = w->carried[2] = 0;
  if (w->on_ground) {
    const b3BodyId body = b3Shape_GetBody(below.shapeId);
    if (b3Body_GetType(body) == b3_dynamicBody) {
      w->standing = b3StoreBodyId(body);
      const b3Vec3 moves = b3Body_GetWorldPointVelocity(body, below.point);
      w->carried[0] = moves.x, w->carried[1] = moves.y, w->carried[2] = moves.z;
      if (!input->ghost)
        b3Body_ApplyLinearImpulse(body, b3MulSV(-kWeight * gravity * dt, up), below.point, stood != w->standing);
    }
  }

  const b3Pos target = b3OffsetPos(at, b3MulSV(dt, b3MulAdd(v, w->spring, up)));
  Planes planes;
  for (int i = 0; i < 5; ++i) {
    planes.count = 0;
    planes.at = at;
    b3World_CollideMover(physics->world, at, &capsule, filter, gather, &planes);
    const b3PlaneSolverResult solved = b3SolvePlanes(b3SubPos(target, at), planes.planes.data(), planes.count);
    const float share = b3World_CastMover(physics->world, at, &capsule, solved.delta, filter, nullptr, nullptr);
    const b3Vec3 delta = b3MulSV(share, solved.delta);
    at = b3OffsetPos(at, delta);
    if (b3LengthSquared(delta) < 1e-6f) break;
  }
  // What it leans on is pushed no harder than somebody can. From above it is
  // held off the head.
  for (int i = 0; i < planes.touched && !input->ghost; ++i) {
    const auto& t = planes.touches[i];
    const float level = b3Dot(t.normal, up);
    if (level > 0.7f || !b3Body_IsValid(t.body)) continue;
    const bool over = level < -0.7f;
    const b3Vec3 into = over ? up : b3Normalize(b3Neg(b3MulSub(t.normal, level, up)));
    const b3Pos middle = b3Body_GetWorldCenter(t.body);
    // Pushed at the height of its middle, or it would tip over at once.
    b3Vec3 off = b3SubPos(t.point, middle);
    off = b3MulSub(off, b3Dot(off, up), up);
    const b3Pos p = b3OffsetPos(middle, off);
    const float gain = b3Dot(b3Sub(over ? b3Vec3_zero : leans, b3Body_GetWorldPointVelocity(t.body, p)), into);
    if (gain <= 0) continue;
    const float most = (over ? 3 : 1) * kPush * dt;
    b3Body_ApplyLinearImpulse(t.body, b3MulSV(b3MinFloat(gain * b3Body_GetMass(t.body), most), into), p, true);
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
