#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <glaze/glaze.hpp>
#include <iterator>
#include <map>
#include <optional>

#include <chrono>
#include <mutex>
#include <set>

#include "forge/glb.hpp"

namespace forge {

/// The parts of glTF 2.0 that are read.
namespace gltf {
struct Primitive {
  std::map<std::string, uint32_t> attributes;
  std::optional<uint32_t> indices, material, mode;
};
struct MeshOf {
  std::string name;
  std::vector<Primitive> primitives;
};
struct Node {
  std::string name;
  std::optional<uint32_t> mesh;
  std::vector<uint32_t> children;
  std::optional<std::array<float, 16>> matrix;
  std::optional<std::array<float, 3>> translation, scale;
  std::optional<std::array<float, 4>> rotation;
};
struct Texture {
  uint32_t index = 0;
  float scale = 1;
};
struct Material {
  struct Pbr {
    std::optional<std::array<float, 4>> baseColorFactor;
    std::optional<float> metallicFactor, roughnessFactor;
    std::optional<Texture> baseColorTexture, metallicRoughnessTexture;
  };
  struct Extensions {
    struct Transmission {
      float transmissionFactor = 0;
    };
    struct Ior {
      float ior = 1.5f;
    };
    struct Volume {
      float thicknessFactor = 0;
    };
    struct Unlit {};
    std::optional<Transmission> KHR_materials_transmission;
    std::optional<Ior> KHR_materials_ior;
    std::optional<Volume> KHR_materials_volume;
    std::optional<Unlit> KHR_materials_unlit;
  };
  Pbr pbrMetallicRoughness;
  std::optional<Texture> normalTexture, emissiveTexture;
  std::array<float, 3> emissiveFactor{};
  Extensions extensions;
};
struct Image {
  std::optional<uint32_t> bufferView;
  std::optional<std::string> uri;
};
struct Buffer {
  std::optional<std::string> uri;
};
struct TextureOf {
  std::optional<uint32_t> source;
};
struct Scene {
  std::vector<uint32_t> nodes;
};
struct Accessor {
  std::optional<uint32_t> bufferView;
  uint64_t byteOffset = 0, count = 0;
  uint32_t componentType = 0;
  std::string type;
};
struct View {
  uint32_t buffer = 0;
  uint64_t byteOffset = 0, byteLength = 0;
  std::optional<uint32_t> byteStride;
};
struct File {
  std::vector<Node> nodes;
  std::vector<MeshOf> meshes;
  std::vector<Material> materials;
  std::vector<Accessor> accessors;
  std::vector<View> bufferViews;
  std::vector<Image> images;
  std::vector<Buffer> buffers;
  std::vector<TextureOf> textures;
  std::vector<Scene> scenes;
  std::optional<uint32_t> scene;
};
}  // namespace gltf

namespace {

float srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f; }

using Bytes = std::vector<char>;

std::optional<Bytes> readFile(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return std::nullopt;
  return Bytes(std::istreambuf_iterator<char>(in), {});
}

std::optional<Bytes> unpacked64(std::string_view text) {
  Bytes out;
  uint32_t bits = 0;
  int count = 0;
  for (const char c : text) {
    if (c == '=') break;
    const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (v < 0) return std::nullopt;
    bits = bits << 6 | uint32_t(v), count += 6;
    if (count >= 8) count -= 8, out.push_back(char(bits >> count & 255));
  }
  return out;
}

/// What a .gltf keeps in itself, or in a file by its side: never on a network
/// or by a path from the root.
std::optional<Bytes> named(const std::string& uri, const std::filesystem::path& folder) {
  if (uri.starts_with("data:")) {
    constexpr std::string_view kPacked = ";base64,";
    const size_t at = uri.find(kPacked);
    return at == std::string::npos ? std::nullopt : unpacked64(std::string_view(uri).substr(at + kPacked.size()));
  }
  std::string name;
  for (size_t i = 0; i < uri.size(); ++i) {
    unsigned code = 0;
    if (uri[i] == '%' && i + 2 < uri.size() && std::sscanf(uri.substr(i + 1, 2).c_str(), "%2x", &code) == 1) name += char(code), i += 2;
    else name += uri[i];
  }
  const std::filesystem::path file = name;
  std::error_code none;
  if (name.empty() || name.contains(':') || file.is_absolute() || !std::filesystem::is_regular_file(folder / file, none)) return std::nullopt;
  return readFile(folder / file);
}

struct Reader {
  gltf::File file;
  std::vector<Bytes> buffers;

  const char* bytes(const gltf::View& v) const {
    if (v.buffer >= buffers.size()) return nullptr;
    const Bytes& b = buffers[v.buffer];
    return v.byteOffset > b.size() || v.byteLength > b.size() - v.byteOffset ? nullptr : b.data() + v.byteOffset;
  }

