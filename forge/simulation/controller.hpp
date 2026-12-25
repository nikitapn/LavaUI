#pragma once
// A controller: a program somebody wrote in Structured Text (IEC 61131-3),
// compiled apart by `stc`, and run ten times a second by a small machine that
// has only so many steps for it. It reaches nothing but what it is handed.
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "forge/model.hpp"

namespace forge {

/// What controllers publish, looked up as a program names it in
/// REMOTE('...'): `5:4.ch1` for one of them, or `ch1` for whichever sends on it.
class Signals {
 public:
  struct Value {
    bool real = false;
    float number = 0;
    friend bool operator==(const Value&, const Value&) = default;
  };
  struct Signal {
    Value value;
    /// Its sender runs and has power. What one that does not sent last is still
    /// there, and not to be trusted.
    bool online = false;
  };
  /// Under each of its names. Where two share a name the one that is online has
  /// it, or else the first.
  void add(const std::set<std::string>& names, bool online, const std::map<int32_t, Value>& channels);
  const Signal* find(const std::string& path) const;

 private:
  std::map<std::string, Signal> all_;
};

/// What a program can ask of the world and do to it. Machines go by number.
struct Hardware {
  virtual ~Hardware() = default;
  virtual uint32_t milliseconds() const = 0;
  virtual float made() const = 0;
  virtual float used() const = 0;
  virtual MachineState turbine(int32_t number) const = 0;
  virtual MachineState gate(int32_t number) const = 0;
  virtual void setGate(int32_t number, float open) = 0;
  virtual void setTurbine(int32_t number, bool on) = 0;
  virtual void setPump(int32_t number, bool on) = 0;
  /// How full it is, 0 to 1.
  virtual float tank(int32_t number) const = 0;
  /// The water at a float, m.
  virtual float depth(int32_t number) const = 0;
  virtual const Signals& signals() const = 0;
};

class Controller {
 public:
  Controller();
  ~Controller();
  Controller(Controller&&) noexcept;
  Controller& operator=(Controller&&) noexcept;

  std::string name;
  /// What it runs, why it does not, and what it has printed.
  const ProgramState& state() const { return state_; }
  /// Compiles it, on another thread, and runs it from a later scan on.
  void run(std::string source);
  /// Goes on with the one it has.
  bool resume();
  void stop();
  /// What it has printed.
  void wipe() { state_.console.clear(); }
  /// Whether one runs that is ready to.
  bool ready();
  void scan(Hardware& hardware);
  const std::map<int32_t, Signals::Value>& published() const { return published_; }

  /// All there is to it, to go on after a save.
  struct Kept {
    std::string source;
    bool running = false;
    std::vector<uint8_t> image{};
    std::vector<uint32_t> memory{};
    struct Channel {
      int32_t number = 0;
      bool real = false;
      float value = 0;
    };
    std::vector<Channel> published{};
    std::vector<std::string> console{};
    uint64_t scans = 0;
  };
  Kept keep() const;
  bool restore(const Kept& kept);

 private:
  struct Machine;
  struct Compiled {
    std::vector<uint8_t> image;
    std::string error;
  };
  static Compiled compile(const std::string& source);
  std::string load(std::vector<uint8_t> image);
  void broken(std::string why);
  void print(std::string line);

  ProgramState state_;
  std::map<int32_t, Signals::Value> published_;
  std::unique_ptr<Machine> machine_;
  /// On a thread of its own, which may outlast who asked for it.
  struct Job {
    std::atomic<bool> done = false;
    Compiled made;
  };
  std::shared_ptr<Job> job_;
};

}  // namespace forge
