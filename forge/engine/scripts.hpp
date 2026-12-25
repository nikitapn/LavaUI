#pragma once
// The scripts of a project: Swift, built by the app into a library, reached
// through C (ForgeSDK, lava_forge_script.h). They move and paint what is seen
// of a scene and nothing of the world: people walk into a thing where it was
// put, and guests do not see it move.
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "forge/client/view.hpp"
#include "lava_forge_script.h"

namespace forge {

class Arranger;

class ScriptHost {
 public:
  ~ScriptHost() { reset(); }

  /// The same file is not loaded twice. One that will not load leaves what
  /// there was, and throws why. None is ever unloaded: the Swift runtime points
  /// into all that it has seen.
  void load(const std::filesystem::path& library);
  uint32_t version() const { return version_; }
  std::vector<std::string> names() const;
  std::vector<std::string> fields() const { return fields_; }
  /// By node: a script that there is none of, or that refuses its parameters.
  const std::map<int, std::string>& problems() const { return problems_; }

  /// One frame of them all, `time` seconds into the scene. True when what is
  /// wrong with them is something else than before.
  bool frame(Arranger& things, View* view, double time);
  /// The scene is another one, or it is played from its start.
  void reset();

 private:
  /// As it hangs on what it hangs on.
  struct Local {
    Vec3 at{}, scale{1, 1, 1};
    Quat turn{};
    std::array<float, 4> color{1, 1, 1, 1};
    friend bool operator==(const Local&, const Local&) = default;
  };
  struct Node {
    int id = -1, over = -1;  ///< `over` is where that one is in the list
    int parent = -1;
    std::string name;
    EntityId thing;
    Local made, now;
    int by = -1;  ///< whose script had it last
    Item is;
  };
  struct Running {
    Script is;
    void* instance = nullptr;
    /// It has not written yet since it was made anew.
    bool fresh = true;
  };
  struct Texture {
    int owner = -1;
    uint32_t width = 0, height = 0;
    int32_t index = -1;
    bool stale = false;
  };
  struct Place {
    DVec3 at;
    Quat turn;
    Vec3 scale{1, 1, 1};
  };
  static LFScriptNode told(const Local& is);
  static bool heard(const LFScriptNode& from, Local& to);
  static ScriptHost& from(void* context) { return *static_cast<ScriptHost*>(context); }
  LFScriptEngine table();
  Node* find(int id);
  Place placeOf(const Node& node, bool made) const;
  void stop(Running& of);
  template <class F>
  void dropTextures(F&& which);
  std::string write(int node, uint32_t slot, uint32_t width, uint32_t height, const uint8_t* rgba, size_t bytes);

  std::optional<LFScriptLibrary> library_;
  std::map<std::string, uint32_t> known_;
  std::vector<std::string> fields_;
  uint32_t version_ = 0, copies_ = 0;
  std::tuple<uint64_t, uint64_t, int64_t, int64_t, int64_t> stamp_{};

  std::map<int, Running> running_;
  std::map<int, std::string> problems_;
  /// Where the scripts have them, by node. Once the script that had it there is
  /// taken off, it is back where it was put.
  struct Moved {
    Local made, now;
    int by = -1;
  };
  std::map<int, Moved> played_;
  std::map<std::pair<int, uint32_t>, Texture> textures_;
  std::vector<Node> nodes_;
  std::unordered_map<int, int> where_;  ///< of each in the list
  int owner_ = -1;
  double last_ = -1;
  LFRenderer* renderer_ = nullptr;
  bool shown_ = false;
};

}  // namespace forge
