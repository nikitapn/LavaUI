// Touchscreens: what one shows, how it is written down, and what its buttons do.
#include <algorithm>
#include <cmath>
#include <glaze/glaze.hpp>

#include "forge/snap.hpp"
#include "world.hpp"

namespace forge {

using Widget = ScreenLayout::Widget;

// MARK: As the editor writes it

/// The names of an enum with values that Swift makes up.
namespace screenfile {
struct Ref {
  uint32_t construct = 0, part = 0;
};
struct Nothing {};
struct Of {
  Ref part;
};
struct Path {
  std::string path;
};
struct Between {
  Ref part, at;
};
struct Binding {
  std::optional<Nothing> powerMadeKw, powerUsedKw, gridHz;
  std::optional<Of> turbineHead, turbineFlow, gateOpen, core, wellPressure, wellFlow, mudWeight, partPower, partShare, line;
  std::optional<Path> plcSignal;
  std::optional<Between> bearing, radio;
};
struct SetGate {
  Ref part;
  float opening = 0;
};
struct StepGate {
  Ref part;
  float delta = 0;
};
struct SendBool {
  int32_t channel = 0;
  bool value = false;
};
struct SendReal {
  int32_t channel = 0;
  float value = 0;
};
struct Letter {
  Ref part;
  int32_t index = 0, by = 1;
};
struct Action {
  std::optional<SetGate> setGate;
  std::optional<StepGate> stepGate;
  std::optional<Of> toggleTurbine, togglePump;
  std::optional<Letter> stepLetter;
  std::optional<SendBool> publishBool;
  std::optional<SendReal> publishReal;
  std::optional<Nothing> openBuilder;
};
struct Widget {
  std::string id, kind;
  float x = 0, y = 0, w = 0, h = 0;
  std::string title;
  std::optional<Binding> binding;
  std::optional<Action> action;
  float minValue = 0, maxValue = 100;
  std::string unit;
  std::optional<uint32_t> color;
};
struct Layout {
  std::string title;
  std::vector<Widget> widgets;
};
constexpr std::array<const char*, 5> kKinds{"label", "readout", "gauge", "button", "core"};
}  // namespace screenfile

std::optional<ScreenLayout> ScreenLayout::read(std::string_view json) {
  screenfile::Layout in;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  // It is read past its end by a word.
  const std::string text(json);
  if (glz::read<kLoose>(in, text)) return std::nullopt;
  ScreenLayout out{in.title, {}};
  const auto ref = [](const screenfile::Ref& r) { return PartRef{r.construct, r.part}; };
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  for (auto& w : in.widgets) {
    const auto kind = std::ranges::find(screenfile::kKinds, w.kind);
    if (kind == screenfile::kKinds.end()) return std::nullopt;
    Widget& to = out.widgets.emplace_back();
    to.id = w.id, to.is = Widget::Is(kind - screenfile::kKinds.begin()), to.title = w.title;
    to.x = w.x, to.y = w.y, to.w = w.w, to.h = w.h, to.lo = w.minValue, to.hi = w.maxValue, to.unit = w.unit, to.color = w.color;
    if (const auto& b = w.binding) {
      if (b->powerMadeKw) to.reads = Reads::Made;
      else if (b->powerUsedKw) to.reads = Reads::Used;
      else if (b->gridHz) to.reads = Reads::Hertz;
      else if (b->turbineHead) to.reads = Reads::Head, to.shows = ref(b->turbineHead->part);
      else if (b->turbineFlow) to.reads = Reads::Flow, to.shows = ref(b->turbineFlow->part);
      else if (b->gateOpen) to.reads = Reads::Open, to.shows = ref(b->gateOpen->part);
      else if (b->core) to.reads = Reads::Core, to.shows = ref(b->core->part);
      else if (b->wellPressure) to.reads = Reads::Pressure, to.shows = ref(b->wellPressure->part);
      else if (b->wellFlow) to.reads = Reads::Litres, to.shows = ref(b->wellFlow->part);
      else if (b->mudWeight) to.reads = Reads::Mud, to.shows = ref(b->mudWeight->part);
      else if (b->partPower) to.reads = Reads::Power, to.shows = ref(b->partPower->part);
      else if (b->partShare) to.reads = Reads::Share, to.shows = ref(b->partShare->part);
      else if (b->line) to.reads = Reads::Line, to.shows = ref(b->line->part);
      else if (b->bearing) to.reads = Reads::Bearing, to.shows = ref(b->bearing->part), to.works = ref(b->bearing->at);
      else if (b->radio) to.reads = Reads::Radio, to.shows = ref(b->radio->part), to.works = ref(b->radio->at);
      else if (b->plcSignal) to.reads = Reads::Signal, to.path = b->plcSignal->path;
    }
    if (const auto& a = w.action) {
      if (a->setGate) to.does = Does::Open, to.works = ref(a->setGate->part), to.value = a->setGate->opening;
      else if (a->stepGate) to.does = Does::Step, to.works = ref(a->stepGate->part), to.value = a->stepGate->delta;
      else if (a->toggleTurbine) to.does = Does::Toggle, to.works = ref(a->toggleTurbine->part);
      else if (a->togglePump) to.does = Does::Pump, to.works = ref(a->togglePump->part);
      else if (a->stepLetter) to.does = Does::Letter, to.works = ref(a->stepLetter->part), to.channel = a->stepLetter->index, to.value = float(a->stepLetter->by);
      else if (a->publishBool) to.does = Does::SendBool, to.channel = a->publishBool->channel, to.value = a->publishBool->value;
      else if (a->publishReal) to.does = Does::SendReal, to.channel = a->publishReal->channel, to.value = a->publishReal->value;
      else if (a->openBuilder) to.does = Does::Edit;
    }
  }
  return out.sound() ? std::optional(std::move(out)) : std::nullopt;
}

std::string ScreenLayout::written() const {
  screenfile::Layout out{title, {}};
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  for (const Widget& w : widgets) {
    screenfile::Widget& to = out.widgets.emplace_back();
    to.id = w.id, to.kind = screenfile::kKinds[size_t(w.is)], to.title = w.title;
    to.x = w.x, to.y = w.y, to.w = w.w, to.h = w.h, to.minValue = w.lo, to.maxValue = w.hi, to.unit = w.unit, to.color = w.color;
    const screenfile::Ref shows{w.shows.construct, w.shows.part}, works{w.works.construct, w.works.part};
    screenfile::Binding b;
    switch (w.reads) {
      case Reads::Nothing: break;
      case Reads::Made: b.powerMadeKw.emplace(); break;
      case Reads::Used: b.powerUsedKw.emplace(); break;
      case Reads::Head: b.turbineHead = {shows}; break;
      case Reads::Flow: b.turbineFlow = {shows}; break;
      case Reads::Open: b.gateOpen = {shows}; break;
      case Reads::Signal: b.plcSignal = {w.path}; break;
      case Reads::Hertz: b.gridHz.emplace(); break;
      case Reads::Core: b.core = {shows}; break;
      case Reads::Pressure: b.wellPressure = {shows}; break;
      case Reads::Litres: b.wellFlow = {shows}; break;
      case Reads::Mud: b.mudWeight = {shows}; break;
      case Reads::Power: b.partPower = {shows}; break;
      case Reads::Share: b.partShare = {shows}; break;
      case Reads::Line: b.line = {shows}; break;
      case Reads::Bearing: b.bearing = {shows, works}; break;
      case Reads::Radio: b.radio = {shows, works}; break;
    }
    if (w.reads != Reads::Nothing) to.binding = std::move(b);
    screenfile::Action a;
    switch (w.does) {
      case Does::Nothing: break;
      case Does::Open: a.setGate = {works, w.value}; break;
      case Does::Step: a.stepGate = {works, w.value}; break;
      case Does::Toggle: a.toggleTurbine = {works}; break;
      case Does::SendBool: a.publishBool = {w.channel, w.value != 0}; break;
      case Does::SendReal: a.publishReal = {w.channel, w.value}; break;
      case Does::Edit: a.openBuilder.emplace(); break;
      case Does::Pump: a.togglePump = {works}; break;
      case Does::Letter: a.stepLetter = {works, w.channel, int32_t(w.value)}; break;
    }
    if (w.does != Does::Nothing) to.action = std::move(a);
  }
  std::string text;
  if (glz::write_json(out, text)) return {};
  return text;
}

// MARK: One by itself

bool ScreenLayout::sound() const {
  return title.size() <= kLongest && widgets.size() <= kMost && std::ranges::all_of(widgets, [](const Widget& w) {
    const auto real = [](std::initializer_list<float> all) { return std::ranges::all_of(all, [](float v) { return std::isfinite(v); }); };
    return w.is <= Widget::Is::Core && w.reads <= Widget::Reads::Radio && w.does <= Widget::Does::Letter && real({w.x, w.y, w.w, w.h, w.value, w.lo, w.hi}) &&
           std::max({w.id.size(), w.title.size(), w.path.size(), w.unit.size()}) <= kLongest;
  });
}

const Widget* ScreenLayout::button(float px, float py) const {
  const Widget* found = nullptr;
  for (const Widget& w : widgets) {
    if (w.is != Widget::Is::Button || !w.under(px, py)) continue;
    if (w.does == Widget::Does::Edit) return &w;
    found = &w;
  }
  return found;
}

namespace {
constexpr uint32_t rgb(uint32_t hex) { return 0xff000000u | (hex & 0xff) << 16 | (hex & 0xff00) | (hex >> 16 & 0xff); }

Widget edit() {
  return {.id = "btn-edit", .is = Widget::Is::Button, .x = 432, .y = 10, .w = 68, .h = 32, .title = "EDIT", .does = Widget::Does::Edit, .color = rgb(0x3E4C63)};
}
std::string named(PartRef part) { return std::to_string(part.construct) + ":" + std::to_string(part.part); }
}  // namespace

ScreenLayout ScreenLayout::editable() && {
  if (std::ranges::none_of(widgets, [](const Widget& w) { return w.is == Widget::Is::Button && w.does == Widget::Does::Edit; })) {
    if (widgets.size() >= kMost) widgets.pop_back();
    widgets.push_back(edit());
  }
  return std::move(*this);
}

ScreenLayout ScreenLayout::ready(PartRef gate, PartRef turbine) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  ScreenLayout out;
  auto& w = out.widgets;
  w.push_back(edit());
  w.push_back({.id = "pwr-made", .is = Is::Readout, .x = 16, .y = 60, .w = 234, .h = 72, .title = "POWER MADE", .reads = Reads::Made, .unit = "kW", .color = rgb(0x36D37C)});
  w.push_back({.id = "pwr-used", .is = Is::Readout, .x = 262, .y = 60, .w = 234, .h = 72, .title = "POWER USED", .reads = Reads::Used, .unit = "kW", .color = rgb(0xF2B649)});
  if (turbine.construct)
    w.push_back({.id = "turb-head", .is = Is::Gauge, .x = 16, .y = 146, .w = 234, .h = 92, .title = "TURBINE #" + named(turbine) + " HEAD", .reads = Reads::Head, .shows = turbine, .hi = 10, .unit = "m", .color = rgb(0xE8A438)});
  else
    w.push_back({.id = "plc-ch1", .is = Is::Readout, .x = 16, .y = 146, .w = 234, .h = 92, .title = "PLC SIGNAL CH1", .reads = Reads::Signal, .path = "ch1", .color = rgb(0xE8A438)});
  if (gate.construct) {
    w.push_back({.id = "gate-open", .is = Is::Gauge, .x = 262, .y = 146, .w = 234, .h = 92, .title = "GATE #" + named(gate) + " OPENING", .reads = Reads::Open, .shows = gate, .unit = "%", .color = rgb(0xEB9B34)});
    w.push_back({.id = "btn-gate-open", .is = Is::Button, .x = 16, .y = 256, .w = 150, .h = 52, .title = "OPEN GATE", .does = Does::Open, .works = gate, .value = 1, .color = rgb(0x28A85A)});
    w.push_back({.id = "btn-gate-half", .is = Is::Button, .x = 181, .y = 256, .w = 150, .h = 52, .title = "50% GATE", .does = Does::Open, .works = gate, .value = 0.5f, .color = rgb(0xCC8A26)});
    w.push_back({.id = "btn-gate-close", .is = Is::Button, .x = 346, .y = 256, .w = 150, .h = 52, .title = "CLOSE GATE", .does = Does::Open, .works = gate, .value = 0, .color = rgb(0xCC3B3B)});
  } else {
    w.push_back({.id = "plc-ch2", .is = Is::Readout, .x = 262, .y = 146, .w = 234, .h = 92, .title = "PLC SIGNAL CH2", .reads = Reads::Signal, .path = "ch2", .color = rgb(0xEB9B34)});
    w.push_back({.id = "btn-ch1-on", .is = Is::Button, .x = 16, .y = 256, .w = 234, .h = 52, .title = "SEND CH1 = ON", .does = Does::SendBool, .channel = 1, .value = 1, .color = rgb(0x28A85A)});
    w.push_back({.id = "btn-ch1-off", .is = Is::Button, .x = 262, .y = 256, .w = 234, .h = 52, .title = "SEND CH1 = OFF", .does = Does::SendBool, .channel = 1, .value = 0, .color = rgb(0xCC3B3B)});
  }
  if (turbine.construct)
    w.push_back({.id = "btn-turb-toggle", .is = Is::Button, .x = 16, .y = 320, .w = 480, .h = 48, .title = "TOGGLE TURBINE #" + named(turbine), .does = Does::Toggle, .works = turbine, .color = rgb(0x3474C4)});
  else
    w.push_back({.id = "lbl-hint", .is = Is::Label, .x = 16, .y = 326, .w = 480, .h = 36, .title = "Click EDIT (top-right) to customize widgets & bindings"});
  return out;
}

