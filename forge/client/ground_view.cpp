#include "ground_view.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <span>
#include <utility>

#include "forge/stamp.hpp"

namespace forge {

namespace {
/// How many pixels off a surface may be, and the finest that is asked for: a
/// cell may be wrong by 1/28 of how far off it is, however large the picture.
/// Without that flat ground takes 50 million triangles, and the GPU is lost.
constexpr float kPixelError = GroundView::kError, kFinest = 28;
/// Sent to the GPU in a frame.
constexpr size_t kFrameBytes = 4 << 20;
}  // namespace

std::unique_ptr<GroundView> GroundView::make(LFRenderer* renderer, const Shown& world, WorldId on, DVec3 eye, float focal, std::string& error) {
  const auto spec = world.groundSpec(on);
  if (!spec) return nullptr;
  std::unique_ptr<GroundView> view(new GroundView(renderer));
  LFRenderVulkanContext gpu{};
  lf_renderer_get_vulkan_context(renderer, &gpu);
  lf_cms_set_shared_gpu_context(view->volume_, gpu.physical_device, gpu.device, gpu.queue, gpu.queue_family, gpu.queue_mutex, gpu.allocator);
  view->planet_ = world.planet(on);
  view->extent_ = spec->extent, view->airless_ = world.settings(on).airless;
  lf_cms_set_lod(view->volume_, -1, 0, 70, 1, kPixelError);
  lf_cms_set_use_gpu(view->volume_, 1);
  lf_cms_set_async(view->volume_, 1);

  // What was dug so far goes along in a file, which stays while it is read.
  std::string dug = (std::filesystem::temp_directory_path() / "forge-cuts-XXXXXX").string();
  if (const int fd = mkstemp(dug.data()); fd >= 0) ::close(fd);
  view->edits_ = dug;
  const char* edits = world.writeCuts(dug, error, on) ? dug.c_str() : nullptr;
  if (!error.empty()) return nullptr;

  char why[256]{};
  LFCmsRecipe* recipe = spec->recipe.empty() ? nullptr : lf_cms_recipe_load(spec->recipe.c_str(), why, sizeof why);
  const Vec3 from(eye);
  const float detail = view->detail(eye, focal);
  const int32_t wrong =
      !spec->recipe.empty() && !recipe ? 1
      : view->planet_ || recipe
          ? lf_cms_generate_sources(view->volume_, view->planet_.get(), recipe, spec->extent, spec->depth, from.x, from.y, from.z, detail,
                                    kPixelError, edits, why, sizeof why)
          : lf_cms_generate(view->volume_, LFCmsScene(spec->seed.value_or(0)), spec->extent, spec->depth, from.x, from.y, from.z, detail,
                            kPixelError, edits, why, sizeof why);
  lf_cms_recipe_destroy(recipe);
  if (wrong) {
    error = why;
    return nullptr;
  }
  view->show(world.veins(on));
  LFMaterial m{};
  std::ranges::fill(m.color, 1.0f);
  m.roughness = 0.9f, m.normal_strength = 1, m.shading_model = LF_SHADING_VOXEL;
  m.albedo_tex = m.normal_tex = m.mr_tex = m.emissive_tex = -1;
  view->material_ = lf_renderer_create_material(renderer, &m, why, sizeof why);
  return view;
}

GroundView::~GroundView() {
  lf_cms_destroy(volume_);
  drop(staging_);
  for (const auto& [id, chunk] : chunks_) lf_renderer_destroy_mesh(renderer_, chunk.mesh);
  if (material_) lf_renderer_destroy_material(renderer_, material_);
  std::error_code ignored;
  if (!edits_.empty()) std::filesystem::remove(edits_, ignored);
}

/// From orbit, where there is no more to see than its outline, more of it.
float GroundView::detail(DVec3 eye, float focal) const {
  const float far = float(length(eye)) / extent_;
  return std::min(focal, error_ * kFinest) * (1 + 2 * std::clamp(far - 1, 0.0f, 1.0f)) * std::max(1.0f, far / 2);
}

void GroundView::drop(Staging& staging) {
  for (const auto& [id, chunk] : staging.made) lf_renderer_destroy_mesh(renderer_, chunk.mesh);
  staging = {};
}

bool GroundView::cut(const Cut& cut) {
  // What was on its way is of the ground before. Its chunks stay marked.
  drop(staging_);
  quiet_ = 0;
  // The last one is not the one that goes: it is made anew from the world.
  if (cut.undo && kept_) return false;
  if (!cut.undo) kept_ = cut.keep;
  return apply(volume_, cut);
}

void GroundView::show(std::span<const Vein> veins) {
  drop(staging_);
  quiet_ = 0;
  std::vector<LFCmsVein> all;
  for (const Vein& v : veins) all.push_back(toC(v));
  lf_cms_set_veins(volume_, all.data(), uint32_t(all.size()));
}

void GroundView::advance(DVec3 eye, float focal) {
  // From somewhere else it is another cut, which nobody has asked for yet.
  if (length(eye - quietAt_) > 2) quietAt_ = eye, quiet_ = 0;
  if (staging_.ids.empty()) {
    const int32_t came = lf_cms_poll(volume_);
    quiet_ = came == 0 ? quiet_ + 1 : 0;
    if (came == -1) return;
    if (came == -2) std::fprintf(stderr, "forge: a part of the ground could not be meshed\n");
    const uint32_t* ids = nullptr;
    uint32_t count = 0;
    lf_cms_dirty_chunks(volume_, &ids, &count);
    if (count) staging_.ids.assign(ids, ids + count), quiet_ = 0;
    // While nobody works on it: it could not say then.
    if (came == 1 || !marked_) inspect();
  }
  if (!staging_.ids.empty()) upload();
  if (!staging_.ids.empty()) return;
  const Vec3 from(eye);
  lf_cms_refresh_view(volume_, from.x, from.y, from.z, detail(eye, focal), error_);
}

void GroundView::mark(bool bricks, bool octree) {
  if (std::exchange(bricks_, bricks) != bricks || std::exchange(octree_, octree) != octree) marked_ = false;
}

void GroundView::inspect() {
  marked_ = true;
  lf_cms_stats(volume_, &stats_);
  marks_.clear();
  if (!bricks_ && !octree_) return;
  const LFCmsDebugLine* lines = nullptr;
  uint32_t count = 0;
  lf_cms_debug_lines(volume_, bricks_, octree_, 0, &lines, &count);
  for (const LFCmsDebugLine& l : std::span(lines, count))
    for (const float* p : {l.a, l.b}) marks_.push_back({{p[0], p[1], p[2]}, {l.color[0], l.color[1], l.color[2], l.color[3]}});
}

void GroundView::marks(DVec3 eye, std::vector<LFOverlayVertex>& into) const {
  for (LFOverlayVertex v : marks_) {
    const Vec3 at(DVec3(Vec3{v.position[0], v.position[1], v.position[2]}) - eye);
    v.position[0] = at.x, v.position[1] = at.y, v.position[2] = at.z;
    into.push_back(v);
  }
}

void GroundView::upload() {
  if (!lf_renderer_try_begin_mesh_upload(renderer_)) return;
  char why[256]{};
  size_t sent = 0;
  bool good = true;
  for (; good && staging_.next < staging_.ids.size() && sent < kFrameBytes; ++staging_.next) {
    const uint32_t id = staging_.ids[staging_.next];
    const LFCmsVertex* vertices = nullptr;
    const uint32_t* indices = nullptr;
    uint32_t count = 0, corners = 0;
    lf_cms_chunk_mesh_data(volume_, id, &vertices, &count, &indices, &corners);
    if (!count || !corners) continue;  // it is empty now
    static_assert(sizeof(LFCmsVertex) == sizeof(LFVertex));
    Chunk chunk{lf_renderer_create_mesh(renderer_, reinterpret_cast<const LFVertex*>(vertices), count, indices, corners, why, sizeof why), {}};
    if (!(good = chunk.mesh != 0)) break;
    float origin[3];
    lf_cms_chunk_origin(volume_, id, origin);
    chunk.origin = {origin[0], origin[1], origin[2]};
    staging_.made[id] = chunk;
    sent += count * sizeof(LFVertex) + corners * sizeof(uint32_t);
  }
  good &= lf_renderer_submit_mesh_batch(renderer_) != 0;
  if (!good) {
    std::fprintf(stderr, "forge: a part of the ground could not be sent to the GPU: %s\n", why);
    drop(staging_);
    return;
  }
  if (staging_.next < staging_.ids.size()) return;
  for (const uint32_t id : staging_.ids) {
    if (const auto old = chunks_.find(id); old != chunks_.end()) {
      lf_renderer_destroy_mesh(renderer_, old->second.mesh);
      chunks_.erase(old);
    }
    if (const auto made = staging_.made.find(id); made != staging_.made.end()) chunks_[id] = made->second;
  }
  staging_ = {};
  lf_cms_clear_dirty_chunks(volume_);
}

void GroundView::draw(DVec3 eye, std::optional<double> sea, std::vector<LFInstance>& into) const {
  const float radius = float(this->radius());
  for (const auto& [id, chunk] : chunks_) {
    LFInstance& i = into.emplace_back();
    std::ranges::copy(placed({DVec3(chunk.origin), {}}, {1, 1, 1}, eye), i.model);
    std::ranges::fill(i.color, 1.0f);
    i.mesh = chunk.mesh, i.material = material_;
    i.voxel_origin[0] = chunk.origin.x, i.voxel_origin[1] = chunk.origin.y, i.voxel_origin[2] = chunk.origin.z;
    i.voxel_planet_radius = radius, i.voxel_airless = airless_;
    i.voxel_ocean = sea.has_value(), i.voxel_sea_level = float(sea.value_or(0));
  }
}

}  // namespace forge