  /// `width` numbers for each, or nothing when it is not all there.
  template <class T, class F>
  bool each(uint32_t accessor, size_t width, F&& f) const {
    if (accessor >= file.accessors.size()) return false;
    const auto& a = file.accessors[accessor];
    if (!a.bufferView || *a.bufferView >= file.bufferViews.size()) return false;
    const auto& v = file.bufferViews[*a.bufferView];
    const size_t one = sizeof(T) * width, stride = v.byteStride.value_or(uint32_t(one));
    const char* from = bytes(v);
    if (!from || stride < one) return false;
    if (a.count > (1u << 26) || a.byteOffset > v.byteLength || (a.count && a.byteOffset + stride * (a.count - 1) + one > v.byteLength)) return false;
    const char* at = from + a.byteOffset;
    for (uint64_t i = 0; i < a.count; ++i, at += stride) {
      std::array<T, 4> value{};
      std::memcpy(value.data(), at, one);
      f(value);
    }
    return true;
  }
  bool indices(uint32_t accessor, std::vector<uint32_t>& out) const {
    const auto put = [&](const auto& v) { out.push_back(uint32_t(v[0])); };
    if (accessor >= file.accessors.size()) return false;
    switch (file.accessors[accessor].componentType) {
      case 5121: return each<uint8_t>(accessor, 1, put);
      case 5123: return each<uint16_t>(accessor, 1, put);
      case 5125: return each<uint32_t>(accessor, 1, put);
      default: return false;
    }
  }
};

/// For a file that brought none: of the faces round each corner, by size.
std::vector<PackedVec3> smooth(const Glb::Mesh& m) {
  std::vector<Vec3> sum(m.at.size());
  for (size_t i = 0; i + 2 < m.indices.size(); i += 3) {
    const uint32_t a = m.indices[i], b = m.indices[i + 1], c = m.indices[i + 2];
    const Vec3 origin = m.at[a];
    const Vec3 n = cross(m.at[b] - origin, m.at[c] - origin);
    for (const uint32_t k : {a, b, c}) sum[k] = sum[k] + n;
  }
  std::vector<PackedVec3> normals;
  normals.reserve(sum.size());
  for (Vec3 n : sum) normals.push_back(packed(length(n) > 0 ? normalized(n) : Vec3{0, 1, 0}));
  return normals;
}

Glb::Node placed(const gltf::Node& n, size_t number) {
  Glb::Node out;
  out.name = n.name.empty() ? "Node " + std::to_string(number) : n.name;
  if (n.matrix) {
    const auto& m = *n.matrix;
    out.at = {m[12], m[13], m[14]};
    Vec3 x{m[0], m[1], m[2]}, y{m[4], m[5], m[6]}, z{m[8], m[9], m[10]};
    out.scale = {length(x), length(y), length(z)};
    if (dot(cross(x, y), z) < 0) out.scale.x = -out.scale.x;
    if (out.scale.x != 0 && out.scale.y != 0 && out.scale.z != 0) out.turn = normalized(fromAxes(x * (1 / out.scale.x), y * (1 / out.scale.y), z * (1 / out.scale.z)));
    return out;
  }
  if (const auto& t = n.translation) out.at = {(*t)[0], (*t)[1], (*t)[2]};
  if (const auto& s = n.scale) out.scale = {(*s)[0], (*s)[1], (*s)[2]};
  if (const auto& r = n.rotation) out.turn = normalized(Quat{(*r)[0], (*r)[1], (*r)[2], (*r)[3]});
  return out;
}

struct Making {
  const Reader& r;
  Glb& out;
  std::map<uint32_t, std::vector<uint32_t>> known;
  std::set<uint32_t> seen;
  std::string wrong;

  int image(const std::optional<gltf::Texture>& t) const {
    if (!t || t->index >= r.file.textures.size()) return -1;
    const auto from = r.file.textures[t->index].source;
    return from && *from < out.images.size() && !out.images[*from].empty() ? int(*from) : -1;
  }

