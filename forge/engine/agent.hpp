#pragma once
// Somebody who asks by text: a line of JSON in, a line of JSON out, over TCP
// on this machine only. It walks, carries, ticks and takes pictures, for
// scripts and agents (tools/lava_forge_mcp.py) and for our own checks.
#include <poll.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "engine.hpp"

namespace forge {

class Agent {
 public:
  /// Null, with a reason, when somebody else has the port: another engine.
  static std::unique_ptr<Agent> listen(Engine& engine, uint16_t port, std::string& error);
  ~Agent();
  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  /// Where the files are that others' worlds are made of.
  void setContent(std::vector<std::filesystem::path> folders) { content_ = std::move(folders); }

  /// To be waited for, on the engine's thread.
  void watch(std::vector<pollfd>& into) const;
  /// Reads, does what it was asked and answers. Never waits for anybody.
  void serve();

  /// The answer to one line. Later, when what was asked takes its time.
  using Answer = std::function<void(std::string)>;
  void handle(const std::string& line, Answer answer);

 private:
  Agent(Engine& engine, int listener) : engine_(engine), listener_(listener) {}
  struct Peer {
    int fd = -1;
    std::string in, out;
    /// Its last line is not answered yet.
    int owed = 0;
    bool over = false;
    ~Peer();
  };
  Engine& engine_;
  int listener_;
  std::vector<std::filesystem::path> content_;
  std::vector<std::shared_ptr<Peer>> peers_;
};

}  // namespace forge
