#include "forge/client/screen_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <utility>
#include <vector>

#include "forge/client/map_sheet.hpp"
#include "forge/snap.hpp"

namespace forge {

namespace {
using Widget = ScreenLayout::Widget;
/// A picture is some megabytes.
constexpr size_t kMostPanels = 16;
constexpr uint32_t kUnseen = 240;

constexpr uint32_t rgb(uint32_t r, uint32_t g, uint32_t b) { return r | g << 8 | b << 16 | 0xff000000u; }
constexpr uint32_t kWhite = rgb(255, 255, 255), kBad = rgb(242, 86, 82), kCard = rgb(28, 34, 46), kRim = rgb(52, 64, 84), kDim = rgb(155, 168, 190);

uint32_t brighter(uint32_t color) {
  uint32_t out = color & 0xff000000u;
  for (const int shift : {0, 8, 16}) out |= std::min(255u, (color >> shift & 0xff) + 36) << shift;
  return out;
}

std::string shown(const Widget& w, const Reading& r) {
  if (r.is != Reading::Is::Good) return r.is == Reading::Is::Offline ? "BAD COMM" : "NO SIGNAL";
  char text[48];
  using Reads = Widget::Reads;
  std::snprintf(text, sizeof text, w.reads == Reads::Bearing ? "%03.0f\u00b0" : w.reads == Reads::Open || w.reads == Reads::Radio ? "%.0f" : "%.2f", double(r.value));
  return w.unit.empty() ? text : text + (" " + w.unit);
}

void widget(Sheet& on, const Widget& w, const Reading& r, bool lit, bool pressed) {
  const uint32_t accent = w.color.value_or(rgb(66, 154, 232));
  const bool bad = r.is != Reading::Is::Good;
  switch (w.is) {
    case Widget::Is::Label: on.words(w.title, w.x, w.y, w.w, w.h, 14, rgb(165, 178, 198), true); break;
    case Widget::Is::Readout:
      on.box(w.x, w.y, w.w, w.h, kCard, 8), on.rim(w.x, w.y, w.w, w.h, kRim);
      on.words(w.title, w.x + 12, w.y + 8, w.w - 24, 18, 12, kDim);
      if (w.reads != Widget::Reads::Nothing) on.words(shown(w, r), w.x + 12, w.y + 28, w.w - 24, w.h - 34, 26, bad ? kBad : accent);
      break;
    case Widget::Is::Gauge: {
      on.box(w.x, w.y, w.w, w.h, kCard, 8), on.rim(w.x, w.y, w.w, w.h, kRim);
      on.words(w.title, w.x + 12, w.y + 8, w.w - 24, 18, 12, kDim);
      on.words(shown(w, r), w.x + 12, w.y + 26, w.w - 24, 28, 22, bad ? kBad : rgb(235, 242, 250));
      const float x = w.x + 12, y = w.y + w.h - 24, wide = w.w - 24;
      on.box(x, y, wide, 14, rgb(16, 20, 28), 5);
      const float much = std::clamp((r.value - w.lo) / std::max(w.hi - w.lo, 1e-4f), 0.0f, 1.0f);
      if (much > 0.01f) on.box(x, y, std::max(8.0f, wide * much), 14, bad ? kBad : accent, 5);
      break;
    }
    case Widget::Is::Core: break;  // with the others
    case Widget::Is::Button:
      on.box(w.x, w.y, w.w, w.h, pressed ? kWhite : lit ? brighter(accent) : accent, 7);
      if (lit) on.rim(w.x, w.y, w.w, w.h, kWhite, 2);
      on.words(w.title, w.x + 6, w.y + 2, w.w - 12, w.h - 4, w.h <= 36 ? 13 : 16, pressed ? rgb(18, 22, 30) : rgb(250, 252, 255), true);
      break;
  }
}
constexpr uint32_t colorOf(Rock rock) {
  switch (rock) {
    case Rock::Soil: return rgb(92, 66, 44);
    case Rock::Clay: return rgb(168, 104, 74);
    case Rock::Sandstone: return rgb(222, 190, 122);
    case Rock::Shale: return rgb(74, 84, 100);
    case Rock::Limestone: return rgb(190, 200, 196);
    case Rock::Granite: return rgb(150, 108, 112);
    case Rock::Oil: return rgb(6, 6, 8);
    case Rock::Iron: return rgb(190, 74, 34);
    case Rock::Copper: return rgb(44, 178, 132);
  }
  return kBad;
}

/// Strips of rock, all to one scale and each as high as it lies: so what
/// belongs together is level, or is not.
struct Heights {
  float top = -INFINITY, low = INFINITY;
  void add(const Reading& r) {
    if (r.is == Reading::Is::Good) top = std::max(top, r.top), low = std::min(low, r.top - std::max(r.value, 10.0f));
  }
};
void core(Sheet& on, const Widget& w, const Reading& r, const Heights& all) {
  on.box(w.x, w.y, w.w, w.h, kCard, 6);
  on.words(w.title, w.x + 2, w.y + 4, w.w - 4, 16, 12, kDim, true);
  char text[48] = "NO DRILL";
  if (r.is == Reading::Is::Good) std::snprintf(text, sizeof text, "%.1f m", double(r.value));
  on.words(text, w.x + 2, w.y + w.h - 22, w.w - 4, 18, 13, r.is == Reading::Is::Good ? kWhite : kBad, true);
  if (r.is != Reading::Is::Good) return;
  const float x = w.x + 6, wide = w.w - 12, from = w.y + 24, high = w.h - 50;
  const auto place = [&](float height) { return from + high * (all.top - height) / std::max(all.top - all.low, 1.0f); };
  on.box(x, from, wide, high, rgb(16, 20, 28));
  float above = 0;
  for (const Bed& b : r.beds) {
    const float y = place(r.top - above), h = place(r.top - b.to) - y;
    on.box(x, y, wide, std::max(h, 1.0f), colorOf(b.is));
    if (h >= 13) on.words(nameOf(b.is), x, y + h / 2 - 8, wide, 16, wide < 90 ? 10 : 12, b.is == Rock::Sandstone || b.is == Rock::Limestone ? rgb(30, 30, 34) : kWhite, true);
    above = b.to;
  }
}

/// The layers under a thumper's line, as high as they lie. Cells that are alike
/// are one box, from the top down.
void section(Sheet& on, const Widget& w, const Reading& r) {
  constexpr size_t kAcross = Section::kAcross, kDown = Section::kDown;
  on.box(w.x, w.y, w.w, w.h, kCard, 6);
  const float left = w.x + 40, top = w.y + 20, wide = w.w - 48, high = w.h - 40;
  char text[64];
  std::snprintf(text, sizeof text, r.is == Reading::Is::Good ? "BLOWS: %.0f OF 16" : "NO THUMPER", double(r.value));
  on.words(text, w.x + 8, w.y + 2, 180, 16, 11, r.is == Reading::Is::Good ? kDim : kBad);
  on.box(left, top, wide, high, rgb(16, 20, 28));
  if (!r.section) return on.words("NOTHING HEARD YET", left, top + high / 2 - 12, wide, 24, 16, kDim, true);
  const Section& s = *r.section;
  const float down = high / float(kDown);
  std::array<bool, kRocks> seen{};
  for (const uint8_t r : s.rocks)
    if (r < kRocks) seen[r] = true;
  // Twice as fine as it is known, and the colours run into each other: it is no
  // more than a blurred picture, and should look like one.
  constexpr int kFine = 2, kWide = int(kAcross) * kFine, kHigh = int(kDown) * kFine;
  // How much each cell round one counts, by where in its own cell that is.
  static const auto kMuch = [] {
    std::array<std::array<float, 16>, 4> out{};
    for (int k = 0; k < 4; ++k)
      for (int i = 0; i < 16; ++i) {
        const float x = float(i / 4 - 1) - (k / 2 ? 0.25f : -0.25f + 1), y = float(i % 4 - 1) - (k % 2 ? 0.25f : -0.25f + 1);
        out[size_t(k)][size_t(i)] = std::exp(-1.6f * (x * x / 2.25f + y * y / 1.21f));
      }
    return out;
  }();
  const auto color = [&](int c, int r) {
    const auto& weights = kMuch[size_t(c % 2 * 2 + r % 2)];
    const int left = (c - 1) >> 1, high = (r - 1) >> 1;
    float sum = 0, red = 0, green = 0, blue = 0;
    for (int dx = -1; dx <= 2; ++dx)
      for (int dy = -1; dy <= 2; ++dy) {
        const int at = left + dx, row = high + dy;
        const float much = weights[size_t((dx + 1) * 4 + dy + 1)];
        const uint8_t is = at < 0 || row < 0 || at >= int(kAcross) || row >= int(kDown) ? Section::kNothing : s.rocks[size_t(at) * kDown + size_t(row)];
        // Past the sides it goes on as it was.
        if (is >= kRocks && (at < 0 || at >= int(kAcross))) continue;
        const uint32_t from = is < kRocks ? colorOf(Rock(is)) : rgb(16, 20, 28);
        sum += much, red += much * float(from & 0xff), green += much * float(from >> 8 & 0xff), blue += much * float(from >> 16 & 0xff);
      }
    // In steps, so that more of them are alike.
    const auto step = [&](float v) { return uint32_t(v / sum / 6 + 0.5f) * 6; };
    return rgb(std::min(step(red), 255u), std::min(step(green), 255u), std::min(step(blue), 255u));
  };
  for (int c = 0; c < kWide; ++c) {
    uint32_t next = color(c, 0);
    for (int r = 0; r < kHigh;) {
      const uint32_t is = next;
      int end = r + 1;
      while (end < kHigh && (next = color(c, end)) == is) ++end;
      // A little over the next one, or lines would show between them.
      if (is != rgb(18, 18, 30)) on.box(left + float(c) * wide / kWide, top + float(r) * high / kHigh, wide / kWide + 0.5f, float(end - r) * high / kHigh + 0.5f, is);
      r = end;
    }
  }
  // How far down, by the highest ground, and how far to each side.
  for (const float deep : {0.0f, 50.0f, 100.0f, 150.0f, 200.0f}) {
    const float y = top + deep / s.tall * down;
    if (y > top + high) break;
    std::snprintf(text, sizeof text, "%.0f m", double(deep));
    on.words(text, w.x + 2, y - 7, 36, 14, 10, kDim, true), on.box(left - 4, y, 4, 1, kDim);
  }
  const float under = top + high + 3, whole = float(kAcross * Section::kApart);
  for (const float at : {-200.0f, -100.0f, 0.0f, 100.0f, 200.0f}) {
    const float x = left + wide * (0.5f + at / whole);
    std::snprintf(text, sizeof text, "%.0f m", double(std::abs(at)));
    on.box(x, top, 1, high, rgb(12, 14, 20)), on.words(at == 0 ? "HERE" : text, x - 25, under, 50, 14, 10, kDim, true);
  }
  on.box(left, under + 2, 10, 10, rgb(224, 60, 50), 5), on.box(left + wide - 10, under + 2, 10, 10, rgb(60, 200, 90), 5);
  // What the colours are.
  float x = w.x + 150;
  for (size_t i = 0; i < kRocks; ++i) {
    if (!seen[i]) continue;
    const std::string name = nameOf(Rock(i));
    on.box(x, w.y + 5, 9, 9, colorOf(Rock(i)), 2), on.words(name, x + 12, w.y + 2, 60, 16, 10, kDim);
    x += 18 + 5.4f * float(name.size());
  }
}
}  // namespace

bool ScreenView::open(Panel& panel) {
  char why[256]{};
  int32_t slot = -1;
  panel.surface = lf_renderer_canvas_create_surface(renderer_, panel.wide, panel.high, 0, &slot, why, sizeof why);
  if (panel.surface > 0) {
    LFMaterial m{};
    std::ranges::fill(m.color, 1.0f);
    m.roughness = 0.25f, m.emissive = 1, m.shading_model = LF_SHADING_UNLIT;
    // Paper wants light, though a little can be read without.
    if (panel.light < 1) m.roughness = 0.85f, m.emissive = panel.light, m.shading_model = LF_SHADING_PBR;
    m.albedo_tex = m.emissive_tex = slot, m.normal_tex = m.mr_tex = -1;
    panel.material = lf_renderer_create_material(renderer_, &m, why, sizeof why);
  }
  if (panel.material) return true;
  close(panel);
  std::fprintf(stderr, "Touchscreens cannot be drawn: %s\n", why);
  never_ = true;
  return false;
}

void ScreenView::close(Panel& panel) {
  if (panel.material) lf_renderer_destroy_material(renderer_, std::exchange(panel.material, 0));
  if (panel.surface > 0) lf_renderer_canvas_destroy_surface(renderer_, std::exchange(panel.surface, -1));
}

uint32_t ScreenView::material(const Shown& world, EntityId id, float level, const Touch& touch) {
  if (never_) return 0;
  const auto known = panels_.find(id);
  if (known == panels_.end() && panels_.size() >= kMostPanels) return 0;
  Panel& panel = known == panels_.end() ? panels_[id] : known->second;
  const MapSheet* map = sheetOf(world, id);
  if (!panel.material && map) panel.board = true, panel.wide = uint32_t(MapFace::kWidth), panel.high = uint32_t(MapFace::kHeight), panel.light = 0.12f;
  if (!panel.material && !open(panel)) return panels_.erase(id), 0;
  panel.unseen = 0;
  if (!map && panel.board) return 0;
  const bool powered = level >= 0.5f;
  const Touch here = touch.screen == id ? touch : Touch{};
  if (panel.stale || panel.powered != powered || panel.touch != here) {
    panel.stale = false, panel.powered = powered, panel.touch = here;
    if (map) {
      Sheet on;
      drawMap(on, *map, world.settings(world.on(id)).planetRadius, here.hand.value_or(MapHand{}), {here.x, here.y, here.screen && here.cursor, here.down});
      show(panel, on);
    } else {
      draw(panel, world.screen(id).value_or(ScreenState{}));
    }
  }
  return panel.material;
}

uint32_t ScreenView::face(Face which, uint32_t wide, uint32_t high, float light, bool anew, const std::function<void(Sheet&)>& draw) {
  if (never_) return 0;
  Panel& panel = faces_[which];
  if (!panel.material) {
    panel.wide = wide, panel.high = high, panel.light = light, panel.stale = true;
    if (!open(panel)) return faces_.erase(which), 0;
  }
  if (std::exchange(panel.stale, false) || anew) {
    Sheet on;
    draw(on);
    show(panel, on);
  }
  return panel.material;
}

uint32_t ScreenView::map(const MapSheet& sheet, double radius, const Touch& touch) {
  const auto known = faces_.find(Face::Paper);
  const bool other = std::exchange(paper_, sheet.id) != sheet.id;
  const bool anew = other || known == faces_.end() || known->second.touch != touch;
  const uint32_t made = face(Face::Paper, uint32_t(MapFace::kWidth), uint32_t(MapFace::kHeight), 0.12f, anew, [&](Sheet& on) {
    drawMap(on, sheet, radius, touch.hand.value_or(MapHand{}), {touch.x, touch.y, touch.cursor, touch.down});
  });
  if (made) faces_[Face::Paper].touch = touch;
  return made;
}

void ScreenView::changed(EntityId id) {
  if (const auto it = panels_.find(id); it != panels_.end()) it->second.stale = true;
}

void ScreenView::drawn() {
  for (auto& [id, panel] : panels_) panel.stale |= panel.board;
  if (const auto it = faces_.find(Face::Paper); it != faces_.end()) it->second.stale = true;
}

void ScreenView::rest() {
  std::erase_if(panels_, [this](auto& one) {
    if (++one.second.unseen < kUnseen) return false;
    close(one.second);
    return true;
  });
}

void ScreenView::forget(EntityId id) {
  if (const auto it = panels_.find(id); it != panels_.end()) close(it->second), panels_.erase(it);
}

void ScreenView::clear() {
  for (auto& [id, panel] : panels_) close(panel);
  panels_.clear();
  for (auto& [which, panel] : faces_) close(panel);
  faces_.clear();
}

/// In the order they are listed.
void ScreenView::draw(const Panel& panel, const ScreenState& state) {
  constexpr float W = ScreenLayout::kWidth, H = ScreenLayout::kHeight;
  Sheet on;
  if (!panel.powered) {
    on.box(0, 0, W, H, rgb(14, 16, 20)), on.rim(8, 8, W - 16, H - 16, rgb(45, 50, 60), 2);
    on.words("NO POWER (400 V)", 0, H * 0.42f, W, 36, 24, rgb(190, 90, 60), true);
    on.words("Connect cable to top terminal in Cable mode", 0, H * 0.54f, W, 24, 14, rgb(120, 130, 145), true);
  } else {
    on.box(0, 0, W, H, rgb(18, 22, 30)), on.box(0, 0, W, 50, rgb(26, 33, 46)), on.box(0, 49, W, 2, rgb(58, 130, 214));
    on.words(state.layout.title, 16, 8, 340, 34, 20, rgb(235, 242, 250));
    on.box(376, 18, 12, 12, rgb(54, 218, 124), 6), on.words("RUN", 392, 12, 36, 24, 13, rgb(140, 230, 175));
    const Touch& t = panel.touch;
    const Widget* under = t.screen ? state.layout.button(t.x, t.y) : nullptr;
    const auto& all = state.layout.widgets;
    Heights heights;
    for (size_t i = 0; i < all.size() && i < state.readings.size(); ++i)
      if (all[i].is == Widget::Is::Core && all[i].reads == Widget::Reads::Core) heights.add(state.readings[i]);
    for (size_t i = 0; i < all.size() && i < state.readings.size(); ++i)
      if (all[i].is == Widget::Is::Core) all[i].reads == Widget::Reads::Line ? section(on, all[i], state.readings[i]) : core(on, all[i], state.readings[i], heights);
    for (size_t i = 0; i < all.size(); ++i)
      widget(on, all[i], i < state.readings.size() ? state.readings[i] : Reading{0, Reading::Is::Nothing}, &all[i] == under, &all[i] == under && t.down);
    if (t.cursor)
      for (const auto& [r, color] : {std::pair{13.0f, rgb(10, 14, 20)}, {11.0f, kWhite}, {4.0f, rgb(58, 130, 214)}}) on.box(t.x - r, t.y - r, 2 * r, 2 * r, color, r);
  }
  show(panel, on);
}

void ScreenView::show(const Panel& panel, const Sheet& on) {
  std::vector<LFCanvasItem> items;
  for (const Sheet::Item& i : on.items) {
    items.push_back(i.is);
    if (i.is.kind == 3) items.back().text = i.text.c_str();
  }
  lf_renderer_canvas_draw_items(renderer_, panel.surface, items.data(), uint32_t(items.size()));
}

}  // namespace forge
