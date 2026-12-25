#include "forge/client/screen_view.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>
#include <vector>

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

/// What is drawn, with the words it is drawn from.
struct Sheet {
  struct Item {
    LFCanvasItem is;
    std::string text;
  };
  std::vector<Item> items;

  void box(float x, float y, float w, float h, uint32_t color, float radius = 0) { items.push_back({{radius > 0 ? 1u : 0u, x, y, w, h, color, radius, 0, nullptr}, {}}); }
  void rim(float x, float y, float w, float h, uint32_t color, uint32_t wide = 1) { items.push_back({{2, x, y, w, h, color, 0, wide, nullptr}, {}}); }
  void words(std::string s, float x, float y, float w, float h, float size, uint32_t color, bool middle = false) {
    items.push_back({{3, x, y, w, h, color, size, middle ? 1u : 0u, nullptr}, std::move(s)});
  }
};

std::string shown(const Widget& w, const Reading& r) {
  if (r.is != Reading::Is::Good) return r.is == Reading::Is::Offline ? "BAD COMM" : "NO SIGNAL";
  char text[48];
  std::snprintf(text, sizeof text, w.reads == Widget::Reads::Open ? "%.0f" : "%.2f", double(r.value));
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
    case Widget::Is::Button:
      on.box(w.x, w.y, w.w, w.h, pressed ? kWhite : lit ? brighter(accent) : accent, 7);
      if (lit) on.rim(w.x, w.y, w.w, w.h, kWhite, 2);
      on.words(w.title, w.x + 6, w.y + 2, w.w - 12, w.h - 4, w.h <= 36 ? 13 : 16, pressed ? rgb(18, 22, 30) : rgb(250, 252, 255), true);
      break;
  }
}
}  // namespace

bool ScreenView::open(Panel& panel) {
  char why[256]{};
  int32_t slot = -1;
  panel.surface = lf_renderer_canvas_create_surface(renderer_, uint32_t(ScreenLayout::kWidth), uint32_t(ScreenLayout::kHeight), 0, &slot, why, sizeof why);
  if (panel.surface > 0) {
    LFMaterial m{};
    std::ranges::fill(m.color, 1.0f);
    m.roughness = 0.25f, m.emissive = 1, m.shading_model = LF_SHADING_UNLIT;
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
  if (!panel.material && !open(panel)) return panels_.erase(id), 0;
  panel.unseen = 0;
  const bool powered = level >= 0.5f;
  const Touch here = touch.screen == id ? touch : Touch{};
  if (panel.stale || panel.powered != powered || panel.touch != here) {
    panel.stale = false, panel.powered = powered, panel.touch = here;
    draw(panel, world.screen(id).value_or(ScreenState{}));
  }
  return panel.material;
}

void ScreenView::changed(EntityId id) {
  if (const auto it = panels_.find(id); it != panels_.end()) it->second.stale = true;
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
}

/// As the Swift engine draws them (HMIController.swift).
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
    for (size_t i = 0; i < all.size(); ++i)
      widget(on, all[i], i < state.readings.size() ? state.readings[i] : Reading{0, Reading::Is::Nothing}, &all[i] == under, &all[i] == under && t.down);
    if (t.cursor)
      for (const auto& [r, color] : {std::pair{13.0f, rgb(10, 14, 20)}, {11.0f, kWhite}, {4.0f, rgb(58, 130, 214)}}) on.box(t.x - r, t.y - r, 2 * r, 2 * r, color, r);
  }
  std::vector<LFCanvasItem> items;
  for (const Sheet::Item& i : on.items) {
    items.push_back(i.is);
    if (i.is.kind == 3) items.back().text = i.text.c_str();
  }
  lf_renderer_canvas_draw_items(renderer_, panel.surface, items.data(), uint32_t(items.size()));
}

}  // namespace forge
