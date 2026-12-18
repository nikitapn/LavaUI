#include "voxel/cms/procedural.hpp"
#include "voxel/cms/erosion_noise.hpp"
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

// Optional members are skipped when absent, so adding one leaves the
// canonical form, and the ID, of every existing recipe unchanged.
struct Operation {
  std::string op;
  std::optional<double> radius;
  std::optional<double> orbit;
  std::optional<std::vector<double>> center;
  std::optional<std::string> material;
  std::optional<double> depth;
  std::optional<double> spacing;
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

double smoothstep(double a, double b, double x) {
  const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
  return t * t * (3 - 2 * t);
}

// Level 3 of the planet pipeline (docs/forge-planet-assets.md#level-3-gullies):
// runnels that follow the terrain's stored flow, evaluated on demand.
struct Gullies {
  double depth, spacing; // metres: deepest cut, distance between runnels
  u64 seed;

  // A runnel's wall: the profile below falls by at most 0.65 per radian of
  // phase, and the phase advances 2 pi per spacing across the flow. The
  // phase advances faster where kernels interfere: on uniform flow half
  // of twice this bound already fails the distance test. Three times
  // leaves room for the flow turning, which bends the phase further.
  double steepness(double cut) const { return 1 + 3 * (0.65 * 6.283185307179586) * cut / spacing; }

  // How strongly the ground here gullies: on slopes, below the ridge crest,
  // not in trunk channels whose beds level 2 already shaped, and not on
  // fans and beds where level 2 deposited.
  static double strength(const TerrainFlow& f) {
    if (f.slope <= 0) return 0;
    return smoothstep(0.08, 0.4, f.slope) * smoothstep(20, 200, f.area) * (1 - smoothstep(2e4, 2e5, f.area)) *
           (1 - smoothstep(0.25, 1.5, f.deposit));
  }

  // Runnels: phasor noise (Tricard et al. 2019). Wave kernels on a
  // jittered lattice, one per cubic spacing, each a wave across the flow
  // with a random phase under a compact envelope one spacing wide. The
  // phase of their sum makes stripes along the flow with even contrast,
  // exactly one spacing apart, that bend as the flow turns and fork where
  // the sum vanishes. Only kernels within one spacing contribute, so a
  // turning flow moves nothing far away. 0 to 1, 1 along a runnel's floor,
  // falling smoothly to the rims: about a third of each spacing is cut.
  double pattern(const vec3& p, const vec3& along) const {
    const vec3 up = hlslpp::normalize(p);
    const vec3 across = hlslpp::normalize(hlslpp::cross(up, along));
    const double px = p.x, py = p.y, pz = p.z, ax = across.x, ay = across.y, az = across.z;
    const double omega = 6.283185307179586 / spacing;
    const i64 cx = i64(std::floor(px / spacing)), cy = i64(std::floor(py / spacing)), cz = i64(std::floor(pz / spacing));
    double re = 0, im = 0;
    for (i64 z = cz - 1; z <= cz + 1; ++z)
      for (i64 y = cy - 1; y <= cy + 1; ++y)
        for (i64 x = cx - 1; x <= cx + 1; ++x) {
          using erosion::noise::mix;
          const u64 h = mix(seed ^ mix(u64(x) * 0x9e3779b97f4a7c15ull ^ mix(u64(y) + 0x632be59bd9b4e019ull) ^
                                       mix(u64(z) + 0x85157af5ull)));
          const auto unit = [&](int k) { return double((h >> (16 * k)) & 0xffff) / 65536.0; };
          const double ox = px - (double(x) + unit(0)) * spacing, oy = py - (double(y) + unit(1)) * spacing,
                       oz = pz - (double(z) + unit(2)) * spacing;
          const double r2 = (ox * ox + oy * oy + oz * oz) / (spacing * spacing);
          if (r2 >= 1) continue;
          const double w = (1 - r2) * (1 - r2);
          const double angle = omega * (ox * ax + oy * ay + oz * az) + 6.283185307179586 * unit(3);
          re += w * std::cos(angle);
          im += w * std::sin(angle);
        }
    // Where kernels cancel, the phase is undefined: fade the cut there.
    const double magnitude = std::hypot(re, im);
    const double c = 0.5 * (1 + std::cos(std::atan2(im, re)));
    return c * c * c * smoothstep(0.05, 0.3, magnitude);
  }