ScreenLayout ScreenLayout::cores(std::span<const PartRef> drills) {
  ScreenLayout out{"CORE LOGS", {edit()}};
  const float wide = (kWidth - 24) / float(std::max<size_t>(drills.size(), 1));
  for (size_t i = 0; i < drills.size(); ++i)
    out.widgets.push_back({.id = "core-" + std::to_string(i + 1), .is = Widget::Is::Core, .x = 12 + float(i) * wide, .y = 58, .w = wide - 6, .h = kHeight - 66,
                           .title = "#" + named(drills[i]), .reads = Widget::Reads::Core, .shows = drills[i], .unit = "m"});
  return out;
}

ScreenLayout ScreenLayout::rig(PartRef rig, PartRef preventer, PartRef mud) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  ScreenLayout out{"OIL RIG #" + named(rig), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "depth", .is = Is::Gauge, .x = 16, .y = 60, .w = 234, .h = 88, .title = "DEPTH", .reads = Reads::Head, .shows = rig, .hi = 200, .unit = "m", .color = rgb(0xE8A438)});
  w.push_back({.id = "flow", .is = Is::Gauge, .x = 262, .y = 60, .w = 234, .h = 88, .title = "COMES UP THE HOLE", .reads = Reads::Litres, .shows = rig, .hi = 6, .unit = "l/s", .color = rgb(0xF25652)});
  w.push_back({.id = "pressure", .is = Is::Gauge, .x = 16, .y = 158, .w = 234, .h = 88, .title = "PRESSURE, SHUT", .reads = Reads::Pressure, .shows = rig, .hi = 10, .unit = "bar", .color = rgb(0xF25652)});
  w.push_back({.id = "mud", .is = Is::Gauge, .x = 262, .y = 158, .w = 112, .h = 88, .title = "MUD WEIGHT", .reads = Reads::Mud, .shows = rig, .lo = 1, .hi = 2, .unit = "kg/l", .color = rgb(0x9C7B4F)});
  if (mud.construct) w.push_back({.id = "mud-tank", .is = Is::Gauge, .x = 384, .y = 158, .w = 112, .h = 88, .title = "MUD LEFT", .reads = Reads::Share, .shows = mud, .hi = 100, .unit = "%", .color = rgb(0x9C7B4F)});
  else w.push_back({.id = "no-mud", .is = Is::Label, .x = 384, .y = 158, .w = 112, .h = 88, .title = "NO MUD TANK"});
  w.push_back({.id = "btn-drill", .is = Is::Button, .x = 16, .y = 258, .w = 234, .h = 50, .title = "DRILL ON / OFF", .does = Does::Pump, .works = rig, .color = rgb(0x2E8B57)});
  w.push_back({.id = "btn-mud-less", .is = Is::Button, .x = 262, .y = 258, .w = 112, .h = 50, .title = "MUD -", .does = Does::Step, .works = rig, .value = -0.05f, .color = rgb(0x3E4C63)});
  w.push_back({.id = "btn-mud-more", .is = Is::Button, .x = 384, .y = 258, .w = 112, .h = 50, .title = "MUD +", .does = Does::Step, .works = rig, .value = 0.05f, .color = rgb(0x3E4C63)});
  if (preventer.construct) w.push_back({.id = "btn-shut", .is = Is::Button, .x = 16, .y = 318, .w = 480, .h = 54, .title = "BLOWOUT PREVENTER: SHUT / OPEN", .does = Does::Pump, .works = preventer, .color = rgb(0xDC2626)});
  else w.push_back({.id = "no-preventer", .is = Is::Label, .x = 16, .y = 318, .w = 480, .h = 54, .title = "NO BLOWOUT PREVENTER WITHIN 15 M"});
  return out;
}

