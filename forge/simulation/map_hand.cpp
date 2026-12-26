// What one draws on a map with, as it lies beside the sheet.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <utility>

#include "forge/map.hpp"

namespace forge {

namespace {
constexpr float kLeft = MapFace::kSheet + 8, kWide = MapFace::kWidth - kLeft - 8;
/// What a button does: a tool, a kind of pin, a colour, a letter by its code, or
/// one of these.
enum Does { kTool = 0, kKind = 10, kColor = 20, kDelete = 30, kDraw, kLarger, kSmaller, kWhole, kLetter = 100 };
constexpr float kCloseBy = 14;  ///< points
}  // namespace

std::vector<MapHand::Button> MapHand::buttons() const {
  std::vector<Button> out;
  const auto row = [&](float y, float h, int across, int from, std::initializer_list<const char*> titles, int lit) {
    const float w = kWide / float(across);
    int i = 0;
    for (const char* t : titles) out.push_back({kLeft + w * float(i % across), y + h * float(i / across), w - 4, h - 4, t, from + i, i == lit}), ++i;
  };
  row(8, 44, 2, kTool, {"PIN", "BEARING", "PENCIL", "RULER", "ERASE", "ZOOM"}, int(tool));
  constexpr float kUnder = 156;
  const auto keys = [&](float y, std::string_view all, int across, float h) {
    const float w = kWide / float(across);
    int i = 0;
    for (const char c : all) out.push_back({kLeft + w * float(i % across), y + h * float(i / across), w - 4, h - 4, c == ' ' ? "_" : std::string(1, c), kLetter + c, false}), ++i;
    return Button{kLeft + w * float(i % across), y + h * float(i / across), w * float(across - i % across) - 4, h - 4, "DEL", kDelete, false};
  };
  if (tool == Tool::Pin) {
    row(kUnder, 40, 3, kKind, {"BASE", "VOR", "CORE", "OIL", "ORE", "MARK"}, int(kind));
    out.push_back(keys(kUnder + 142, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-. ", 6, 44));
  } else if (tool == Tool::Bearing) {
    out.push_back(keys(kUnder + 142, "1234567890", 3, 56));
    out.push_back({kLeft, kUnder + 142 + 4 * 56 + 8, kWide - 4, 60, "DRAW THE LINE", kDraw, from.has_value() && !degrees.empty()});
  } else if (tool == Tool::Pencil) {
    row(kUnder, 48, 2, kColor, {"GREY", "BLUE", "RED", "GREEN"}, int(color));
  } else if (tool == Tool::Zoom) {
    out.push_back({kLeft, kUnder + 60, kWide / 2 - 4, 60, "+", kLarger}), out.push_back({kLeft + kWide / 2, kUnder + 60, kWide / 2 - 4, 60, "-", kSmaller});
    out.push_back({kLeft, kUnder + 124, kWide - 4, 48, "WHOLE SHEET", kWhole});
  }
  return out;
}

MapPoint MapHand::under(const MapSheet& s, float x, float y) const {
  const float each = s.span / zoom / MapFace::kSheet;
  return {middle.x + (x - MapFace::kSheet / 2) * each, middle.y - (y - MapFace::kSheet / 2) * each};
}
MapPoint MapHand::seen(const MapSheet& s, MapPoint at) const {
  const float each = s.span / zoom / MapFace::kSheet;
  return {MapFace::kSheet / 2 + (at.x - middle.x) / each, MapFace::kSheet / 2 - (at.y - middle.y) / each};
}

namespace {
/// It never looks past the edge of the paper.
void keepOn(MapHand& hand, const MapSheet& s) {
  hand.zoom = std::clamp(hand.zoom, 1.0f, 16.0f);
  const float most = s.span / 2 * (1 - 1 / hand.zoom);
  hand.middle = {std::clamp(hand.middle.x, -most, most), std::clamp(hand.middle.y, -most, most)};
}
float apart(MapPoint a, MapPoint b) { return std::hypot(a.x - b.x, a.y - b.y); }
/// From a point to a line between two others.
float apart(MapPoint p, MapPoint a, MapPoint b) {
  const float dx = b.x - a.x, dy = b.y - a.y, all = dx * dx + dy * dy;
  const float t = all > 0 ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / all, 0.0f, 1.0f) : 0;
  return apart(p, {a.x + dx * t, a.y + dy * t});
}
}  // namespace

std::optional<MapEdit> MapHand::type(const MapSheet& sheet, char key) {
  const int what = key == '\b' ? kDelete : key == '\n' ? kDraw : kLetter + (key >= 'a' && key <= 'z' ? key - 'a' + 'A' : key);
  for (const Button& b : buttons())
    if (b.does == what) return does(sheet, what);
  return std::nullopt;
}

std::optional<MapEdit> MapHand::does(const MapSheet& sheet, int what) {
  std::string& text = tool == Tool::Bearing ? degrees : label;
  if (what >= kLetter) {
    if (text.size() < (tool == Tool::Bearing ? 3 : MapPin::kLongest)) text.push_back(char(what - kLetter));
  } else if (what == kDelete) {
    if (!text.empty()) text.pop_back();
  } else if (what == kDraw) {
    int now = 0;
    const auto pin = std::ranges::find(sheet.pins, from.value_or(0), &MapPin::id);
    if (pin == sheet.pins.end() || degrees.empty() || std::from_chars(degrees.data(), degrees.data() + degrees.size(), now).ec != std::errc{} || now > 360) return std::nullopt;
    degrees.clear();
    return MapRay{.at = pin->at, .bearing = float(now % 360)};
  } else if (what == kLarger || what == kSmaller || what == kWhole) {
    zoom = what == kWhole ? 1 : what == kLarger ? zoom * 2 : zoom / 2;
    keepOn(*this, sheet);
  } else if (what >= kColor) {
    color = uint8_t(what - kColor);
  } else if (what >= kKind) {
    kind = MapPin::Is(what - kKind);
  } else {
    tool = Tool(what), a.reset(), b.reset(), line.clear(), drawing = false;
  }
  return std::nullopt;
}

std::optional<MapEdit> MapHand::press(const MapSheet& sheet, double radius, float x, float y) {
  if (x >= MapFace::kSheet) {
    for (const Button& k : buttons())
      if (x >= k.x && x < k.x + k.w && y >= k.y && y < k.y + k.h) return does(sheet, k.does);
    return std::nullopt;
  }
  const MapPoint at = under(sheet, x, y), here{x, y};
  const auto nearest = [&]() -> const MapPin* {
    const MapPin* best = nullptr;
    for (const MapPin& p : sheet.pins)
      if (const float far = apart(seen(sheet, p.at), here); far < kCloseBy && (!best || far < apart(seen(sheet, best->at), here))) best = &p;
    return best;
  };
  switch (tool) {
    case Tool::Pin: {
      const MapPin made{.at = at, .is = kind, .label = label};
      label.clear();
      return made;
    }
    case Tool::Bearing:
      if (const MapPin* p = nearest()) from = p->id;
      return std::nullopt;
    case Tool::Pencil: line = {at}, drawing = true; return std::nullopt;
    case Tool::Ruler:
      // From pin to pin where there are any.
      if (const MapPin* p = nearest(); !a || b) a = p ? p->at : at, b.reset();
      else b = p ? p->at : at;
      return std::nullopt;
    case Tool::Zoom:
      middle = at, zoom *= 2, keepOn(*this, sheet);
      return std::nullopt;
    case Tool::Erase: break;
  }
  if (const MapPin* p = nearest()) return MapErase{p->id};
  uint32_t best = 0;
  float far = kCloseBy;
  const auto line = [&](uint32_t id, MapPoint p, MapPoint q) {
    if (const float now = apart(here, seen(sheet, p), seen(sheet, q)); now < far) far = now, best = id;
  };
  for (const MapStroke& s : sheet.strokes)
    for (size_t i = 0; i + 1 < s.points.size(); ++i) line(s.id, {float(s.points[i][0]), float(s.points[i][1])}, {float(s.points[i + 1][0]), float(s.points[i + 1][1])});
  for (const MapRay& r : sheet.rays) line(r.id, r.at, endOf(sheet, r, radius));
  return best ? std::optional<MapEdit>(MapErase{best}) : std::nullopt;
}

void MapHand::drag(const MapSheet& sheet, float x, float y) {
  if (!drawing) return;
  const MapPoint at = under(sheet, std::clamp(x, 0.0f, MapFace::kSheet), std::clamp(y, 0.0f, MapFace::kSheet));
  if (apart(seen(sheet, at), seen(sheet, line.back())) < 3) return;
  line.push_back(at);
  // Every other one goes when there are too many: a long line has less detail.
  if (line.size() <= MapStroke::kMost) return;
  std::vector<MapPoint> less;
  for (size_t i = 0; i < line.size(); i += 2) less.push_back(line[i]);
  if (line.size() % 2 == 0) less.push_back(line.back());
  line = std::move(less);
}

void MapHand::closer(const MapSheet& sheet, float times, float x, float y) {
  x = std::min(x, MapFace::kSheet);
  const MapPoint was = under(sheet, x, y);
  zoom = std::clamp(zoom * times, 1.0f, 16.0f);
  const MapPoint now = under(sheet, x, y);
  middle = {middle.x + was.x - now.x, middle.y + was.y - now.y};
  keepOn(*this, sheet);
}

std::optional<MapEdit> MapHand::release() {
  if (!std::exchange(drawing, false)) return std::nullopt;
  MapStroke made{.color = color};
  for (const MapPoint p : std::exchange(line, {})) made.points.push_back({int16_t(std::lround(p.x)), int16_t(std::lround(p.y))});
  if (made.points.size() < 2) return std::nullopt;
  return made;
}

}  // namespace forge
