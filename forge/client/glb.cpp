#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <glaze/glaze.hpp>
#include <iterator>
#include <map>
#include <optional>

#include "part_models.hpp"

namespace forge {

/// The parts of glTF 2.0 that are read.
namespace gltf {
struct Primitive {
  std::map<std::string, uint32_t> attributes;
  std::optional<uint32_t> indices, material, mode;
};
struct MeshOf {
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
struct Material {
  struct Pbr {
    std::array<float, 4> baseColorFactor{1, 1, 1, 1};
    float metallicFactor = 1, roughnessFactor = 1;
  };
  Pbr pbrMetallicRoughness;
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
};
}  // namespace gltf

namespace {

float srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f; }

/// Moved, turned and scaled.
struct Frame {
  Vec3 at{}, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};
  Vec3 along(Vec3 v) const { return x * v.x + y * v.y + z * v.z; }
  Frame operator*(const Frame& o) const { return {at + along(o.at), along(o.x), along(o.y), along(o.z)}; }
  /// Of a normal, which is not scaled as what it stands on.
  Vec3 facing(Vec3 n) const {
    const Vec3 v = cross(y, z) * n.x + cross(z, x) * n.y + cross(x, y) * n.z;
    return length(v) > 0 ? normalized(v) : Vec3{0, 1, 0};
  }
  bool mirrored() const { return dot(cross(x, y), z) < 0; }
};
Frame frameOf(const gltf::Node& n) {
  if (n.matrix) {
    const auto& m = *n.matrix;
    return {{m[12], m[13], m[14]}, {m[0], m[1], m[2]}, {m[4], m[5], m[6]}, {m[8], m[9], m[10]}};
  }
  const auto t = n.translation.value_or(std::array{0.f, 0.f, 0.f}), s = n.scale.value_or(std::array{1.f, 1.f, 1.f});
  const auto r = n.rotation.value_or(std::array{0.f, 0.f, 0.f, 1.f});
  const Quat q = normalized(Quat{r[0], r[1], r[2], r[3]});
  return {{t[0], t[1], t[2]}, q.turn({s[0], 0, 0}), q.turn({0, s[1], 0}), q.turn({0, 0, s[2]})};
}

struct Reader {
  gltf::File file;
  std::vector<char> bytes;

