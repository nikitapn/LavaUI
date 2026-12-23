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

uint32_t GroupStore::add(const double origin[3], const LFInstance *instances, uint32_t count,
                         const MeshStore &store) {
  std::vector<std::pair<uint32_t, uint32_t>> order;  // mesh, instance
  order.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (store.find(instances[i].mesh)) order.emplace_back(instances[i].mesh, i);
  }
  if (order.empty()) return 0;
  std::stable_sort(order.begin(), order.end(),
                   [](const auto &a, const auto &b) { return a.first < b.first; });
  StaticGroup g;
  std::copy(origin, origin + 3, g.origin);
  g.rows.resize(order.size());
  g.balls.resize(order.size());
  AABB all;
  for (uint32_t k = 0; k < order.size(); ++k) {
    const auto [handle, i] = order[k];
    const LFInstance &in = instances[i];
    const GpuMaterial mat = MaterialStore::fromInstance(in);
    uint32_t m = 0;
    while (m < g.materials.size() && std::memcmp(&g.materials[m], &mat, sizeof mat) != 0) ++m;
    if (m == g.materials.size()) g.materials.push_back(mat);
    LFRenderer::writeInstance(g.rows[k], in.model, m, (in.selected ? 1u : 0u) | (in.cube_edges ? 2u : 0u));
    const AABB box = store.find(handle)->bounds.transformed(loadMat4(in.model));
    const float3 c = box.valid() ? box.center() : float3(in.model[12], in.model[13], in.model[14]);
    StaticGroup::Ball &ball = g.balls[k];
    hlslpp::store(ball.c, c);
    ball.r = box.radius();
    g.largest = std::max(g.largest, ball.r);
    g.smallest = std::min(g.smallest, ball.r);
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
      g.ranges.push_back({it->second, k, 0});
    }
    ++g.ranges.back().count;
  }
  if (all.valid()) {
    g.centre = all.center();
    g.radius = all.radius();
  }
  const uint32_t handle = next++;
  groups.emplace(handle, std::move(g));
  ++version;
  return handle;
}

void GroupStore::remove(uint32_t handle) {
  const auto it = groups.find(handle);
  if (it == groups.end()) return;
  for (const StaticGroup::Range &r : it->second.ranges) {
    if (--users[r.slot] == 0) slotOf.erase(meshes[r.slot]);
  }
  groups.erase(it);
  ++version;
}

void GroupStore::pick(const Culler &culler, std::vector<GpuMaterial> &materials, Picked &out) const {
  LF_CPU_ZONE("pick groups");
  out.seen.resize(meshes.size());
  out.shading.resize(meshes.size());
  for (const auto &[handle, g] : groups) {
    Picked::Row row{};
    for (int i = 0; i < 3; ++i) row.offset[i] = float(g.origin[i] - frameOrigin[i]);
    const float3 offset(row.offset[0], row.offset[1], row.offset[2]);
    const float3 c = g.centre + offset;
    // From its near side, for its largest thing.
    const float3 to = culler.eye - c;
    const float far = hlslpp::length(to);
    if (far > g.radius && culler.tooSmall(c + to * (g.radius / far), g.largest)) continue;
    const int in = culler.inView(c, g.radius);
    const bool shades = in != 1 && culler.shades(c, float3(g.radius));
    if (in < 0 && !shades) continue;
    row.materials = uint32_t(materials.size());
    materials.insert(materials.end(), g.materials.begin(), g.materials.end());
    const bool sizes = far + g.radius > 2 * g.smallest * culler.focal / kLeastPixels;
    for (const StaticGroup::Range &r : g.ranges) {
      auto &seen = out.seen[r.slot];
      auto &shading = out.shading[r.slot];
      for (uint32_t k = r.first; k < r.first + r.count; ++k) {
        row.from = &g.rows[k];
        if (in < 0) {
          shading.push_back(row);
          continue;
        }
        const StaticGroup::Ball &b = g.balls[k];
        const float3 at = float3(b.c[0], b.c[1], b.c[2]) + offset;
        if (sizes && culler.tooSmall(at, b.r)) continue;
        if (in == 1 || culler.inView(at, b.r) >= 0) {
          seen.push_back(row);
        } else if (shades) {
          shading.push_back(row);
        }
      }
    }
  }
}

}  // namespace lf
