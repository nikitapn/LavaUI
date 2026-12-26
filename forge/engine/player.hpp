#pragma once
// A scene inside of another program's window, such as the lamp of the lock
// screen (LavaBakedScene): seen by one of its cameras, with nobody in it, and
// with a few things that the program can set by name while it goes on.
#include <functional>
#include <memory>
#include <string>

#include "loop.hpp"

namespace forge {

class ScenePlayer {
 public:
  /// Says hello. Null with a reason when the program cannot be reached.
  static std::unique_ptr<ScenePlayer> connect(Loop& loop, const std::string& parts, const std::string& viewport, std::string& error);
  ~ScenePlayer();
  /// Draws until it is over.
  void run(const std::function<bool()>& going);

 private:
  struct Line;
  explicit ScenePlayer(std::unique_ptr<Line> line);
  std::unique_ptr<Line> line_;
};

}  // namespace forge
