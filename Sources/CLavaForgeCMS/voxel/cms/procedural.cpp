#include "voxel/cms/procedural.hpp"
#include "lava_forge_cms.h"

#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <charconv>
#include <fstream>
#include <vector>

namespace cms {
namespace recipe {

constexpr size_t kMaxBytes = 64 * 1024;
constexpr size_t kMaxOperations = 64;
constexpr u32 kRecipeVersion = 1;

void require(bool ok, const std::string& message) {
  if (!ok) throw std::invalid_argument("procedural: " + message);
}

struct Operation {
  std::string op;
  double radius;
  std::optional<double> orbit;
  std::optional<std::vector<double>> center;
  std::optional<std::string> material;
};

struct Document {
  u32 version, evaluator, seed;
  std::string base;
  std::optional<std::string> requiresTerrain;
  std::vector<Operation> operations;
};

struct Strict : glz::opts {
  bool validate_trailing_whitespace = true;
  bool validate_skipped = true;
  constexpr Strict() {
    null_terminated = false;
    error_on_missing_keys = true;
  }
};

template<class T>
T decode(std::string_view bytes) {
  T value{};
  if (auto error = glz::read<Strict{}>(value, bytes))
    throw std::invalid_argument("procedural: " + glz::format_error(error, bytes));
  return value;
}

// A repeated key could silently replace an operation or a terrain binding.
// Glaze preserves all object members when reading into a sequence of pairs.
void uniqueKeys(std::string_view bytes) {
  using Members = std::vector<std::pair<std::string, glz::raw_json_view>>;
  const auto members = decode<Members>(bytes);
  for (size_t i = 0; i < members.size(); ++i) {
    const auto& [key, value] = members[i];
    for (size_t j = 0; j < i; ++j)
      require(key != members[j].first, "duplicate key " + key);
    if (key == "operations")
      for (const auto& op : decode<std::vector<glz::raw_json_view>>(value.str))
        uniqueKeys(op.str);
  }
}

ContentId terrainId(const std::string& hex) {
  ContentId id;
  require(hex.size() == 2 * id.size(), "expected 32 hex digits for requiresTerrain");
  for (size_t i = 0; i < id.size(); ++i) {
    const char* first = hex.data() + 2*i;
    auto [end, error] = std::from_chars(first, first + 2, id[i], 16);
    require(error == std::errc{} && end == first + 2, "invalid terrain ID");
  }
  return id;
}

struct Galleries { double orbit, radius, phase; };
struct Sphere {
  double x, y, z, radius;
  double distance(const vec3& p) const {
    const double a = double(p.x) - x, b = double(p.y) - y, c = double(p.z) - z;
    return std::sqrt(a*a + b*b + c*c) - radius;
  }
};
struct Brush { Sphere sphere; bool fill; };
struct Paint { Sphere sphere; u8 material; };

u8 materialId(const std::string& name) {
  if (name == "auto") return LF_CMS_MAT_AUTO;
  if (name == "rock") return LF_CMS_MAT_ROCK;
  if (name == "dirt") return LF_CMS_MAT_DIRT;
  if (name == "snow") return LF_CMS_MAT_SNOW;
  if (name == "ice") return LF_CMS_MAT_ICE;
  throw std::invalid_argument("procedural: unknown material " + name);
}

} // namespace recipe

using namespace recipe;

struct ProceduralRecipe::Program {
  ContentId id;
  bool terrain;
  std::optional<ContentId> required;
  u32 seed;
  std::vector<std::variant<Galleries, Brush>> geometry;
  std::vector<Paint> paint;

  double apply(const vec3& p, double radius, double d) const {
    // All operands are conservative distance bounds. Ordered min/max keeps
    // this property even where the recipe cuts through a terrain tile.
    for (const auto& op : geometry) {
      if (const auto* g = std::get_if<Galleries>(&op)) {
        d = planet::galleries(p, radius, d, g->orbit, g->radius, g->phase);
      } else {
        const auto& b = std::get<Brush>(op);
        const double brush = b.sphere.distance(p);
        d = b.fill ? std::min(d, brush) : std::max(d, -brush);
      }
    }
    return d;
  }

