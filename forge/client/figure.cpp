#include "figure.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "forge/glb.hpp"

namespace forge {

namespace {
constexpr float kPi = std::numbers::pi_v<float>, kWalk = 1.8f;
Vec3 across(Vec3 v, Vec3 up) {
  v = v - up * dot(v, up);
  const float far = length(v);
  return far > 1e-4f ? v * (1 / far) : normalized(cross(up, std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}));
}
Mat4 moved(Vec3 by) { return placed({DVec3(by), {}}, {1, 1, 1}, {}); }
Mat4 bent(float forward) { return placed({{}, Camera::about({1, 0, 0}, forward)}, {1, 1, 1}, {}); }
}  // namespace

InHand out(const PlayerState& who) { return who.holding || who.helm || who.swimming ? InHand::None : who.carries; }

Stride Stride::of(const PlayerState& who) {
  Stride g;
  g.facing = across(who.heading, who.up);
  g.holding = who.holding ? 1.0f : 0.0f, g.swims = who.swimming ? 1.0f : 0.0f;
  g.shows = out(who) != InHand::None, g.both = out(who) == InHand::Map;
  return g;
}

void Stride::step(const PlayerState& who, float seconds) {
  const auto to = [seconds](float& now, float then, float fast) { now += (then - now) * (1 - std::exp(-fast * seconds)); };
  const auto face = [&](Vec3 way, float fast) { facing = across(facing + (way - facing) * (1 - std::exp(-fast * seconds)), who.up); };
  facing = across(facing, who.up);
  // In a ship they stand, however fast it is.
  const Vec3 through = who.aboard ? Vec3{} : who.velocity;
  const Vec3 along = through - who.up * dot(through, who.up);
  const float speed = length(along);
  // They face what they carry, and walk backwards or aside with it.
  if (who.holding || who.aboard) face(across(who.heading, who.up), 14);
  else if (speed > 0.3f) face(along * (1 / speed), 10);
  // A full swing of both legs is 1.5 m walking, 2.9 m running.
  phase += who.swimming ? seconds * (3 + 2.6f * length(through)) : speed * seconds * 2 * kPi / (1.5f + 0.38f * std::max(0.0f, speed - kWalk));
  to(wide, who.onGround || who.aboard ? std::min(speed / kWalk, 1.0f) + std::max(0.0f, speed - kWalk) * 0.22f : 0.6f, 9);
  const bool stroke = who.swimming && length(through) > 0.2f;
  to(holding, who.holding ? 1 : 0, 12);
  to(shows, out(who) != InHand::None, 9), to(both, out(who) == InHand::Map, 9);
  to(swims, who.swimming ? 1 : 0, 4);
  to(strokes, stroke ? 1 : 0, 4);
  to(lean, stroke ? std::acos(std::clamp(dot(normalized(through), who.up), -1.0f, 1.0f)) * 0.93f : who.swimming ? 0.15f : 0, 4);
}

Stride between(const Stride& a, const Stride& b, float t) {
  const auto mix = [t](float x, float y) { return x + (y - x) * t; };
  Stride g = b;
  g.facing = normalized(a.facing + (b.facing - a.facing) * t);
  g.phase = mix(a.phase, b.phase), g.wide = mix(a.wide, b.wide), g.holding = mix(a.holding, b.holding), g.shows = mix(a.shows, b.shows), g.both = mix(a.both, b.both);
  g.swims = mix(a.swims, b.swims), g.strokes = mix(a.strokes, b.strokes), g.lean = mix(a.lean, b.lean);
  return g;
}

bool Figure::open(LFRenderer* renderer, const std::filesystem::path& model, std::string& error) {
  const auto glb = readGlb(model, error);
  if (!glb) return false;
  std::vector<int> last;  // of each node, the limb that others hang on
  char why[256]{};
  for (const Glb::Node& n : glb->nodes) {
    Limb limb;
    limb.parent = n.parent < 0 ? -1 : last[size_t(n.parent)];
    limb.at = placed({DVec3(n.at), n.turn}, n.scale, {});
    limb.right = n.name.ends_with('r');
    const std::string_view joint = std::string_view(n.name).substr(0, n.name.empty() ? 0 : n.name.size() - 1);
    limb.joint = joint == "leg" ? Joint::Leg : joint == "shin" ? Joint::Shin : joint == "arm" ? Joint::Arm : joint == "fore" ? Joint::Forearm : Joint::None;
    limb.shirt = n.name == "shirt" || limb.joint == Joint::Arm;
    last.push_back(int(limbs_.size()));
    limbs_.push_back(limb);
    for (const uint32_t which : n.meshes) {
      const Glb::Mesh& m = glb->meshes[which];
      std::vector<LFVertex> vertices;
      for (size_t i = 0; i < m.at.size(); ++i) vertices.push_back({{m.at[i].x, m.at[i].y, m.at[i].z}, {m.facing[i].x, m.facing[i].y, m.facing[i].z}, {m.uv[i][0], m.uv[i][1]}});
      Limb piece{.parent = last.back(), .at = moved({}), .shirt = limb.shirt};
      piece.mesh = lf_renderer_create_mesh(renderer, vertices.data(), uint32_t(vertices.size()), m.indices.data(), uint32_t(m.indices.size()), why, sizeof why);
      if (!piece.mesh) {
        error = why;
        return false;
      }
      piece.color = m.surface.color, piece.metallic = m.surface.metallic, piece.roughness = m.surface.roughness;
      limbs_.push_back(piece);
    }
  }
  return true;
}

