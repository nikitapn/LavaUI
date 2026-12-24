#pragma once
// The app's end of the line (idl/forge.npidl): it starts the engine with the
// reference of its viewport, gets the frames, and asks for things.
#include <memory>
#include <string>

#include "engine.hpp"
#include "loop.hpp"

namespace nprpc {
class Rpc;
}

namespace forge {

class Editor {
 public:
  /// Says hello. Null with a reason when the app cannot be reached.
  static std::unique_ptr<Editor> connect(Loop& loop, Engine& engine, const std::string& viewport, std::string& error);
  ~Editor();
  nprpc::Rpc& rpc();

 private:
  struct Line;
  explicit Editor(std::unique_ptr<Line> line);
  std::unique_ptr<Line> line_;
};

}  // namespace forge
