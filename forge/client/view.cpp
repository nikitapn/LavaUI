#include "view.hpp"

#include "forge/trace.hpp"
#include "forge/ship.hpp"

#include <algorithm>
#include <set>
#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <utility>

#include <unistd.h>

namespace forge {

namespace {

constexpr Vec3 kWood{0.62f, 0.45f, 0.27f}, kConcrete{0.6f, 0.6f, 0.58f}, kSteel{0.42f, 0.46f, 0.5f};
/// Seen from outside, each side with its own corners.
uint32_t makeCube(LFRenderer* renderer, std::string& error) {
  std::vector<LFVertex> vertices;
  std::vector<uint32_t> indices;
  for (int side = 0; side < 6; ++side) {
    const float s = side % 2 ? -1.0f : 1.0f;
    const Vec3 n = side < 2 ? Vec3{s, 0, 0} : side < 4 ? Vec3{0, s, 0} : Vec3{0, 0, s};
    const Vec3 u = side < 2 ? Vec3{0, 1, 0} : side < 4 ? Vec3{0, 0, 1} : Vec3{1, 0, 0}, v = cross(n, u);
    const uint32_t first = uint32_t(vertices.size());
    for (int k = 0; k < 4; ++k) {
      const float a = k == 1 || k == 2 ? 0.5f : -0.5f, b = k > 1 ? 0.5f : -0.5f;
      const Vec3 p = n * 0.5f + u * a + v * b;
      vertices.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}, {a + 0.5f, b + 0.5f}});
    }
    for (const uint32_t k : {0, 1, 2, 0, 2, 3}) indices.push_back(first + k);
  }
  char why[256]{};
  const uint32_t mesh = lf_renderer_create_mesh(renderer, vertices.data(), uint32_t(vertices.size()), indices.data(), uint32_t(indices.size()), why, sizeof why);
  if (!mesh) error = why;
  return mesh;
}

/// A metre across, and seen from outside.
Mesh ballMesh() {
  constexpr uint32_t kRound = 48, kUp = 28;
  Mesh m;
  for (uint32_t j = 0; j <= kUp; ++j)
    for (uint32_t i = 0; i <= kRound; ++i) {
      const float u = float(i) / kRound, v = float(j) / kUp, t = u * 2 * std::numbers::pi_v<float>, r = std::sin(v * std::numbers::pi_v<float>);
      const Vec3 n{r * std::cos(t), std::cos(v * std::numbers::pi_v<float>), r * std::sin(t)};
      m.vertices.push_back({{n.x / 2, n.y / 2, n.z / 2}, {n.x, n.y, n.z}, {u, v}});
    }
  for (uint32_t j = 0; j < kUp; ++j)
    for (uint32_t i = 0; i < kRound; ++i) {
      const uint32_t a = j * (kRound + 1) + i, b = a + kRound + 1;
      m.indices.insert(m.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
    }
  return m;
}
/// A metre by a metre and level, seen from both sides.
Mesh sheetMesh() {
  Mesh m;
  for (const float up : {1.0f, -1.0f})
    for (const auto& [x, z] : {std::pair{-1.0f, up}, {1.0f, up}, {1.0f, -up}, {-1.0f, -up}})
      m.vertices.push_back({{x / 2, 0, z / 2}, {0, up, 0}, {(x + 1) / 2, (z + 1) / 2}});
  m.indices = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
  return m;
}

void put(float (&to)[3], DVec3 v) { to[0] = float(v.x), to[1] = float(v.y), to[2] = float(v.z); }
DVec3 between(DVec3 a, DVec3 b, float t) { return a + (b - a) * double(t); }
Quat between(Quat a, Quat b, float t) {
  const float near = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -t : t, far = 1 - t;
  return normalized(Quat{a.x * far + b.x * near, a.y * far + b.y * near, a.z * far + b.z * near, a.w * far + b.w * near});
}

}  // namespace

static std::filesystem::path modelFolder() {
  const char* folder = std::getenv("LAVA_FORGE_MODELS");
  return folder ? folder : FORGE_MODELS;
}