  void surface(Glb::Mesh& m, const gltf::Material& is) const {
    const auto& pbr = is.pbrMetallicRoughness;
    m.albedo = image(pbr.baseColorTexture), m.metal = image(pbr.metallicRoughnessTexture);
    m.bumps = image(is.normalTexture), m.glow = image(is.emissiveTexture);
    if (is.normalTexture) m.bumpiness = std::clamp(is.normalTexture->scale, 0.0f, 1.0f);
    Surface& s = m.surface;
    if (const auto& c = pbr.baseColorFactor) s.color = {srgb((*c)[0]), srgb((*c)[1]), srgb((*c)[2])}, s.opacity = std::clamp((*c)[3], 0.0f, 1.0f);
    else if (m.albedo >= 0) s.color = {1, 1, 1};
    // Not said it is all metal, and Blender does not say it then. Of roughness
    // it would be all of it too, which is only so where a picture scales it.
    s.metallic = std::clamp(pbr.metallicFactor.value_or(1), 0.0f, 1.0f);
    s.roughness = std::clamp(pbr.roughnessFactor.value_or(m.metal >= 0 ? 1 : 0.45f), 0.04f, 1.0f);
    s.emissive = std::clamp(std::max({is.emissiveFactor[0], is.emissiveFactor[1], is.emissiveFactor[2]}), 0.0f, 1.0f);
    const auto& more = is.extensions;
    m.unlit = more.KHR_materials_unlit.has_value();
    if (more.KHR_materials_transmission && more.KHR_materials_transmission->transmissionFactor > 0) {
      s.bends = more.KHR_materials_ior ? more.KHR_materials_ior->ior : 1.5f;
      s.thickness = more.KHR_materials_volume ? more.KHR_materials_volume->thicknessFactor : 0.5f;
    }
  }

  std::vector<uint32_t> meshes(uint32_t of) {
    if (const auto it = known.find(of); it != known.end()) return it->second;
    std::vector<uint32_t> made;
    if (of >= r.file.meshes.size()) return wrong = "a mesh is missing", made;
    const auto& from = r.file.meshes[of];
    for (size_t k = 0; k < from.primitives.size(); ++k) {
      const auto& p = from.primitives[k];
      Glb::Mesh m;
      m.name = (from.name.empty() ? "Mesh " + std::to_string(of) : from.name) + (from.primitives.size() > 1 ? " #" + std::to_string(k) : "");
      if (p.mode.value_or(4) != 4) {
        out.skipped.push_back(m.name + ": no triangles");
        continue;
      }
      const auto spot = p.attributes.find("POSITION"), facing = p.attributes.find("NORMAL"), uv = p.attributes.find("TEXCOORD_0");
      if (spot == p.attributes.end()) {
        out.skipped.push_back(m.name + ": no places");
        continue;
      }
      if (!r.each<float>(spot->second, 3, [&](const auto& v) { m.at.push_back({v[0], v[1], v[2]}); })) return wrong = "a mesh is not all there", made;
      if (p.indices) {
        if (!r.indices(*p.indices, m.indices)) return wrong = "a mesh is not all there", made;
      } else {
        for (uint32_t i = 0; i < m.at.size(); ++i) m.indices.push_back(i);
      }
      if (m.at.empty() || m.indices.empty() || m.indices.size() % 3 || std::ranges::any_of(m.indices, [&](uint32_t i) { return i >= m.at.size(); }))
        return wrong = "a mesh has no triangles", made;
      if (std::ranges::any_of(m.at, [](Vec3 v) { return !std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z); })) return wrong = "a mesh is nowhere", made;
      if (facing != p.attributes.end()) {
        if (!r.each<float>(facing->second, 3, [&](const auto& v) { m.facing.push_back({v[0], v[1], v[2]}); }) || m.facing.size() != m.at.size())
          return wrong = "a mesh is not all there", made;
      } else {
        m.facing = smooth(m);
      }
      if (uv != p.attributes.end() && uv->second < r.file.accessors.size() && r.file.accessors[uv->second].componentType == 5126)
        r.each<float>(uv->second, 2, [&](const auto& v) { m.uv.push_back({v[0], v[1]}); });
      m.uv.resize(m.at.size());
      m.lo = m.hi = m.at[0];
      for (const Vec3 v : m.at) {
        m.lo = {std::min(m.lo.x, v.x), std::min(m.lo.y, v.y), std::min(m.lo.z, v.z)};
        m.hi = {std::max(m.hi.x, v.x), std::max(m.hi.y, v.y), std::max(m.hi.z, v.z)};
      }
      if (p.material && *p.material < r.file.materials.size()) surface(m, r.file.materials[*p.material]);
      made.push_back(uint32_t(out.meshes.size()));
      out.meshes.push_back(std::move(m));
    }
    return known[of] = made;
  }

  /// The topmost first.
  void visit(uint32_t node, int parent) {
    if (!wrong.empty()) return;
    if (node >= r.file.nodes.size() || !seen.insert(node).second || seen.size() > 100000) return void(wrong = "its nodes are no tree");
    const auto& from = r.file.nodes[node];
    Glb::Node made = placed(from, node);
    made.parent = parent;
    if (from.mesh) made.meshes = meshes(*from.mesh);
    const int me = int(out.nodes.size());
    // Deep trees are made up by nobody but who wants to break this.
    int deep = 0;
    for (int up = parent; up >= 0; up = out.nodes[size_t(up)].parent)
      if (++deep > 256) return void(wrong = "its nodes are too deep");
    out.nodes.push_back(std::move(made));
    for (const uint32_t c : from.children) visit(c, me);
  }
};