ScreenLayout ScreenLayout::wellhead(PartRef head) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  ScreenLayout out{"OIL WELL #" + named(head), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "flow", .is = Is::Gauge, .x = 16, .y = 60, .w = 234, .h = 92, .title = "FLOW", .reads = Reads::Litres, .shows = head, .hi = 6, .unit = "l/s", .color = rgb(0x36D37C)});
  w.push_back({.id = "pressure", .is = Is::Gauge, .x = 262, .y = 60, .w = 234, .h = 92, .title = "PRESSURE", .reads = Reads::Pressure, .shows = head, .hi = 10, .unit = "bar", .color = rgb(0xF25652)});
  w.push_back({.id = "given", .is = Is::Readout, .x = 16, .y = 164, .w = 152, .h = 72, .title = "OIL SO FAR", .reads = Reads::Head, .shows = head, .unit = "m3", .color = rgb(0xE8A438)});
  w.push_back({.id = "water", .is = Is::Readout, .x = 180, .y = 164, .w = 152, .h = 72, .title = "WATER IN IT", .reads = Reads::Share, .shows = head, .unit = "%", .color = rgb(0x38BDF8)});
  w.push_back({.id = "choke", .is = Is::Readout, .x = 344, .y = 164, .w = 152, .h = 72, .title = "CHOKE OPEN", .reads = Reads::Open, .shows = head, .unit = "%", .color = rgb(0x38BDF8)});
  w.push_back({.id = "btn-less", .is = Is::Button, .x = 16, .y = 250, .w = 234, .h = 54, .title = "CHOKE -10%", .does = Does::Step, .works = head, .value = -0.1f, .color = rgb(0x3E4C63)});
  w.push_back({.id = "btn-more", .is = Is::Button, .x = 262, .y = 250, .w = 234, .h = 54, .title = "CHOKE +10%", .does = Does::Step, .works = head, .value = 0.1f, .color = rgb(0x3E4C63)});
  w.push_back({.id = "btn-shut", .is = Is::Button, .x = 16, .y = 314, .w = 480, .h = 56, .title = "SHUT THE WELL", .does = Does::Open, .works = head, .value = 0, .color = rgb(0xDC2626)});
  return out;
}

