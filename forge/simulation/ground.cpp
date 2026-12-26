#include "ground.hpp"

#include "forge/stamp.hpp"

#include <algorithm>
#include <ranges>
#include <vector>

namespace forge {

namespace {
/// Blocks that nothing needs are kept this long, in case it comes back.
constexpr Tick kKept = 20 * kTickRate;
/// Made ahead of need, a tick.
constexpr uint32_t kAhead = 2;
}  // namespace

std::unique_ptr<Ground> Ground::make(const GroundSpec& spec, const std::string& edits, LFPhysics* physics, std::string& error) {
  std::unique_ptr<Ground> ground(new Ground(spec, physics));
  lf_cms_set_meshed(ground->volume_, 0);
  char why[256]{};
  LFCmsPlanet* planet = spec.planet.empty() ? nullptr : lf_cms_planet_load(spec.planet.c_str(), why, sizeof why);
  LFCmsRecipe* recipe = spec.recipe.empty() ? nullptr : lf_cms_recipe_load(spec.recipe.c_str(), why, sizeof why);
  const bool there = (planet || spec.planet.empty()) && (recipe || spec.recipe.empty()) && (planet || recipe || spec.seed);
  // Without a camera (focal length 0): nothing is cut for a view.
  const bool made = there && [&] {
    const char* dug = edits.empty() ? nullptr : edits.c_str();
    return planet || recipe
               ? lf_cms_generate_sources(ground->volume_, planet, recipe, spec.extent, spec.depth, 0, 0, 0, 0, 1, dug, why, sizeof why)
               : lf_cms_generate(ground->volume_, LFCmsScene(*spec.seed), spec.extent, spec.depth, 0, 0, 0, 0, 1, dug, why, sizeof why);
  }() == 0;
  ground->planet_ = std::shared_ptr<const LFCmsPlanet>(planet, [](LFCmsPlanet* p) { lf_cms_planet_destroy(p); });
  lf_cms_recipe_destroy(recipe);
  if (made) return ground;
  error = why[0] ? why : "a ground needs a recipe or a planet";
  return nullptr;
}

Ground::~Ground() {
  for (auto& [key, block] : blocks_) empty(block);
  lf_cms_destroy(volume_);
}

template <class F>
void Ground::within(DVec3 at, double reach, F&& f) const {
  const auto block = [this](DVec3 p) {
    const float q[3] = {float(p.x), float(p.y), float(p.z)};
    int32_t out[3];
    lf_cms_collision_block_at(volume_, q, out);
    return Key{out[0], out[1], out[2]};
  };
  const DVec3 r{reach, reach, reach};
  const Key lo = block(at - r), hi = block(at + r);
  for (int32_t x = lo.x; x <= hi.x; ++x)
    for (int32_t y = lo.y; y <= hi.y; ++y)
      for (int32_t z = lo.z; z <= hi.z; ++z) f(Key{x, y, z});
}

void Ground::empty(Block& block) {
  if (block.body) lf_physics_remove(physics_, block.body);
  lf_physics_mesh_destroy(block.mesh);
  block.body = 0;
  block.mesh = nullptr;
}

void Ground::fill(Key key, Block& block) {
  empty(block);
  const int32_t at[3] = {key.x, key.y, key.z};
  LFCmsCollisionMesh* made = nullptr;
  if (!lf_cms_collision_block(volume_, at, 1, &made) || !made) return;
  const float* xyz;
  const uint32_t* indices;
  uint32_t vertices, count;
  lf_cms_collision_mesh_data(made, &xyz, &vertices, &indices, &count);
  block.mesh = lf_physics_mesh_create(xyz, 3 * sizeof(float), vertices, indices, count);
  lf_cms_collision_mesh_destroy(made);
  if (!block.mesh) return;
  float corner[3];
  lf_cms_collision_block_corner(volume_, at, corner);
  const double place[3] = {corner[0], corner[1], corner[2]};
  const float turn[4] = {0, 0, 0, 1};
  block.body = lf_physics_add(physics_, block.mesh, place, turn);
}

uint32_t Ground::surround(std::span<const Anchor> anchors, Tick tick) {
  uint32_t made = 0;
  for (const Anchor& a : anchors)
    within(a.at, a.need, [&](Key key) {
      const auto [it, fresh] = blocks_.try_emplace(key);
      it->second.used = tick;
      if (fresh) fill(key, it->second), ++made;
    });
  uint32_t ahead = 0;
  for (const Anchor& a : anchors) {
    if (a.soon <= a.need) continue;
    within(a.at, a.soon, [&](Key key) {
      const auto it = blocks_.find(key);
      if (it != blocks_.end()) {
        it->second.used = tick;
      } else if (ahead < kAhead) {
        Block& block = blocks_[key];
        block.used = tick;
        fill(key, block), ++ahead;
      }
    });
  }
  if (tick % kTickRate == 0)
    std::erase_if(blocks_, [&](auto& known) {
      if (known.second.pins || known.second.used + kKept > tick) return false;
      empty(known.second);
      return true;
    });
  return made + ahead;
}

void Ground::pin(DVec3 at, double reach) {
  within(at, reach, [&](Key key) {
    const auto [it, fresh] = blocks_.try_emplace(key);
    if (fresh) fill(key, it->second);
    ++it->second.pins;
  });
}

void Ground::unpin(DVec3 at, double reach) {
  within(at, reach, [&](Key key) {
    const auto it = blocks_.find(key);
    if (it != blocks_.end() && it->second.pins) --it->second.pins;
  });
}

bool apply(LFCmsVolume* to, const Cut& c) {
  if (c.undo) return lf_cms_undo(to) != 0;
  const Vec3 at(c.at), x = c.turn.turn({1, 0, 0}), y = c.turn.turn({0, 1, 0}), z = c.turn.turn({0, 0, 1});
  // Rock that somebody put there has no ore in it.
  const uint8_t material = c.add && !c.paint && c.material <= LF_CMS_MAT_ROCK ? uint8_t(LF_CMS_MAT_FILLED - c.material) : c.material;
  const float axes[9] = {x.x, x.y, x.z, y.x, y.y, y.z, z.x, z.y, z.z};
  switch (c.shape) {
    case Cut::Shape::Ball: lf_cms_apply_sphere(to, at.x, at.y, at.z, c.radius, c.add, material, c.paint); break;
    case Cut::Shape::Box: lf_cms_apply_box(to, at.x, at.y, at.z, c.radius, c.radius, c.radius, axes, c.add, material, c.paint); break;
    case Cut::Shape::Stamp:
      if (!c.stamp) return false;
      lf_cms_apply_stamp(to, c.stamp->get(), at.x, at.y, at.z, axes, c.radius / c.stamp->half(), c.add, material, c.paint);
      break;
  }
  return true;
}

std::optional<Ground::Box> Ground::cut(const Cut& c) {
  std::optional<Box> box;
  if (c.undo) {
    const auto last = std::ranges::find_if(dug_ | std::views::reverse, [](const Dug& d) { return !d.keep; });
    if (last == dug_.rend()) return std::nullopt;
    const size_t which = size_t(dug_.rend() - last) - 1;
    for (size_t i = dug_.size(); i > which; --i)
      if (!apply(volume_, c)) return std::nullopt;
    box = dug_[which].box;
    dug_.erase(dug_.begin() + long(which));
    for (size_t i = which; i < dug_.size(); ++i) apply(volume_, *dug_[i].keep);
  } else {
    if (!apply(volume_, c)) return std::nullopt;
    // The triangles reach a cell past what changed. A box and a stamp reach
    // their corners, and a stamp's middle need not be that of its model.
    const double cell = lf_cms_collision_block_size(volume_) / 16;
    double reach = c.radius;
    if (c.shape == Cut::Shape::Box) reach *= 1.7321;
    if (c.shape == Cut::Shape::Stamp) {
      const Vec3 far{std::max(-c.stamp->lo.x, c.stamp->hi.x), std::max(-c.stamp->lo.y, c.stamp->hi.y), std::max(-c.stamp->lo.z, c.stamp->hi.z)};
      reach = length(far) * c.radius / c.stamp->half();
    }
    reach += 2 * cell;
    const DVec3 r{reach, reach, reach};
    if (!c.paint) box = Box{c.at - r, c.at + r};
    dug_.push_back({box, c.keep ? std::optional(c) : std::nullopt});
  }
  if (box)
    within((box->lo + box->hi) * 0.5, (box->hi.x - box->lo.x) / 2, [&](Key key) {
      const auto it = blocks_.find(key);
      if (it != blocks_.end()) fill(key, it->second);
    });
  return box;
}

std::shared_ptr<const Stamp> Stamp::make(std::span<const PackedVec3> vertices, std::span<const uint32_t> triangles, int resolution, std::string& error) {
  if (vertices.empty() || triangles.empty()) {
    error = "the model has no triangles";
    return nullptr;
  }
  std::shared_ptr<Stamp> out(new Stamp());
  out->lo = out->hi = vertices[0];
  for (const PackedVec3& v : vertices)
    out->lo = {std::min(out->lo.x, v.x), std::min(out->lo.y, v.y), std::min(out->lo.z, v.z)}, out->hi = {std::max(out->hi.x, v.x), std::max(out->hi.y, v.y), std::max(out->hi.z, v.z)};
  if (!(out->half() > 0) || !std::isfinite(out->half())) {
    error = "the model has no size";
    return nullptr;
  }
  char why[256]{};
  out->stamp_ = lf_cms_stamp_bake(&vertices[0].x, uint32_t(vertices.size()), triangles.data(), uint32_t(triangles.size()), std::clamp(resolution, 16, 512), why, sizeof why);
  if (out->stamp_) return out;
  error = why;
  return nullptr;
}
Stamp::~Stamp() { lf_cms_stamp_destroy(stamp_); }

bool Ground::natural(DVec3 at) const {
  const float p[3] = {float(at.x), float(at.y), float(at.z)};
  return lf_cms_material_at(volume_, p) <= LF_CMS_MAT_ROCK;
}

bool Ground::solid(DVec3 at) const {
  const float p[3] = {float(at.x), float(at.y), float(at.z)};
  return lf_cms_solid_at(volume_, p) != 0;
}

std::optional<DVec3> Ground::along(DVec3 origin, Vec3 direction) const {
  float hit[3];
  const float reach = float(std::max(2048.0, length(origin) + 2 * spec_.extent));
  if (!lf_cms_raycast(volume_, float(origin.x), float(origin.y), float(origin.z), direction.x, direction.y, direction.z, reach, hit))
    return std::nullopt;
  return DVec3{hit[0], hit[1], hit[2]};
}

/// Boxes as triangles, seen from outside.
LFPhysicsMesh* meshOf(std::span<const BlocksSpec::Block> blocks) {
  std::vector<PackedVec3> v;
  std::vector<uint32_t> indices;
  static constexpr uint32_t sides[] = {0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5, 0, 1, 5, 0, 5, 4,
                                       2, 6, 7, 2, 7, 3, 0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6};
  for (const auto& b : blocks) {
    for (const uint32_t k : sides) indices.push_back(uint32_t(v.size()) + k);
    for (int i = 0; i < 8; ++i)
      v.push_back(packed(b.middle + Vec3{i & 1 ? b.half.x : -b.half.x, i & 2 ? b.half.y : -b.half.y, i & 4 ? b.half.z : -b.half.z}));
  }
  return v.empty() ? nullptr
                   : lf_physics_mesh_create(&v[0].x, sizeof(PackedVec3), uint32_t(v.size()), indices.data(), uint32_t(indices.size()));
}

}  // namespace forge