std::shared_ptr<Glb> read(const std::filesystem::path& path, std::string& error) {
  const auto fail = [&](const std::string& why) {
    error = path.string() + ": " + why;
    return nullptr;
  };
  std::ifstream in(path, std::ios::binary);
  const std::vector<char> all(std::istreambuf_iterator<char>(in), {});
  if (!in.good() && all.empty()) return fail("cannot be read");
  const auto word = [&](size_t at) {
    uint32_t w = 0;
    if (at + 4 <= all.size()) std::memcpy(&w, all.data() + at, 4);
    return w;
  };
  Reader r;
  // One file, or JSON with its buffers and pictures beside it.
  const bool binary = word(0) == 0x46546c67;
  if (binary && (word(4) != 2 || word(16) != 0x4e4f534a)) return fail("is no glTF 2.0");
  const size_t begins = binary ? 20 : 0, json = binary ? word(12) : all.size(), rest = begins + json;
  if (rest > all.size()) return fail("ends too soon");
  Bytes inside;
  if (binary && rest + 8 <= all.size() && word(rest + 4) == 0x004e4942) {
    const size_t n = word(rest);
    if (n > all.size() - rest - 8) return fail("ends too soon");
    inside.assign(all.begin() + ptrdiff_t(rest + 8), all.begin() + ptrdiff_t(rest + 8 + n));
  }
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (glz::read<kLoose>(r.file, std::string(all.data() + begins, json))) return fail(binary ? "makes no sense" : "is no glTF 2.0");
  if (r.file.buffers.empty() && binary) r.file.buffers.emplace_back();
  for (size_t i = 0; i < r.file.buffers.size(); ++i) {
    if (const auto& uri = r.file.buffers[i].uri) {
      auto from = named(*uri, path.parent_path());
      if (!from) return fail("the file with its shapes is not there: " + uri->substr(0, 80));
      r.buffers.push_back(std::move(*from));
    } else {
      r.buffers.push_back(i ? Bytes{} : std::move(inside));
    }
  }

  auto out = std::make_shared<Glb>();
  for (const auto& image : r.file.images) {
    auto& to = out->images.emplace_back();
    if (image.uri) {
      if (const auto from = named(*image.uri, path.parent_path())) to.assign(from->begin(), from->end());
      else out->skipped.push_back("the picture " + image.uri->substr(0, 80) + ", which is not there");
      continue;
    }
    if (!image.bufferView || *image.bufferView >= r.file.bufferViews.size()) {
      out->skipped.push_back("a picture that is not in the file");
      continue;
    }
    const auto& v = r.file.bufferViews[*image.bufferView];
    const char* from = r.bytes(v);
    if (!from) return fail("a picture is not all there");
    to.assign(from, from + v.byteLength);
  }
  std::vector<uint32_t> tops;
  if (!r.file.scenes.empty()) {
    tops = r.file.scenes[std::min<size_t>(r.file.scene.value_or(0), r.file.scenes.size() - 1)].nodes;
  } else {
    std::set<uint32_t> below;
    for (const auto& n : r.file.nodes) below.insert(n.children.begin(), n.children.end());
    for (uint32_t i = 0; i < r.file.nodes.size(); ++i)
      if (!below.contains(i)) tops.push_back(i);
  }
  Making making{r, *out, {}, {}, {}};
  for (const uint32_t top : tops) making.visit(top, -1);
  if (!making.wrong.empty()) return fail(making.wrong);
  if (out->meshes.empty()) return fail("there is nothing in it");
  return out;
}

}  // namespace

std::shared_ptr<const Glb> readGlb(const std::filesystem::path& file, std::string& error) {
  struct Kept {
    std::filesystem::file_time_type changed;
    std::weak_ptr<const Glb> is;
  };
  static std::mutex mutex;
  static std::map<std::filesystem::path, Kept> all;
  std::error_code failed;
  const auto changed = std::filesystem::last_write_time(file, failed);
  if (failed) return error = file.string() + ": cannot be read", nullptr;
  const std::lock_guard lock(mutex);
  Kept& kept = all[file];
  if (auto is = kept.is.lock(); is && kept.changed == changed) return is;
  std::shared_ptr<const Glb> is = read(file, error);
  kept = {changed, is};
  return is;
}

}  // namespace forge
