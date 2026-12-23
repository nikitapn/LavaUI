// See groups.hpp.

#include "renderer_internal.hpp"

namespace lf {

Culler::Culler(const LFCamera &camera, uint32_t height, const std::vector<GpuLight> &lights,
               bool rayTracing) {
  const float4x4 viewProj = loadMat4(camera.view_proj);
  frustum = Frustum::fromViewProj(viewProj);
  eye = float3(camera.eye[0], camera.eye[1], camera.eye[2]);
  // The view turns without stretching, so this row's length is the
  // projection's own scale. A parallel projection has w = 1 everywhere, and
  // sizes there do not depend on the distance.
  const float *m = camera.view_proj;
  const bool parallel = m[3] == 0 && m[7] == 0 && m[11] == 0;
  focal = parallel ? 0 : std::sqrt(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]) * 0.5f * float(height);

  // The renderer's own key light, when the scene has none.
  if (lights.empty() && rayTracing) {
    suns.push_back(hlslpp::normalize(float3(0.45f, 0.85f, 0.35f)));
  }
  for (size_t i = 0; i < std::min<size_t>(lights.size(), kMaxLights); ++i) {
    const GpuLight &l = lights[i];
    if (l.colorInt[3] <= 0) continue;
    if (int(l.posKind[3] + 0.5f) == int(LF_LIGHT_DIRECTIONAL)) {
      // Without ray tracing only point lights cast shadows.
      if (rayTracing) suns.push_back(-float3(l.dirRange[0], l.dirRange[1], l.dirRange[2]));
      continue;
    }
    const float3 at(l.posKind[0], l.posKind[1], l.posKind[2]);
    const float range = l.dirRange[3];
    if (range <= 0.1f) {
      endless = true;
    } else if (!rayTracing || inView(at, range) >= 0) {
      // The shadow cubemaps are shared with the camera preview, which looks
      // elsewhere, so they need what is round lights out of sight too.
      lamps.push_back(float4(at, range));
    }
  }
  shadows = rayTracing || !lamps.empty() || endless;
}

int Culler::inView(const float3 &c, float r) const {
  bool inside = true;
  for (const float4 &p : frustum.planes) {
    const float d = float(hlslpp::dot(p.xyz, c)) + float(p.w);
    if (d < -r) return -1;
    inside = inside && d >= r;
  }
  return inside ? 1 : 0;
}

bool Culler::tooSmall(const float3 &c, float r) const {
  if (focal <= 0) return false;
  const float3 d = c - eye;
  const float least = 2 * r * focal / kLeastPixels;
  return float(hlslpp::dot(d, d)) > least * least;
}

bool Culler::shades(const float3 &c, const float3 &extents) const {
  if (!shadows) return false;
  if (endless) return true;
  for (const float4 &l : lamps) {
    const float3 d = hlslpp::max(hlslpp::abs(l.xyz - c) - extents, float3(0.0f));
    if (float(hlslpp::dot(d, d)) < float(l.w) * float(l.w)) return true;
  }
  // The box swept away from a light must get into view.
  const auto sweeps = [&](const float3 &way, float margin) {
    for (const float4 &p : frustum.planes) {
      const float3 n = p.xyz;
      const float d = float(hlslpp::dot(n, c)) + float(p.w) + support(extents, n) + margin +
                      std::max(0.0f, float(hlslpp::dot(n, way)));
      if (d < 0) return false;
    }
    return true;
  };
  if (sweeps(float3(0.0f), kOcclusionReach)) return true;
  for (const float3 &sun : suns) {
    if (sweeps(-kSunShadowReach * sun, 0)) return true;
  }
  return false;
}

Sight Culler::box(const AABB &world) const {
  if (!world.valid()) return Sight::Seen;
  const float3 c = world.center(), e = world.extents();
  if (tooSmall(c, world.radius())) return Sight::None;
  if (frustum.intersects(world)) return Sight::Seen;
  return shades(c, e) ? Sight::Shadow : Sight::None;
}

