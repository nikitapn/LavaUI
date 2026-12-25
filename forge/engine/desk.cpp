#include "desk.hpp"

#include <algorithm>
#include <cstdio>
#include <glaze/glaze.hpp>

namespace forge {

namespace {
constexpr float kEnough = 0.5f;

struct Failed {
  bool ok = false;
  std::string error;
};
std::string wrong(const std::string& why) { return glz::write_json(Failed{false, why}).value_or("{}"); }
std::string named(PartRef part) { return std::to_string(part.construct) + ":" + std::to_string(part.part); }
std::optional<PartRef> partOf(const std::string& text) {
  PartRef part;
  char more = 0;
  return std::sscanf(text.c_str(), "%u:%u%c", &part.construct, &part.part, &more) == 2 ? std::optional(part) : std::nullopt;
}

/// The machines that are parts, in the order of these.
std::vector<std::pair<PartRef, EntityId>> machinesOf(const Shown& world) {
  std::vector<std::pair<PartRef, EntityId>> all;
  for (const EntityId id : world.machines())
    if (const PartRef part = world.partOf(id); part.construct) all.push_back({part, id});
  std::ranges::sort(all, {}, [](const auto& one) { return one.first; });
  return all;
}

struct ControllerNow {
  std::string id, name;
  bool running = false, powered = false;
  std::string status;
  uint64_t scanCount = 0;
  int lastSteps = 0;
  std::string source, diagnostics;
  std::vector<std::string> console;
};
struct DeviceNow {
  std::string kind;
  uint32_t partId = 0, constructId = 0;
  std::string name, value, snippet;
};
struct DeskNow {
  bool ok = true;
  std::string activeId;
  bool compilerReady = true;
  double powerMadeWatts = 0, powerUsedWatts = 0;
  std::vector<ControllerNow> controllers;
  std::vector<DeviceNow> devices;
};
struct ScreenNow {
  bool ok = true;
  std::string panelId;
  bool powered = false;
  std::string layoutJson;
  std::vector<std::string> gates, turbines;
};
}  // namespace

std::string controllerDesk(Engine& engine, const std::string& action, const std::string& controller, const std::string& source) {
  try {
    const Shown* world = engine.shown();
    if (!world) return wrong("There is no world.");
    if (action == "deploy" || action == "stop") {
      const auto part = partOf(controller);
      if (!part) return wrong("Choose a controller that is built: the laptop runs nothing by itself.");
      engine.program(*part, action == "deploy", action == "deploy" ? source : "");
    }
    DeskNow out{.activeId = controller, .controllers = {}, .devices = {}};
    for (const auto& [part, id] : machinesOf(*world)) {
      const auto thing = world->thing(id);
      const MachineState s = world->machine(id).value_or(MachineState{});
      if (!thing) continue;
      char value[96];
      const std::string number = std::to_string(uint64_t(part.construct) * 100'000 + part.part);
      if (std::holds_alternative<TurbineSpec>(*thing)) {
        out.powerMadeWatts += double(s.watts);
        std::snprintf(value, sizeof value, "%s · %.2f m³/s · %.2f m", s.on ? "ON" : "OFF", double(s.flow), double(s.head));
        out.devices.push_back({"turbine", part.part, part.construct, "Turbine #" + named(part), value, "head := TURBINE_HEAD(" + number + ");"});
      } else if (std::holds_alternative<GateSpec>(*thing)) {
        std::snprintf(value, sizeof value, "%.0f%% open", double(s.open) * 100);
        out.devices.push_back({"gate", part.part, part.construct, "Gate #" + named(part), value, "SET_GATE(" + number + ", 0.5);"});
      } else if (std::holds_alternative<LampSpec>(*thing) || std::holds_alternative<PlumbingSpec>(*thing)) {
        out.powerUsedWatts += double(s.watts);
      }
      // From a server it comes a moment later: they ask again.
      if (net::Remote* there = engine.remote(); there && named(part) == controller) there->look(id);
      const auto p = world->program(id);
      if (!p) continue;
      using Is = ProgramState::Is;
      const bool powered = s.level >= kEnough, runs = p->is == Is::Running || p->is == Is::Compiling;
      const char* status = p->is == Is::Broken ? "COMPILE ERROR" : p->is == Is::Compiling ? "COMPILING" : !powered ? "NO POWER" : runs ? "RUNNING" : "STOPPED";
      out.controllers.push_back({named(part), p->name.empty() ? named(part) : p->name, runs, powered, status, p->scans, 0, p->source, p->why, p->console});
    }
    return glz::write_json(out).value_or("{}");
  } catch (const std::exception& e) {
    return wrong(e.what());
  }
}

std::string screenDesk(Engine& engine, const std::string& action, const std::string& panel, const std::string& payload) {
  const auto part = partOf(panel);
  if (!part) return wrong("invalid panelId");
  try {
    if (action == "save") {
      auto layout = ScreenLayout::read(payload);
      if (!layout) return wrong("invalid HMILayout JSON");
      engine.design(*part, std::move(layout));
    } else if (action == "reset") {
      engine.design(*part, std::nullopt);
    }
    const Shown* world = engine.shown();
    const EntityId id = world ? world->part(*part) : EntityId{};
    const auto screen = id ? world->screen(id) : std::nullopt;
    if (!screen) return wrong("There is no such touchscreen.");
    ScreenNow out{.panelId = panel, .powered = world->machine(id)->level >= kEnough, .layoutJson = screen->layout.written(), .gates = {}, .turbines = {}};
    for (const auto& [of, m] : machinesOf(*world)) {
      const auto thing = world->thing(m);
      if (thing && std::holds_alternative<GateSpec>(*thing)) out.gates.push_back(named(of));
      else if (thing && std::holds_alternative<TurbineSpec>(*thing)) out.turbines.push_back(named(of));
    }
    return glz::write_json(out).value_or("{}");
  } catch (const std::exception& e) {
    return wrong(e.what());
  }
}

}  // namespace forge
