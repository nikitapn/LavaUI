#include "voxel/cms/field.hpp"

#include <algorithm>
#include <xxhash.h>
#include <stdexcept>

namespace cms {

ContentId contentId(std::string_view bytes) {
  // Use the same byte order as xxhsum on every host.
  XXH128_canonical_t id;
  XXH128_canonicalFromHash(&id, XXH3_128bits(bytes.data(), bytes.size()));
  return std::to_array(id.digest);
}

void FieldSources::validate() const {
  if (procedural) {
    if (!procedural->evaluatorRevision) throw std::invalid_argument("missing voxel evaluator revision");
    if (auto* base = std::get_if<Generator>(&procedural->operation)) {
      if (terrain) throw std::invalid_argument("two voxel base fields");
      if (!base->density) throw std::invalid_argument("missing voxel generator");
      return;
    }
    const auto& modifier = std::get<TerrainModifier>(procedural->operation);
    if (!terrain) throw std::invalid_argument("recipe requires a separate terrain");
    if (modifier.requiredTerrain && *modifier.requiredTerrain != terrain->id)
      throw std::invalid_argument("recipe requires a different terrain");
    if (!modifier.density && !modifier.material)
      throw std::invalid_argument("empty terrain modifier");
  }
  if (!terrain || !terrain->density) throw std::invalid_argument("missing voxel terrain");
  if (!std::isfinite(terrain->radius) || terrain->radius <= 0)
    throw std::invalid_argument("invalid terrain radius");
}

namespace {

Generator compose(FieldSources sources) {
  sources.validate();
  auto& terrain = sources.terrain;
  auto& recipe = sources.procedural;
  if (!terrain) return std::move(std::get<Generator>(recipe->operation));
  const double radius = terrain->radius;
  auto* modifier = recipe ? &std::get<TerrainModifier>(recipe->operation) : nullptr;

  Generator result;
  result.planetRadius = radius;
  if (terrain->edgeDensity && modifier && modifier->density) {
    result.edgeDensity = [base = std::move(terrain->edgeDensity), apply = modifier->density, radius]
        (const vec3& p, float error) { return float(apply(p, radius, base(p, error))); };
  } else if (terrain->edgeDensity) {
    result.edgeDensity = std::move(terrain->edgeDensity);
  }
  if (modifier && modifier->density) {
    result.density = [base = std::move(terrain->density), apply = std::move(modifier->density), radius]
        (const vec3& p) { return float(apply(p, radius, base(p))); };
  } else {
    result.density = std::move(terrain->density);
  }
  if (modifier && modifier->material) {
    result.material = [base = std::move(terrain->material), apply = std::move(modifier->material)]
        (const vec3& p) { return apply(p, base ? base(p) : 0); };
  } else {
    result.material = std::move(terrain->material);
  }
  return result;
}

} // namespace

SourceIdentity sourceIdentity(const FieldSources& sources, float extent, int maxDepth) {
  SourceIdentity id{};
  if (sources.terrain) id.terrain = sources.terrain->id;
  if (sources.procedural) {
    id.procedural = sources.procedural->id;
    id.evaluatorRevision = sources.procedural->evaluatorRevision;
  }
  id.extent = extent;
  id.brickDepth = std::clamp(maxDepth, 0, kMaxBrickDepth);
  return id;
}

// The built-in presets use their canonical scene name as recipe content.
SourceIdentity sceneIdentity(Scene scene, float extent, int maxDepth) {
  SourceIdentity id{std::nullopt, contentId(sceneName(scene)), kGeneratorRevision, extent,
                    std::clamp(maxDepth, 0, kMaxBrickDepth)};
  return id;
}

std::optional<Scene> builtinScene(const SourceIdentity& id) {
  if (id.terrain || !id.procedural || id.evaluatorRevision != kGeneratorRevision) return std::nullopt;
  for (u32 s = 0; s < u32(Scene::Count); ++s)
    if (contentId(sceneName(Scene(s))) == *id.procedural) return Scene(s);
  return std::nullopt;
}

void BrickField::generate(FieldSources sources, float extent, int maxDepth) {
  const auto id = cms::sourceIdentity(sources, extent, maxDepth);
  generate(compose(std::move(sources)), extent, maxDepth);
  identity_ = id;
}

void BrickField::generate(Scene scene, float extent, int maxDepth) {
  if (scene >= Scene::Count) throw std::invalid_argument("invalid voxel scene");
  Generator base{sceneFunction(scene, extent)};
  if (scene == Scene::Planet) base.planetRadius = planet::radius(extent);
  ProceduralSource preset{contentId(sceneName(scene)), kGeneratorRevision, std::move(base)};
  generate(FieldSources{std::nullopt, std::move(preset)}, extent, maxDepth);
}

} // namespace cms