ScreenLayout ScreenLayout::injector(PartRef injector) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  ScreenLayout out{"INJECTION WELL #" + named(injector), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "flow", .is = Is::Gauge, .x = 16, .y = 60, .w = 234, .h = 100, .title = "WATER INTO THE FIELD", .reads = Reads::Litres, .shows = injector, .hi = 8, .unit = "l/s", .color = rgb(0x38BDF8)});
  w.push_back({.id = "pressure", .is = Is::Gauge, .x = 262, .y = 60, .w = 234, .h = 100, .title = "PUMPED WITH", .reads = Reads::Pressure, .shows = injector, .hi = 6, .unit = "bar", .color = rgb(0xF25652)});
  w.push_back({.id = "put", .is = Is::Readout, .x = 16, .y = 172, .w = 234, .h = 100, .title = "WATER SO FAR", .reads = Reads::Head, .shows = injector, .unit = "m3", .color = rgb(0x38BDF8)});
  w.push_back({.id = "choke", .is = Is::Readout, .x = 262, .y = 172, .w = 234, .h = 100, .title = "OPEN", .reads = Reads::Open, .shows = injector, .unit = "%", .color = rgb(0x36D37C)});
  w.push_back({.id = "btn-less", .is = Is::Button, .x = 16, .y = 288, .w = 234, .h = 80, .title = "-10%", .does = Does::Step, .works = injector, .value = -0.1f, .color = rgb(0x3E4C63)});
  w.push_back({.id = "btn-more", .is = Is::Button, .x = 262, .y = 288, .w = 234, .h = 80, .title = "+10%", .does = Does::Step, .works = injector, .value = 0.1f, .color = rgb(0x3E4C63)});
  return out;
}

ScreenLayout ScreenLayout::waterWell(PartRef well) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  ScreenLayout out{"WATER WELL #" + named(well), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "flow", .is = Is::Gauge, .x = 16, .y = 60, .w = 234, .h = 100, .title = "GIVES", .reads = Reads::Litres, .shows = well, .hi = 50, .unit = "l/s", .color = rgb(0x38BDF8)});
  w.push_back({.id = "power", .is = Is::Gauge, .x = 262, .y = 60, .w = 234, .h = 100, .title = "USES", .reads = Reads::Power, .shows = well, .hi = 10, .unit = "kW", .color = rgb(0xF2A33A)});
  w.push_back({.id = "water", .is = Is::Readout, .x = 16, .y = 172, .w = 234, .h = 100, .title = "WATER STANDS UNDER HERE", .reads = Reads::Pressure, .shows = well, .unit = "m", .color = rgb(0x38BDF8)});
  w.push_back({.id = "depth", .is = Is::Readout, .x = 262, .y = 172, .w = 234, .h = 100, .title = "DRILLED", .reads = Reads::Head, .shows = well, .unit = "m", .color = rgb(0x36D37C)});
  return out;
}

ScreenLayout ScreenLayout::thumper(PartRef thumper) {
  using Is = Widget::Is;
  ScreenLayout out{"SEISMIC LINE #" + named(thumper), {edit()}};
  out.widgets.push_back({.id = "line", .is = Is::Core, .x = 12, .y = 56, .w = 488, .h = 268, .title = "LAYERS UNDER THE LINE", .reads = Widget::Reads::Line, .shows = thumper, .unit = "m"});
  out.widgets.push_back({.id = "btn-thump", .is = Is::Button, .x = 12, .y = 332, .w = 488, .h = 42, .title = "THUMP / STOP", .does = Widget::Does::Pump, .works = thumper, .color = rgb(0x2E8B57)});
  return out;
}