uint32_t GroupStore::materialIndex(const GpuMaterial &material) {
  // Few: as many as looks there are, not parts.
  size_t unused = materials.size();
  for (size_t i = 0; i < materials.size(); ++i) {
    if (materialUsers[i] == 0) {
      unused = i;
    } else if (std::memcmp(&materials[i], &material, sizeof material) == 0) {
      return uint32_t(i);
    }
  }
  if (unused == materials.size()) {
    materials.emplace_back();
    materialUsers.push_back(0);
  }
  materials[unused] = material;
  return uint32_t(unused);
}

uint32_t GroupStore::add(const double origin[3], const LFInstance *instances, uint32_t count,
                         const MeshStore &store, const MaterialStore &materialStore) {
  std::vector<std::pair<uint32_t, uint32_t>> order;  // mesh, instance
  order.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (store.find(instances[i].mesh)) order.emplace_back(instances[i].mesh, i);
  }
  if (order.empty()) return 0;
  std::stable_sort(order.begin(), order.end(),
                   [](const auto &a, const auto &b) { return a.first < b.first; });
  auto made = std::make_unique<StaticGroup>();
  StaticGroup &g = *made;
  Outline outline{.finest = 1e30f};
  std::copy(origin, origin + 3, outline.origin);
  g.rows.resize(order.size());
  g.balls.resize(order.size());
  AABB all;
  for (uint32_t k = 0; k < order.size(); ++k) {
    const auto [handle, i] = order[k];
    const LFInstance &in = instances[i];
    const GpuMaterial *named = in.material != 0 ? materialStore.find(in.material) : nullptr;
    const GpuMaterial mat = named ? *named : MaterialStore::fromInstance(in);
    const uint32_t m = materialIndex(mat);
    if (std::find(g.materials.begin(), g.materials.end(), m) == g.materials.end()) {
      g.materials.push_back(m);
      ++materialUsers[m];
    }
    LFRenderer::writeInstance(g.rows[k], in.model, m, (in.selected ? 1u : 0u) | (in.cube_edges ? 2u : 0u));
    const Mesh &mesh = *store.find(handle);
    const AABB box = mesh.bounds.transformed(loadMat4(in.model));
    const float3 c = box.valid() ? box.center() : float3(in.model[12], in.model[13], in.model[14]);
    StaticGroup::Ball &ball = g.balls[k];
    hlslpp::store(ball.c, c);
    ball.r = box.radius();
    outline.largest = std::max(outline.largest, ball.r);
    all.expand(box);
    if (k == 0 || order[k - 1].first != handle) {
      auto [it, fresh] = slotOf.try_emplace(handle, 0);
      if (fresh) {
        const auto unused = std::find(users.begin(), users.end(), 0u);
        it->second = uint32_t(unused - users.begin());
        if (unused == users.end()) {
          users.push_back(0);
          meshes.push_back(0);
        }
        meshes[it->second] = handle;
      }
      ++users[it->second];
      StaticGroup::Range range{.slot = it->second, .first = k, .largest = 0, .smallest = 1e30f};
      range.levelCount = std::min<uint32_t>(uint32_t(mesh.levels.size()), kMeshLevels - 1);
      std::copy_n(mesh.levels.begin(), range.levelCount, range.levels);
      g.ranges.push_back(range);
    }
    StaticGroup::Range &range = g.ranges.back();
    ++range.count;
    range.largest = std::max(range.largest, ball.r);
    range.smallest = std::min(range.smallest, ball.r);
    if (!mesh.levels.empty()) outline.finest = std::min(outline.finest, ball.r * mesh.levels[0].error);
  }
  if (all.valid()) {
    hlslpp::store(outline.centre, all.center());
    outline.radius = all.radius();
  }
  const uint32_t handle = next++;
  outline.handle = handle;
  outline.group = std::move(made);
  where.emplace(handle, uint32_t(outlines.size()));
  outlines.push_back(std::move(outline));
  ++version;
  return handle;
}