void Figure::close(LFRenderer* renderer) {
  for (const Limb& l : limbs_)
    if (l.mesh) lf_renderer_destroy_mesh(renderer, l.mesh);
  limbs_.clear();
}

std::array<Vec3, 2> Figure::draw(const PlayerState& who, const Stride& g, DVec3 feet, const Vec3* shirt, DVec3 eye, std::vector<LFInstance>& into) const {
  constexpr float kChest = 1.3f;
  const Vec3 up = who.up, ahead = across(g.facing, up);
  const float swing = std::min(g.wide, 1.8f), run = std::max(0.0f, swing - 1), dry = 1 - g.swims;
  // Hips drop as the legs part.
  const float drop = -0.03f * swing * std::abs(std::sin(g.phase)) * dry;
  const Mat4 stands = placed({feet, fromAxes(normalized(cross(up, ahead)), up, ahead)}, {1, 1, 1}, eye) * moved({0, drop + kChest, 0}) *
                      bent(0.12f * run * dry + g.lean) * moved({0, -kChest, 0});
  // About its joint: forward is negative.
  const auto turned = [&](Joint joint, bool right) {
    const float side = right ? kPi : 0, s = std::sin(g.phase + side), c = std::cos(g.phase + side);
    float walks = 0, treads = 0, crawls = 0;
    // The model's +X, its "r", is at the left of who looks along +Z.
    const float up = right ? g.both : g.shows;
    switch (joint) {
      case Joint::None: return 0.0f;
      case Joint::Leg:
        walks = -0.42f * swing * s - 0.12f * run;
        treads = -0.55f + 0.3f * s, crawls = 0.2f * std::sin(3 * g.phase + side);
        break;
      case Joint::Shin:  // bends while the leg comes forward
        walks = 0.08f * swing + (0.75f * swing + 0.5f * run) * std::max(0.0f, c);
        treads = 0.95f + 0.35f * c, crawls = 0.15f + 0.12f * std::cos(3 * g.phase + side);
        break;
      case Joint::Arm:  // goes right round in a crawl
        walks = (1 - g.holding) * ((1 - up) * 0.38f * swing * s - up * 0.42f) - g.holding * (0.95f + std::clamp(who.pitch, -0.7f, 0.9f));
        treads = -0.75f + 0.25f * s, crawls = std::atan2(s, c);
        break;
      case Joint::Forearm:
        walks = (1 - g.holding) * ((1 - up) * (-0.12f - 0.2f * swing - run) - up * 1.25f) - g.holding * 0.45f;
        treads = -0.8f + 0.3f * c, crawls = -0.25f - 0.45f * std::max(0.0f, s);
        break;
    }
    return walks * dry + (treads + (crawls - treads) * g.strokes) * g.swims;
  };
  std::vector<Mat4> all;
  std::array<Vec3, 2> hands{};
  for (const Limb& l : limbs_) {
    all.push_back((l.parent < 0 ? stands : all[size_t(l.parent)]) * l.at);
    if (l.joint != Joint::None) all.back() = all.back() * bent(turned(l.joint, l.right));
    if (l.joint == Joint::Forearm) {
      const Mat4 palm = all.back() * moved({0, -0.37f, 0.03f});
      hands[l.right] = {palm[12], palm[13], palm[14]};
    }
    if (!l.mesh) continue;
    LFInstance& i = into.emplace_back();
    std::ranges::copy(all.back(), i.model);
    const Vec3 color = shirt && l.shirt ? *shirt : l.color;
    i.color[0] = color.x, i.color[1] = color.y, i.color[2] = color.z, i.color[3] = 1;
    i.mesh = l.mesh, i.metallic = l.metallic, i.roughness = l.roughness;
  }
  return hands;
}

}  // namespace forge
