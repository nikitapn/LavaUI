#include "controller.hpp"

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#include "stvm/stvm.h"

extern char** environ;

namespace forge {

namespace {
/// So many steps to a scan: a program that never ends is stopped, and holds up
/// nobody.
constexpr uint64_t kSteps = 50'000;
constexpr size_t kLines = 64;
/// So many compilers at once. The others wait their turn.
constexpr int kAtOnce = 3;
std::atomic<int> compiling = 0;
/// Nothing anybody writes takes the compiler so long, s.
constexpr int kCompileSeconds = 20;

std::filesystem::path compiler() {
  std::error_code none;
  if (const char* told = std::getenv("LAVA_STC_PATH")) return told;
  // Beside the program when it is installed, or where it is built.
  const auto beside = std::filesystem::read_symlink("/proc/self/exe", none).parent_path() / "stc";
  return std::filesystem::exists(beside, none) ? beside : std::filesystem::path(FORGE_STC);
}
std::string readAll(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return std::move(text).str();
}
}  // namespace

void Signals::add(const std::set<std::string>& names, bool online, const std::map<int32_t, Value>& channels) {
  for (const auto& [channel, value] : channels) {
    const std::string bare = "ch" + std::to_string(channel);
    const auto put = [&](const std::string& path) {
      const auto [it, fresh] = all_.try_emplace(path, Signal{value, online});
      if (!fresh && !it->second.online && online) it->second = {value, online};
    };
    for (const std::string& name : names)
      if (!name.empty()) put(name + "." + bare);
    put(bare);
  }
}
const Signals::Signal* Signals::find(const std::string& path) const {
  const auto it = all_.find(path);
  return it == all_.end() ? nullptr : &it->second;
}

struct Controller::Machine {
  std::vector<uint8_t> image;
  std::array<stvm_word_t, 256> stack{};
  std::array<stvm_word_t, 1024> locals{};
  std::array<stvm_frame_t, 64> frames{};
  std::array<stvm_word_t, 512> globals{};
  stvm_module_t module{};
  stvm_vm_t vm{};
  // Of the scan that goes on.
  Controller* owner = nullptr;
  Hardware* hardware = nullptr;

