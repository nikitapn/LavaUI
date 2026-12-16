#include "voxel/cms/field.hpp"

#include <xxhash.h>
#include <stdexcept>

namespace cms {

ContentId contentId(std::string_view bytes) {
  // Use the same byte order as xxhsum on every host.
  XXH128_canonical_t id;
  XXH128_canonicalFromHash(&id, XXH3_128bits(bytes.data(), bytes.size()));
  return std::to_array(id.digest);
}

namespace {

Generator compose(FieldSources sources) {
  auto& terrain = sources.terrain;
  auto& recipe = sources.procedural;
  if (recipe) {
    if (auto* base = std::get_if<Generator>(&recipe->operation)) {
      if (terrain) throw std::invalid_argument("two voxel base fields");
      return std::move(*base);
    }
  }
  if (!terrain || !terrain->density) throw std::invalid_argument("missing voxel terrain");
  const double radius = terrain->radius;
  if (!std::isfinite(radius) || radius <= 0) throw std::invalid_argument("invalid terrain radius");

  auto* modifier = recipe ? &std::get<TerrainModifier>(recipe->operation) : nullptr;
  if (modifier) {
    if (modifier->requiredTerrain && *modifier->requiredTerrain != terrain->id)
      throw std::invalid_argument("recipe requires a different terrain");
    if (!modifier->density && !modifier->material)
      throw std::invalid_argument("empty terrain modifier");
  }

  Generator result;
  result.planetRadius = radius;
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

void BrickField::generate(FieldSources sources, float extent, int maxDepth) {
  SourceIdentity id{};
  if (sources.terrain) id.terrain = sources.terrain->id;
  if (sources.procedural) {
    id.procedural = sources.procedural->id;
    id.evaluatorRevision = sources.procedural->evaluatorRevision;
    if (!id.evaluatorRevision) throw std::invalid_argument("missing voxel evaluator revision");
  }
  generate(compose(std::move(sources)), extent, maxDepth);
  id.extent = extent_;
  id.brickDepth = brickDepth_;
  identity_ = id;
}

void BrickField::generate(Scene scene, float extent, int maxDepth) {
  if (scene >= Scene::Count) throw std::invalid_argument("invalid voxel scene");
  Generator base{sceneFunction(scene, extent)};
  if (scene == Scene::Planet) base.planetRadius = planet::radius(extent);
  ProceduralSource preset{contentId(sceneName(scene)), kGeneratorRevision, std::move(base)};
  generate(FieldSources{std::nullopt, std::move(preset)}, extent, maxDepth);
  scene_ = scene;
}

} // namespace cms
