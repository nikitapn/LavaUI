#pragma once

#include "voxel/cms/types.hpp"

#include <optional>
#include <string_view>
#include <variant>

namespace cms {

// All callbacks are deterministic concurrent reads in volume-local coordinates.
// Density is negative inside. Its magnitude must conservatively bound distance
// to the surface for both subtree rejection and ray steps.
using MaterialFn = std::function<u8(const vec3&)>;
struct Generator {
  DensityFn density;
  MaterialFn material{};
  double planetRadius = 0; // zero for non-radial fields
  // Optional smooth approximation for Hermite probes only. Topology and
  // picking always use density, which resolves ambiguous signs.
  std::function<float(const vec3&, float)> edgeDensity{};
};

// Hash canonical content, including generation parameters, never the path
// or an in-memory callback. A new interpretation requires a new revision.
using ContentId = std::array<u8, 16>;
ContentId contentId(std::string_view bytes);
constexpr u32 kGeneratorRevision = 1;

struct SourceIdentity {
  std::optional<ContentId> terrain;
  std::optional<ContentId> procedural;
  u32 evaluatorRevision;
  float extent;
  int brickDepth;
  bool operator==(const SourceIdentity&) const = default;
};

struct TerrainSource {
  ContentId id;
  double radius;
  std::function<double(const vec3&)> density;
  MaterialFn material{};
  std::function<double(const vec3&, float)> edgeDensity{};
};

struct TerrainModifier {
  // (position, planet radius, underlying density) -> final density.
  // Keep the channels independent so geometry never forces material I/O.
  std::function<double(const vec3&, double, double)> density;
  std::function<u8(const vec3&, u8)> material{};
  std::optional<ContentId> requiredTerrain{};
};

struct ProceduralSource {
  ContentId id;
  u32 evaluatorRevision;
  std::variant<Generator, TerrainModifier> operation;
};

struct FieldSources {
  std::optional<TerrainSource> terrain;
  std::optional<ProceduralSource> procedural;
  void validate() const;
};

} // namespace cms