ScreenLayout ScreenLayout::mast(PartRef mast, std::string_view call, std::span<const Station> heard) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  ScreenLayout out{"RADIO BEACON " + std::string(call), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "lbl-call", .is = Is::Label, .x = 16, .y = 58, .w = 190, .h = 20, .title = "CALL SIGN"});
  for (int i = 0; i < 3 && size_t(i) < call.size(); ++i) {
    const float x = 16 + 65 * float(i);
    const std::string n = std::to_string(i + 1);
    w.push_back({.id = "btn-up-" + n, .is = Is::Button, .x = x, .y = 84, .w = 58, .h = 54, .title = "+", .does = Widget::Does::Letter, .works = mast, .channel = i, .value = 1, .color = rgb(0x3E4C63)});
    w.push_back({.id = "letter-" + n, .is = Is::Readout, .x = x, .y = 146, .w = 58, .h = 34, .title = "     " + std::string(1, call[size_t(i)])});
    w.push_back({.id = "btn-down-" + n, .is = Is::Button, .x = x, .y = 188, .w = 58, .h = 54, .title = "-", .does = Widget::Does::Letter, .works = mast, .channel = i, .value = -1, .color = rgb(0x3E4C63)});
  }
  w.push_back({.id = "lbl-hint", .is = Is::Label, .x = 16, .y = 262, .w = 190, .h = 20, .title = "0 NORTH, 90 EAST"});
  if (heard.empty()) w.push_back({.id = "lbl-none", .is = Is::Label, .x = 222, .y = 190, .w = 274, .h = 30, .title = "HEARS NO OTHER BEACON"});
  for (size_t i = 0; i < std::min(heard.size(), kMostStations); ++i) {
    const float y = 58 + 80 * float(i);
    const std::string n = std::to_string(i + 1);
    w.push_back({.id = "from-" + n, .is = Is::Readout, .x = 222, .y = y, .w = 120, .h = 77, .title = "FROM " + heard[i].call, .reads = Reads::Bearing, .shows = heard[i].part, .works = mast, .color = rgb(0x36D37C)});
    w.push_back({.id = "signal-" + n, .is = Is::Gauge, .x = 350, .y = y, .w = 146, .h = 77, .title = "SIGNAL", .reads = Reads::Radio, .shows = heard[i].part, .works = mast, .hi = 100, .unit = "%", .color = rgb(0x38BDF8)});
  }
  return out;
}

ScreenLayout ScreenLayout::generator(PartRef generator) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  using Does = Widget::Does;
  ScreenLayout out{"GENERATOR #" + named(generator), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "power", .is = Is::Gauge, .x = 16, .y = 60, .w = 234, .h = 100, .title = "MAKES", .reads = Reads::Power, .shows = generator, .hi = 50, .unit = "kW", .color = rgb(0x36D37C)});
  w.push_back({.id = "hertz", .is = Is::Gauge, .x = 262, .y = 60, .w = 234, .h = 100, .title = "FREQUENCY", .reads = Reads::Hertz, .lo = 45, .hi = 55, .unit = "Hz", .color = rgb(0x38BDF8)});
  w.push_back({.id = "fuel", .is = Is::Gauge, .x = 16, .y = 172, .w = 480, .h = 100, .title = "OIL IN ITS OWN TANK", .reads = Reads::Head, .shows = generator, .hi = 20, .unit = "l", .color = rgb(0xE8A438)});
  w.push_back({.id = "btn-run", .is = Is::Button, .x = 16, .y = 288, .w = 480, .h = 80, .title = "GENERATOR ON / OFF", .does = Does::Toggle, .works = generator, .color = rgb(0x2E8B57)});
  return out;
}

ScreenLayout ScreenLayout::battery(PartRef battery) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  ScreenLayout out{"BATTERY #" + named(battery), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "charge", .is = Is::Gauge, .x = 16, .y = 60, .w = 300, .h = 100, .title = "CHARGE", .reads = Reads::Share, .shows = battery, .hi = 100, .unit = "%", .color = rgb(0x36D37C)});
  w.push_back({.id = "holds", .is = Is::Readout, .x = 328, .y = 60, .w = 168, .h = 100, .title = "HOLDS", .reads = Reads::Head, .shows = battery, .unit = "kWh", .color = rgb(0x36D37C)});
  w.push_back({.id = "takes", .is = Is::Gauge, .x = 16, .y = 172, .w = 152, .h = 100, .title = "TAKES", .reads = Reads::Flow, .shows = battery, .hi = 10, .unit = "kW", .color = rgb(0x38BDF8)});
  w.push_back({.id = "gives", .is = Is::Gauge, .x = 180, .y = 172, .w = 152, .h = 100, .title = "GIVES", .reads = Reads::Power, .shows = battery, .hi = 10, .unit = "kW", .color = rgb(0xF2A33A)});
  w.push_back({.id = "lasts", .is = Is::Readout, .x = 344, .y = 172, .w = 152, .h = 100, .title = "LASTS", .reads = Reads::Pressure, .shows = battery, .unit = "min", .color = rgb(0xF2A33A)});
  w.push_back({.id = "btn-run", .is = Is::Button, .x = 16, .y = 288, .w = 480, .h = 80, .title = "OUTPUT ON / OFF", .does = Widget::Does::Toggle, .works = battery, .color = rgb(0x2E8B57)});
  return out;
}

ScreenLayout ScreenLayout::solar(PartRef panel) {
  using Is = Widget::Is;
  using Reads = Widget::Reads;
  ScreenLayout out{"SOLAR PANEL #" + named(panel), {edit()}};
  auto& w = out.widgets;
  w.push_back({.id = "power", .is = Is::Gauge, .x = 16, .y = 60, .w = 480, .h = 100, .title = "MAKES", .reads = Reads::Power, .shows = panel, .hi = 2, .unit = "kW", .color = rgb(0x36D37C)});
  w.push_back({.id = "sun", .is = Is::Gauge, .x = 16, .y = 172, .w = 480, .h = 100, .title = "SUN", .reads = Reads::Share, .shows = panel, .hi = 100, .unit = "%", .color = rgb(0xF2C14E)});
  w.push_back({.id = "btn-run", .is = Is::Button, .x = 16, .y = 288, .w = 480, .h = 80, .title = "PANEL ON / OFF", .does = Widget::Does::Toggle, .works = panel, .color = rgb(0x2E8B57)});
  return out;
}