  /// `width` numbers for each, or nothing when it is not all there.
  template <class T, class F>
  bool each(uint32_t accessor, size_t width, F&& f) const {
    if (accessor >= file.accessors.size()) return false;
    const auto& a = file.accessors[accessor];
    if (!a.bufferView || *a.bufferView >= file.bufferViews.size()) return false;
    const auto& v = file.bufferViews[*a.bufferView];
    const size_t one = sizeof(T) * width, stride = v.byteStride.value_or(uint32_t(one));
    if (v.buffer != 0 || stride < one || v.byteOffset > bytes.size() || v.byteLength > bytes.size() - v.byteOffset) return false;
    if (a.count > (1u << 26) || a.byteOffset > v.byteLength || (a.count && a.byteOffset + stride * (a.count - 1) + one > v.byteLength)) return false;
    const char* at = bytes.data() + v.byteOffset + a.byteOffset;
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
void smooth(Mesh& m) {
  std::vector<Vec3> sum(m.vertices.size());
  const auto at = [&](uint32_t i) { const float* p = m.vertices[i].position; return Vec3{p[0], p[1], p[2]}; };
  for (size_t i = 0; i + 2 < m.indices.size(); i += 3) {
    const uint32_t a = m.indices[i], b = m.indices[i + 1], c = m.indices[i + 2];
    const Vec3 n = cross(at(b) - at(a), at(c) - at(a));
    for (const uint32_t k : {a, b, c}) sum[k] = sum[k] + n;
  }
  for (size_t i = 0; i < sum.size(); ++i) {
    const Vec3 n = length(sum[i]) > 0 ? normalized(sum[i]) : Vec3{0, 1, 0};
    m.vertices[i].normal[0] = n.x, m.vertices[i].normal[1] = n.y, m.vertices[i].normal[2] = n.z;
  }
}

}  // namespace

bool readModel(const std::filesystem::path& path, std::vector<ModelNode>& out, std::string& error) {
  const auto fail = [&](const char* why) {
    error = path.string() + ": " + why;
    return false;
  };
  std::ifstream in(path, std::ios::binary);
  const std::vector<char> all(std::istreambuf_iterator<char>(in), {});
  if (!in.good() && all.empty()) return fail("cannot be read");
  const auto word = [&](size_t at) {
    uint32_t w = 0;
    if (at + 4 <= all.size()) std::memcpy(&w, all.data() + at, 4);
    return w;
  };
  if (word(0) != 0x46546c67 || word(4) != 2 || word(16) != 0x4e4f534a) return fail("is no binary glTF 2.0");
  const size_t json = word(12), rest = 20 + json;
  if (rest > all.size()) return fail("ends too soon");
  Reader r;
  if (rest + 8 <= all.size() && word(rest + 4) == 0x004e4942) {
    const size_t n = word(rest);
    if (n > all.size() - rest - 8) return fail("ends too soon");
    r.bytes.assign(all.begin() + ptrdiff_t(rest + 8), all.begin() + ptrdiff_t(rest + 8 + n));
  }
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (glz::read<kLoose>(r.file, std::string(all.data() + 20, json))) return fail("makes no sense");

  const auto& nodes = r.file.nodes;
  std::vector<int> above(nodes.size(), -1);
  for (size_t i = 0; i < nodes.size(); ++i)
    for (const uint32_t c : nodes[i].children) {
      if (c >= nodes.size() || above[c] >= 0 || c == i) return fail("its nodes are no tree");
      above[c] = int(i);
    }
  for (size_t i = 0; i < nodes.size(); ++i) {
    if (!nodes[i].mesh) continue;
    if (*nodes[i].mesh >= r.file.meshes.size()) return fail("a mesh is missing");
    Frame frame = frameOf(nodes[i]);
    size_t deep = 0;
    for (int up = above[i]; up >= 0; up = above[size_t(up)]) {
      if (++deep > nodes.size()) return fail("its nodes are no tree");
      frame = frameOf(nodes[size_t(up)]) * frame;
    }
    for (const auto& p : r.file.meshes[*nodes[i].mesh].primitives) {
      if (p.mode.value_or(4) != 4) continue;
      ModelNode& node = out.emplace_back();
      node.name = nodes[i].name, node.at = frame.at;
      Mesh& m = node.mesh;
      const auto spot = p.attributes.find("POSITION"), facing = p.attributes.find("NORMAL"), uv = p.attributes.find("TEXCOORD_0");
      if (spot == p.attributes.end()) return fail("a mesh has no places");
      if (!r.each<float>(spot->second, 3, [&](const auto& v) {
            const Vec3 at = frame.along({v[0], v[1], v[2]});
            m.vertices.push_back({{at.x, at.y, at.z}, {0, 1, 0}, {0, 0}});
          }))
        return fail("a mesh is not all there");
      if (p.indices) {
        if (!r.indices(*p.indices, m.indices)) return fail("a mesh is not all there");
      } else {
        for (uint32_t k = 0; k < m.vertices.size(); ++k) m.indices.push_back(k);
      }
      if (m.indices.empty() || m.indices.size() % 3 || std::ranges::any_of(m.indices, [&](uint32_t k) { return k >= m.vertices.size(); }))
        return fail("a mesh has no triangles");
      if (frame.mirrored())
        for (size_t k = 0; k < m.indices.size(); k += 3) std::swap(m.indices[k + 1], m.indices[k + 2]);
      size_t n = 0;
      const auto count = m.vertices.size();
      if (facing != p.attributes.end()) {
        if (!r.each<float>(facing->second, 3, [&](const auto& v) {
              const Vec3 f = frame.facing({v[0], v[1], v[2]}) * (frame.mirrored() ? -1.0f : 1.0f);
              if (n < count) m.vertices[n].normal[0] = f.x, m.vertices[n].normal[1] = f.y, m.vertices[n].normal[2] = f.z;
              ++n;
            }) || n != count)
          return fail("a mesh is not all there");
      } else {
        smooth(m);
      }
      n = 0;
      if (uv != p.attributes.end() && uv->second < r.file.accessors.size() && r.file.accessors[uv->second].componentType == 5126)
        r.each<float>(uv->second, 2, [&](const auto& v) {
          if (n < count) m.vertices[n].uv[0] = v[0], m.vertices[n].uv[1] = v[1];
          ++n;
        });
      if (p.material && *p.material < r.file.materials.size()) {
        const auto& pbr = r.file.materials[*p.material].pbrMetallicRoughness;
        node.color = {srgb(pbr.baseColorFactor[0]), srgb(pbr.baseColorFactor[1]), srgb(pbr.baseColorFactor[2])};
        node.metallic = pbr.metallicFactor, node.roughness = std::clamp(pbr.roughnessFactor, 0.04f, 1.0f);
      }
    }
  }
  return !out.empty() || fail("there is nothing in it");
}

}  // namespace forge