  u8 material(const vec3& p, u8 base) const {
    for (const auto& op : paint)
      if (op.sphere.distance(p) <= 0) base = op.material;
    return base;
  }
};

ProceduralRecipe ProceduralRecipe::load(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) throw std::runtime_error("cannot open procedural recipe " + path);
  std::string bytes(kMaxBytes + 1, '\0');
  file.read(bytes.data(), bytes.size());
  if (file.bad() || (!file.eof() && file.fail())) throw std::runtime_error("cannot read recipe " + path);
  bytes.resize(file.gcount());
  return parse(bytes);
}

ProceduralRecipe ProceduralRecipe::parse(std::string_view bytes) {
  require(bytes.size() <= kMaxBytes && bytes.find('\0') == bytes.npos, "invalid or oversized recipe");
  auto doc = decode<Document>(bytes);
  require(doc.version == kRecipeVersion, "unsupported format version");
  require(doc.evaluator == kGeneratorRevision, "unsupported evaluator revision");
  require(doc.base == "planet" || doc.base == "terrain", "unknown base " + doc.base);
  require(doc.operations.size() <= kMaxOperations, "too many operations");
  uniqueKeys(bytes);

  auto program = std::make_shared<Program>();
  program->seed = doc.seed;
  program->terrain = doc.base == "terrain";
  if (doc.requiresTerrain) {
    require(program->terrain, "requiresTerrain needs a terrain base");
    program->required = terrainId(*doc.requiresTerrain);
    for (char& c : *doc.requiresTerrain) if (c >= 'A' && c <= 'F') c += 'a' - 'A';
  }
  require(!program->terrain || !doc.operations.empty(), "empty terrain modifier");
  for (auto& op : doc.operations) {
    require(op.radius > 0 && op.radius <= 1e9, "invalid radius");
    if (op.op == "galleries") {
      require(op.orbit && *op.orbit > 0 && *op.orbit <= 1.5 && op.radius <= 1 &&
              !op.center && !op.material, "invalid galleries parameters");
      // A phase shift changes placement without increasing the slope bound.
      const u32 phase = doc.seed * 0x9e3779b9u;
      program->geometry.emplace_back(Galleries{*op.orbit, op.radius, phase * (6.283185307179586 / 4294967296.0)});
      continue;
    }
    require(op.op == "carve" || op.op == "fill" || op.op == "paint", "unknown operation " + op.op);
    require(!op.orbit && op.center && op.center->size() == 3, "expected three center coordinates");
    require(op.material.has_value() == (op.op == "paint"), "only paint requires a material");
    auto& c = *op.center;
    for (double& x : c) {
      require(std::abs(x) <= 1e9, "coordinate out of range");
      if (x == 0) x = 0; // Canonicalise negative zero.
    }
    Sphere sphere{c[0], c[1], c[2], op.radius};
    if (op.material)
      program->paint.push_back({sphere, materialId(*op.material)});
    else
      program->geometry.emplace_back(Brush{sphere, op.op == "fill"});
  }
  // Hash the typed document in schema order. Whitespace and input key
  // order disappear while operation order and all parameters survive.
  auto canonical = glz::write_json(doc);
  require(bool(canonical), "cannot encode recipe identity");
  program->id = contentId(*canonical);
  return ProceduralRecipe(std::move(program));
}

bool ProceduralRecipe::needsTerrain() const { return program_->terrain; }

ProceduralSource ProceduralRecipe::source(float extent) const {
  const auto& code = program_;
  if (code->terrain) {
    TerrainModifier modifier;
    modifier.requiredTerrain = code->required;
    if (!code->geometry.empty())
      modifier.density = [code](const vec3& p, double r, double d) { return code->apply(p, r, d); };
    if (!code->paint.empty())
      modifier.material = [code](const vec3& p, u8 base) { return code->material(p, base); };
    return {code->id, kGeneratorRevision, std::move(modifier)};
  }
  const double r = planet::radius(extent);
  Generator base;
  base.planetRadius = r;
  base.density = [code, r](const vec3& p) {
    return float(code->apply(p, r, planet::rock(p, r, code->seed)));
  };
  if (!code->paint.empty())
    base.material = [code](const vec3& p) { return code->material(p, LF_CMS_MAT_AUTO); };
  return {code->id, kGeneratorRevision, std::move(base)};
}

} // namespace cms