  // Carving only removes rock, so air keeps the terrain's density, and rock
  // deeper than the cut moves up by it. Only the band in between reads the
  // flow. Its density is divided by a bound on the cut's own gradient.
  double apply(const vec3& p, double d, float tolerance, const FlowFn& flow) const {
    // An edge probe at a tolerance coarser than the runnels sees none.
    const double fade = tolerance < 0 ? 1 : 1 - smoothstep(spacing / 8, spacing / 2, tolerance);
    const double cut = depth * fade;
    // Density changes by at most one per unit of height, so this band
    // contains every point the cut can reach.
    if (cut <= 0 || d >= 0) return d;
    if (d < -cut) return d + cut;
    const auto f = flow(p, tolerance);
    const double k = f.densityPerHeight;
    const double g = cut * strength(f) * (f.slope > 0 ? pattern(p, f.direction) : 0);
    return (d + k * g) / (1 + k * steepness(cut));
  }
};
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
  bool flat = false; // ground at y = 0, open above, gravity down -y
  std::optional<ContentId> required;
  u32 seed;
  std::vector<std::variant<Galleries, Brush, Gullies>> geometry;
  std::vector<Paint> paint;

  bool followsFlow() const {
    for (const auto& op : geometry)
      if (std::holds_alternative<Gullies>(op)) return true;
    return false;
  }

  double apply(const vec3& p, double radius, double d, float tolerance = -1, const FlowFn* flow = nullptr) const {
    // All operands are conservative distance bounds. Ordered min/max keeps
    // this property even where the recipe cuts through a terrain tile.
    for (const auto& op : geometry) {
      if (const auto* g = std::get_if<Galleries>(&op)) {
        d = planet::galleries(p, radius, d, g->orbit, g->radius, g->phase);
      } else if (const auto* g = std::get_if<Gullies>(&op)) {
        d = g->apply(p, d, tolerance, *flow);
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
  require(doc.base == "planet" || doc.base == "terrain" || doc.base == "flat", "unknown base " + doc.base);
  require(doc.operations.size() <= kMaxOperations, "too many operations");
  uniqueKeys(bytes);

  auto program = std::make_shared<Program>();
  program->seed = doc.seed;
  program->terrain = doc.base == "terrain";
  program->flat = doc.base == "flat";
  if (doc.requiresTerrain) {
    require(program->terrain, "requiresTerrain needs a terrain base");
    program->required = terrainId(*doc.requiresTerrain);
    for (char& c : *doc.requiresTerrain) if (c >= 'A' && c <= 'F') c += 'a' - 'A';
  }
  require(!program->terrain || !doc.operations.empty(), "empty terrain modifier");
  for (auto& op : doc.operations) {
    if (op.op == "gullies") {
      require(program->terrain, "gullies need a terrain base");
      require(op.depth && *op.depth > 0 && *op.depth <= 16 && op.spacing && *op.spacing >= 0.5 &&
              *op.spacing <= 256 && !op.radius && !op.orbit && !op.center && !op.material,
              "gullies take depth in (0, 16] and spacing in [0.5, 256] metres");
      program->geometry.emplace_back(Gullies{*op.depth, *op.spacing, erosion::noise::mix(doc.seed + 0x67756c6c)});
      continue;
    }
    require(op.radius && *op.radius > 0 && *op.radius <= 1e9 && !op.depth && !op.spacing, "invalid radius");
    if (op.op == "galleries") {
      require(!program->flat, "galleries orbit a planet, not a flat base");
      require(op.orbit && *op.orbit > 0 && *op.orbit <= 1.5 && *op.radius <= 1 &&
              !op.center && !op.material, "invalid galleries parameters");
      // A phase shift changes placement without increasing the slope bound.
      const u32 phase = doc.seed * 0x9e3779b9u;
      program->geometry.emplace_back(Galleries{*op.orbit, *op.radius, phase * (6.283185307179586 / 4294967296.0)});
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
    Sphere sphere{c[0], c[1], c[2], *op.radius};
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
    if (code->followsFlow())
      modifier.flowDensity = [code](const vec3& p, double r, double d, float tolerance, const FlowFn& flow) {
        return code->apply(p, r, d, tolerance, &flow);
      };
    else if (!code->geometry.empty())
      modifier.density = [code](const vec3& p, double r, double d) { return code->apply(p, r, d); };
    if (!code->paint.empty())
      modifier.material = [code](const vec3& p, u8 base) { return code->material(p, base); };
    return {code->id, kGeneratorRevision, std::move(modifier)};
  }
  if (code->flat) {
    // Rock below y = 0: the distance to the plane, a Lipschitz-1 bound
    // like the brushes. No planet radius, so water falls down -y.
    Generator base;
    base.density = [code](const vec3& p) { return float(code->apply(p, 0, double(p.y))); };
    if (!code->paint.empty())
      base.material = [code](const vec3& p) { return code->material(p, LF_CMS_MAT_AUTO); };
    return {code->id, kGeneratorRevision, std::move(base)};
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