// MARK: In the world

/// The one pressed last first, so that of two for the same thing the last press
/// counts. What one sent stays when it has no power, and is not to be trusted.
void Simulation::World::hear(Signals& signals) const {
  std::vector<std::pair<const Touchscreen*, const Machine*>> sent;
  for (const auto [e, screen, machine] : registry.view<Touchscreen, Machine>().each())
    if (!screen.sent.empty()) sent.push_back({&screen, &machine});
  std::ranges::sort(sent, std::greater{}, [](const auto& s) { return s.first->pressed; });
  for (const auto& [s, m] : sent) signals.add({named(m->part)}, m->state.level >= kEnough, s->sent);
}

void Simulation::World::readScreens(const Signals& signals) {
  const auto view = registry.view<Touchscreen, Machine>();
  if (view.begin() == view.end()) return;
  // Of each world, for those that nobody changed.
  std::vector<std::pair<PartRef, PartRef>> firsts(lands.size());
  const auto first = [&](entt::entity e, PartRef& of) {
    const PartRef part = registry.get<Machine>(e).part;
    if (part.construct && (!of.construct || std::pair(part.construct, part.part) < std::pair(of.construct, of.part))) of = part;
  };
  for (const entt::entity e : registry.view<Gate, Machine>()) first(e, firsts[registry.get<On>(e).on].first);
  for (const entt::entity e : registry.view<Turbine, Machine>()) first(e, firsts[registry.get<On>(e).on].second);

  std::map<entt::entity, PartRef> wells;  // the rig or wellhead a screen is tied to
  std::set<entt::entity> drilled;  // what is tied to a drill
  std::map<entt::entity, entt::entity> masts;  // and the radio mast one is
  if (!registry.storage<Plumbing>().empty() || !registry.storage<Mast>().empty())
    for (const entt::entity e : cables) {
      const Cable& c = registry.get<Cable>(e);
      if (registry.any_of<Drill>(c.a)) drilled.insert(c.b);
      if (registry.any_of<Drill>(c.b)) drilled.insert(c.a);
      for (const auto& [screen, other] : {std::pair{c.a, c.b}, {c.b, c.a}}) {
        if (registry.all_of<Mast>(other) && registry.all_of<Touchscreen>(screen)) masts[screen] = other;
        if (const Plumbing* p = registry.try_get<Plumbing>(other); p && (p->spec.is == PlumbingSpec::Is::Rig || p->spec.is == PlumbingSpec::Is::Wellhead || p->spec.is == PlumbingSpec::Is::Injector || p->spec.is == PlumbingSpec::Is::WaterWell || p->spec.is == PlumbingSpec::Is::Thumper || p->spec.is == PlumbingSpec::Is::Generator || p->spec.is == PlumbingSpec::Is::Battery || p->spec.is == PlumbingSpec::Is::Panel) && registry.any_of<Touchscreen>(screen)) wells[screen] = registry.get<Machine>(other).part;
      }
    }
  /// The nearest ones, in the order of their numbers.
  const auto coresFor = [&](const Machine& of, WorldId where) {
    std::vector<std::pair<double, PartRef>> all;
    for (const auto [e, drill, machine, is] : registry.view<Drill, Machine, On>().each())
      if (is.on == where && machine.part.construct) all.push_back({length(machine.at - of.at), machine.part});
    const auto order = [](PartRef p) { return std::pair(p.construct, p.part); };
    std::ranges::sort(all, {}, [&](const auto& a) { return std::pair(a.first, order(a.second)); });
    if (all.size() > ScreenLayout::kMostCores) all.resize(ScreenLayout::kMostCores);
    std::vector<PartRef> out;
    for (const auto& [far, part] : all) out.push_back(part);
    std::ranges::sort(out, {}, order);
    return out;
  };

  for (const auto [e, screen, machine] : view.each()) {
    const Land& in = on(e);
    const auto& [gate, turbine] = firsts[in.id];
    bool fresh = false;
    if (const auto tied = wells.find(e); !screen.own && tied != wells.end() && find(tied->second)) {
      const Machine& m = registry.get<Machine>(find(tied->second)->machine);
      const PlumbingSpec::Is what = registry.get<Plumbing>(find(tied->second)->machine).spec.is;
      PartRef preventer, mud;
      double near = 15, nearMud = 15;
      for (const auto [p, plumbing, machine, is] : registry.view<Plumbing, Machine, On>().each())
        if (plumbing.spec.is == PlumbingSpec::Is::Preventer && is.on == in.id && length(machine.at - m.at) < near) near = length(machine.at - m.at), preventer = machine.part;
        else if (const Plumbing* w = registry.try_get<Plumbing>(find(tied->second)->machine); plumbing.spec.is == PlumbingSpec::Is::MudTank && is.on == in.id && length(plumbing.spec.at - w->spec.at) < nearMud) nearMud = length(plumbing.spec.at - w->spec.at), mud = machine.part;
      ScreenLayout wanted = what == PlumbingSpec::Is::Battery ? ScreenLayout::battery(tied->second) : what == PlumbingSpec::Is::Panel ? ScreenLayout::solar(tied->second) : what == PlumbingSpec::Is::Generator ? ScreenLayout::generator(tied->second) : what == PlumbingSpec::Is::Rig ? ScreenLayout::rig(tied->second, preventer, mud) : what == PlumbingSpec::Is::Injector ? ScreenLayout::injector(tied->second) : what == PlumbingSpec::Is::WaterWell ? ScreenLayout::waterWell(tied->second) : what == PlumbingSpec::Is::Thumper ? ScreenLayout::thumper(tied->second) : ScreenLayout::wellhead(tied->second);
      if (screen.layout != wanted) screen.layout = std::move(wanted), fresh = true;
      // Whatever it shows after that is another.
      screen.gate = tied->second, screen.turbine = tied->second;
    }
    if (const auto tied = masts.find(e); !screen.own && tied != masts.end() && !wells.contains(e)) {
      const Mast& mast = registry.get<Mast>(tied->second);
      std::vector<std::pair<double, ScreenLayout::Station>> all;
      for (const auto& [part, how] : mast.hears)
        if (const Construct::Part* p = find(part); p && p->machine != entt::null) all.push_back({how.second, {part, registry.get<Mast>(p->machine).call}});
      // The best, but always in the same order.
      std::ranges::sort(all, std::greater{}, [](const auto& a) { return a.first; });
      if (all.size() > ScreenLayout::kMostStations) all.resize(ScreenLayout::kMostStations);
      std::ranges::sort(all, {}, [](const auto& a) { return a.second.part; });
      std::vector<ScreenLayout::Station> heard;
      for (auto& [much, station] : all) heard.push_back(std::move(station));
      ScreenLayout wanted = ScreenLayout::mast(registry.get<Machine>(tied->second).part, mast.call, heard);
      if (screen.layout != wanted) screen.layout = std::move(wanted), fresh = true;
      screen.gate = screen.turbine = registry.get<Machine>(tied->second).part;
    }
    std::vector<PartRef> cores = !screen.own && drilled.contains(e) ? coresFor(machine, in.id) : std::vector<PartRef>{};
    if (!screen.own && !wells.contains(e) && !masts.contains(e) && (screen.layout.widgets.empty() || screen.gate != gate || screen.turbine != turbine || screen.cores != cores)) {
      screen.gate = gate, screen.turbine = turbine, screen.cores = std::move(cores);
      screen.layout = screen.cores.empty() ? ScreenLayout::ready(gate, turbine) : ScreenLayout::cores(screen.cores);
      fresh = true;
    }
    if (std::exchange(screen.changed, false)) fresh = true;
    if (fresh) next.screens.push_back(id(e));

    std::vector<Reading> now;
    now.reserve(screen.layout.widgets.size());
    for (const Widget& w : screen.layout.widgets) {
      const Construct::Part* part = w.shows.construct ? find(w.shows) : nullptr;
      const Machine* shows = part && part->machine != entt::null ? &registry.get<Machine>(part->machine) : nullptr;
      using Reads = Widget::Reads;
      Reading r{0, Reading::Is::Good};
      switch (w.reads) {
        case Reads::Nothing: break;
        case Reads::Made: r.value = in.made / 1000; break;
        case Reads::Used: r.value = in.used / 1000; break;
        case Reads::Hertz: r.value = machine.state.hertz; break;
        case Reads::Head:
        case Reads::Flow:
        case Reads::Open:
          if (!shows) r.is = Reading::Is::Nothing;
          else r.value = w.reads == Reads::Head ? shows->state.head : w.reads == Reads::Flow ? shows->state.flow : shows->state.open * 100;
          break;
        case Reads::Pressure:
        case Reads::Litres:
        case Reads::Mud:
        case Reads::Power:
        case Reads::Share:
          if (!shows) r.is = Reading::Is::Nothing;
          else r.value = w.reads == Reads::Pressure ? shows->state.pressure : w.reads == Reads::Litres ? shows->state.flow * 1000 : w.reads == Reads::Power ? shows->state.watts / 1000 : w.reads == Reads::Share ? shows->state.level * 100 : 1 + shows->state.open;
          break;
        case Reads::Core:
          if (const Drill* d = part && part->machine != entt::null ? registry.try_get<Drill>(part->machine) : nullptr) {
            // By the half metre: it is told anew each time.
            r.value = std::floor(float(d->depth) * 2 + 0.01f) / 2;
            r.top = float(geology(*lands[in.id]).height(registry.get<Plumbing>(part->machine).spec.at));
            for (const Bed& b : d->beds)
              if (r.beds.empty() || r.beds.back().to < r.value) r.beds.push_back({b.is, std::min(b.to, r.value)});
          } else r.is = Reading::Is::Nothing;
          break;
        case Reads::Line:
          if (const Thumper* t = part && part->machine != entt::null ? registry.try_get<Thumper>(part->machine) : nullptr) {
            r.value = float(t->thumps);
            if (!t->is.rocks.empty()) r.section = t->is;
          } else r.is = Reading::Is::Nothing;
          break;
        case Reads::Bearing:
        case Reads::Radio: {
          const Construct::Part* at = w.works.construct ? find(w.works) : nullptr;
          const Mast* mast = at && at->machine != entt::null ? registry.try_get<Mast>(at->machine) : nullptr;
          const auto how = mast ? mast->hears.find(w.shows) : decltype(mast->hears.find(w.shows)){};
          if (!mast || how == mast->hears.end()) r.is = Reading::Is::Nothing;
          // A dial is read to a degree.
          else r.value = float(w.reads == Reads::Bearing ? std::fmod(std::round(how->second.first), 360.0) : std::round(how->second.second * 100));
          break;
        }
        case Reads::Signal:
          if (const auto* s = signals.find(w.path)) r.value = s->value.number, r.is = s->online ? Reading::Is::Good : Reading::Is::Offline;
          else r.is = Reading::Is::Nothing;
          break;
      }
      // As fine as it is shown: nobody is told of less.
      r.value = std::isfinite(r.value) ? std::round(r.value * 100) / 100 : 0;
      now.push_back(r);
    }
    // One without power shows nothing.
    if (machine.state.level < kEnough) continue;
    if (now != screen.readings) screen.readings = std::move(now), next.readings.push_back(id(e));
  }
}

