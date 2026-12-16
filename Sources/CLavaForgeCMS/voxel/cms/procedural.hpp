#pragma once

#include "voxel/cms/field_sources.hpp"

#include <memory>

namespace cms {

// Parsing and validation happen once on scene load. Copies of the compiled
// program can outlive the scene while a worker finishes the previous cut.
class ProceduralRecipe {
public:
  static ProceduralRecipe parse(std::string_view bytes);
  static ProceduralRecipe load(const std::string& path);

  bool needsTerrain() const;
  ProceduralSource source(float extent) const;

private:
  struct Program;
  explicit ProceduralRecipe(std::shared_ptr<const Program> program) : program_(std::move(program)) {}
  std::shared_ptr<const Program> program_;
};

} // namespace cms
