// Groups of instances that stand still, kept with their rows already made,
// and what of a scene a camera needs: what it sees, and what it does not see
// but whose shadow it may.

#pragma once

// Included by renderer_internal.hpp, after math.hpp and the shared types.

namespace lf {

/// Up to which distance shadow rays towards a directional light look
/// (rt_shadow.glsl's tMax).
constexpr float kSunShadowReach = 80.0f;
/// How near a thing out of sight can still darken what is in sight without a
/// light's help: ambient occlusion's rays, with room to spare.
constexpr float kOcclusionReach = 3.0f;
/// Things smaller than this many pixels across are not drawn.
constexpr float kLeastPixels = 0.7f;

/// What to do with a thing in one frame.
enum class Sight : uint8_t { None, Shadow, Seen };

/// Decides that, for one camera and the lights of the frame.
struct Culler {
  Frustum frustum;
  /// Half a view's height in pixels at distance 1.
  float focal = 0;
  float3 eye{0.0f};
  /// Lights whose shadows can show: where the light comes from for
  /// directional ones, spheres for the others (radius 0: without end).
  std::vector<float3> suns;
  std::vector<float4> lamps;
  /// Whether anything unseen is of use at all.
  bool shadows = false;
  bool endless = false;

  Culler(const LFCamera &camera, uint32_t height, const std::vector<GpuLight> &lights, bool rayTracing);

  /// How far outside a plane's inner side `c` may be: the support of a box.
  static float support(const float3 &extents, const float3 &n) {
    return hlslpp::dot(extents, hlslpp::abs(n));
  }
  /// -1 outside, 1 wholly inside, 0 across the edge.
  int inView(const float3 &c, float r) const;
  bool tooSmall(const float3 &c, float r) const;
  /// Whether something out of sight can shade what is in sight.
  bool shades(const float3 &c, const float3 &extents) const;
  Sight box(const AABB &world) const;
};

/// One group. Its rows are as the shaders take them but for the translation,
/// which is from `origin`, and the material index, which is into `materials`.
struct StaticGroup {
  double origin[3] = {};
  /// Round everything in it, from `origin`.
  float3 centre{0.0f};
  float radius = 0;
  /// The largest and the smallest thing's radius.
  float largest = 0, smallest = 1e30f;
  struct Ball {
    float c[3];
    float r;
  };
  struct Range {
    uint32_t slot;  // into GroupStore::meshes
    uint32_t first, count;
  };
  std::vector<GpuInstance> rows;
  std::vector<Ball> balls;
  std::vector<Range> ranges;
  std::vector<GpuMaterial> materials;
};

struct GroupStore {
  /// By handle.
  std::unordered_map<uint32_t, StaticGroup> groups;
  uint32_t next = 1;
  /// The mesh handles in use, by the slot the ranges name them with, and how
  /// many ranges do.
  std::vector<uint32_t> meshes;
  std::vector<uint32_t> users;
  std::unordered_map<uint32_t, uint32_t> slotOf;
  /// Where the frame's 0 is, as the groups' origins are given.
  double frameOrigin[3] = {};
  /// Changes with every group added or removed.
  uint64_t version = 0;

  uint32_t add(const double origin[3], const LFInstance *instances, uint32_t count, const MeshStore &store);
  void remove(uint32_t handle);

  /// What one frame takes of the groups.
  struct Picked {
    struct Row {
      const GpuInstance *from;
      float offset[3];
      uint32_t materials;  // added to its material index
    };
    /// By slot.
    std::vector<std::vector<Row>> seen, shading;
  };
  /// Adds the materials of the groups it takes to `materials`.
  void pick(const Culler &culler, std::vector<GpuMaterial> &materials, Picked &out) const;
};

}  // namespace lf