std::optional<ScreenState> Simulation::World::screen(EntityId id) const {
  const Touchscreen* s = find<Touchscreen>(id);
  return s ? std::optional(ScreenState{s->layout, s->readings}) : std::nullopt;
}

Outcome Simulation::World::design(const Design& how) {
  Touchscreen* s = find<Touchscreen>(how.machine);
  if (!s || (how.layout && !how.layout->sound())) return Outcome::NoSuchThing;
  s->own = how.layout.has_value();
  // One nobody made comes with the next scan.
  s->layout = how.layout ? ScreenLayout(*how.layout).editable() : ScreenLayout{};
  s->changed = true;
  return Outcome::Done;
}

Outcome Simulation::World::press(const Press& how) {
  Touchscreen* s = find<Touchscreen>(how.machine);
  if (!s) return Outcome::NoSuchThing;
  if (find<Machine>(how.machine)->state.level < kEnough) return Outcome::NoPower;
  const Widget* w = s->layout.button(how.x, how.y);
  if (!w) return Outcome::NoSuchThing;
  const Construct::Part* part = w->works.construct ? find(w->works) : nullptr;
  const entt::entity works = part ? part->machine : entt::entity(entt::null);
  using Does = Widget::Does;
  switch (w->does) {
    case Does::Nothing:
    case Does::Edit: return Outcome::Done;
    case Does::Open:
    case Does::Step:
      if (const Plumbing* p = works == entt::null ? nullptr : registry.try_get<Plumbing>(works); works == entt::null || !(registry.all_of<Gate>(works) || (p && (p->spec.is == PlumbingSpec::Is::Rig || p->spec.is == PlumbingSpec::Is::Wellhead || p->spec.is == PlumbingSpec::Is::Injector)))) return Outcome::NoSuchThing;
      return set(id(works), std::clamp(w->value + (w->does == Does::Step ? registry.get<Machine>(works).state.set : 0), 0.0f, 1.0f));
    case Does::Toggle:
    case Does::Pump: {
      if (works == entt::null || !(w->does == Does::Pump ? registry.all_of<Motor>(works) || (registry.all_of<Plumbing>(works) && registry.get<Plumbing>(works).spec.is == PlumbingSpec::Is::Preventer) : registry.any_of<Turbine, Generator, Battery, Panel>(works))) return Outcome::NoSuchThing;
      bool& on = registry.get<Machine>(works).state.on;
      on = !on, this->on(works).pipesChanged = true;
      return Outcome::Done;
    }
    case Does::Letter: {
      Mast* mast = works == entt::null ? nullptr : registry.try_get<Mast>(works);
      if (!mast || w->channel < 0 || w->channel > 2) return Outcome::NoSuchThing;
      char& letter = mast->call[size_t(w->channel)];
      letter = char('A' + (letter - 'A' + (w->value < 0 ? 25 : 1)) % 26);
      return Outcome::Done;
    }
    case Does::SendBool:
    case Does::SendReal:
      s->sent.insert_or_assign(w->channel, Signals::Value{w->does == Does::SendReal, w->value});
      s->pressed = ++presses;
      return Outcome::Done;
  }
  return Outcome::NoSuchThing;
}