std::unique_ptr<View> View::open(const std::string& node, const std::vector<uint64_t>& modifiers, bool rayTracing, std::string& error) {
  char why[512]{};
  LFRenderer* renderer = lf_renderer_create_with_ray_tracing(node.c_str(), modifiers.data(), modifiers.size(), rayTracing, why, sizeof why);
  if (!renderer) {
    error = why;
    return nullptr;
  }
  std::unique_ptr<View> view(new View(renderer));
  view->cube_ = makeCube(renderer, error);
  if (!view->cube_) return nullptr;
  if (std::string wrong; !view->figure_.open(renderer, modelFolder() / "person.glb", wrong)) std::fprintf(stderr, "forge: nobody can be seen: %s\n", wrong.c_str());
  if (std::string wrong; !view->held_.open(renderer, modelFolder(), wrong)) std::fprintf(stderr, "forge: nothing can be held: %s\n", wrong.c_str());
  const Mesh crate = crateMesh();
  view->crate_ = lf_renderer_create_mesh(renderer, crate.vertices.data(), uint32_t(crate.vertices.size()), crate.indices.data(), uint32_t(crate.indices.size()), why, sizeof why);
  if (!view->crate_) {
    error = why;
    return nullptr;
  }
  lf_renderer_add_mesh_levels(renderer, view->crate_, crate.vertices.data(), uint32_t(crate.vertices.size()), crate.indices.data(), uint32_t(crate.indices.size()));
  for (const auto& [to, m] : {std::pair{&view->ball_, ballMesh()}, {&view->sheet_, sheetMesh()}, {&view->wire_, wireMesh()}}) {
    *to = lf_renderer_create_mesh(renderer, m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
    if (!*to) {
      error = why;
      return nullptr;
    }
  }
  for (size_t i = 0; i < kShipPieces; ++i) {
    const ShipMesh m = shipMesh(ShipPiece(i));
    view->ship_[i] = lf_renderer_create_mesh(renderer, m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
    if (!view->ship_[i]) {
      error = why;
      return nullptr;
    }
  }
  LFRenderVulkanContext gpu{};
  lf_renderer_get_vulkan_context(renderer, &gpu);
  view->compute_ = Compute::borrow({gpu.physical_device, gpu.device, gpu.queue, gpu.queue_mutex, gpu.allocator, gpu.queue_family,
                                    gpu.graphics_family, view->device()});
  return view;
}

View::~View() {
  clear();
  unlearn();
  figure_.close(renderer_), held_.close(renderer_);
  screens_.reset(), compute_.reset();
  lf_renderer_destroy(renderer_);
}

void View::clear() {
  for (const Side& s : sides_)
    for (const auto& [id, group] : s.standing) lf_renderer_remove_group(renderer_, group);
  for (const auto& [id, meshes] : merged_)
    for (const uint32_t mesh : meshes) lf_renderer_destroy_mesh(renderer_, mesh);
  sides_.clear();  // waits for what reads the old world
  screens_->clear();
  merged_.clear(), working_.clear(), rotors_.clear(), gates_.clear();
  for (const auto& [id, pane] : panes_) lf_renderer_destroy_material(renderer_, pane.material);
  for (const auto& [id, l] : loose_) lf_renderer_destroy_material(renderer_, l.material);
  for (const auto& [name, file] : files_) {
    for (const ModelLook& m : file.meshes)
      if (m.mesh) lf_renderer_destroy_mesh(renderer_, m.mesh);
    for (const int32_t t : file.textures) lf_renderer_destroy_texture(renderer_, t);
  }
  for (auto& [id, wax] : waxes_) drop(wax);
  waxes_.clear(), played_.clear();
  panes_.clear(), shining_.clear(), files_.clear();
  loose_.clear(), people_.clear(), lamps_.clear(), wires_.clear(), wells_.clear(), fires_.clear();
  world_ = nullptr;
}

bool View::show(Shown* world, const Camera& camera, std::string& error) {
  clear();
  error.clear();
  if (!(world_ = world)) return true;
  const DVec3 eye = camera.eye();
  tick_ = world->tick(), from_ = camera.on;
  sides_.resize(world->worlds());
  for (size_t i = 0; i < sides_.size(); ++i) sides_[i].water = std::make_unique<WaterView>(renderer_, WorldId(i));
  if (world->parts()) learn(world->parts());
  // Walls together, or each of them is waited for.
  lf_renderer_begin_mesh_batch(renderer_);
  for (const EntityId id : world->everything()) meet(id);
  if (!lf_renderer_end_mesh_batch(renderer_)) std::fprintf(stderr, "forge: what is built did not get onto the GPU\n");
  // Without a sky it stands still: an afternoon where one looks first.
  const Vec3 top = up(eye, camera.on), side = normalized(cross(top, std::abs(top.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
  sun_ = normalized(top * 0.75f + side * 0.55f + cross(side, top) * 0.35f);
  this->side(camera.on, eye, error);
  // The others are seen from here before long, and a planet takes a while.
  if (const auto from = world->settings(camera.on).body; from && world->sky())
    for (size_t i = 0; i < sides_.size(); ++i)
      if (const auto to = world->settings(WorldId(i)).body; to && error.empty())
        this->side(WorldId(i), world->sky()->carried(eye, *from, *to, world->skyTime()), error);
  return error.empty();
}

View::Side& View::side(WorldId on, DVec3 eye, std::string& error) {
  Side& s = sides_[on];
  if (!std::exchange(s.met, true)) s.ground = GroundView::make(renderer_, *world_, on, eye, 1000, error), s.detailFrom = eye;
  return s;
}

bool View::settled() const {
  return std::ranges::all_of(sides_, [](const Side& s) { return !s.drawn || ((!s.ground || s.ground->settled()) && s.water->settled()); });
}
uint32_t View::groundChunks() const { return from_ < sides_.size() && sides_[from_].ground ? sides_[from_].ground->chunks() : 0; }

/// The renderer knows one space. The worlds are so far apart in it that none
/// reaches into another, and exact there all the same.
constexpr double kApart = 1e8;
void View::origin(WorldId on, DVec3 eye) const {
  const double at[3] = {eye.x + kApart * on, eye.y, eye.z};
  lf_renderer_set_frame_origin(renderer_, at);
}

Vec3 View::up(DVec3 at, WorldId on) const {
  return world_ && world_->settings(on).planetRadius > 0 && length(at) > 0 ? Vec3(normalized(at)) : Vec3{0, 1, 0};
}

void View::box(const Pose& pose, Vec3 size, Vec3 color, float emissive, DVec3 eye, std::vector<LFInstance>& into) const {
  LFInstance& i = into.emplace_back();
  std::ranges::copy(placed(pose, size, eye), i.model);
  i.color[0] = color.x, i.color[1] = color.y, i.color[2] = color.z, i.color[3] = 1;
  i.mesh = cube_, i.emissive = emissive, i.roughness = 0.75f;
}

/// Read once for as long as a world is shown. Null for what is not there: then
/// it is drawn as it is solid.
const View::ModelLook* View::model(const Guise& guise) {
  if (guise.form != Guise::Form::Model || guise.model.empty()) return nullptr;
  const auto [it, fresh] = files_.try_emplace(guise.model);
  ModelFile& file = it->second;
  if (fresh) {
    std::string error;
    char why[256]{};
    if (const auto glb = readGlb(guise.model, error)) {
      // A picture that is a colour here and numbers there is there twice.
      std::map<std::pair<int, bool>, int32_t> known;
      const auto picture = [&](int which, bool color) -> int32_t {
        if (which < 0) return -1;
        const auto [to, first] = known.try_emplace({which, color}, -1);
        if (first) {
          const auto& bytes = glb->images[size_t(which)];
          to->second = lf_renderer_create_texture_encoded(renderer_, bytes.data(), bytes.size(), color, why, sizeof why);
          if (to->second >= 0) file.textures.push_back(to->second);
          else std::fprintf(stderr, "forge: a picture of %s: %s\n", guise.model.c_str(), why);
        }
        return to->second;
      };
      for (const Glb::Mesh& m : glb->meshes) {
        std::vector<LFVertex> vertices;
        for (size_t i = 0; i < m.at.size(); ++i) vertices.push_back({{m.at[i].x, m.at[i].y, m.at[i].z}, {m.facing[i].x, m.facing[i].y, m.facing[i].z}, {m.uv[i][0], m.uv[i][1]}});
        const uint32_t made = lf_renderer_create_mesh(renderer_, vertices.data(), uint32_t(vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
        file.meshes.push_back({made, picture(m.albedo, true), picture(m.bumps, false), picture(m.metal, false), picture(m.glow, true), m.bumpiness, m.unlit});
      }
    } else {
      std::fprintf(stderr, "forge: %s\n", error.c_str());
    }
  }
  return guise.mesh < file.meshes.size() && file.meshes[guise.mesh].mesh ? &file.meshes[guise.mesh] : nullptr;
}

/// 0 for what needs none.
uint32_t View::materialOf(const Guise& guise, const std::array<int32_t, 4>& instead) {
  static const ModelLook nothing;
  const ModelLook* m = model(guise);
  const bool painted = std::ranges::any_of(instead, [](int32_t t) { return t >= 0; });
  if (!painted && (!m || m->plain())) return 0;
  if (!m) m = &nothing;
  const Surface& s = guise.surface;
  LFMaterial is{};
  is.color[0] = s.color.x, is.color[1] = s.color.y, is.color[2] = s.color.z, is.color[3] = s.opacity;
  is.metallic = s.metallic, is.roughness = std::max(s.roughness, 0.04f), is.emissive = s.emissive, is.normal_strength = m->bumpiness, is.checker = s.checker;
  is.shading_model = s.bends > 0 ? LF_SHADING_GLASS : m->unlit ? LF_SHADING_UNLIT : LF_SHADING_PBR;
  is.ior = s.bends, is.thickness = s.thickness;
  const auto of = [&](size_t slot, int32_t own) { return instead[slot] >= 0 ? instead[slot] : own; };
  is.albedo_tex = of(0, m->albedo), is.normal_tex = of(1, m->bumps), is.mr_tex = of(2, m->metal), is.emissive_tex = of(3, m->glow);
  char why[256]{};
  return lf_renderer_create_material(renderer_, &is, why, sizeof why);
}

void View::dressed(const Pose& pose, const Guise& guise, DVec3 eye, std::vector<LFInstance>& into, uint32_t material) const {
  const Surface& s = guise.surface;
  box(pose, guise.form == Guise::Form::Sheet ? Vec3{guise.sides.x, 1, guise.sides.z} : guise.sides, s.color, s.emissive, eye, into);
  LFInstance& i = into.back();
  if (guise.form == Guise::Form::Model) {
    const auto file = files_.find(guise.model);
    i.mesh = file != files_.end() && guise.mesh < file->second.meshes.size() ? file->second.meshes[guise.mesh].mesh : 0;
  } else {
    const uint32_t meshes[] = {cube_, crate_, ball_, sheet_};
    i.mesh = meshes[size_t(guise.form)];
  }
  i.color[3] = s.opacity, i.metallic = s.metallic, i.roughness = std::max(s.roughness, 0.04f), i.checker = s.checker, i.material = material;
  if (s.bends > 0) i.glass = 1, i.ior = s.bends, i.thickness = s.thickness;
}

bool View::surround(const std::string& file, std::string& error) {
  if (file == surrounding_) return true;
  char why[256]{};
  const auto read = [&](const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
  };
  const auto fail = [&](const std::string& what) { return error = file + ": " + what, false; };
  std::error_code failed;
  if (file.empty()) {
    lf_renderer_set_skybox_cubemap(renderer_, nullptr, nullptr, why, sizeof why);
    if (lf_renderer_set_environment_hdr(renderer_, nullptr, 0, why, sizeof why) != 0) return fail(why);
  } else if (std::filesystem::is_directory(file, failed)) {
    // Told by how their names end.
    static const std::vector<std::string> ends[6] = {{"posx", "px", "right", "+x"}, {"negx", "nx", "left", "-x"}, {"posy", "py", "top", "up", "+y"},
                                                     {"negy", "ny", "bottom", "down", "-y"}, {"posz", "pz", "front", "+z"}, {"negz", "nz", "back", "-z"}};
    std::vector<uint8_t> faces[6];
    for (const auto& entry : std::filesystem::directory_iterator(file, failed)) {
      const auto small = [](std::string s) { return std::ranges::transform(s, s.begin(), [](unsigned char c) { return char(std::tolower(c)); }), s; };
      const std::string kind = small(entry.path().extension().string()), stem = small(entry.path().stem().string());
      if (kind != ".png" && kind != ".jpg" && kind != ".jpeg" && kind != ".hdr") continue;
      for (int i = 0; i < 6; ++i)
        if (faces[i].empty() && std::ranges::any_of(ends[i], [&](const std::string& end) { return stem == end || stem.ends_with("_" + end) || stem.ends_with("-" + end); })) faces[i] = read(entry.path());
    }
    const uint8_t* bytes[6];
    size_t sizes[6];
    for (int i = 0; i < 6; ++i) {
      if (faces[i].empty()) return fail("there is no picture of the side " + ends[i][0]);
      bytes[i] = faces[i].data(), sizes[i] = faces[i].size();
    }
    if (lf_renderer_set_skybox_cubemap(renderer_, bytes, sizes, why, sizeof why) != 0) return fail(why);
  } else {
    const auto bytes = read(file);
    if (bytes.empty()) return fail("cannot be read");
    if (lf_renderer_set_environment_hdr(renderer_, bytes.data(), bytes.size(), why, sizeof why) != 0) return fail(why);
  }
  surrounding_ = file;
  return true;
}

void View::coarse(WorldId on, float pixels) {
  if (on >= sides_.size()) return;
  sides_[on].pixels = pixels;
  if (sides_[on].ground) sides_[on].ground->coarse(pixels);
}

void View::play(std::map<EntityId, Played> all) {
  if (!world_) return void(played_.clear());
  // Back as they are.
  const std::map<EntityId, Played> before = played_;
  for (const auto& [id, was] : before)
    if (!all.contains(id)) {
      if (!panes_.contains(id) && !shining_.contains(id) && !waxes_.contains(id)) continue;
      forget(id), meet(id);
      for (WaxLook& wax : gone_) drop(wax);
      gone_.clear();
    }
  for (const auto& [id, to] : all) {
    if (const auto light = shining_.find(id); light != shining_.end()) {
      light->second.is.pose = to.pose;
    } else if (const auto wax = waxes_.find(id); wax != waxes_.end()) {
      WaxSpec& is = wax->second.is;
      is.pose = to.pose, is.sides = to.sides, is.surface.color = {to.color[0], to.color[1], to.color[2]}, is.surface.opacity = to.color[3];
    } else if (const auto guise = world_->guise(id); guise && !loose_.contains(id)) {
      const auto was = played_.find(id);
      const bool known = was != played_.end() && panes_.contains(id);
      if (known && was->second == to) continue;
      // The renderer has it among what stands still.
      if (!panes_.contains(id)) forget(id);
      Pane& pane = panes_[id];
      const Guise had = std::exchange(pane.guise, *guise);
      pane.pose = to.pose, pane.on = world_->on(id), pane.guise.sides = to.sides;
      pane.guise.surface.color = {to.color[0], to.color[1], to.color[2]}, pane.guise.surface.opacity = to.color[3];
      if (known && had.surface == pane.guise.surface && was->second.textures == to.textures) continue;
      lf_renderer_destroy_material(renderer_, pane.material);
      pane.material = materialOf(pane.guise, to.textures);
    }
  }
  played_ = std::move(all);
}

void View::drop(WaxLook& wax) {
  if (wax.volume) lf_renderer_destroy_volume(renderer_, wax.volume);
  wax.volume = 0;
}

void View::show(EntityId id, LavaLamp::Show how, const std::string& clip, float time) {
  if (const auto it = waxes_.find(id); it != waxes_.end() && it->second.lamp) it->second.lamp->show(how, clip, time);
}
std::optional<LavaLamp::At> View::playing(EntityId id) const {
  const auto it = waxes_.find(id);
  if (it == waxes_.end() || !it->second.lamp || it->second.lamp->shown() == LavaLamp::Show::Off) return std::nullopt;
  return it->second.lamp->playing();
}

/// The wax of all lamps here, and the light under it. It moves on by the time
/// of the world, for as long as somebody looks.
void View::wax(DVec3 eye, WorldId on, double now, bool aside, std::vector<LFVolume>& volumes, std::vector<LFLight>& lights) {
  const float passed = aside ? 0 : float(std::clamp(now - waxTime_, 0.0, 0.1));
  if (!aside) waxTime_ = now;
  std::vector<LFInstance> at;
  for (auto& [id, w] : waxes_) {
    if (w.on != on || !w.volume) continue;
    const Wax& is = w.is.wax;
    const Wax::Drive& d = is.drive;
    LFVolume& v = volumes.emplace_back();
    v = {};
    v.volume = w.volume;
    at.clear(), box(w.is.pose, w.is.sides, {}, 0, eye, at);
    std::ranges::copy(at[0].model, v.model);
    const Surface& s = w.is.surface;
    v.color[0] = s.color.x, v.color[1] = s.color.y, v.color[2] = s.color.z, v.color[3] = s.opacity;
    v.emissive = s.emissive, v.bulb = is.bulb;
    v.box_min[0] = is.lo.x, v.box_min[1] = is.lo.y, v.box_min[2] = is.lo.z;
    v.box_max[0] = is.hi.x, v.box_max[1] = is.hi.y, v.box_max[2] = is.hi.z;
    v.threshold = is.threshold, v.dt = passed, v.reset = !aside && std::exchange(w.fresh, false);
    v.fluid = {d.steps, d.heater, d.cooling, d.room, d.buoyancy, d.crossover, d.tension, d.hotDrag, d.viscosity, d.liquidDrag, d.diffusion, d.cohesion};
    if (w.lamp) {
      if (!aside) {
        w.lamp->step(passed);
        // The field of one alone is at the threshold where its surface is.
        const float reach = 1 / std::max(std::sqrt(1 - std::cbrt(is.threshold)), 0.01f);
        w.blobs.clear();
        for (const WaxBone& b : w.lamp->bones()) {
          if (w.blobs.size() == LF_MAX_BLOBS) break;
          w.blobs.push_back({{b.from.x, b.from.y, b.from.z}, b.radii[0] * reach, {b.to.x, b.to.y, b.to.z}, b.radii[3] * reach, b.squash, b.glow, {b.radii[1] * reach, b.radii[2] * reach}});
        }
      }
      v.blobs = w.blobs.data(), v.blob_count = uint32_t(w.blobs.size());
    }
    if (lights.size() >= 64) continue;
    LFLight& l = lights.emplace_back();
    l = {};
    const Vec3 middle{(is.lo.x + is.hi.x) / 2 * w.is.sides.x, (is.lo.y + 0.08f) * w.is.sides.y, (is.lo.z + is.hi.z) / 2 * w.is.sides.z};
    const Vec3 bulb(w.is.pose.at + DVec3(w.is.pose.turn.turn(middle)) - eye);
    l.kind = LF_LIGHT_POINT;
    l.position[0] = bulb.x, l.position[1] = bulb.y, l.position[2] = bulb.z, l.direction[1] = 1;
    // Warm, and a little of the wax's own colour.
    l.color[0] = 0.72f + 0.28f * s.color.x, l.color[1] = 0.72f * 0.72f + 0.28f * s.color.y, l.color[2] = 0.72f * 0.34f + 0.28f * s.color.z;
    l.intensity = is.bulb, l.range = 7, l.radius = 0.18f;
  }
}

/// Triangles that somebody else has the file of.
uint32_t View::shapeOf(const MeshSpec& from) {
  std::vector<Vec3> facing(from.vertices.size());
  for (size_t i = 0; i + 2 < from.indices.size(); i += 3) {
    const uint32_t a = from.indices[i], b = from.indices[i + 1], c = from.indices[i + 2];
    if (std::max({a, b, c}) >= from.vertices.size()) return 0;
    const Vec3 origin = from.vertices[a];
    const Vec3 n = cross(from.vertices[b] - origin, from.vertices[c] - origin);
    for (const uint32_t k : {a, b, c}) facing[k] = facing[k] + n;
  }
  std::vector<LFVertex> vertices;
  for (size_t i = 0; i < facing.size(); ++i) {
    const Vec3 p = from.vertices[i], n = length(facing[i]) > 0 ? normalized(facing[i]) : Vec3{0, 1, 0};
    vertices.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}, {0, 0}});
  }
  char why[256]{};
  return lf_renderer_create_mesh(renderer_, vertices.data(), uint32_t(vertices.size()), from.indices.data(), uint32_t(from.indices.size()), why, sizeof why);
}

void View::meet(EntityId id) {
  const auto thing = world_->thing(id);
  if (!thing) return;
  const WorldId on = world_->on(id);
  // Drawn with the piece of the grid that it is in.
  const bool part = world_->partOf(id).construct != 0;
  const auto lay = [&](const Pose& pose, std::span<const BlocksSpec::Block> blocks, Vec3 color, std::vector<LFInstance>& all) {
    for (const auto& b : blocks) box({pose.at + DVec3(pose.turn.turn(b.middle)), pose.turn}, b.half * 2.0f, color, 0, pose.at, all);
  };
  const auto put = [&](const Pose& pose, const std::vector<LFInstance>& all) {
    const double origin[3] = {pose.at.x + kApart * on, pose.at.y, pose.at.z};
    if (!all.empty()) sides_[on].standing[id] = lf_renderer_add_group(renderer_, origin, all.data(), uint32_t(all.size()));
  };
  const auto stand = [&](const Pose& pose, const std::vector<BlocksSpec::Block>& blocks, Vec3 color) {
    std::vector<LFInstance> all;
    lay(pose, blocks, color, all);
    put(pose, all);
  };
  if (std::get_if<PersonSpec>(&*thing)) {
    const PlayerState now = world_->player(id).value_or(PlayerState{});
    people_[id] = {now, now, 0, Stride::of(now), Stride::of(now)};
  } else if (const auto* loose = std::get_if<LooseSpec>(&*thing)) {
    // The box round it: other shapes come with their models.
    Vec3 lo = loose->hull.front(), hi = lo;
    for (const Vec3 p : loose->hull) {
      lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
      hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const LooseState now = world_->loose(id).value_or(LooseState{});
    loose_[id] = {(lo + hi) * 0.5f, hi - lo, now, now, 0, false, world_->guise(id), 0};
    LooseLook& look = loose_[id];
    if (look.guise && look.guise->form == Guise::Form::Model) {
      // Who has no file of it sees the box round it.
      if (!model(*look.guise)) look.guise.reset();
      else look.material = materialOf(*look.guise);
    }
  } else if (std::get_if<ShipSpec>(&*thing)) {
    const LooseState now = world_->loose(id).value_or(LooseState{});
    loose_[id] = {{}, {}, now, now, 0, true, world_->guise(id), 0};
  } else if (const auto* light = std::get_if<LightSpec>(&*thing)) {
    shining_[id] = {*light, on};
  } else if (const auto* lava = std::get_if<WaxSpec>(&*thing)) {
    WaxLook now{.is = *lava, .on = on};
    // Changed by somebody, it is there anew: the wax goes on in it.
    const auto was = std::ranges::find_if(gone_, [&](const WaxLook& w) { return w.on == on && w.is.wax.lo == lava->wax.lo && w.is.wax.hi == lava->wax.hi && w.is.wax.lamp == lava->wax.lamp && w.is.wax.cells == lava->wax.cells; });
    if (was != gone_.end()) now = std::move(*was), now.is = *lava, gone_.erase(was);
    if (now.lamp) now.lamp->set(lava->wax);
    else if (lava->wax.lamp) now.lamp.emplace(lava->wax);
    char why[256]{};
    if (!now.volume && !(now.volume = lf_renderer_create_volume(renderer_, lava->wax.cells[0], lava->wax.cells[1], lava->wax.cells[2], why, sizeof why)))
      std::fprintf(stderr, "forge: a lava lamp cannot be drawn: %s\n", why);
    waxes_[id] = std::move(now);
  } else if (const auto guise = world_->guise(id)) {
    const auto *mesh = std::get_if<MeshSpec>(&*thing);
    const auto* box = std::get_if<BlocksSpec>(&*thing);
    if (!mesh && !box) return;
    const Pose& pose = mesh ? mesh->pose : box->pose;
    const bool shape = guise->form == Guise::Form::Model && !model(*guise);
    const uint32_t material = materialOf(*guise);
    if (material || (!shape && (guise->surface.opacity < 1 || guise->surface.bends > 0))) {
      panes_[id] = {pose, *guise, on, material};
      return;
    }
    std::vector<LFInstance> all;
    dressed(pose, *guise, pose.at, all);
    if (shape) {
      const uint32_t made = mesh ? shapeOf(*mesh) : 0;
      if (!made) return;
      merged_[id] = {made};
      // As large as it is.
      this->box(pose, {1, 1, 1}, guise->surface.color, guise->surface.emissive, pose.at, all);
      std::ranges::copy(all.back().model, all.front().model);
      all.pop_back(), all.front().mesh = made, all.front().glass = 0, all.front().color[3] = 1;
    }
    put(pose, all);
  } else if (const auto* built = std::get_if<BlocksSpec>(&*thing)) {
    stand(built->pose, built->blocks, kConcrete);
  } else if (const auto* pieces = std::get_if<PiecesSpec>(&*thing); pieces && world_->parts()) {
    build(id, *pieces, on);
  } else if (const auto* gate = std::get_if<GateSpec>(&*thing)) {
    gates_[id] = {*gate, on, world_->machine(id).value_or(MachineState{}).open, part};
  } else if (const auto* t = std::get_if<TurbineSpec>(&*thing)) {
    if (part) return;
    // Its wall, open where the water goes through.
    const float half = t->bore / 2, wide = t->size.x / 2, deep = t->size.z / 2, low = -1, high = t->size.y - 1;
    const auto part = [&](float x0, float x1, float y0, float y1) {
      return BlocksSpec::Block{{(x0 + x1) / 2, (y0 + y1) / 2, 0}, {(x1 - x0) / 2, (y1 - y0) / 2, deep}};
    };
    stand(t->pose, {part(-wide, -half, low, high), part(half, wide, low, high), part(-half, half, low, t->height - half),
                    part(-half, half, t->height + half, high)}, kSteel);
  } else if (const auto* p = std::get_if<PlumbingSpec>(&*thing); p && p->is == PlumbingSpec::Is::Well) {
    wells_[id] = {p->at, on};
  } else if (const auto* lamp = std::get_if<LampSpec>(&*thing)) {
    const MachineState now = world_->machine(id).value_or(MachineState{});
    lamps_[id] = {lamp->at, on, now.level, now.on, lamp->watts >= 100, part};
  } else if (const auto* cable = std::get_if<CableSpec>(&*thing)) {
    hang(wires_[id] = {*cable, on});
  }
}

/// From insulator to insulator, and not across when the poles look different
/// ways. One wire while either is not here.
void View::hang(Wire& wire) const {
  wire.lines = {{wire.is.from, wire.is.to}};
  const auto ends = [&](EntityId machine, int side) {
    std::vector<DVec3> out;
    const PartRef ref = world_->partOf(machine);
    if (!ref.construct || !world_->parts()) return out;
    for (const PiecesSpec& all : world_->built(side ? wire.is.to : wire.is.from, side ? wire.is.to : wire.is.from, 20, wire.on)) {
      if (all.construct != ref.construct) continue;
      const auto piece = std::ranges::find(all.pieces, ref.part, &Piece::part);
      const PartDef* def = piece == all.pieces.end() ? nullptr : world_->parts()->find(piece->kind);
      const size_t of = size_t(side ? wire.is.bSide : wire.is.aSide);
      if (def && of < def->terminals.size())
        for (const Vec3& p : def->terminals[of]) out.push_back(all.grid.point(*piece, *def, p));
    }
    return out;
  };
  const auto a = ends(wire.is.a, 0);
  auto b = ends(wire.is.b, 1);
  wire.whole = !a.empty() && !b.empty();
  if (a.size() != b.size() || a.size() < 2) return;
  if (length(a.front() - b.front()) + length(a.back() - b.back()) > length(a.front() - b.back()) + length(a.back() - b.front())) std::ranges::reverse(b);
  wire.lines.clear();
  for (size_t i = 0; i < a.size(); ++i) wire.lines.push_back({a[i], b[i]});
}

LFInstance View::bar(Vec3 from, Vec3 to, float radius) const {
  const Vec3 along = to - from, dir = normalized(along), side = normalized(cross(dir, std::abs(dir.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
  const Vec3 x = side * radius, z = cross(side, dir) * radius;
  LFInstance one{};
  const Mat4 model{x.x, x.y, x.z, 0, along.x, along.y, along.z, 0, z.x, z.y, z.z, 0, from.x, from.y, from.z, 1};
  std::ranges::copy(model, one.model);
  one.mesh = wire_, one.color[3] = 1;
  return one;
}

/// 44 mm thick, or as much as can still be drawn from far away. A parabola,
/// which one this taut is: it hangs through by 3% of its length.
void View::hang(const Wire& wire, DVec3 eye, float pixel, std::vector<LFInstance>& into) const {
  const Vec3 top = up(wire.is.from, wire.on);
  for (const auto& [from, to] : wire.lines) {
    const Vec3 a(from - eye), way(to - from);
    const float span = length(way);
    const int pieces = std::clamp(int(span), 4, 24);
    const auto at = [&](int i) {
      const float t = float(i) / float(pieces);
      return a + way * t - top * (4 * 0.03f * span * t * (1 - t));
    };
    for (int i = 0; i < pieces; ++i) {
      const Vec3 p = at(i), q = at(i + 1);
      if (!(length(q - p) > 0)) continue;
      LFInstance& one = into.emplace_back(bar(p, q, std::max(0.022f, length((p + q) * 0.5f) * pixel * 0.35f)));
      one.color[0] = one.color[1] = 0.06f, one.color[2] = 0.07f, one.color[3] = 1;
      one.metallic = 0.1f, one.roughness = 0.6f;
    }
  }
}

void View::forget(EntityId id) {
  played_.erase(id);
  for (Side& s : sides_)
    if (const auto it = s.standing.find(id); it != s.standing.end()) {
      lf_renderer_remove_group(renderer_, it->second);
      s.standing.erase(it);
    }
  if (const auto it = merged_.find(id); it != merged_.end()) {
    for (const uint32_t mesh : it->second) lf_renderer_destroy_mesh(renderer_, mesh);
    merged_.erase(it);
  }
  working_.erase(id);
  if (const auto it = panes_.find(id); it != panes_.end()) lf_renderer_destroy_material(renderer_, it->second.material);
  if (const auto it = loose_.find(id); it != loose_.end()) lf_renderer_destroy_material(renderer_, it->second.material);
  if (const auto it = waxes_.find(id); it != waxes_.end()) gone_.push_back(std::move(it->second)), waxes_.erase(it);
  panes_.erase(id), shining_.erase(id);
  loose_.erase(id), people_.erase(id), lamps_.erase(id), wires_.erase(id), gates_.erase(id), wells_.erase(id);
  screens_->forget(id);
}

void View::apply(const Changes& changes) {
  FORGE_ZONE("View: changes");
  const Tick passed = changes.tick > tick_ ? std::min<Tick>(changes.tick - tick_, 30) : 0;
  tick_ = changes.tick;
  for (const EntityId id : changes.removed) forget(id);
  for (const EntityId id : changes.added)
    if (!loose_.contains(id) && !people_.contains(id) && !panes_.contains(id) && !waxes_.contains(id) && std::ranges::none_of(sides_, [id](const Side& s) { return s.standing.contains(id); })) meet(id);
  if (!changes.added.empty())
    for (auto& [id, wire] : wires_)
      if (!wire.whole) hang(wire);
  for (WaxLook& wax : gone_) drop(wax);
  gone_.clear();
  const auto move = [this](auto& known, const auto& states) {
    for (const auto& [id, state] : states)
      if (const auto it = known.find(id); it != known.end()) it->second.before = it->second.now.on == state.on ? it->second.now : state, it->second.now = state, it->second.moved = tick_;
  };
  move(loose_, changes.loose);
  move(people_, changes.players);
  for (auto& [id, who] : people_) {
    who.stepped = who.stride;
    for (Tick i = 0; i < passed; ++i) who.stride.step(who.now, float(kTickSeconds));
    // Of both, or the legs would swing back to where they began.
    if (const float round = 2 * std::numbers::pi_v<float>; who.stride.phase > round) who.stride.phase -= round, who.stepped.phase -= round;
  }
  for (const auto& [id, state] : changes.machines) {
    if (const auto gate = gates_.find(id); gate != gates_.end()) gate->second.open = state.open;
    if (const auto it = lamps_.find(id); it != lamps_.end()) it->second.level = state.level, it->second.lit = state.on;
  }
  for (const EntityId id : changes.screens) screens_->changed(id);
  for (const EntityId id : changes.readings) screens_->changed(id);
  if (!changes.sheets.empty()) screens_->drawn();
  std::set<WorldId> richer;
  for (const auto& found : changes.veins) richer.insert(found.on);
  for (const WorldId on : richer)
    if (on < sides_.size() && sides_[on].ground) sides_[on].ground->show(world_->veins(on));
  std::set<WorldId> anew;
  for (const Cut& cut : changes.cuts) {
    Side& s = sides_[cut.on];
    if (!s.ground || anew.contains(cut.on) || s.ground->cut(cut) || !cut.undo) continue;
    // As it is now, with whatever comes after this one.
    std::string error;
    s.ground = GroundView::make(renderer_, *world_, cut.on, s.detailFrom, 1000, error);
    if (s.ground) s.ground->coarse(s.pixels);
    if (!error.empty()) std::fprintf(stderr, "forge: the ground cannot be drawn: %s\n", error.c_str());
    anew.insert(cut.on);
  }
}

Pose View::poseOf(EntityId id, float t) const {
  const auto it = loose_.find(id);
  if (it == loose_.end()) return {};
  const LooseLook& l = it->second;
  if (l.moved != tick_) return l.now.pose;
  return {between(l.before.pose.at, l.now.pose.at, t), between(l.before.pose.turn, l.now.pose.turn, t)};
}

DVec3 View::feetOf(EntityId id, float t) const {
  const auto it = people_.find(id);
  if (it == people_.end()) return {};
  return it->second.moved == tick_ ? between(it->second.before.at, it->second.now.at, t) : it->second.now.at;
}

// MARK: What is built

void View::unlearn() {
  for (const auto& [kind, model] : models_)
    for (const Drawn& d : model.pieces) lf_renderer_destroy_mesh(renderer_, d.mesh);
  for (uint32_t& m : blockMaterials_)
    if (m) lf_renderer_destroy_material(renderer_, std::exchange(m, 0));
  if (learned_)
    for (const int32_t t : blockTextures_) lf_renderer_destroy_texture(renderer_, t);
  models_.clear(), learned_.reset();
}

void View::learn(const std::shared_ptr<const Parts>& parts) {
  if (learned_ == parts) return;
  unlearn();
  learned_ = parts;
  std::vector<std::string> wrong;
  auto all = partModels(*parts, modelFolder(), wrong);
  char why[256]{};
  lf_renderer_begin_mesh_batch(renderer_);
  for (auto& [kind, model] : all) {
    Model& to = models_[kind];
    const PartDef& def = *parts->find(kind);
    to.blocks = model.blocks;
    to.drills = float(def.speed());
    if (def.panel) to.travel = float(def.panel->travel) * Grid{}.cell;
    for (const ModelPiece& p : model.pieces) {
      const Mesh& m = p.mesh;
      const uint32_t mesh = lf_renderer_create_mesh(renderer_, m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
      if (!mesh) {
        wrong.push_back(kind + ": " + why);
        continue;
      }
      lf_renderer_add_mesh_levels(renderer_, mesh, m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(), uint32_t(m.indices.size()));
      to.pieces.push_back({mesh, p.moves, p.pivot, p.color, p.metallic, p.roughness, p.grow});
      to.moves |= p.moves != ModelPiece::Moves::No;
    }
  }
  if (!lf_renderer_end_mesh_batch(renderer_)) wrong.push_back("the models of parts did not get onto the GPU"), models_.clear();
  for (size_t i = 0; i < kBlockMaterials; ++i) {
    const BlockMaterial m = blockMaterial(i);
    const auto texture = [&](const std::vector<uint8_t>& texels, bool srgb) {
      return lf_renderer_create_texture_rgba8(renderer_, texels.data(), m.kSize, m.kSize, srgb, why, sizeof why);
    };
    LFMaterial out{};
    std::ranges::fill(out.color, 1.0f);
    out.metallic = m.metallic, out.roughness = m.roughness, out.normal_strength = 1, out.shading_model = LF_SHADING_PBR;
    out.albedo_tex = blockTextures_[2 * i] = texture(m.color, true), out.normal_tex = blockTextures_[2 * i + 1] = texture(m.normal, false);
    out.mr_tex = out.emissive_tex = -1;
    blockMaterials_[i] = lf_renderer_create_material(renderer_, &out, why, sizeof why);
    if (!blockMaterials_[i]) wrong.push_back(std::string("what walls are made of: ") + why);
  }
  for (const std::string& w : wrong) std::fprintf(stderr, "forge: %s\n", w.c_str());
}

LFInstance View::instance(const Drawn& piece, const Pose& part, DVec3 eye) {
  LFInstance i{};
  std::ranges::copy(placed({part.at + DVec3(part.turn.turn(piece.pivot)), part.turn}, {1, 1, 1}, eye), i.model);
  i.color[0] = piece.color.x, i.color[1] = piece.color.y, i.color[2] = piece.color.z, i.color[3] = 1;
  i.mesh = piece.mesh, i.metallic = piece.metallic, i.roughness = piece.roughness;
  return i;
}

void View::build(EntityId id, const PiecesSpec& spec, WorldId on) {
  learn(world_->parts());
  if (spec.pieces.empty()) return;
  // Everything round a corner of its own, near enough to be exact.
  const Grid& grid = spec.grid;
  const Cell first = spec.pieces[0].cell;
  const Vec3 corner = Vec3{float(first[0]), float(first[1]), float(first[2])} * grid.cell;
  const DVec3 origin = grid.out(corner);
  std::vector<LFInstance> all;
  std::vector<Block> blocks;
  const Grid own{{{}, {}}, grid.cell};
  for (const Piece& p : spec.pieces) {
    const auto model = models_.find(p.kind);
    if (model == models_.end()) continue;
    if (model->second.blocks)
      for (const CellBox& box : learned_->find(p.kind)->solids) blocks.push_back({p.on(box), p.material < kBlockMaterials ? p.material : size_t(0)});
    const Pose pose{grid.out(grid.middle(p.cell)), grid.turnOf(p)};
    for (const Drawn& d : model->second.pieces)
      if (d.moves == ModelPiece::Moves::No) all.push_back(instance(d, pose, origin));
    if (model->second.moves) working_[id].push_back({{spec.construct, p.part}, pose, &model->second, on});
  }
  // By themselves: what is in the next piece of the grid may not be known here,
  // and would leave a hole when it goes.
  std::array<Mesh, kBlockMaterials> walls;
  addBlocks(walls, own, blocks);
  char why[256]{};
  for (size_t i = 0; i < walls.size(); ++i) {
    Mesh& m = walls[i];
    if (m.indices.empty()) continue;
    for (LFVertex& v : m.vertices) v.position[0] -= corner.x, v.position[1] -= corner.y, v.position[2] -= corner.z;
    const uint32_t mesh = lf_renderer_create_mesh(renderer_, m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
    if (!mesh) {
      std::fprintf(stderr, "forge: walls cannot be drawn: %s\n", why);
      continue;
    }
    merged_[id].push_back(mesh);
    LFInstance& w = all.emplace_back();
    std::ranges::copy(placed({{}, grid.pose.turn}, {1, 1, 1}, {}), w.model);
    std::ranges::fill(w.color, 1.0f);
    w.mesh = mesh, w.material = blockMaterials_[i], w.roughness = 0.9f;
  }
  const double at[3] = {origin.x + kApart * on, origin.y, origin.z};
  if (!all.empty()) sides_[on].standing[id] = lf_renderer_add_group(renderer_, at, all.data(), uint32_t(all.size()));
}

void View::flame(Vec3 foot, const Quat& turn, float high, int puffs, double now, std::vector<LFInstance>& into) const {
  for (int k = 0; k < puffs; ++k) {
    // A large one takes its time.
    const float t = float(std::fmod(now * 1.35 / std::max(1.0, std::sqrt(double(high))) + k * 0.618034, 1.0)), a = float(k) * 2.39996f;
    // A large one is many tongues, each with its own colour, or it would be
    // one flat shape.
    const float large = std::clamp((high - 2) / 3, 0.0f, 1.0f), own = float((k * 29) % 17) / 16 - 0.5f;
    const float wide = high * (0.46f - (0.22f - 0.12f * own) * large) * (t < 0.22f ? 0.55f + 2.05f * t : std::pow((1 - t) / 0.78f, 0.75f));
    const float away = high * 0.2f * (0.3f + t) * (1 + large * (1.6f - 1.4f * t) * float((k * 11) % 13) / 8);
    const float sway = high * t * t * (0.45f - 0.27f * large), rises = high * 2.7f * std::pow(t, 0.85f);
    const Vec3 at = foot + turn.turn({away * std::cos(a) + sway * float(std::sin(now * 2.7 - t * 3)), rises, away * std::sin(a) + sway * float(std::cos(now * 2.1 - t * 2.4))});
    LFInstance& puff = into.emplace_back();
    puff = {};
    std::ranges::copy(Mat4{wide, 0, 0, 0, 0, wide * 1.35f, 0, 0, 0, 0, wide, 0, at.x, at.y, at.z, 1}, puff.model);
    puff.mesh = ball_, puff.roughness = 1;
    const float cool = std::clamp(t * 1.15f + 0.45f * own * large, 0.0f, 1.0f);
    puff.color[0] = 1, puff.color[1] = 0.62f * (1 - cool) * (1 - cool) + 0.1f, puff.color[2] = 0.2f * std::pow(1 - cool, 4.0f) + 0.008f, puff.color[3] = 1;
    puff.emissive = (2.6f - 1.7f * cool) * (1 - 0.35f * large);
  }
}

/// Black, and off with the wind.
void View::smoke(Vec3 foot, const Quat& turn, float wide, float high, int puffs, double now, std::vector<LFInstance>& into) const {
  for (int k = 0; k < puffs; ++k) {
    const float t = float(std::fmod(now * 5 / double(high) + k * 0.618034, 1.0)), a = float(k) * 2.39996f;
    const float is = wide * (0.5f + 1.5f * t) * (1 - std::pow(t, 5.0f)) * std::min(1.0f, t * 9), away = wide * (0.35f + 1.3f * t) * float((k * 5) % 7) / 6;
    const Vec3 at = foot + turn.turn({away * std::cos(a) + high * 0.55f * t * t, high * t, away * std::sin(a) + high * 0.2f * t * t});
    LFInstance& puff = into.emplace_back();
    puff = {};
    std::ranges::copy(Mat4{is, 0, 0, 0, 0, is * 0.85f, 0, 0, 0, 0, is, 0, at.x, at.y, at.z, 1}, puff.model);
    puff.mesh = ball_, puff.roughness = 1;
    const float pale = 0.012f + 0.07f * t + 0.05f * float((k * 7) % 11) / 10;
    puff.color[0] = pale, puff.color[1] = pale * 0.95f, puff.color[2] = pale * 0.9f, puff.color[3] = 1;
  }
}

void View::blaze(DVec3 eye, WorldId on, double now, std::vector<LFInstance>& into) {
  constexpr double kGrows = 1.5;
  if (world_)
    for (const Fire& f : world_->fires(on)) {
      const auto [it, fresh] = fires_.try_emplace({std::llround(f.at.x * 4), std::llround(f.at.y * 4), std::llround(f.at.z * 4), on}, FireLook{f.at, on, f.size, now, now});
      it->second.seen = now;
      // A gusher comes and goes with what feeds it.
      it->second.size += (f.size - it->second.size) * 0.05f;
    }
  std::erase_if(fires_, [&](const auto& one) { return now - one.second.seen > kGrows || now < one.second.from; });
  size_t n = 0, lit = 0;
  for (const auto& [key, f] : fires_) {
    ++n;
    const double far = length(f.at - eye);
    if (f.on != on || far > 6000) continue;
    const float much = float(std::min((now - f.from) / kGrows, 1.0) * (1 - (now - f.seen) / kGrows));
    if (!(much > 0.02f)) continue;
    const Vec3 rise = up(f.at, on), side = normalized(cross(std::abs(rise.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}, rise));
    const Quat turn = fromAxes(side, rise, cross(side, rise));
    const Vec3 at(f.at - eye);
    const double own = now + double(n) * 1.7;
    if (f.size > 1.5f) {
      const float high = f.size * 0.42f * much;
      flame(at + rise * (high * 0.25f), turn, high, 260, now, into);
      smoke(at + rise * (high * 2.0f), turn, high * 0.55f, 70 + 40 * much, 130, now, into);
      flares_.push_back({f.at + DVec3(rise * high), on, high * 2.2f, 40 + 6 * high});
      continue;
    }
    const float high = (0.42f + 0.3f * float((n * 7) % 5) / 4) * much;
    flame(at, turn, high, far < 60 ? 14 : far < 250 ? 8 : 4, own, into);
    if (n % 7 == 1 && lit < 14) flares_.push_back({f.at + DVec3(rise * 0.6f), on, high * 1.6f, 22}), ++lit;
  }
}

/// A thick jet that falls apart into drops on its way down.
void View::gush(const WellLook& well, float flow, bool burns, double now, DVec3 eye, std::vector<LFInstance>& into) const {
  if (length(well.at - eye) > 6000) return;
  const Vec3 up = this->up(well.at, well.on);
  const Vec3 side = normalized(cross(std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}, up)), front = cross(up, side);
  // Five litres a second go up some twenty metres.
  const float high = std::clamp(9 * std::sqrt(flow * 1000), 2.0f, 40.0f), fast = std::sqrt(2 * 9.81f * high);
  const Vec3 from(well.at - eye);
  const auto black = [&](LFInstance i) {
    i.color[0] = 0.018f, i.color[1] = 0.013f, i.color[2] = 0.01f, i.color[3] = 1, i.roughness = 0.18f, i.metallic = 0;
    into.push_back(i);
  };
  constexpr int kStreams = 26, kSteps = 11;
  for (int k = 0; k < kStreams; ++k) {
    const float a = float(k) * 2.39996f, beat = float(std::sin(now * (1.7 + 0.13 * k) + k * 1.9));
    const float lean = 0.03f + 0.11f * std::sqrt(float(k) / kStreams) + 0.012f * beat, speed = fast * (0.86f + 0.13f * float((k * 7) % 5) / 4 + 0.03f * beat);
    const Vec3 way = up + (side * std::cos(a + 0.2f * beat) + front * std::sin(a + 0.2f * beat)) * lean;
    const float whole = 2 * speed / 9.81f;
    // Each step moves along the jet, so that it is seen to run.
    const float shift = float(std::fmod(now * 5 + k * 0.37, 1.0));
    Vec3 last = from;
    for (int i = 0; i <= kSteps; ++i) {
      const float t = std::min(whole, whole * (float(i) + shift) / kSteps);
      const Vec3 at = from + way * (speed * t) - up * (4.905f * t * t);
      const float gone = t / whole;
      // The rest of it is flame by then.
      if (burns && gone > 0.16f) break;
      // Whole at first, and then drops, smaller the longer they fall.
      const float step = length(at - last), apart = std::clamp((gone - 0.3f) * 4, 0.0f, 1.0f), thick = 0.17f * (1 - gone) * (1 - 0.6f * float(k) / kStreams);
      if (step > 1e-3f && apart < 1) black(bar(last + (at - last) * (apart * 0.7f), at, 0.03f + thick));
      else if (step > 1e-3f)
        for (int d = 0; d < 3; ++d) {
          const Vec3 drop = last + (at - last) * ((float(d) + 0.5f * float((k + i + d) % 3)) / 3.5f) + (side * std::sin(float(k * 5 + i * 3 + d)) + front * std::cos(float(k * 3 + i * 7 + d))) * (0.35f * gone);
          const float wide = 0.09f + 0.14f * (1 - gone);
          LFInstance one{};
          std::ranges::copy(Mat4{wide, 0, 0, 0, 0, wide, 0, 0, 0, 0, wide, 0, drop.x, drop.y, drop.z, 1}, one.model);
          one.mesh = ball_;
          black(one);
        }
      last = at;
      if (t >= whole) break;
    }
  }
}

/// Its depth is told ten times a second, and between that it goes on.
float View::hoist(const PartRef& part, const MachineState& s, double now, float grow, float speed) {
  const float kCell = 0.25f * grow;
  constexpr float kUp = 5;
  Rotor& r = rotors_[{part.construct, part.part}];
  const float passed = float(std::clamp(now - std::exchange(r.at, now), 0.0, 0.25));
  const bool runs = s.on && s.level > 0.5f;
  r.speed += ((runs ? 9.0f : 0.0f) - r.speed) * (1 - std::exp(-passed / 0.6f));
  r.angle = std::fmod(r.angle - r.speed * passed, 2 * std::numbers::pi_v<float>);
  if (r.depth < 0 || std::abs(r.depth - s.head) > 1) r.depth = s.head;
  // It never goes back up by itself for being a little ahead.
  if (runs && r.depth < s.head + 0.1) r.depth += passed * speed * (r.depth < s.head - 0.05 ? 1.3f : 1.0f);
  const float down = float(std::fmod(r.depth, double(DrillLook::kPipe * kCell)));
  r.hangs = down < r.hangs ? std::max(down, r.hangs - kUp * passed) : down;
  return DrillLook::kRest * kCell + r.hangs;
}

float View::thump(const PartRef& part, const Pose& pose, const MachineState& s, WorldId on, DVec3 eye, double now, std::vector<LFInstance>& into) {
  constexpr float kCell = 0.25f, kLifts = 2.1f;
  Rotor& r = rotors_[{part.construct, part.part}];
  const bool first = r.depth < 0;
  if (!first && s.head > 0 && double(s.head) != r.depth) r.fell = now;
  r.depth = s.head;
  // As deep as the ground gave way (forge/simulation/seismic.cpp).
  const float dent = s.head >= 7 ? 0.6f : s.head >= 3 ? 0.45f : s.head >= 1 ? 0.25f : 0;
  const float far = ThumperLook::kFalls * kCell + dent, falls = std::sqrt(2 * far / 9.81f), t = float(std::min(now - r.fell, 60.0));
  const float up = (t - falls - 0.5f) / kLifts;
  const float down = t < falls ? 4.905f * t * t : up < 0 ? far : up < 1 ? far * (1 - up * up * (3 - 2 * up)) : 0;

  // Clods fly up all round where it hits, and dust stays a moment.
  const DVec3 foot = pose.at + DVec3(pose.turn.turn(Vec3{9.5f, 3.6f, 9.5f} * kCell));
  if (const float since = t - falls; since > 0 && since < 1.6f)
    for (int k = 0; k < 90; ++k) {
      const bool dust = k % 3 == 0;
      const float a = float(k) * 2.39996f, fast = 0.45f + 0.55f * float((k * 7) % 11) / 10, gone = since / 1.6f;
      const float out = 1.15f + (dust ? 2.4f * fast * (1 - std::exp(-2.2f * since)) : 2.1f * fast * since);
      const float high = dust ? 0.15f + 0.5f * fast * gone : 5.2f * fast * since - 4.905f * since * since;
      if (high < 0) continue;
      const float wide = dust ? 0.55f * fast * std::sqrt(gone) * (1 - gone * gone) : 0.035f + 0.05f * float((k * 5) % 7) / 6;
      const Vec3 at = Vec3(foot - eye) + pose.turn.turn({out * std::cos(a), high, out * std::sin(a)});
      LFInstance& puff = into.emplace_back();
      puff = {};
      std::ranges::copy(Mat4{wide, 0, 0, 0, 0, wide * (dust ? 0.55f : 0.8f), 0, 0, 0, 0, wide, 0, at.x, at.y, at.z, 1}, puff.model);
      puff.mesh = ball_, puff.roughness = 1;
      const Vec3 is = dust ? Vec3{0.36f, 0.27f, 0.2f} : Vec3{0.2f, 0.15f, 0.11f};
      puff.color[0] = is.x, puff.color[1] = is.y, puff.color[2] = is.z, puff.color[3] = 1;
    }

  // A few at a time: each takes a ray to know how high it lies.
  constexpr int kEars = 20;
  constexpr float kApart = 24;
  if (!s.on && s.head <= 0) r.ears.clear();
  else
    for (int k = 0; k < 2 && int(r.ears.size()) < kEars; ++k) {
      const int n = int(r.ears.size()) / 2 + 1;
      const DVec3 over = foot + DVec3(pose.turn.turn({r.ears.size() % 2 ? kApart * float(n) : -kApart * float(n), 0, 0}));
      const Vec3 rise = this->up(over, on);
      r.ears.push_back(world_->groundAlong(over + DVec3(rise) * 300.0, rise * -1.0f, on).value_or(over));
    }
  for (size_t k = 0; k < r.ears.size(); ++k) {
    const Vec3 at(r.ears[k] - eye), rise = this->up(r.ears[k], on);
    if (length(at) > 700) continue;
    // It lights up as the blow goes by.
    const float late = t - falls - kApart * float(k / 2 + 1) / 220;
    const float glow = late > 0 && late < 0.7f ? 1 - late / 0.7f : 0;
    const Vec3 color = k % 2 ? Vec3{0.12f, 0.75f, 0.25f} : Vec3{0.85f, 0.1f, 0.08f};
    const auto paint = [&](LFInstance i, Vec3 c, float shine) {
      i.color[0] = c.x, i.color[1] = c.y, i.color[2] = c.z, i.color[3] = 1, i.emissive = shine, i.roughness = 0.6f, i.metallic = 0;
      into.push_back(i);
    };
    paint(bar(at - rise * 0.2f, at + rise * 1.15f, 0.045f), {0.8f, 0.8f, 0.78f}, 0);
    const float wide = 0.19f + 0.1f * glow;
    LFInstance head{};
    const Vec3 p = at + rise * 1.25f;
    std::ranges::copy(Mat4{wide, 0, 0, 0, 0, wide, 0, 0, 0, 0, wide, 0, p.x, p.y, p.z, 1}, head.model);
    head.mesh = ball_;
    paint(head, color, 0.25f + 3 * glow);
  }
  return ThumperLook::kRest * kCell - 0.6f * kCell + down;
}

void View::follow(Rotor& r, const Pose& pose, WorldId on, bool runs, double now) const {
  constexpr float kPi = std::numbers::pi_v<float>, kFast = 0.35f;
  // It went on while nobody looked.
  const bool first = std::abs(now - r.at) > 1;
  const float passed = float(std::clamp(now - std::exchange(r.at, now), 0.0, 0.25));
  DVec3 sun(sun_);
  const auto body = world_->settings(on).body;
  if (const auto& sky = world_->sky(); sky && body) sun = sky->state(world_->skyTime(), pose.at, *body).sun.direction;
  const Vec3 way = pose.turn.inverse().turn(Vec3(sun));
  const bool up = runs && dot(Vec3(sun), this->up(pose.at, on)) > 0;
  // Right under it any way will do, and it stays as it is.
  const float round = up && way.x * way.x + way.z * way.z > 1e-4f ? std::atan2(way.x, way.z) : r.angle;
  const float leans = up ? std::min(std::acos(std::clamp(way.y, -1.0f, 1.0f)), 1.4f) : 0;
  const float turn = std::remainder(round - r.angle, 2 * kPi), most = first ? 10 : kFast * passed;
  r.angle = std::remainder(r.angle + std::clamp(turn, -most, most), 2 * kPi);
  r.leans += std::clamp(leans - r.leans, -most, most);
}

/// What of the parts moves or shines, by how their machines are.
void View::work(DVec3 eye, WorldId on, double now, const ScreenView::Touch& touch, std::vector<LFInstance>& into) {
  constexpr double kFar = 1500, kSmall = 250, kRead = 40;
  flares_.clear();
  using Moves = ModelPiece::Moves;
  for (const auto& [id, all] : working_)
    for (const Working& w : all) {
      const double far = length(w.pose.at - eye);
      if (w.on != on || far > kFar) continue;
      const EntityId machine = world_->part(w.part);
      const MachineState s = machine ? world_->machine(machine).value_or(MachineState{}) : MachineState{};
      std::optional<float> hangs;
      for (const Drawn& d : w.model->pieces) {
        if (d.moves == Moves::No || (far > kSmall && (d.moves == Moves::Status || d.moves == Moves::Screen))) continue;
        Pose pose = w.pose;
        if (d.moves == Moves::Panel) pose.at += DVec3(pose.turn.turn({0, s.open * w.model->travel, 0}));
        LFInstance& i = into.emplace_back(instance(d, pose, eye));
        const auto shine = [&](Vec3 color, float much) { i.color[0] = color.x, i.color[1] = color.y, i.color[2] = color.z, i.emissive = much; };
        if (d.moves == Moves::Rotor) {
          Rotor& r = rotors_[{w.part.construct, w.part.part}];
          const float passed = float(std::clamp(now - std::exchange(r.at, now), 0.0, 0.25));
          // Its governor holds the speed over a wide range of flows, and under
          // that it follows the water. Tonnes of it, so it takes seconds.
          const float wanted = 2.4f * std::numbers::pi_v<float> * std::min(1.0f, s.flow / 0.4f);
          r.speed += (wanted - r.speed) * (1 - std::exp(-passed / 1.5f));
          r.angle = std::fmod(r.angle + r.speed * passed, 2 * std::numbers::pi_v<float>);
          const Pose turned{pose.at + DVec3(pose.turn.turn(d.pivot)), pose.turn * Camera::about({0, 0, 1}, r.angle)};
          std::ranges::copy(placed(turned, {1, 1, 1}, eye), i.model);
        } else if (d.moves == Moves::Hoist || d.moves == Moves::String || d.moves == Moves::Rope) {
          if (!hangs) hangs = hoist(w.part, s, now, d.grow, w.model->drills);
          const bool rope = d.moves == Moves::Rope;
          const Quat turn = d.moves == Moves::String ? Camera::about({0, 1, 0}, rotors_[{w.part.construct, w.part.part}].angle) : Quat{};
          const Pose there{pose.at + DVec3(pose.turn.turn(d.pivot - Vec3{0, rope ? 0 : *hangs, 0})), pose.turn * turn};
          std::ranges::copy(placed(there, {1, rope ? *hangs / (0.25f * d.grow) : 1, 1}, eye), i.model);
        } else if (d.moves == Moves::Weight || d.moves == Moves::Sling) {
          const LFInstance made = i;
          if (!hangs) into.pop_back(), hangs = thump(w.part, pose, s, on, eye, now, into), into.push_back(made);
          LFInstance& to = into.back();
          // The rope is made for its wheel, and is as long as a cell.
          const bool rope = d.moves == Moves::Sling;
          const Pose there{pose.at + DVec3(pose.turn.turn(d.pivot - Vec3{0, rope ? 0 : *hangs + 8.6f * 0.25f, 0})), pose.turn};
          std::ranges::copy(placed(there, {1, rope ? *hangs / 0.25f : 1, 1}, eye), to.model);
        } else if (d.moves == Moves::Lever) {
          const Pose there{pose.at + DVec3(pose.turn.turn(d.pivot)), pose.turn * Camera::about({1, 0, 0}, s.on || !machine ? 0.0f : 2.2f)};
          std::ranges::copy(placed(there, {1, 1, 1}, eye), i.model);
        } else if (d.moves == Moves::Flame) {
          if (!s.on || !(s.flow > 0)) {
            into.pop_back();
            continue;
          }
          const DVec3 foot = pose.at + DVec3(pose.turn.turn(d.pivot));
          const float high = std::clamp(0.45f + s.flow * 130, 0.45f, 1.3f);
          into.pop_back();
          flame(Vec3(foot - eye), pose.turn, high, 64, now, into);
          flares_.push_back({foot, on, high});
        } else if (d.moves == Moves::Mud) {
          // It never lies quite still while it goes round.
          const float stands = 5.3f * 0.25f * std::clamp(s.level, 0.0f, 1.0f) + (s.on ? 0.02f * float(std::sin(now * 5)) : 0.0f);
          std::ranges::copy(placed({pose.at + DVec3(pose.turn.turn(d.pivot + Vec3{0, stands, 0})), pose.turn}, {1, 1, 1}, eye), i.model);
          if (!s.on) continue;
          // Wet rock, up the belt and off its end.
          constexpr int kLumps = 40;
          for (int k = 0; k < kLumps; ++k) {
            const float t = float(std::fmod(now * 0.22 + double(k) / kLumps, 1.0)), wide = 0.09f + 0.05f * float((k * 7) % 5) / 4;
            constexpr float kBelt = 0.8f;
            Vec3 at = t < kBelt ? Vec3{18, 8.5f, 4} + Vec3{13, 3.8f, 0} * (t / kBelt) : Vec3{31, 12.3f, 4} + Vec3{4 * (t - kBelt) / (1 - kBelt), 0, 0};
            if (t >= kBelt) at.y -= 11 * (t - kBelt) * (t - kBelt) / ((1 - kBelt) * (1 - kBelt));
            at.z += float((k * 13) % 7 - 3) * 0.32f;
            const Vec3 p = Vec3(pose.at - eye) + pose.turn.turn(at * 0.25f);
            LFInstance& lump = into.emplace_back();
            lump = {};
            std::ranges::copy(Mat4{wide, 0, 0, 0, 0, wide * 0.8f, 0, 0, 0, 0, wide, 0, p.x, p.y, p.z, 1}, lump.model);
            lump.mesh = ball_, lump.roughness = 0.35f, lump.color[0] = 0.24f, lump.color[1] = 0.19f, lump.color[2] = 0.14f, lump.color[3] = 1;
          }
        } else if (d.moves == Moves::Yoke || d.moves == Moves::Sunward) {
          Rotor& r = rotors_[{w.part.construct, w.part.part}];
          // The yoke is the first of them, and turns it for both.
          if (d.moves == Moves::Yoke) follow(r, pose, on, s.on, now);
          const Quat turn = d.moves == Moves::Yoke ? Camera::about({0, 1, 0}, r.angle) : Camera::about({0, 1, 0}, r.angle) * Camera::about({1, 0, 0}, r.leans);
          std::ranges::copy(placed({pose.at + DVec3(pose.turn.turn(d.pivot)), pose.turn * turn}, {1, 1, 1}, eye), i.model);
        } else if (d.moves == Moves::Charge) {
          std::ranges::copy(placed({pose.at + DVec3(pose.turn.turn(d.pivot)), pose.turn}, {1, std::max(s.level, 0.02f), 1}, eye), i.model);
          if (!machine) continue;
          const Vec3 color = s.level > 0.5f ? Vec3{0.1f, 0.85f, 0.3f} : s.level > 0.15f ? Vec3{0.95f, 0.6f, 0.08f} : Vec3{0.95f, 0.1f, 0.05f};
          // It breathes while it is charged.
          shine(color, s.flow > 0 ? 1.0f + 0.5f * float(std::sin(now * 3)) : 0.8f);
        } else if (d.moves == Moves::Fan) {
          Rotor& r = rotors_[{w.part.construct, w.part.part}];
          const float passed = float(std::clamp(now - std::exchange(r.at, now), 0.0, 0.25));
          r.speed += ((s.on && s.flow > 0 ? 26.0f : 0.0f) - r.speed) * (1 - std::exp(-passed / 1.2f));
          r.angle = std::fmod(r.angle + r.speed * passed, 2 * std::numbers::pi_v<float>);
          std::ranges::copy(placed({pose.at + DVec3(pose.turn.turn(d.pivot)), pose.turn * Camera::about({1, 0, 0}, r.angle)}, {1, 1, 1}, eye), i.model);
        } else if (d.moves == Moves::Glow) {
          i.emissive = s.on ? std::clamp(s.level, 0.0f, 1.0f) : 0;
        } else if (d.moves == Moves::Blink) {
          if (s.on && s.level > 0.5f && std::fmod(now + double(w.part.construct) * 0.37, 1.8) < 0.5) shine({1, 0.08f, 0.04f}, 4);
        } else if (d.moves == Moves::Status) {
          // Green when it runs, amber when it only could.
          if (s.level < 0.5f) shine({0.14f, 0.15f, 0.18f}, 0);
          else if (s.on) shine({0.16f, 0.94f, 0.4f}, 1);
          else shine({0.95f, 0.68f, 0.14f}, 0.85f);
        } else if (d.moves == Moves::Screen) {
          i.material = machine && far < kRead ? screens_->material(*world_, machine, s.level, touch) : 0;
          if (!i.material && s.level >= 0.5f) shine({0.1f, 0.22f, 0.3f}, 0.8f);
        }
      }
    }
}

void View::person(EntityId id, const PersonLook& who, bool mine, float t, DVec3 eye, std::vector<LFInstance>& into) const {
  const DVec3 feet = who.moved == tick_ ? between(who.before.at, who.now.at, t) : who.now.at;
  if (length(feet - eye) > 3000) return;
  // To be told apart: each has a shirt of their own.
  static constexpr Vec3 kShirts[] = {{0.10f, 0.42f, 0.62f}, {0.16f, 0.50f, 0.20f}, {0.62f, 0.12f, 0.16f}, {0.55f, 0.50f, 0.12f}};
  const Stride stride = between(who.stepped, who.stride, t);
  const auto hands = figure_.draw(who.now, stride, feet, mine ? nullptr : &kShirts[id.index % std::size(kShirts)], eye, into);
  const InHand what = out(who.now);
  if (what == InHand::None || stride.shows < 0.5f || length(feet - eye) > 60) return;
  // Leaned back, for them to look down on it.
  const Vec3 up = who.now.up, ahead = normalized(stride.facing - up * dot(stride.facing, up));
  const Quat turn = normalized(fromAxes(normalized(cross(ahead, up)), up, ahead * -1) * Camera::about({1, 0, 0}, -0.85f));
  const bool map = what == InHand::Map;
  const Vec3 at = map ? (hands[0] + hands[1]) * 0.5f + turn.turn({0, 0.06f, 0.02f}) : hands[0] + turn.turn({0, 0.05f, 0.03f});
  const double north = Compass::at(who.now.at, world_->settings(who.now.on).planetRadius).degrees(DVec3(ahead));
  held_.carried(what, {DVec3(at), turn}, float(north * std::numbers::pi / 180), *screens_, into);
}

/// Its hull, what is on it, its flames, and the lamp in its cabin.
void View::ship(const Pose& pose, const ShipState& state, const Surface& paint, double now, DVec3 eye, std::vector<LFInstance>& into, std::vector<LFLight>& lights) const {
  const auto add = [&](ShipPiece piece, const Pose& at, Vec3 scale, Vec3 color) -> LFInstance& {
    LFInstance& i = into.emplace_back();
    std::ranges::copy(placed(at, scale, eye), i.model);
    i.color[0] = color.x, i.color[1] = color.y, i.color[2] = color.z, i.color[3] = 1;
    i.mesh = ship_[size_t(piece)];
    return i;
  };
  constexpr Vec3 kOne{1, 1, 1};
  LFInstance& hull = add(ShipPiece::Paint, pose, kOne, paint.color);
  hull.metallic = paint.metallic, hull.roughness = std::max(paint.roughness, 0.04f), hull.emissive = paint.emissive;
  LFInstance& dark = add(ShipPiece::Dark, pose, kOne, {0.16f, 0.17f, 0.19f});
  dark.metallic = 0.35f, dark.roughness = 0.6f;
  LFInstance& glow = add(ShipPiece::Glow, pose, kOne, {1, 0.86f, 0.62f});
  glow.emissive = 1.6f, glow.roughness = 0.5f;
  // Only from ahead: from the cabin it would mirror the lamp in there.
  if (ship::within(pose, {eye, {}}).at.z < -3.4) {
    LFInstance& glass = add(ShipPiece::Glass, pose, kOne, {0.93f, 0.97f, 1});
    glass.glass = 1, glass.ior = 1.02f, glass.thickness = 0.02f;
  }
  const DVec3 inside = ship::outside(pose, {{0, 1, 0.2}, {}}).at - eye;
  if (length(inside) < 80 && lights.size() < 60) {
    LFLight& l = lights.emplace_back();
    l.kind = LF_LIGHT_POINT;
    put(l.position, inside), l.direction[1] = -1;
    l.range = 6, l.radius = 0.2f, l.intensity = 2.2f;
    l.color[0] = 1, l.color[1] = 0.86f, l.color[2] = 0.66f;
  }
  if (!state.engines) return;
  const auto wave = [now](double fast) { return std::sin(float(std::fmod(now * fast, 2 * std::numbers::pi))); };
  const float flicker = 1 + 0.08f * wave(47) + 0.05f * wave(83);
  const auto flame = [&](Vec3 at, Quat turn, float wide, float far) {
    const Pose from = ship::outside(pose, {DVec3(at), turn});
    LFInstance& i = add(ShipPiece::Flame, from, {wide, wide, std::max(far, 0.02f)}, {0.45f, 0.72f, 1});
    i.emissive = 5, i.roughness = 1;
  };
  for (const Vec3 at : ship::kEngines) flame(at + Vec3{0, 0.04f, -0.12f}, {}, 0.9f, 2.6f * state.push * flicker);
  if (state.lift > 0.03f)
    for (const Vec3 at : ship::kLifters) flame(at, Camera::about({1, 0, 0}, std::numbers::pi_v<float> / 2), 0.55f, 0.9f * state.lift * flicker);
}

namespace {
/// Lights take sRGB.
float srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f; }

LFLight shines(DVec3 from, std::array<float, 3> color, float intensity, float radius) {
  LFLight l{};
  l.kind = LF_LIGHT_DIRECTIONAL;
  l.position[0] = 1;  // of the sky, which colours it, and it sets
  put(l.direction, from * -1.0);
  for (size_t i = 0; i < 3; ++i) l.color[i] = srgb(color[i]);
  l.intensity = intensity, l.radius = radius;
  return l;
}
}  // namespace

/// The sky over a planet from a place there, and what shines on it: the sun,
/// then the moon that shines most.
std::optional<View::Look> View::look(WorldId on, DVec3 eye, double time) const {
  const WorldSettings* is = world_ ? &world_->settings(on) : nullptr;
  if (!is || !(is->planetRadius > 0)) return std::nullopt;
  Look all{};
  LFSky& out = all.sky;
  std::vector<LFLight>& lights = all.lights;
  put(out.center, eye * -1.0);
  // Without air it only stands in for ground too far off to be drawn, and must
  // not show over the lowest there is.
  out.radius = float(is->planetRadius * (is->airless ? 0.965 : 1));
  out.airless = is->airless;
  const auto& sky = world_->sky();
  if (!sky || !is->body) {
    put(out.sun_direction, DVec3(sun_));
    out.sun_angular_radius = 0.00465f, out.sun_shown = 1;
    std::ranges::fill(out.sun_color, 1.0f);
    out.to_system[0] = out.to_system[4] = out.to_system[8] = 1;
    lights.push_back(shines(DVec3(sun_), {1, 1, 1}, lf_sky_sun_strength(), 0.02f));
    return all;
  }
  const int host = *is->body;
  const double away = length(eye), low = 1.1 * is->planetRadius;
  const Sky::State state = sky->state(time, eye, host);
  put(out.sun_direction, state.sun.direction);
  out.sun_angular_radius = float(state.sun.angularRadius);
  std::ranges::copy(sky->bodies[0].color, out.sun_color);
  out.sun_shown = float(state.sunShown);
  for (size_t r = 0; r < 3; ++r)
    out.to_system[3 * r] = float(state.toSystem[r].x), out.to_system[3 * r + 1] = float(state.toSystem[r].y),
                      out.to_system[3 * r + 2] = float(state.toSystem[r].z);
  // The nearest, when there are too many.
  const size_t most = std::min<size_t>(state.others.size(), LF_MAX_SKY_BODIES);
  for (const Sky::Seen& s : std::span(state.others).last(most)) {
    LFSkyBody& b = out.bodies[out.body_count++];
    put(b.direction, s.direction);
    b.angular_radius = float(s.angularRadius);
    std::ranges::copy(sky->bodies[size_t(s.body)].color, b.color);
    b.sunlight = float(s.sunlight);
    b.living = s.body == sky->home && !world_->settings().airless;
    put(b.towards_sun, s.towardsSun);
    all.bodies.push_back(s.body);
  }

  // What shines on the planet is what does at its ground, also when that is
  // seen from halfway to its moon.
  const Sky::State there = away > low ? sky->state(time, eye * (low / away), host) : state;
  all.sunShown = float(there.sunShown);
  lights.push_back(shines(there.sun.direction, sky->bodies[0].color, lf_sky_sun_strength() * all.sunShown, 0.02f));
  // Moonlight, far stronger than it is, as nights here are to be played in.
  const Sky::Seen* moon = nullptr;
  float strength = 0.001f;
  for (const Sky::Seen& s : there.others) {
    const auto& c = sky->bodies[size_t(s.body)].color;
    const double size = std::min(s.angularRadius / 0.019, 2.0);
    const float is = 0.5f * float(std::pow(s.phase(), 1.5) * s.sunlight * size * size) * (c[0] + c[1] + c[2]) / 1.2f;
    if (is > strength) strength = is, moon = &s;
  }
  if (moon) {
    const auto& c = sky->bodies[size_t(moon->body)].color;
    const float full = std::max(std::ranges::max(c), 0.01f);
    lights.push_back(shines(moon->direction, {0.8f * c[0] / full, 0.9f * c[1] / full, 1.1f * c[2] / full}, strength, 0.03f));
  }
  return all;
}

/// Those that can be seen, the widest first.
std::vector<View::Far> View::others(const Shot& shot, double time) const {
  std::vector<Far> out;
  const auto from = world_->settings(shot.camera.on).body;
  if (!world_->sky() || !from) return out;
  const Sky& sky = *world_->sky();
  const DVec3 eye = shot.camera.eye();
  const double aspect = double(shot.width) / std::max(shot.height, 1u);
  const double corner = std::atan(std::tan(0.5 * double(shot.camera.fovY)) * std::sqrt(1 + aspect * aspect));
  for (size_t i = 0; i < sides_.size(); ++i) {
    const WorldSettings& is = world_->settings(WorldId(i));
    if (i == shot.camera.on || !is.body) continue;
    Far f;
    f.on = WorldId(i), f.body = *is.body;
    f.place = sky.carried(eye, *from, *is.body, time);
    f.away = length(f.place);
    if (!(f.away > 1.05 * is.planetRadius)) continue;
    const DVec3 ahead = f.place * (-1 / f.away);
    const DVec3 right = normalized(cross(ahead, std::abs(ahead.y) < 0.9 ? DVec3{0, 1, 0} : DVec3{1, 0, 0}));
    // Past its edge as far as there is air to see, or hills to stand out.
    f.half = std::tan(std::asin(std::min(is.planetRadius * (is.airless ? 1.06 : 1.24) / f.away, 0.95)));
    f.camera.on = f.on, f.camera.fovY = 2 * std::atan(float(f.half)), f.camera.distance = 1;
    f.camera.turn = fromAxes(Vec3(right), Vec3(cross(right, ahead)), Vec3(ahead * -1.0));
    f.camera.target = f.place + DVec3(f.camera.forward());
    f.right = sky.turned(DVec3(f.camera.right()), *is.body, *from, time);
    f.ahead = sky.turned(DVec3(f.camera.forward()), *is.body, *from, time);
    const double aside = std::acos(std::clamp(dot(f.ahead, DVec3(shot.camera.forward())), -1.0, 1.0));
    if (aside < corner + std::atan(f.half * std::numbers::sqrt2)) out.push_back(f);
  }
  std::ranges::sort(out, std::greater{}, &Far::half);
  if (out.size() > LF_MAX_PICTURES) out.resize(LF_MAX_PICTURES);
  return out;
}

/// Draws a world as it is from the eye, for the sky to show: the same ground,
/// water, light and air as when one is there. Leaves the renderer with that
/// world's sky, water and lights. `pixel`: how wide one of the viewport is,
/// radians.
void View::picture(uint32_t index, const Far& f, double time, double now, float pixel, Look& into) {
  std::string error;
  Side& s = side(f.on, f.place, error);
  if (!error.empty()) std::fprintf(stderr, "forge: the ground of a world in the sky cannot be drawn: %s\n", error.c_str());
  s.drawn = true;
  const WorldSettings& is = world_->settings(f.on);
  // Kept until the eye has moved for good. Worlds never stand still in each
  // other's sky, and would be meshed anew all the time.
  if (length(f.place - s.detailFrom) > 0.1 * (f.away - is.planetRadius)) s.detailFrom = f.place;
  world_->lookFrom(s.detailFrom, f.on);
  s.water->advance(*world_, s.detailFrom, now);
  if (!s.ground) return;
  s.ground->advance(s.detailFrom, 1 / pixel);

  // Small ones larger, to be averaged. Only halved with room to spare, as
  // another size costs a wait.
  const double shown = 2 * f.half / double(pixel), need = shown * std::clamp(512 / shown, 1.0, 6.0);
  uint32_t size = 64;
  while (size < need && size < 2048) size *= 2;
  if (size * 2 == pictureSizes_[index] && need > 0.8 * size) size *= 2;
  char why[256]{};
  const int32_t texture = lf_renderer_allocate_picture(renderer_, index, size, why, sizeof why);
  if (texture < 0 && pictureSizes_[index]) std::fprintf(stderr, "forge: no picture of a world in the sky: %s\n", why);
  pictureSizes_[index] = texture < 0 ? 0 : size;
  auto look = this->look(f.on, f.place, time);
  std::vector<LFInstance> ground;
  const auto ocean = s.water->draw(*world_, f.place, now);
  s.ground->draw(f.place, ocean ? std::optional(double(ocean->sea_level)) : std::nullopt, ground);
  if (texture < 0 || !look || ground.empty()) return;
  look->sky.only_air = 1, look->sky.sun_shown = look->sunShown;
  LFCamera camera{};
  // Nothing is nearer, and depth is worth more so.
  const float near = float(std::max(0.5 * (f.away - 1.1 * is.planetRadius), 0.1));
  std::ranges::copy(f.camera.viewProjection(1, float(f.away + 2 * is.planetRadius), near), camera.view_proj);
  camera.eye[3] = 1;
  origin(f.on, f.place);
  lf_renderer_set_sky(renderer_, &look->sky);
  lf_renderer_set_ocean(renderer_, ocean ? &*ocean : nullptr);
  lf_renderer_set_lights(renderer_, look->lights.data(), uint32_t(look->lights.size()));
  const int fence = lf_renderer_draw_target(renderer_, LF_TARGET_PICTURES + index, frame_ % LF_PICTURE_BUFFERS, &camera, ground.data(),
                                            uint32_t(ground.size()), nullptr, 0, 0, nullptr, 0, 0, nullptr, 0);
  if (fence >= 0) ::close(fence);
  if (fence == -2) return;
  const auto at = std::ranges::find(into.bodies, f.body);
  if (at == into.bodies.end()) return;
  LFSkyBody& body = into.sky.bodies[at - into.bodies.begin()];
  body.picture = uint32_t(texture) + 1, body.picture_half = float(f.half);
  put(body.right, f.right);
  ++pictured_;
}

int View::draw(uint32_t target, uint32_t index, const Shot& shot) {
  FORGE_ZONE("View: draw");
  const DVec3 eye = shot.camera.eye();
  const float aspect = float(shot.width) / float(std::max(shot.height, 1u));
  const WorldId on = shot.camera.on;
  const bool planet = world_ && world_->settings(on).planetRadius > 0;
  const bool aside = shot.aside && on == from_;
  from_ = on;
  if (!aside) pictured_ = 0, ++frame_;
  const double now = (double(tick_) + shot.between - 1) * double(kTickSeconds);
  const float pixel = 2 * std::tan(shot.camera.fovY / 2) / float(std::max(shot.height, 1u));
  std::string error;
  if (!aside)
    for (Side& s : sides_) s.drawn = false;
  Side* const here = world_ ? &side(on, eye, error) : nullptr;
  if (here && !aside) {
    here->drawn = true, here->detailFrom = eye;
    world_->lookFrom(eye, on), here->water->advance(*world_, eye, now);
    const Marks marks = marked_.contains(on) ? marked_[on] : Marks{};
    if (here->ground) here->ground->mark(marks.bricks, marks.octree), here->ground->advance(eye, 1 / pixel);
    world_->markTiles(marks.water, on);
  }
  // The other worlds first, for the sky of this one to show.
  const double time = world_ ? world_->skyTime(shot.between) : 0;
  auto look = this->look(on, eye, time);
  // Those of the picture before are the same ones.
  if (look && !aside) {
    uint32_t k = 0;
    for (const Far& f : others(shot, time)) picture(k++, f, time, now, pixel, *look);
  }

  std::vector<LFInstance> instances;
  std::vector<LFLight> lights = look ? look->lights : std::vector<LFLight>{};
  std::vector<LFOverlayVertex> lines;
  std::vector<LFVolume> volumes;
  const auto ocean = here ? here->water->draw(*world_, eye, now) : std::nullopt;
  // Told of the frame its water is in, sea or none.
  if (here && here->ground) here->ground->draw(eye, ocean ? std::optional(double(ocean->sea_level)) : std::nullopt, instances);
  for (const auto& [id, l] : loose_) {
    if (l.now.on != on) continue;
    const Pose p = poseOf(id, shot.between);
    if (l.ship) {
      ship(p, world_->ship(id).value_or(ShipState{}), l.guise ? l.guise->surface : shipPaint(), now, eye, instances, lights);
      continue;
    }
    if (l.guise) {
      dressed(p, *l.guise, eye, instances, l.material);
      continue;
    }
    box({p.at + DVec3(p.turn.turn(l.middle)), p.turn}, l.size, kWood, 0, eye, instances);
    instances.back().mesh = crate_;
  }
  for (const auto& [id, pane] : panes_)
    if (pane.on == on) dressed(pane.pose, pane.guise, eye, instances, pane.material);
  for (const auto& [id, who] : people_)
    if (id != shot.self && who.now.on == on) person(id, who, id == shot.mine || !shot.mine, shot.between, eye, instances);

  work(eye, on, now, shot.touch, instances);
  if (shot.held && !aside && shot.height) screens_->aspect = float(shot.width) / float(shot.height), held_.draw(*shot.held, *world_, shot.camera, *screens_, instances);
  screens_->rest();

  wax(eye, on, now, aside, volumes, lights);
  bool sun = look.has_value();
  std::vector<std::pair<double, const LightSpec*>> near;
  for (const auto& [id, s] : shining_)
    if (s.on == on) {
      const bool all = s.is.light.kind == Light::Kind::Sun;
      sun |= all;
      near.push_back({all ? 0 : length(s.is.pose.at - eye), &s.is});
    }
  std::ranges::sort(near, {}, &std::pair<double, const LightSpec*>::first);
  for (const auto& [far, s] : near) {
    // Lamps that burn have some left.
    if (lights.size() >= 40) break;
    const Light& is = s->light;
    LFLight& l = lights.emplace_back();
    const Vec3 at(s->pose.at - eye);
    l.kind = is.kind == Light::Kind::Sun ? LF_LIGHT_DIRECTIONAL : is.kind == Light::Kind::Bulb ? LF_LIGHT_POINT : LF_LIGHT_SPOT;
    if (is.kind != Light::Kind::Sun) l.position[0] = at.x, l.position[1] = at.y, l.position[2] = at.z;
    put(l.direction, DVec3(s->pose.turn.turn({0, 0, -1})));
    l.color[0] = is.color.x, l.color[1] = is.color.y, l.color[2] = is.color.z;
    l.intensity = is.intensity, l.range = is.range, l.radius = is.radius;
    l.inner_cos = std::cos(is.inner * std::numbers::pi_v<float> / 180), l.outer_cos = std::cos(is.outer * std::numbers::pi_v<float> / 180);
  }
  std::vector<std::pair<double, const LampLook*>> lit;
  for (const auto& [id, gate] : gates_)
    if (gate.on == on && !gate.part) box(panelAt(gate.spec, gate.open), gate.spec.half * 2.0f, {0.62f, 0.3f, 0.13f}, 0, eye, instances);
  for (const auto& [id, lamp] : lamps_) {
    if (!lamp.glows || lamp.on != on) continue;
    const float glow = lamp.lit ? std::clamp(lamp.level, 0.0f, 1.0f) : 0;
    const DVec3 bulb = lamp.at + DVec3(up(lamp.at, on) * 3.4f);
    const Vec3 top = up(lamp.at, on), side = normalized(cross(top, std::abs(top.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
    if (!lamp.part) box({bulb, fromAxes(side, top, cross(side, top))}, {0.3f, 0.3f, 0.3f}, {1, 0.85f, 0.6f}, glow, eye, instances);
    if (glow > 0.05f) lit.push_back({length(bulb - eye), &lamp});
  }
  std::ranges::sort(lit, {}, &std::pair<double, const LampLook*>::first);
  blaze(eye, on, now, instances);
  for (const Flare& f : flares_) {
    if (f.on != on || lights.size() == 64) continue;
    LFLight& l = lights.emplace_back();
    const Vec3 at(f.at + DVec3(up(f.at, on) * 0.9f) - eye);
    l.kind = LF_LIGHT_POINT;
    l.position[0] = at.x, l.position[1] = at.y, l.position[2] = at.z;
    l.direction[1] = -1;
    l.range = f.reach, l.radius = 0.4f, l.intensity = 40 * f.high * (1 + 0.12f * float(std::sin(now * 11) + std::sin(now * 17.3)));
    l.color[0] = 1, l.color[1] = 0.5f, l.color[2] = 0.16f;
  }
  for (const auto& [far, lamp] : lit) {
    if (lights.size() == 64) break;
    LFLight& l = lights.emplace_back();
    const Vec3 at(lamp->at + DVec3(up(lamp->at, on) * 3.1f) - eye);
    l.kind = LF_LIGHT_POINT;
    l.position[0] = at.x, l.position[1] = at.y, l.position[2] = at.z;
    l.direction[1] = -1;
    l.range = 16, l.radius = 0.15f, l.intensity = 14 * std::clamp(lamp->level, 0.0f, 1.0f);
    l.color[0] = 1, l.color[1] = 0.82f, l.color[2] = 0.56f;
  }
  for (const auto& [id, wire] : wires_)
    if (wire.on == on) hang(wire, eye, pixel, instances);
  if (world_)
    for (const auto& [id, well] : wells_)
      if (const auto state = well.on == on ? world_->machine(id) : std::nullopt; state && state->on) gush(well, state->flow, std::ranges::any_of(fires_, [&](const auto& f) { return f.second.size > 1.5f && length(f.second.at - well.at) < 1; }), now, eye, instances);
  if (world_)
    for (const Jet& jet : world_->jets(on))
      for (size_t i = 0; i + 1 < jet.points.size(); ++i) {
        const Vec3 p(DVec3(jet.points[i]) - eye), q(DVec3(jet.points[i + 1]) - eye);
        if (!(length(q - p) > 0)) continue;
        LFInstance& one = instances.emplace_back(bar(p, q, std::max((jet.radii[i] + jet.radii[i + 1]) / 2, length(p) * pixel * 0.35f)));
        one.color[0] = 0.62f, one.color[1] = 0.8f, one.color[2] = 0.88f, one.roughness = 0.08f;
      }

  if (here && here->ground) here->ground->marks(eye, lines);
  if (world_)
    for (const Line& l : world_->tileMarks(on))
      for (const Vec3 p : {l.from, l.to}) {
        const Vec3 at(DVec3(p) - eye);
        lines.push_back({{at.x, at.y, at.z}, {l.color[0], l.color[1], l.color[2], l.color[3]}});
      }

  std::optional<size_t> hidden;
  if (shot.ghost && shot.ghost->on == on && world_) {
    if (world_->parts()) learn(world_->parts());
    const View::Ghost& g = *shot.ghost;
    for (const Piece& p : g.pieces) {
      const auto model = models_.find(p.kind);
      if (model == models_.end()) continue;
      if (model->second.blocks)
        for (const CellBox& cells : learned_->find(p.kind)->solids) {
          const auto [middle, half] = metres(g.grid, p.on(cells));
          box({g.grid.out(middle), g.grid.pose.turn}, half * 2.0f, g.color, 0.25f, eye, instances);
        }
      const Pose pose{g.grid.out(g.grid.middle(p.cell)), g.grid.turnOf(p)};
      for (const Drawn& d : model->second.pieces) {
        LFInstance& i = instances.emplace_back(instance(d, pose, eye));
        i.color[0] = g.color.x, i.color[1] = g.color.y, i.color[2] = g.color.z, i.emissive = 0.25f, i.metallic = 0.1f, i.roughness = 0.5f;
      }
    }
    for (const auto& [a, b, c] : g.lines)
      for (const DVec3& p : {a, b}) {
        const Vec3 at(p - eye);
        // They are lit as if by the sun.
        lines.push_back({{at.x, at.y, at.z}, {c.x * c.x * 0.3f, c.y * c.y * 0.3f, c.z * c.z * 0.3f, 1}});
      }
    hidden = lines.size();
    // Those are drawn onto the finished picture.
    for (const auto& [a, b, c] : g.over)
      for (const DVec3& p : {a, b}) {
        const Vec3 at(p - eye);
        lines.push_back({{at.x, at.y, at.z}, {c.x, c.y, c.z, 1}});
      }
  }

  LFCamera camera{};
  std::ranges::copy((shot.lens ? shot.camera.viewProjection(aspect, shot.lens->far, shot.lens->near) : shot.camera.viewProjection(aspect, planet ? 262144.0f : 5000.0f)), camera.view_proj);
  camera.eye[3] = look || shot.studio ? 1 : 0.04f;  // how much of the light from all round
  camera.clear[0] = 0.11f, camera.clear[1] = 0.12f, camera.clear[2] = 0.14f, camera.clear[3] = 1;
  if (shot.lens && shot.lens->clear) std::ranges::fill(camera.clear, 0.0f);
  origin(on, eye);
  lf_renderer_set_sky(renderer_, look ? &look->sky : nullptr);
  lf_renderer_set_ocean(renderer_, ocean ? &*ocean : nullptr);
  // On flat ground there is the renderer's own light, which goes as soon as
  // anything else shines.
  if (!sun && (!lights.empty() || !shot.studio)) {
    LFLight key{};
    key.kind = LF_LIGHT_DIRECTIONAL, key.direction[0] = -0.45f, key.direction[1] = -0.85f, key.direction[2] = -0.35f;
    key.color[0] = 1, key.color[1] = 0.99f, key.color[2] = 0.977f, key.intensity = !shot.studio ? 0 : volumes.empty() ? 2.4f : 1.65f, key.radius = 0.1f;
    lights.insert(lights.begin(), key);
  }
  lf_renderer_set_lights(renderer_, lights.data(), uint32_t(std::min<size_t>(lights.size(), 64)));
  return lf_renderer_draw_target(renderer_, target, index, &camera, instances.data(), uint32_t(instances.size()), volumes.data(), uint32_t(volumes.size()), !aside,
                                 lines.data(), uint32_t(lines.size()), uint32_t(hidden.value_or(lines.size())), nullptr, 0);
}

}  // namespace forge