void GroupStore::remove(uint32_t handle) {
  const auto it = where.find(handle);
  if (it == where.end()) return;
  const uint32_t at = it->second;
  where.erase(it);
  for (const StaticGroup::Range &r : outlines[at].group->ranges) {
    if (--users[r.slot] == 0) slotOf.erase(meshes[r.slot]);
  }
  for (const uint32_t m : outlines[at].group->materials) --materialUsers[m];
  // The last one takes its place.
  if (at + 1 < outlines.size()) {
    outlines[at] = std::move(outlines.back());
    where[outlines[at].handle] = at;
  }
  outlines.pop_back();
  ++version;
}

void GroupStore::pick(const Culler &culler, Picked &out) const {
  LF_CPU_ZONE("pick groups");
  out.seen.resize(meshes.size() * kMeshLevels);
  out.shading.resize(meshes.size() * kMeshLevels);
  for (const Outline &o : outlines) {
    Picked::Run run{};
    for (int i = 0; i < 3; ++i) run.offset[i] = float(o.origin[i] - frameOrigin[i]);
    const float3 offset(run.offset[0], run.offset[1], run.offset[2]);
    const float3 c = float3(o.centre[0], o.centre[1], o.centre[2]) + offset;
    // From its near side, for its largest thing.
    const float3 to = culler.eye - c;
    const float far = hlslpp::length(to);
    if (far > o.radius && culler.tooSmall(c + to * (o.radius / far), o.largest)) continue;
    const int in = culler.inView(c, o.radius);
    const bool shades = in != 1 && culler.shades(c, float3(o.radius));
    if (in < 0 && !shades) continue;
    const StaticGroup &g = *o.group;
    // How near and how far anything in it can be.
    const float nearest = std::max(0.0f, far - o.radius), farthest = far + o.radius;
    const bool simpler = farthest > o.finest * culler.focal / kLevelPixels;
    const auto levelAt = [&](const StaticGroup::Range &r, float radius, float distance2) {
      return simpler && r.levelCount ? culler.level(r.levels, r.levelCount, radius, distance2) : 0;
    };
    const auto put = [&](std::vector<Picked::Run> &list, const GpuInstance *from, uint32_t count) {
      if (!list.empty() && list.back().from + list.back().count == from) {
        list.back().count += count;
        return;
      }
      run.from = from;
      run.count = count;
      list.push_back(run);
    };
    for (const StaticGroup::Range &r : g.ranges) {
      auto *seen = &out.seen[r.slot * kMeshLevels];
      auto *shading = &out.shading[r.slot * kMeshLevels];
      const float least = culler.focal > 0 ? 2 * culler.focal / kLeastPixels : 1e30f;  // for a radius of 1
      if (nearest > r.largest * least) continue;
      const uint32_t first = levelAt(r, r.largest, nearest * nearest);
      // Far away nearly always the same answer for all of them.
      if (in != 0 && farthest <= r.smallest * least && first == levelAt(r, r.smallest, farthest * farthest)) {
        put((in == 1 ? seen : shading)[first], &g.rows[r.first], r.count);
        continue;
      }
      for (uint32_t k = r.first; k < r.first + r.count; ++k) {
        const StaticGroup::Ball &b = g.balls[k];
        const float3 at = float3(b.c[0], b.c[1], b.c[2]) + offset;
        const float3 d = at - culler.eye;
        const float distance2 = hlslpp::dot(d, d);
        if (distance2 > b.r * b.r * least * least) continue;
        const uint32_t level = levelAt(r, b.r, distance2);
        if (in == 1 || (in == 0 && culler.inView(at, b.r) >= 0)) {
          put(seen[level], &g.rows[k], 1);
        } else if (shades) {
          put(shading[level], &g.rows[k], 1);
        }
      }
    }
  }
}

}  // namespace lf