std::optional<std::pair<DVec3, Vec3>> paperOf(const Shown& world, EntityId board) {
  const PartRef ref = world.partOf(board);
  const auto thing = world.thing(board);
  const auto* p = thing ? std::get_if<PlumbingSpec>(&*thing) : nullptr;
  if (!p || p->is != PlumbingSpec::Is::Board) return std::nullopt;
  for (const PiecesSpec& all : world.built(p->at, p->at, 3, world.on(board)))
    if (all.construct == ref.construct)
      for (const Piece& piece : all.pieces)
        if (piece.part == ref.part) {
          const Quat turn = all.grid.turnOf(piece);
          constexpr ScreenGlass g = kBoardGlass;
          const Vec3 middle{(g.left + g.right) / 2, (g.low + g.high) / 2, g.z};
          return std::pair{all.grid.out(all.grid.middle(piece.cell)) + DVec3(turn.turn(middle * all.grid.cell)), turn.turn({0, 0, 1})};
        }
  return std::nullopt;
}

std::optional<ScreenSpot> screenAt(const Shown& world, DVec3 from, Vec3 ray, WorldId on) {
  const Parts* parts = world.parts().get();
  const float far = length(ray);
  if (!parts || !(far > 0)) return std::nullopt;
  std::optional<ScreenSpot> best;
  for (const PiecesSpec& all : world.built(from, from + DVec3(ray), 1, on))
    for (const Piece& p : all.pieces) {
      const PartDef* def = parts->find(p.kind);
      if (!def || !(def->screen || def->board)) continue;
      const ScreenGlass g = def->board ? kBoardGlass : ScreenGlass{};
      const float wide = def->board ? MapFace::kWidth : ScreenLayout::kWidth, high = def->board ? MapFace::kHeight : ScreenLayout::kHeight;
      // Into the part's own space, in cells, from the middle of its first one.
      const Quat back = all.grid.turnOf(p).inverse();
      const Vec3 eye = back.turn(Vec3(from - all.grid.out(all.grid.middle(p.cell)))) / all.grid.cell, way = back.turn(ray) / all.grid.cell;
      if (way.z > -1e-6f) continue;  // from behind
      const float t = (g.z - eye.z) / way.z;
      if (!(t > 0) || t > 1 || (best && t * far >= best->far)) continue;
      const float u = (eye.x + way.x * t - g.left) / (g.right - g.left), v = (g.high - eye.y - way.y * t) / (g.high - g.low);
      if (u < 0 || u > 1 || v < 0 || v > 1) continue;
      if (const EntityId id = world.part({all.construct, p.part})) best = {id, u * wide, v * high, t * far};
    }
  return best;
}

}  // namespace forge
