#include "scripts.hpp"

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "arranger.hpp"

namespace forge {

namespace {

constexpr uint32_t kLargest = 4096;

/// Z, then X, then Y, as scripts turn things.
Vec3 anglesOf(Quat q) {
  const Vec3 a = q.turn({1, 0, 0}), b = q.turn({0, 1, 0}), c = q.turn({0, 0, 1});
  const float x = std::asin(std::clamp(-c.y, -1.0f, 1.0f));
  if (std::abs(c.y) > 0.99999f) return {x, std::atan2(-a.z, a.x), 0};
  return {x, std::atan2(c.x, c.z), std::atan2(a.y, b.y)};
}
Quat turnOf(Vec3 angles) {
  return normalized(Camera::about({0, 1, 0}, angles.y) * Camera::about({1, 0, 0}, angles.x) * Camera::about({0, 0, 1}, angles.z));
}
/// What a scene has for its scale.
Vec3 scaleOf(const Item& is) {
  if (is.is == Item::Is::Ship || is.is == Item::Is::Light || is.is == Item::Is::Camera) return {1, 1, 1};
  return is.sides * (is.is == Item::Is::Crate ? 1 / 0.6f : 1);
}
Vec3 times(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }

}  // namespace

// MARK: The library

void ScriptHost::load(const std::filesystem::path& library) {
  struct stat is{};
  if (::stat(library.c_str(), &is) != 0) throw std::runtime_error("There is no script library " + library.string() + ": " + std::strerror(errno));
  const std::tuple stamp{uint64_t(is.st_dev), uint64_t(is.st_ino), int64_t(is.st_size), int64_t(is.st_mtim.tv_sec), int64_t(is.st_mtim.tv_nsec)};
  if (library_ && stamp == stamp_) return;
  // One that has been opened before is not read again, so each goes by a name
  // of its own, for as long as opening it takes.
  const std::filesystem::path copy = std::filesystem::temp_directory_path() / ("lava-forge-" + std::to_string(getpid()) + "-" + std::to_string(++copies_) + ".so");
  std::filesystem::copy_file(library, copy, std::filesystem::copy_options::overwrite_existing);
  void* const image = dlopen(copy.c_str(), RTLD_NOW | RTLD_LOCAL);
  const char* const why = image ? nullptr : dlerror();
  std::filesystem::remove(copy);
  if (!image) throw std::runtime_error(why ? why : "The script library cannot be opened.");
  const auto entry = reinterpret_cast<LFScriptEntry>(dlsym(image, LF_SCRIPT_ENTRY));
  const LFScriptLibrary* const table = entry ? entry() : nullptr;
  if (!table) throw std::runtime_error(library.filename().string() + " has no " LF_SCRIPT_ENTRY);
  if (table->abi != LF_SCRIPT_ABI)
    throw std::runtime_error("The library was built for script ABI " + std::to_string(table->abi) + ", and this engine speaks " + std::to_string(LF_SCRIPT_ABI) + ". Build it again.");
  // Who was made by one library is taken away by that one. Its textures stay,
  // for the same script to write again.
  for (auto& [node, of] : running_) stop(of);
  library_ = *table, stamp_ = stamp, ++version_;
  known_.clear(), fields_.clear(), problems_.clear();
  for (uint32_t i = 0; i < library_->count; ++i) {
    const char *name = library_->name(i), *fields = library_->fields(i);
    if (name) known_[name] = i;
    fields_.push_back(fields ? fields : "[]");
  }
}

std::vector<std::string> ScriptHost::names() const {
  std::vector<std::string> out(fields_.size());
  for (const auto& [name, i] : known_) out[i] = name;
  return out;
}

void ScriptHost::stop(Running& of) {
  if (of.instance && library_) library_->destroy(of.instance);
  of.instance = nullptr, of.fresh = true;
}

void ScriptHost::reset() {
  for (auto& [node, of] : running_) stop(of);
  running_.clear(), problems_.clear(), played_.clear(), nodes_.clear(), where_.clear();
  dropTextures([](const auto&, const Texture&) { return true; });
  last_ = -1, shown_ = false;
}

// MARK: Textures

/// Of the engine and not of who made them: a library that comes instead writes
/// the same ones again.
template <class F>
void ScriptHost::dropTextures(F&& which) {
  std::erase_if(textures_, [&](const auto& of) {
    if (!which(of.first, of.second)) return false;
    if (renderer_) lf_renderer_destroy_texture(renderer_, of.second.index);
    return true;
  });
}

std::string ScriptHost::write(int node, uint32_t slot, uint32_t width, uint32_t height, const uint8_t* rgba, size_t bytes) {
  if (!find(node)) return "there is no node " + std::to_string(node);
  if (slot >= LF_SCRIPT_TEXTURE_SLOT_COUNT) return "there is no texture slot " + std::to_string(slot);
  if (!width || !height || width > kLargest || height > kLargest) return std::to_string(width) + " by " + std::to_string(height) + " is no size from 1 to " + std::to_string(kLargest);
  if (!rgba || bytes != size_t(width) * height * 4) return "a picture that large has " + std::to_string(size_t(width) * height * 4) + " bytes, not " + std::to_string(bytes);
  if (!renderer_) return "the renderer has not started";
  char why[256]{};
  const auto it = textures_.find({node, slot});
  if (it != textures_.end() && it->second.width == width && it->second.height == height) {
    if (lf_renderer_update_texture_rgba8(renderer_, it->second.index, rgba, width, height, why, sizeof why) != 0) return why;
    it->second.owner = owner_, it->second.stale = false;
    return "";
  }
  const bool color = slot == LF_SCRIPT_TEXTURE_ALBEDO || slot == LF_SCRIPT_TEXTURE_EMISSIVE;
  const int32_t made = lf_renderer_create_texture_rgba8(renderer_, rgba, width, height, color, why, sizeof why);
  if (made < 0) return why;
  if (it != textures_.end()) lf_renderer_destroy_texture(renderer_, it->second.index);
  textures_[{node, slot}] = {owner_, width, height, made, false};
  return "";
}

// MARK: What scripts may ask

LFScriptNode ScriptHost::told(const Local& is) {
  const Vec3 angles = anglesOf(is.turn);
  return {{is.at.x, is.at.y, is.at.z}, {angles.x, angles.y, angles.z}, {is.scale.x, is.scale.y, is.scale.z}, {is.color[0], is.color[1], is.color[2], is.color[3]}};
}

bool ScriptHost::heard(const LFScriptNode& from, Local& to) {
  const auto good = [](const float* v, int n) { return std::all_of(v, v + n, [](float x) { return std::isfinite(x); }); };
  if (!good(from.position, 3) || !good(from.rotation, 3) || !good(from.scale, 3) || !good(from.color, 4)) return false;
  const LFScriptNode was = told(to);
  to.at = {from.position[0], from.position[1], from.position[2]}, to.scale = {from.scale[0], from.scale[1], from.scale[2]};
  // Through angles and back it would creep.
  if (!std::equal(from.rotation, from.rotation + 3, was.rotation)) to.turn = turnOf({from.rotation[0], from.rotation[1], from.rotation[2]});
  std::copy(from.color, from.color + 4, to.color.begin());
  return true;
}

ScriptHost::Node* ScriptHost::find(int id) {
  const auto it = where_.find(id);
  return it == where_.end() ? nullptr : &nodes_[size_t(it->second)];
}

ScriptHost::Place ScriptHost::placeOf(const Node& node, bool made) const {
  const Place up = node.over >= 0 ? placeOf(nodes_[size_t(node.over)], made) : Place{};
  const Local& is = made ? node.made : node.now;
  // What hangs on nothing is where it is, to the last digit.
  const DVec3 at = node.over >= 0 || !made ? up.at + DVec3(up.turn.turn(times(is.at, up.scale))) : node.is.pose.at;
  return {at, normalized(up.turn * is.turn), times(up.scale, is.scale)};
}

LFScriptEngine ScriptHost::table() {
  LFScriptEngine out{};
  out.context = this;
  out.find_node = [](void* c, const char* name) -> int32_t {
    if (!name) return -1;
    const auto& all = from(c).nodes_;
    const auto it = std::ranges::find(all, name, &Node::name);
    return it == all.end() ? -1 : it->id;
  };
  out.write_texture = [](void* c, int32_t node, uint32_t slot, uint32_t width, uint32_t height, const uint8_t* rgba, size_t bytes, char* error, size_t room) -> int32_t {
    const std::string why = from(c).write(node, slot, width, height, rgba, bytes);
    if (why.empty()) return 0;
    if (error && room) error[why.copy(error, room - 1)] = 0;
    return -1;
  };
  out.clear_texture = [](void* c, int32_t node, uint32_t slot) {
    from(c).dropTextures([&](const auto& key, const Texture&) { return key == std::pair(int(node), slot); });
  };
  out.get_node = [](void* c, int32_t id, LFScriptNode* now, LFScriptNode* made) -> int32_t {
    const Node* node = from(c).find(id);
    if (!node) return -1;
    if (now) *now = told(node->now);
    if (made) *made = told(node->made);
    return 0;
  };
  out.set_node = [](void* c, int32_t id, const LFScriptNode* to) -> int32_t {
    Node* node = from(c).find(id);
    if (!node || !to || !heard(*to, node->now)) return -1;
    node->by = from(c).owner_;
    return 0;
  };
  out.parent = [](void* c, int32_t id) -> int32_t {
    const Node* node = from(c).find(id);
    return node ? node->parent : -1;
  };
  out.children = [](void* c, int32_t id, int32_t* to, uint32_t room) -> uint32_t {
    uint32_t n = 0;
    for (const Node& node : from(c).nodes_)
      if (node.parent == id && id >= 0) {
        if (to && n < room) to[n] = node.id;
        ++n;
      }
    return n;
  };
  out.world_matrix = [](void* c, int32_t id, float* to) -> int32_t {
    const Node* node = from(c).find(id);
    if (!node || !to) return -1;
    const Place p = from(c).placeOf(*node, false);
    std::ranges::copy(placed({p.at, p.turn}, p.scale, {}), to);
    return 0;
  };
  return out;
}

// MARK: A frame

bool ScriptHost::frame(Arranger& things, View* view, double time) {
  renderer_ = view ? view->renderer() : nullptr;
  nodes_.clear(), where_.clear();
  if (things.scripted())
    for (const Arranger::Node& n : things.nodes()) {
      if (!n.item) continue;
      Node& node = nodes_.emplace_back();
      node.id = n.id, node.parent = n.parent, node.name = n.name, node.thing = things.thing(n.id), node.is = *n.item;
      if (const auto over = where_.find(n.parent); over != where_.end()) node.over = over->second;
      where_[n.id] = int(nodes_.size()) - 1;
      const Place up = node.over >= 0 ? placeOf(nodes_[size_t(node.over)], true) : Place{};
      const Quat back = up.turn.inverse();
      const Vec3 off = back.turn(Vec3(node.is.pose.at - up.at)), scale = scaleOf(node.is);
      const Surface& s = node.is.surface;
      node.made = {{off.x / up.scale.x, off.y / up.scale.y, off.z / up.scale.z}, {scale.x / up.scale.x, scale.y / up.scale.y, scale.z / up.scale.z}, normalized(back * node.is.pose.turn),
                   {s.color.x, s.color.y, s.color.z, s.opacity}};
      node.now = node.made;
    }

  // Those that are bound, and no others.
  const auto problems = problems_;
  std::erase_if(running_, [&](auto& of) {
    const Node* node = find(of.first);
    if (node && !node->is.script.name.empty()) return false;
    stop(of.second), problems_.erase(of.first);
    std::erase_if(played_, [&](const auto& moved) { return moved.second.by == of.first; });
    dropTextures([&](const auto&, const Texture& t) { return t.owner == of.first; });
    return true;
  });
  dropTextures([&](const auto& key, const Texture&) { return !find(key.first); });
  for (const Node& node : nodes_) {
    const Script& is = node.is.script;
    if (is.name.empty()) continue;
    Running& of = running_[node.id];
    if (of.is != is) {
      stop(of), problems_.erase(node.id);
      // The same one with other parameters writes over what it had.
      if (of.is.name != is.name) dropTextures([&](const auto&, const Texture& t) { return t.owner == node.id; });
      of.is = is;
    }
    if (of.instance || problems_.contains(node.id) || !library_) continue;
    const auto script = known_.find(is.name);
    char why[512]{};
    if (script == known_.end()) problems_[node.id] = node.name + ": there is no script " + is.name;
    else if (!(of.instance = library_->create(script->second, is.parameters.c_str(), why, sizeof why))) problems_[node.id] = node.name + ": " + is.name + " refused \"" + is.parameters + "\": " + why;
    for (auto& [key, t] : textures_)
      if (t.owner == node.id) t.stale = true;
  }

  // Somebody who arranges it has the last word.
  for (Node& node : nodes_)
    if (const auto was = played_.find(node.id); was != played_.end() && was->second.made == node.made) node.now = was->second.now, node.by = was->second.by;

  const double passed = last_ < 0 ? 0 : std::clamp(time - last_, 0.0, 0.25);
  last_ = time;
  const LFScriptEngine engine = table();
  for (size_t i = 0; i < nodes_.size(); ++i) {
    const auto of = running_.find(nodes_[i].id);
    if (of == running_.end() || !of->second.instance || (passed <= 0 && !of->second.fresh)) continue;
    owner_ = nodes_[i].id;
    LFScriptNode now = told(nodes_[i].now);
    const LFScriptNode made = told(nodes_[i].made);
    library_->update(of->second.instance, owner_, &now, &made, time, passed, &engine);
    const Local before = nodes_[i].now;
    if (heard(now, nodes_[i].now) && nodes_[i].now != before) nodes_[i].by = owner_;
    if (std::exchange(of->second.fresh, false)) dropTextures([&](const auto&, const Texture& t) { return t.owner == owner_ && t.stale; });
  }
  owner_ = -1;

  played_.clear();
  std::map<EntityId, View::Played> all;
  for (const Node& node : nodes_) {
    if (node.now != node.made) played_[node.id] = {node.made, node.now, node.by};
    const Place is = placeOf(node, false), was = placeOf(node, true);
    View::Played to{.pose = {is.at, is.turn}, .sides = times(node.is.sides, {is.scale.x / was.scale.x, is.scale.y / was.scale.y, is.scale.z / was.scale.z}), .color = node.now.color};
    bool painted = false;
    for (uint32_t slot = 0; slot < LF_SCRIPT_TEXTURE_SLOT_COUNT; ++slot)
      if (const auto t = textures_.find({node.id, slot}); t != textures_.end()) to.textures[slot] = t->second.index, painted = true;
    if (painted || node.now.color != node.made.color || length(is.at - was.at) > 1e-6 || std::abs((was.turn.inverse() * is.turn).w) < 1 - 1e-7f || length(is.scale - was.scale) > 1e-6f)
      all[node.thing] = to;
  }
  if (view && (shown_ || !all.empty())) shown_ = !all.empty(), view->play(std::move(all));
  return problems != problems_;
}

}  // namespace forge