  static int call(void* user, uint8_t number, stvm_word_t* stack, uint16_t* used);
};

Controller::Controller() = default;
Controller::~Controller() = default;
Controller::Controller(Controller&&) noexcept = default;
Controller& Controller::operator=(Controller&&) noexcept = default;

Controller::Compiled Controller::compile(const std::string& source) {
  std::string folder = (std::filesystem::temp_directory_path() / "forge-program-XXXXXX").string();
  if (!::mkdtemp(folder.data())) return {{}, "there is no room for the program"};
  const std::filesystem::path in = folder, text = in / "program.st", made = in / "program.stvm", said = in / "said";
  std::ofstream(text, std::ios::binary) << source;
  const std::string tool = compiler().string();
  std::array<std::string, 5> words{tool, "-O2", text.string(), "-o", made.string()};
  std::array<char*, 6> args{};
  for (size_t i = 0; i < words.size(); ++i) args[i] = words[i].data();
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&files, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&files, 2, said.c_str(), O_WRONLY | O_CREAT, 0600);
  pid_t pid = 0;
  const int wrong = posix_spawn(&pid, tool.c_str(), &files, nullptr, args.data(), environ);
  posix_spawn_file_actions_destroy(&files);
  Compiled out;
  if (wrong) {
    out.error = "there is no compiler at " + tool;
  } else {
    // Guests write programs too: what one of them does to the compiler stays
    // with the compiler.
    const auto atMost = [pid](auto what, rlim_t n) {
      const rlimit limit{n, n};
      ::prlimit(pid, what, &limit, nullptr);
    };
    atMost(RLIMIT_AS, rlim_t(2) << 30), atMost(RLIMIT_CPU, kCompileSeconds), atMost(RLIMIT_FSIZE, rlim_t(16) << 20), atMost(RLIMIT_CORE, 0);
    int status = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(kCompileSeconds);
    while (::waitpid(pid, &status, WNOHANG) == 0) {
      if (std::chrono::steady_clock::now() > until) {
        ::kill(pid, SIGKILL), ::waitpid(pid, &status, 0);
        out.error = "it took too long to compile";
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (out.error.empty() && (!WIFEXITED(status) || WEXITSTATUS(status))) {
      out.error = readAll(said).substr(0, 4000);
      // By the name it has for who wrote it.
      for (size_t at; (at = out.error.find(text.string())) != std::string::npos;) out.error.replace(at, text.string().size(), "program.st");
      while (!out.error.empty() && std::isspace(uint8_t(out.error.back()))) out.error.pop_back();
      if (out.error.empty()) out.error = "it cannot be compiled";
    }
    if (out.error.empty()) {
      const std::string bytes = readAll(made);
      out.image.assign(bytes.begin(), bytes.end());
    }
  }
  std::error_code ignored;
  std::filesystem::remove_all(in, ignored);
  return out;
}

void Controller::run(std::string source) {
  state_.source = std::move(source);
  state_.is = ProgramState::Is::Compiling;
  state_.why.clear();
  job_.reset();  // of what it was before
}

bool Controller::resume() {
  if (state_.is == ProgramState::Is::Compiling || state_.is == ProgramState::Is::Running) return true;
  if (state_.source.empty()) return false;
  if (!machine_ || state_.is == ProgramState::Is::Broken) run(state_.source);
  else state_.is = ProgramState::Is::Running;
  return true;
}

void Controller::stop() {
  if (state_.is == ProgramState::Is::Compiling) machine_.reset();
  job_.reset();
  if (state_.is != ProgramState::Is::Empty) state_.is = ProgramState::Is::Stopped;
}

void Controller::broken(std::string why) {
  state_.is = ProgramState::Is::Broken;
  state_.why = std::move(why);
}

void Controller::print(std::string line) {
  state_.console.push_back(std::move(line));
  if (state_.console.size() > kLines) state_.console.erase(state_.console.begin());
}

std::string Controller::load(std::vector<uint8_t> image) {
  auto m = std::make_unique<Machine>();
  m->image = std::move(image);
  if (const auto s = stvm_module_load(&m->module, m->image.data(), m->image.size()); s != STVM_OK) return stvm_status_str(s);
  const auto s = stvm_init(&m->vm, &m->module, m->stack.data(), uint16_t(m->stack.size()), m->locals.data(), uint16_t(m->locals.size()), m->frames.data(),
                           uint16_t(m->frames.size()), m->globals.data(), uint16_t(m->globals.size()));
  if (s != STVM_OK) return stvm_status_str(s);
  machine_ = std::move(m);
  return {};
}

bool Controller::ready() {
  if (state_.is == ProgramState::Is::Compiling && !job_ && compiling < kAtOnce) {
    ++compiling;
    job_ = std::make_shared<Job>();
    std::thread([job = job_, text = state_.source] {
      job->made = compile(text);
      job->done = true;
      --compiling;
    }).detach();
  }
  if (job_ && job_->done) {
    Compiled made = std::move(job_->made);
    job_.reset();
    state_.scans = 0, state_.console.clear(), published_.clear();
    if (made.error.empty()) made.error = load(std::move(made.image));
    if (made.error.empty()) state_.is = ProgramState::Is::Running;
    else broken(std::move(made.error));
  }
  return state_.is == ProgramState::Is::Running && machine_;
}

int Controller::Machine::call(void* user, uint8_t number, stvm_word_t* stack, uint16_t* used) {
  auto& self = *static_cast<Machine*>(user);
  Hardware& world = *self.hardware;
  const auto needs = [&](uint16_t n) { return *used >= n; };
  const auto pop = [&] { return stack[--*used]; };
  const auto give = [&](auto value) {
    stvm_word_t w{};
    if constexpr (std::is_same_v<decltype(value), float>) w.f = value;
    else w.i = int32_t(value);
    stack[(*used)++] = w;
    return 0;
  };
  char text[48];
  switch (stvm_syscall_t(number)) {
    case STVM_SYS_PRINT_INT: return needs(1) ? self.owner->print(std::to_string(pop().i)), 0 : 1;
    case STVM_SYS_PRINT_REAL:
      if (!needs(1)) return 1;
      std::snprintf(text, sizeof text, "%.3f", double(pop().f));
      return self.owner->print(text), 0;
    case STVM_SYS_PRINT_BOOL: return needs(1) ? self.owner->print(pop().i ? "TRUE" : "FALSE"), 0 : 1;
    case STVM_SYS_TICKS_MS: return give(world.milliseconds());
    case STVM_SYS_POWER_MADE: return give(world.made());
    case STVM_SYS_POWER_USED: return give(world.used());
    case STVM_SYS_TURBINE_FLOW: return needs(1) ? give(world.turbine(pop().i).flow) : 1;
    case STVM_SYS_TURBINE_HEAD: return needs(1) ? give(world.turbine(pop().i).head) : 1;
    case STVM_SYS_GATE_OPEN: return needs(1) ? give(world.gate(pop().i).open) : 1;
    case STVM_SYS_SET_GATE: {
      if (!needs(2)) return 1;
      const float open = pop().f;
      const int32_t which = pop().i;
      return world.setGate(which, open), 0;
    }
    case STVM_SYS_TANK_LEVEL: return needs(1) ? give(world.tank(pop().i)) : 1;
    case STVM_SYS_WATER_DEPTH: return needs(1) ? give(world.depth(pop().i)) : 1;
    case STVM_SYS_SET_TURBINE:
    case STVM_SYS_SET_PUMP: {
      if (!needs(2)) return 1;
      const bool on = pop().i != 0;
      const int32_t which = pop().i;
      return number == STVM_SYS_SET_PUMP ? world.setPump(which, on) : world.setTurbine(which, on), 0;
    }
    case STVM_SYS_PUBLISH_REAL:
    case STVM_SYS_PUBLISH_BOOL: {
      if (!needs(2)) return 1;
      const bool real = number == STVM_SYS_PUBLISH_REAL;
      const stvm_word_t value = pop();
      const int32_t channel = pop().i;
      // Nobody has more to say than this.
      auto& all = self.owner->published_;
      if (all.size() >= 256 && !all.contains(channel)) return 1;
      const float is = real ? value.f : float(value.i != 0);
      all[channel] = {real, std::isfinite(is) ? is : 0};
      return 0;
    }
    default: return 1;
  }
}

void Controller::scan(Hardware& hardware) {
  Machine& m = *machine_;
  for (uint16_t t = 0; m.module.header && t < m.module.header->num_tags; ++t) {
    const char* path = stvm_tag_value_path(&m.module, t);
    if (!path || m.module.tags[t].value_global >= m.globals.size()) continue;
    const Signals::Signal* signal = hardware.signals().find(path);
    // Its sender is gone, or never was: the value stays as it is, but a program
    // must not go on taking it for good.
    stvm_word_t word = m.vm.globals[m.module.tags[t].value_global];
    if (signal && signal->value.real) word.f = signal->value.number;
    else if (signal) word.i = signal->value.number != 0;
    stvm_tag_write(&m.vm, t, word, uint32_t(signal && signal->online ? STVM_Q_GOOD : STVM_Q_BAD_NO_COMMUNICATION));
  }
  m.owner = this, m.hardware = &hardware;
  m.vm.user = &m, m.vm.syscall = &Machine::call;
  m.vm.steps = 0, m.vm.step_limit = kSteps;
  // What one broken off left behind is not in the way of the next.
  m.vm.sp = 0, m.vm.fp = 0, m.vm.locals_top = 0;
  const stvm_status_t s = stvm_run_entry(&m.vm);
  m.hardware = nullptr;
  if (s == STVM_OK || s == STVM_HALTED) ++state_.scans;
  else broken(stvm_status_str(s));
}

Controller::Kept Controller::keep() const {
  using Is = ProgramState::Is;
  Kept out{state_.source, state_.is == Is::Running || state_.is == Is::Compiling, {}, {}, {}, state_.console, state_.scans};
  for (const auto& [n, v] : published_) out.published.push_back({n, v.real, v.number});
  if (state_.is != Is::Compiling && state_.is != Is::Broken && machine_) {
    out.image = machine_->image;
    for (const stvm_word_t w : machine_->globals) out.memory.push_back(w.u);
  }
  return out;
}

bool Controller::restore(const Kept& kept) {
  state_ = {}, published_.clear();
  if (kept.source.empty()) return true;
  if (kept.image.empty()) {
    state_.source = kept.source, state_.is = ProgramState::Is::Stopped;
    if (kept.running) run(kept.source);
    return true;
  }
  if (!load(kept.image).empty() || kept.memory.size() != machine_->globals.size()) return false;
  for (size_t i = 0; i < kept.memory.size(); ++i) machine_->globals[i].u = kept.memory[i];
  state_ = {kept.running ? ProgramState::Is::Running : ProgramState::Is::Stopped, kept.source, {}, kept.console, kept.scans};
  for (const auto& c : kept.published) published_[c.number] = {c.real, c.value};
  return true;
}

}  // namespace forge
