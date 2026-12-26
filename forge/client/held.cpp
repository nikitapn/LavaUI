#include "forge/client/held.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>

#include "forge/client/map_sheet.hpp"
#include "forge/client/part_models.hpp"

namespace forge {

namespace {
constexpr float kPi = std::numbers::pi_v<float>;
/// Where the engine draws on them, as tools/forge-parts/make_held.py made them.
constexpr Vec3 kDial{0, 0.050f, 0.0205f}, kDisplay{0, -0.062f, 0.0215f}, kSheet{0, -0.010f, 0.0042f};
constexpr float kDialWide = 0.0555f, kDisplayWide = 0.056f, kDisplayHigh = 0.026f;
constexpr uint32_t kFace = 512, kGlassWide = 448, kGlassHigh = 208;

constexpr uint32_t rgb(uint32_t r, uint32_t g, uint32_t b) { return r | g << 8 | b << 16 | 0xff000000u; }

uint32_t make(LFRenderer* renderer, const Mesh& m) {
  char why[256]{};
  return lf_renderer_create_mesh(renderer, m.vertices.data(), uint32_t(m.vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
}
Mesh plate(float wide, float high) {
  Mesh m;
  for (const auto& [x, y] : {std::pair{-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}}) m.vertices.push_back({{x * wide, y * high, 0}, {0, 0, 1}, {(x + 1) / 2, (1 - y) / 2}});
  m.indices = {0, 1, 2, 0, 2, 3};
  return m;
}
Mesh disc(float r) {
  constexpr uint32_t kSides = 72;
  Mesh m;
  m.vertices.push_back({{0, 0, 0}, {0, 0, 1}, {0.5f, 0.5f}});
  for (uint32_t i = 0; i < kSides; ++i) {
    const float a = 2 * kPi * float(i) / kSides, x = std::cos(a), y = std::sin(a);
    m.vertices.push_back({{x * r, y * r, 0}, {0, 0, 1}, {(1 + x) / 2, (1 - y) / 2}});
    m.indices.insert(m.indices.end(), {0, i + 1, (i + 1) % kSides + 1});
  }
  return m;
}

/// Letters of lines, for they stand all round the card: 4 wide and 6 high, by
/// the corners each goes along.
struct Stroke {
  char is;
  std::vector<std::vector<std::array<float, 2>>> lines;
};
const std::vector<Stroke>& strokes() {
  static const std::vector<Stroke> all{
      {'N', {{{0, 6}, {0, 0}, {4, 6}, {4, 0}}}}, {'E', {{{4, 0}, {0, 0}, {0, 6}, {4, 6}}, {{0, 3}, {3, 3}}}},
      {'S', {{{4, 0.6f}, {3, 0}, {1, 0}, {0, 1}, {0, 2.2f}, {1, 3}, {3, 3}, {4, 3.8f}, {4, 5}, {3, 6}, {1, 6}, {0, 5.4f}}}}, {'W', {{{0, 0}, {1, 6}, {2, 2}, {3, 6}, {4, 0}}}},
      {'0', {{{1, 0}, {3, 0}, {4, 1.5f}, {4, 4.5f}, {3, 6}, {1, 6}, {0, 4.5f}, {0, 1.5f}, {1, 0}}}}, {'1', {{{1, 1}, {2, 0}, {2, 6}}}},
      {'2', {{{0, 1}, {1, 0}, {3, 0}, {4, 1}, {4, 2.2f}, {0, 6}, {4, 6}}}}, {'3', {{{0, 0}, {4, 0}, {2, 2.4f}, {3.4f, 2.6f}, {4, 4}, {3.4f, 5.6f}, {2, 6}, {0, 5.4f}}}},
      {'4', {{{3, 6}, {3, 0}, {0, 4}, {4, 4}}}}, {'5', {{{4, 0}, {0.4f, 0}, {0, 2.6f}, {2.4f, 2.2f}, {4, 3.4f}, {4, 4.8f}, {2.6f, 6}, {0, 5.4f}}}},
      {'6', {{{3.4f, 0}, {1, 1.6f}, {0, 4}, {1, 6}, {3, 6}, {4, 4.6f}, {3, 3}, {0.4f, 3.4f}}}}};
  return all;
}

/// The card: every ten degrees, and a number for every thirty in tens of them.
void drawCard(Sheet& on) {
  constexpr float kMid = kFace / 2.0f;
  constexpr uint32_t kInk = rgb(238, 234, 220), kDim = rgb(150, 150, 142), kNorth = rgb(255, 92, 74);
  on.box(0, 0, kFace, kFace, rgb(20, 24, 28));
  const auto place = [&](float degrees, float r, float aside) {
    const float a = degrees * kPi / 180;
    return MapPoint{kMid + r * std::sin(a) + aside * std::cos(a), kMid - r * std::cos(a) + aside * std::sin(a)};
  };
  const auto line = [&](MapPoint a, MapPoint b, uint32_t color, float wide) { on.line(a.x, a.y, b.x, b.y, color, wide); };
  for (int d = 0; d < 360; d += 5) line(place(float(d), 250, 0), place(float(d), d % 30 == 0 ? 218 : d % 10 == 0 ? 228 : 238, 0), d % 10 ? kDim : kInk, d % 30 == 0 ? 5 : 3);
  for (int d = 0; d < 360; d += 30) {
    const std::string text = d % 90 == 0 ? std::string(1, "NESW"[d / 90]) : std::to_string(d / 10);
    const float size = d % 90 == 0 ? 9.0f : 5.0f, wide = float(text.size()) * 5.4f - 1.4f, thick = d % 90 == 0 ? 7 : 4.5f;
    for (size_t k = 0; k < text.size(); ++k)
      for (const Stroke& s : strokes())
        if (s.is == text[k])
          for (const auto& along : s.lines)
            for (size_t i = 0; i + 1 < along.size(); ++i) {
              const auto at = [&](std::array<float, 2> p) { return place(float(d), 206 - p[1] * size, (float(k) * 5.4f + p[0] - wide / 2) * size); };
              line(at(along[i]), at(along[i + 1]), d == 0 ? kNorth : kInk, thick);
            }
  }
  for (int d = 0; d < 360; d += 10) line(place(float(d), 100, 0), place(float(d + 10), 100, 0), rgb(60, 66, 70), 2);
}

void drawDisplay(Sheet& on, const Held& h) {
  constexpr uint32_t kLit = rgb(255, 188, 72), kDim = rgb(120, 86, 34);
  on.box(0, 0, kGlassWide, kGlassHigh, rgb(24, 18, 8));
  if (!h.station) {
    on.words("NO SIGNAL", 0, 50, kGlassWide, 60, 50, kLit, true), on.words("go higher, or nearer", 0, 126, kGlassWide, 30, 24, kDim, true);
    return;
  }
  char text[32];
  on.words(h.station->call, 20, 14, 200, 76, 72, kLit);
  std::snprintf(text, sizeof text, "%03d\u00b0", int(std::lround(h.station->bearing)) % 360);
  on.words(text, 214, 14, 220, 76, 72, kLit);
  on.words("FROM", 216, 88, 100, 24, 20, kDim);
  std::snprintf(text, sizeof text, "%zu / %zu", h.which + 1, h.of);
  on.words(text, 22, 88, 160, 24, 20, kDim);
  const float much = std::clamp(h.station->signal, 0.0f, 1.0f);
  constexpr int kBars = 20;
  for (int i = 0; i < kBars; ++i) on.box(22 + 15 * float(i), 132, 11, 48, float(i) < much * kBars ? kLit : rgb(50, 37, 16), 2);
  std::snprintf(text, sizeof text, "%.0f %%", double(much) * 100);
  on.words(text, 334, 138, 104, 36, 32, kLit);
}

/// Between two ways of holding something.
Quat between(const Quat& a, const Quat& b, float t) {
  const float s = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -1.0f : 1.0f;
  return normalized(Quat{a.x + (s * b.x - a.x) * t, a.y + (s * b.y - a.y) * t, a.z + (s * b.z - a.z) * t, a.w + (s * b.w - a.w) * t});
}
}  // namespace

float HeldView::reach(float fovY, float aspect) {
  constexpr float kWide = kPaper * 1.05f, kHigh = kPaper * MapFace::kHeight / MapFace::kWidth * 1.05f;
  return std::max(kHigh, kWide / aspect) / 2 / std::tan(fovY / 2);
}

bool HeldView::read(LFRenderer* renderer, const std::filesystem::path& file, std::vector<Piece>& into, std::string& error) {
  std::vector<ModelNode> nodes;
  if (!readModel(file, nodes, error)) return false;
  for (const ModelNode& n : nodes)
    if (const uint32_t mesh = make(renderer, n.mesh)) into.push_back({n.name, n.at, n.color, n.metallic, n.roughness, mesh});
  return true;
}

bool HeldView::open(LFRenderer* renderer, const std::filesystem::path& models, std::string& error) {
  dial_ = make(renderer, disc(kDialWide)), display_ = make(renderer, plate(kDisplayWide, kDisplayHigh));
  paper_ = make(renderer, plate(kPaper / 2, kPaper / 2 * MapFace::kHeight / MapFace::kWidth));
  return read(renderer, models / "receiver.glb", receiver_, error) && read(renderer, models / "clipboard.glb", clipboard_, error);
}

void HeldView::close(LFRenderer* renderer) {
  for (auto* all : {&receiver_, &clipboard_}) {
    for (const Piece& p : *all) lf_renderer_destroy_mesh(renderer, p.mesh);
    all->clear();
  }
  for (uint32_t* mesh : {&dial_, &display_, &paper_})
    if (*mesh) lf_renderer_destroy_mesh(renderer, std::exchange(*mesh, 0));
}

void HeldView::carried(InHand what, const Pose& at, float card, ScreenView& screens, std::vector<LFInstance>& into) const {
  const auto put = [&](uint32_t mesh, Vec3 where, float turned) -> LFInstance& {
    LFInstance& i = into.emplace_back();
    i = {};
    std::ranges::copy(placed({at.at + DVec3(at.turn.turn(where)), at.turn * Camera::about({0, 0, 1}, turned)}, {1, 1, 1}, {}), i.model);
    std::ranges::fill(i.color, 1.0f);
    i.mesh = mesh, i.roughness = 0.6f;
    return i;
  };
  const bool map = what == InHand::Map;
  for (const Piece& p : map ? clipboard_ : receiver_) {
    // The hands of the model are for whoever looks out of its eyes.
    if (p.name.starts_with("radial") || p.name.starts_with("hand") || p.name.starts_with("sleeve")) continue;
    LFInstance& i = put(p.mesh, p.at, p.name.starts_with("needle") ? card : 0);
    i.color[0] = p.color.x, i.color[1] = p.color.y, i.color[2] = p.color.z, i.metallic = p.metallic, i.roughness = p.roughness;
  }
  if (map) {
    LFInstance& i = put(paper_, kSheet, 0);
    i.color[0] = 0.05f, i.color[1] = 0.10f, i.color[2] = 0.27f;
  } else {
    put(dial_, kDial, card).material = screens.face(ScreenView::Face::Card, kFace, kFace, 0.35f, false, drawCard);
    LFInstance& i = put(display_, kDisplay, 0);
    i.color[0] = 0.30f, i.color[1] = 0.17f, i.color[2] = 0.03f, i.emissive = 0.5f;
  }
}

void HeldView::draw(const Held& h, const Shown& world, const Camera& from, ScreenView& screens, std::vector<LFInstance>& into) const {
  using What = Held::What;
  if (h.what == What::None || h.out <= 0) return;
  const bool map = h.what == What::Map;
  const auto eased = [](float t) { return t * t * (3 - 2 * t); };
  const float out = eased(h.out), up = map ? eased(h.up) : 0;
  // Low to a side, leaned back as one looks down on it.
  // Nearer to the middle where the picture is narrow.
  const float aside = 0.155f * std::min(1.0f, screens.aspect / 1.7f);
  const Vec3 low = map ? Vec3{-aside, -0.165f, -0.50f} : Vec3{aside, -0.092f, -0.49f};
  const Quat leans = map ? Camera::about({0, 1, 0}, 0.30f) * Camera::about({1, 0, 0}, -0.55f) : Camera::about({0, 1, 0}, -0.22f) * Camera::about({1, 0, 0}, -0.30f);
  const Vec3 near = Vec3{0, 0, -reach(from.fovY, screens.aspect)} - kSheet;
  const Vec3 rests = low + h.sway + Vec3{0, -0.38f * (1 - out), 0.05f * (1 - out)};
  const Pose hand{DVec3(from.turn.turn(rests + (near - rests) * up)), normalized(from.turn * between(leans, Quat{}, up))};

  const auto put = [&](uint32_t mesh, Vec3 at, float turned) -> LFInstance& {
    LFInstance& i = into.emplace_back();
    i = {};
    std::ranges::copy(placed({hand.at + DVec3(hand.turn.turn(at)), hand.turn * Camera::about({0, 0, 1}, turned)}, {1, 1, 1}, {}), i.model);
    std::ranges::fill(i.color, 1.0f);
    i.mesh = mesh, i.roughness = 0.6f;
    return i;
  };
  for (const Piece& p : map ? clipboard_ : receiver_) {
    const bool radial = p.name.starts_with("radial");
    if (radial && !h.station) continue;
    LFInstance& i = put(p.mesh, p.at, p.name.starts_with("needle") ? h.card : radial ? h.radial : 0);
    i.color[0] = p.color.x, i.color[1] = p.color.y, i.color[2] = p.color.z, i.metallic = p.metallic, i.roughness = p.roughness;
    // They can be read at night.
    if (radial || p.name == "needle_n") i.emissive = 0.35f;
  }
  if (map) {
    const MapSheet* sheet = world.sheet(h.on, h.sheet);
    LFInstance& i = put(paper_, kSheet, 0);
    i.material = sheet ? screens.map(*sheet, world.settings(h.on).planetRadius, h.touch) : 0;
    return;
  }
  put(dial_, kDial, h.card).material = screens.face(ScreenView::Face::Card, kFace, kFace, 0.35f, false, drawCard);
  const std::string shows = h.station ? h.station->call + " " + std::to_string(std::lround(h.station->bearing)) + " " + std::to_string(std::lround(h.station->signal * 100)) + " " + std::to_string(h.which) + "/" + std::to_string(h.of) : "";
  put(display_, kDisplay, 0).material = screens.face(ScreenView::Face::Display, kGlassWide, kGlassHigh, 1, screens.shown != shows, [&](Sheet& on) { drawDisplay(on, h); });
  screens.shown = shows;
}

}  // namespace forge
