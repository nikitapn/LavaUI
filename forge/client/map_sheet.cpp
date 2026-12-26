#include "forge/client/map_sheet.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>

#include "forge/radio.hpp"

namespace forge {

namespace {
constexpr uint32_t rgb(uint32_t r, uint32_t g, uint32_t b) { return r | g << 8 | b << 16 | 0xff000000u; }
constexpr float kEdge = MapFace::kSheet;
constexpr uint32_t kPaper = rgb(24, 52, 92), kFine = rgb(34, 66, 110), kGrid = rgb(58, 96, 146), kInk = rgb(226, 236, 248), kFaint = rgb(140, 170, 208);
constexpr std::array<uint32_t, MapStroke::kColors> kPencils{rgb(226, 236, 248), rgb(250, 214, 92), rgb(255, 122, 108), rgb(120, 224, 140)};
constexpr std::array<uint32_t, MapPin::kKinds> kPins{rgb(255, 255, 255), rgb(255, 110, 96), rgb(120, 220, 240), rgb(30, 26, 24), rgb(245, 170, 80), rgb(250, 214, 92)};

/// What of a line is on the paper.
void inside(Sheet& on, MapPoint a, MapPoint b, uint32_t color, float wide) {
  float from = 0, to = 1;
  const float dx = b.x - a.x, dy = b.y - a.y;
  for (const auto& [way, room] : {std::pair{-dx, a.x}, {dx, kEdge - a.x}, {-dy, a.y}, {dy, kEdge - a.y}}) {
    if (way == 0) {
      if (room < 0) return;
    } else if (way < 0) {
      from = std::max(from, room / way);
    } else {
      to = std::min(to, room / way);
    }
  }
  if (from < to) on.line(a.x + dx * from, a.y + dy * from, a.x + dx * to, a.y + dy * to, color, wide);
}

void ring(Sheet& on, MapPoint p, float r, int sides, uint32_t color, float wide, float turn = 0) {
  const auto at = [&](int i) {
    const float a = turn + 2 * std::numbers::pi_v<float> * float(i) / float(sides);
    return MapPoint{p.x + r * std::sin(a), p.y - r * std::cos(a)};
  };
  for (int i = 0; i < sides; ++i) inside(on, at(i), at(i + 1), color, wide);
}

void symbol(Sheet& on, MapPin::Is is, MapPoint p) {
  using Is = MapPin::Is;
  const uint32_t color = kPins[size_t(is)];
  constexpr float quarter = std::numbers::pi_v<float> / 4;
  const auto dot = [&](float r, uint32_t c) { on.box(p.x - r, p.y - r, 2 * r, 2 * r, c, r); };
  switch (is) {
    case Is::Base: ring(on, p, 10, 4, color, 2.5f, quarter), dot(2.5f, color); break;
    case Is::Vor: ring(on, p, 11, 6, color, 2.5f, quarter * 2), dot(3, color); break;
    case Is::Core: ring(on, p, 8, 16, color, 2.5f), dot(3, color); break;
    case Is::Oil: dot(8, color), ring(on, p, 9, 16, kInk, 2); break;
    case Is::Ore: ring(on, p, 10, 4, color, 3), dot(2.5f, color); break;
    case Is::Mark:
      inside(on, {p.x - 7, p.y - 7}, {p.x + 7, p.y + 7}, color, 3), inside(on, {p.x - 7, p.y + 7}, {p.x + 7, p.y - 7}, color, 3);
      break;
  }
}

/// 1, 2 or 5 and noughts, so that so many points are at least `most` apart.
float round(float metresEach, float most) {
  const float want = metresEach * most, ten = std::pow(10.0f, std::floor(std::log10(want)));
  for (const float n : {1.0f, 2.0f, 5.0f})
    if (n * ten >= want) return n * ten;
  return 10 * ten;
}
std::string metres(float m) {
  char text[32];
  if (std::abs(m) >= 1000) std::snprintf(text, sizeof text, std::fmod(std::abs(m), 1000.0f) < 1 ? "%.0f km" : "%.1f km", double(m / 1000));
  else std::snprintf(text, sizeof text, "%.0f m", double(m));
  return text;
}
std::string degrees(double d) {
  char text[16];
  std::snprintf(text, sizeof text, "%03d\u00b0", int(std::lround(d)) % 360);
  return text;
}
}  // namespace

void drawMap(Sheet& on, const MapSheet& s, double radius, const MapHand& hand, const MapCursor& cursor) {
  const auto seen = [&](MapPoint p) { return hand.seen(s, p); };
  const auto there = [](MapPoint p) { return p.x >= 0 && p.x <= kEdge && p.y >= 0 && p.y <= kEdge; };
  const float each = s.span / hand.zoom / kEdge;
  on.box(0, 0, kEdge, kEdge, kPaper);
  const float step = round(each, 90);
  const MapPoint low = hand.under(s, 0, kEdge), high = hand.under(s, kEdge, 0);
  for (const bool fine : {true, false}) {
    const float by = fine ? step / 5 : step;
    for (float m = std::ceil(low.x / by) * by; m <= high.x; m += by) on.box(std::round(seen({m, 0}).x), 0, 1, kEdge, fine ? kFine : kGrid);
    for (float m = std::ceil(low.y / by) * by; m <= high.y; m += by) on.box(0, std::round(seen({0, m}).y), kEdge, 1, fine ? kFine : kGrid);
  }

  for (const MapStroke& line : s.strokes)
    for (size_t i = 0; i + 1 < line.points.size(); ++i) {
      const auto& [a, b] = std::tie(line.points[i], line.points[i + 1]);
      inside(on, seen({float(a[0]), float(a[1])}), seen({float(b[0]), float(b[1])}), kPencils[line.color], 3);
    }
  for (size_t i = 0; i + 1 < hand.line.size(); ++i) inside(on, seen(hand.line[i]), seen(hand.line[i + 1]), kPencils[hand.color % kPencils.size()], 3);
  for (const MapRay& r : s.rays) {
    const MapPoint a = seen(r.at), b = seen(endOf(s, r, radius));
    inside(on, a, b, kInk, 1.8f);
    const float all = std::hypot(b.x - a.x, b.y - a.y);
    if (all < 60) continue;
    const MapPoint by{a.x + (b.x - a.x) * 70 / all, a.y + (b.y - a.y) * 70 / all};
    if (there(by)) on.box(by.x - 19, by.y - 10, 38, 20, kPaper, 4), on.words(degrees(double(r.bearing)), by.x - 24, by.y - 10, 48, 20, 15, kInk, true);
  }
  for (const MapPin& p : s.pins) {
    const MapPoint at = seen(p.at);
    if (!there(at)) continue;
    symbol(on, p.is, at);
    if (hand.tool == MapHand::Tool::Bearing && hand.from == p.id) ring(on, at, 17, 24, kPencils[1], 3);
    if (!p.label.empty()) on.words(p.label, at.x + 15, at.y - 11, 200, 22, 17, kInk);
  }

  // A rose and a scale, in the corners.
  constexpr MapPoint rose{kEdge - 58, 62};
  ring(on, rose, 34, 36, kFaint, 1.5f);
  for (int i = 0; i < 8; ++i) {
    const float a = std::numbers::pi_v<float> / 4 * float(i), from = i % 2 ? 28.0f : 22.0f;
    on.line(rose.x + from * std::sin(a), rose.y - from * std::cos(a), rose.x + 34 * std::sin(a), rose.y - 34 * std::cos(a), kFaint, 1.5f);
  }
  on.line(rose.x, rose.y + 18, rose.x, rose.y - 18, kInk, 2), on.line(rose.x, rose.y - 18, rose.x - 6, rose.y - 8, kInk, 2), on.line(rose.x, rose.y - 18, rose.x + 6, rose.y - 8, kInk, 2);
  on.words("N", rose.x - 10, rose.y - 56, 20, 20, 16, kInk, true), on.words("E", rose.x + 36, rose.y - 10, 18, 20, 14, kFaint, true);
  on.words("S", rose.x - 10, rose.y + 35, 20, 18, 14, kFaint, true), on.words("W", rose.x - 54, rose.y - 10, 18, 20, 14, kFaint, true);
  const float wide = step / each;
  on.box(20, kEdge - 26, wide, 3, kInk), on.box(20, kEdge - 32, 2, 12, kInk), on.box(18 + wide, kEdge - 32, 2, 12, kInk);
  on.words(metres(step), 20, kEdge - 54, wide, 20, 15, kInk, true);

  if (hand.tool == MapHand::Tool::Ruler && hand.a) {
    const MapPoint to = hand.b ? *hand.b : cursor.there && cursor.x < kEdge ? hand.under(s, cursor.x, cursor.y) : *hand.a, a = seen(*hand.a), b = seen(to);
    inside(on, a, b, kPencils[1], 2);
    for (const MapPoint p : {a, b})
      if (there(p)) on.box(p.x - 4, p.y - 4, 8, 8, kPencils[1], 4);
  }

  // What lies beside it.
  on.box(kEdge, 0, MapFace::kWidth - kEdge, MapFace::kHeight, rgb(58, 46, 36)), on.box(kEdge, 0, 3, MapFace::kHeight, rgb(36, 28, 22));
  const float left = kEdge + 8, room = MapFace::kWidth - left - 12;
  for (const MapHand::Button& k : hand.buttons()) {
    const bool under = cursor.there && cursor.x >= k.x && cursor.x < k.x + k.w && cursor.y >= k.y && cursor.y < k.y + k.h;
    on.box(k.x, k.y, k.w, k.h, k.lit ? rgb(226, 178, 84) : under ? rgb(122, 100, 80) : rgb(92, 74, 58), 6);
    on.words(k.title, k.x, k.y, k.w, k.h, k.w < 60 ? 18 : 16, k.lit ? rgb(36, 28, 22) : rgb(246, 238, 226), true);
  }
  const auto say = [&](std::string text, float y, float size = 15, uint32_t color = rgb(246, 238, 226)) { on.words(std::move(text), left, y, room, size + 8, size, color); };
  const auto field = [&](const std::string& text, float y) { on.box(left, y, room, 38, rgb(246, 240, 226), 5), on.words(text + "|", left + 10, y, room - 20, 38, 18, rgb(36, 28, 22)); };
  constexpr uint32_t kSoft = rgb(206, 188, 166);
  switch (hand.tool) {
    case MapHand::Tool::Pin: field(hand.label, 246), say("Click the map to put it there", 620, 14, kSoft); break;
    case MapHand::Tool::Bearing: {
      const auto pin = std::ranges::find(s.pins, hand.from.value_or(0), &MapPin::id);
      say(pin == s.pins.end() ? "1. Click a pin" : "From " + (pin->label.empty() ? std::string("a pin") : pin->label), 160);
      say("2. Degrees, 0 north, 90 east", 190, 14, kSoft), field(hand.degrees, 246);
      break;
    }
    case MapHand::Tool::Pencil: say("Hold the button and draw", 262, 14, kSoft); break;
    case MapHand::Tool::Ruler:
      say(!hand.a ? "Click a first place" : !hand.b ? "Click the other one" : "Between the two:", 166, 14, kSoft);
      if (hand.a && hand.b) {
        char text[32];
        std::snprintf(text, sizeof text, "%.0f m", metresBetween(s, *hand.a, *hand.b, radius));
        say(text, 196, 34), say("bearing " + degrees(bearing(offSheet(s, *hand.a, radius), offSheet(s, *hand.b, radius), radius)), 246, 20);
      }
      break;
    case MapHand::Tool::Erase: say("Click what is to go", 166, 14, kSoft); break;
    case MapHand::Tool::Zoom: say("Click the map to look closer", 166, 14, kSoft); break;
  }
  if (cursor.there && cursor.x < kEdge) {
    const float r = cursor.down ? 7 : 10;
    for (const auto& [color, w] : {std::pair{rgb(10, 20, 36), 5.0f}, {rgb(255, 255, 255), 2.0f}})
      on.line(cursor.x - r, cursor.y, cursor.x + r, cursor.y, color, w), on.line(cursor.x, cursor.y - r, cursor.x, cursor.y + r, color, w);
  } else if (cursor.there) {
    for (const auto& [r, color] : {std::pair{9.0f, rgb(20, 16, 12)}, {7.0f, rgb(255, 255, 255)}}) on.box(cursor.x - r, cursor.y - r, 2 * r, 2 * r, color, r);
  }
}

}  // namespace forge
