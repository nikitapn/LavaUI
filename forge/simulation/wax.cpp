#include "forge/wax.hpp"

#include <algorithm>
#include <cmath>
#include <glaze/glaze.hpp>
#include <numbers>
#include <ranges>
#include <utility>

namespace forge {

namespace {

constexpr float kPi = std::numbers::pi_v<float>;
/// The most free blobs at once.
constexpr size_t kMost = 5;
constexpr float kRoll = 3, kSnap = 1, kSink = 1.4f, kKnob = 1.2f;
constexpr uint32_t kPool = 1, kCore = 2;

float smooth(float t) { return t * t * (3 - 2 * t); }
float ballOf(float r) { return 4.0f / 3 * kPi * r * r * r; }
float mix(float a, float b, float t) { return a + (b - a) * t; }
Vec3 mix(Vec3 a, Vec3 b, float t) { return a + (b - a) * t; }

WaxBone ball(uint32_t id, Vec3 at, float across, float up, float heat) {
  return {id, at, at, {across, across, across, across}, up / std::max(across, 1e-6f), heat};
}
WaxBone eased(const WaxBone& a, const WaxBone& b, float shape, float place) {
  WaxBone out{b.id, mix(a.from, b.from, place), mix(a.to, b.to, place), {}, mix(a.squash, b.squash, shape), mix(a.glow, b.glow, shape)};
  for (size_t i = 0; i < 4; ++i) out.radii[i] = mix(a.radii[i], b.radii[i], shape);
  return out;
}

}  // namespace

// MARK: Clips

float LampClip::Pose::ball() const { return ballOf(radii[0]) * squash; }

std::vector<std::string> LampClip::bones() const {
  std::vector<std::string> out;
  for (const Key& k : keys)
    for (const Bone& b : k.bones)
      if (!std::ranges::contains(out, b.name)) out.push_back(b.name);
  return out;
}

float LampClip::length() const { return duration.value_or(keys.empty() ? 0 : keys.back().time); }

std::optional<LampClip::Pose> LampClip::pose(const std::string& bone, float t) const {
  const auto in = [&](const Key& k) -> std::optional<Pose> {
    const auto b = std::ranges::find(k.bones, bone, &Bone::name);
    if (b == k.bones.end()) return std::nullopt;
    const auto point = [](const std::vector<float>& v) { return v.size() >= 3 ? Vec3{v[0], v[1], v[2]} : Vec3{}; };
    Pose out{point(b->at), b->to ? point(*b->to) : point(b->at), {}, b->squash.value_or(1), b->heat};
    if (b->profile && b->profile->size() == 4) {
      std::ranges::copy(*b->profile, out.radii.begin());
    } else {
      for (int i = 0; i < 4; ++i) out.radii[size_t(i)] = mix(b->radius, b->endRadius.value_or(b->radius), float(i) / 3);
    }
    return out;
  };
  if (keys.empty()) return std::nullopt;
  if (t <= keys.front().time) return in(keys.front());
  for (size_t i = 0; i + 1 < keys.size(); ++i) {
    if (t > keys[i + 1].time) continue;
    auto a = in(keys[i]), b = in(keys[i + 1]);
    if (!a && !b) return std::nullopt;
    // Where only one has it, it grows there, or goes.
    if (!a) a = b, a->radii = {};
    if (!b) b = a, b->radii = {};
    float f = (t - keys[i].time) / std::max(keys[i + 1].time - keys[i].time, 1e-5f);
    if (keys[i + 1].ease != "linear") f = smooth(f);
    Pose out{mix(a->at, b->at, f), mix(a->to, b->to, f), {}, mix(a->squash, b->squash, f), a->heat ? a->heat : b->heat};
    for (size_t k = 0; k < 4; ++k) out.radii[k] = mix(a->radii[k], b->radii[k], f);
    if (a->heat && b->heat) out.heat = mix(*a->heat, *b->heat, f);
    return out;
  }
  return in(keys.back());
}

std::optional<std::vector<LampClip>> LampClip::read(const std::string& json, std::string& error) {
  std::vector<LampClip> out;
  if (json.empty()) return out;
  constexpr glz::opts kLoose{.error_on_unknown_keys = false};
  if (glz::read<kLoose>(out, json)) return error = "The clips make no sense.", std::nullopt;
  const auto good = [](float v) { return std::isfinite(v) && std::abs(v) <= 1000; };
  const auto all = [&](const std::optional<std::vector<float>>& v) { return !v || std::ranges::all_of(*v, good); };
  size_t bones = 0;
  for (LampClip& c : out) {
    bool fine = good(c.weight.value_or(1)) && good(c.duration.value_or(0)) && all(c.scale);
    for (const Key& k : c.keys) {
      fine &= good(k.time);
      for (const Bone& b : k.bones) fine &= good(b.radius) && b.radius >= 0 && good(b.endRadius.value_or(0)) && good(b.squash.value_or(1)) && good(b.heat.value_or(0)) && all(b.at) && all(b.to) && all(b.profile);
      bones += k.bones.size();
    }
    if (c.releases)
      for (const Release& r : *c.releases) fine &= good(r.time);
    if (!fine || bones > 100000) return error = "The clip \"" + c.name + "\" has numbers that are no good.", std::nullopt;
    std::ranges::stable_sort(c.keys, {}, &Key::time);
  }
  return out;
}

// MARK: The lamp

float LavaLamp::Body::across() const { return std::cbrt(3 * volume / (4 * kPi * std::max(stretch, 0.2f))); }
float LavaLamp::Body::up() const { return across() * std::max(stretch, 0.2f); }

LavaLamp::LavaLamp(const Wax& wax, uint64_t seed) : wax_(wax), random_(seed) {
  std::string ignored;
  clips_ = LampClip::read(wax.clips, ignored).value_or(std::vector<LampClip>{});
  const float blob = usual(), cross = wax.drive.crossover;
  pool_ = 3 * blob, poolHeat_ = cross - 0.08f, coreHeat_ = cross - 0.02f;
  // It is on for a while already: one hangs under the cap, one is on its way
  // down, and the pool is about to send up another.
  const Vec3 c = middle();
  bodies_ = {{.id = 4, .at = {c.x + 0.04f * half(), wax.lo.y + 0.84f * height(), c.z - 0.03f * half()}, .velocity = {}, .volume = 1.3f * blob, .heat = cross + 0.03f},
             {.id = 8, .at = {c.x - 0.12f * half(), wax.lo.y + 0.55f * height(), c.z + 0.08f * half()}, .velocity = {0, -0.03f, 0}, .volume = 0.9f * blob, .heat = cross - 0.06f}};
  drawn_ = wanted();
}

float LavaLamp::half() const { return 0.5f * std::min(wax_.hi.x - wax_.lo.x, wax_.hi.z - wax_.lo.z); }
Vec3 LavaLamp::middle() const { return {(wax_.lo.x + wax_.hi.x) / 2, 0, (wax_.lo.z + wax_.hi.z) / 2}; }
float LavaLamp::usual() const { return ballOf(0.34f * half()); }

float LavaLamp::random(float lo, float hi) {
  uint64_t z = random_ += 0x9E3779B97F4A7C15u;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9u;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBu;
  return lo + (hi - lo) * float((z ^ (z >> 31)) >> 40) / float(1 << 24);
}

/// The outline of the bottle, as shaders/volume_common.glsl has it.
float LavaLamp::glass(float y) const {
  static constexpr float at[] = {0, 0.08f, 0.22f, 0.36f, 0.55f, 0.73f, 0.89f, 1}, wide[] = {0.76f, 0.9f, 0.96f, 0.95f, 0.86f, 0.72f, 0.57f, 0.46f};
  const float t = std::clamp((y - wax_.lo.y) / std::max(height(), 1e-4f), 0.0f, 1.0f);
  int i = 0;
  while (i < 6 && t > at[i + 1]) ++i;
  const auto slope = [&](int k) {
    const int a = std::max(k - 1, 0), b = std::min(k + 1, 7);
    return (wide[b] - wide[a]) / (at[b] - at[a]);
  };
  const float h = at[i + 1] - at[i], x = (t - at[i]) / h, x2 = x * x, x3 = x2 * x;
  return ((2 * x3 - 3 * x2 + 1) * wide[i] + (x3 - 2 * x2 + x) * h * slope(i) + (3 * x2 - 2 * x3) * wide[i + 1] + (x3 - x2) * h * slope(i + 1)) * half();
}

float LavaLamp::poolTop() const {
  const float r = glass(wax_.lo.y);
  return wax_.lo.y + pool_ / (kPi * r * r * 0.85f);
}

float LavaLamp::volume() const {
  float out = pool_ + (plume_ ? plume_->head.volume : 0) + (stump_ ? stump_->knobVolume : 0) + (playing_ ? playing_->reserved : 0);
  for (const Body& b : bodies_) out += b.volume;
  return out;
}

void LavaLamp::step(float seconds) {
  const float total = std::clamp(seconds, 0.0f, 0.1f);
  for (float left = total; left > 1e-5f;) {
    const float h = std::min(left, 1.0f / 60);
    pass(h);
    left -= h;
  }
  // While it stands still, whoever scrubs a clip sees the time they chose.
  const float dt = total > 0 ? total : 1, shape = 1 - std::exp(-dt / 0.25f), place = 1 - std::exp(-dt / 0.08f);
  std::map<uint32_t, WaxBone> had;
  for (const WaxBone& b : drawn_) had[b.id] = b;
  std::vector<WaxBone> now;
  for (const WaxBone& to : wanted()) {
    WaxBone from = to;
    if (const auto old = had.extract(to.id)) from = old.mapped();
    else from.radii = {};
    now.push_back(eased(from, to, shape, place));
  }
  // What is no more goes where it was.
  for (const WaxBone& old : drawn_) {
    if (!had.contains(old.id)) continue;
    WaxBone gone = old;
    gone.radii = {};
    gone = eased(old, gone, shape, 0);
    if (std::ranges::max(gone.radii) > 1e-4f) now.push_back(gone);
  }
  drawn_ = std::move(now);
}

void LavaLamp::pass(float h) {
  const float cross = wax_.drive.crossover, heater = std::max(wax_.drive.heater, 0.0f);
  poolHeat_ += h * 0.05f * (cross - 0.08f - poolHeat_);
  coreHeat_ += h * (0.03f * heater * (1 - coreHeat_) - 0.04f * (coreHeat_ - poolHeat_));
  const bool ready = bodies_.size() < kMost && coreHeat_ > cross + 0.12f;
  if (clips_.empty()) {
    rise(h);
    if (!plume_ && !stump_ && ready && pool_ > 2.2f * usual()) {
      Vec3 base = middle();
      base.x += random(-0.1f, 0.1f) * half(), base.z += random(-0.1f, 0.1f) * half();
      const float start = 0.12f * usual();
      pool_ -= start;
      Body head{.id = number(), .at = {base.x, poolTop(), base.z}, .velocity = {}, .volume = start, .heat = coreHeat_, .stretch = 0.9f};
      const uint32_t stem = number();
      const float most = usual() * random(0.7f, 1.5f), up = height() * random(0.3f, 0.45f);
      plume_ = Plume{head, stem, base, most, up};
    }
    leave(h);
  } else {
    play(h);
    if (!playing_ && show_ == Show::Off && ready) beginAny();
  }
  for (Body& b : bodies_) move(b, h);
  press(h);
  std::erase_if(bodies_, [](const Body& b) { return b.volume < 1e-6f; });
}

// MARK: Clips that play

float LavaLamp::unitOf(const LampClip& c) {
  const float lo = c.scale && !c.scale->empty() ? c.scale->front() : 1, hi = c.scale && c.scale->size() > 1 ? (*c.scale)[1] : lo;
  return half() * std::clamp(random(std::min(lo, hi), std::max(lo, hi)), 0.01f, 10.0f);
}

void LavaLamp::beginAny() {
  const auto weight = [](const LampClip& c) { return c.keys.empty() ? 0 : std::max(c.weight.value_or(1), 0.0f); };
  float total = 0;
  const LampClip* clip = nullptr;
  for (const LampClip& c : clips_)
    if (weight(c) > 0) total += weight(c), clip = &c;
  if (!clip) return;
  float pick = random(0, total);
  for (const LampClip& c : clips_)
    if (weight(c) > 0 && (pick -= weight(c)) <= 0) {
      clip = &c;
      break;
    }
  const float unit = unitOf(*clip);
  float needs = 0;
  if (clip->releases)
    for (const auto& r : *clip->releases)
      if (const auto pose = clip->pose(r.bone, r.time)) needs += pose->ball() * unit * unit * unit;
  // The floor stays covered.
  if (pool_ - needs <= 1.2f * usual() || bodies_.size() + (clip->releases ? clip->releases->size() : 0) > kMost + 1) return;
  begin(*clip, 0);
  playing_->unit = unit;
}

void LavaLamp::begin(const LampClip& clip, float t) {
  Vec3 base = middle();
  base.x += random(-0.1f, 0.1f) * half(), base.z += random(-0.1f, 0.1f) * half();
  Playing p{.clip = clip, .t = t, .base = base, .unit = 1, .ids = {}, .released = {}, .reserved = 0, .last = {}};
  for (const std::string& name : clip.bones()) p.ids[name] = number();
  // What it let go of before then is long gone.
  if (show_ >= Show::Once && clip.releases)
    for (const auto& r : *clip.releases)
      if (r.time < t) p.released.insert(r.bone);
  playing_ = std::move(p);
}

void LavaLamp::end() {
  if (playing_) pool_ += playing_->reserved;
  playing_.reset();
}

void LavaLamp::set(const Wax& wax) {
  const bool other = wax.clips != wax_.clips;
  wax_ = wax;
  if (!other) return;
  std::string ignored;
  clips_ = LampClip::read(wax.clips, ignored).value_or(std::vector<LampClip>{});
  if (!playing_) return;
  // One that plays goes on as what it is now.
  const auto now = std::ranges::find(clips_, playing_->clip.name, &LampClip::name);
  if (now == clips_.end() || now->keys.empty()) return show_ = Show::Off, end();
  playing_->clip = *now;
  for (const std::string& name : now->bones())
    if (!playing_->ids.contains(name)) playing_->ids[name] = number();
}

void LavaLamp::show(Show how, const std::string& name, float time) {
  const Show was = std::exchange(show_, how);
  if (how == Show::Off) {
    if (was == Show::Hold) end();
    return;
  }
  const auto clip = std::ranges::find(clips_, name, &LampClip::name);
  if (clip == clips_.end() || clip->keys.empty() || !std::isfinite(time)) {
    show_ = Show::Off;
    if (was == Show::Hold) end();
    return;
  }
  if (how == Show::Hold && was == Show::Hold && playing_ && playing_->clip.name == name) return void(playing_->t = time);
  end();
  const float unit = unitOf(*clip);
  begin(*clip, time);
  playing_->unit = unit;
}

std::optional<LavaLamp::At> LavaLamp::playing() const {
  if (!playing_) return std::nullopt;
  return At{playing_->clip.name, playing_->t};
}

void LavaLamp::play(float h) {
  if (!playing_) return;
  Playing& p = *playing_;
  const bool held = show_ == Show::Hold;
  if (!held) p.t += h * std::clamp(wax_.drive.heater / 1.5f, 0.3f, 2.0f);
  coreHeat_ -= h * 0.03f * (coreHeat_ - poolHeat_);
  static const std::vector<LampClip::Release> none;
  const auto& releases = p.clip.releases ? *p.clip.releases : none;
  // What it will let go of comes out of the pool as it grows.
  const float cube = p.unit * p.unit * p.unit;
  float reserved = 0;
  std::set<std::string> counted;
  for (const auto& r : releases)
    if (!p.released.contains(r.bone) && counted.insert(r.bone).second)
      if (const auto pose = p.clip.pose(r.bone, p.t)) reserved += pose->ball() * cube;
  pool_ -= reserved - p.reserved, p.reserved = reserved;
  for (const auto& r : releases) {
    if (held || r.time > p.t || !p.released.insert(r.bone).second) continue;
    const auto pose = p.clip.pose(r.bone, p.t);
    const auto id = p.ids.find(r.bone);
    if (!pose || id == p.ids.end()) continue;
    const float volume = pose->ball() * cube;
    p.reserved -= volume;
    if (volume <= 1e-7f) {
      pool_ += volume;
      continue;
    }
    const Vec3 at = placeOf(pose->at);
    const auto last = p.last.find(r.bone);
    bodies_.push_back({.id = id->second, .at = at, .velocity = last == p.last.end() ? Vec3{} : (at - last->second) * (1 / std::max(h, 1e-4f)), .volume = volume,
                       .heat = pose->heat ? wax_.drive.crossover + *pose->heat : coreHeat_, .stretch = pose->squash, .age = r.roll.value_or(false) ? 0 : kRoll});
  }
  for (const auto& [name, id] : p.ids)
    if (!p.released.contains(name))
      if (const auto pose = p.clip.pose(name, p.t)) p.last[name] = placeOf(pose->at);
  if (held || p.t < p.clip.length()) return;
  const std::string name = p.clip.name;
  end();
  coreHeat_ = poolHeat_ + 0.02f;
  if (show_ == Show::Loop) show(Show::Loop, name, 0);
  else show_ = Show::Off;
}

// MARK: What it does by itself

/// How thick the stem is at the pool, or under the head: it thins as that climbs.
float LavaLamp::stemAt(const Plume& p, bool head) const {
  const float climbed = std::clamp((p.head.at.y - p.head.up() - poolTop()) / p.height, 0.0f, 1.0f);
  return p.head.across() * (head ? 0.42f * (1 - climbed) + 0.1f : 0.75f);
}

void LavaLamp::rise(float h) {
  if (!plume_) return;
  Plume& p = *plume_;
  Body& head = p.head;
  const float fill = std::min({p.most / 7 * std::max(wax_.drive.heater, 0.2f) * h, std::max(p.most - head.volume, 0.0f), std::max(pool_ - 1.2f * usual(), 0.0f)});
  head.volume += fill, pool_ -= fill;
  head.heat += h * 0.5f * (coreHeat_ - head.heat);
  coreHeat_ -= h * 0.03f * (coreHeat_ - poolHeat_);
  // Its stem holds it back: half as fast as a free one.
  const float speed = 0.5f * std::max(wax_.drive.buoyancy * (head.heat - wax_.drive.crossover), 0.02f) / std::max(wax_.drive.liquidDrag, 0.2f);
  const float up = head.up(), under = std::max(poolTop(), head.at.y - up);
  head.at.y = std::max(head.at.y, poolTop() + up * 0.4f) + speed * h;
  head.at.x += (p.base.x - head.at.x) * std::min(h * 2, 1.0f), head.at.z += (p.base.z - head.at.z) * std::min(h * 2, 1.0f);
  head.velocity = {0, speed, 0};
  // What it pushes up through presses it flat.
  head.stretch = 0.85f - 0.25f * std::min((under - poolTop()) / p.height, 1.0f);
  if (under - poolTop() < p.height) return;
  Body free = head;
  free.velocity = {0, speed * 1.4f, 0}, free.age = 0, free.stretching = 0;
  const float foot = stemAt(p, false), neck = stemAt(p, true);
  bodies_.push_back(free);
  const bool drips = random(0, 1) < 0.75f && bodies_.size() < kMost;
  Stump s;
  s.stem = p.stem, s.knob = number(), s.base = p.base, s.heat = free.heat;
  s.top = poolTop() + 0.72f * (under - poolTop()), s.tip = std::max(neck, 0.2f * foot), s.foot = foot;
  s.topThen = head.at.y - 0.6f * head.up(), s.tipThen = neck;
  s.stands = random(1.3f, 2), s.knobMost = drips ? usual() * random(0.06f, 0.14f) : 0;
  coreHeat_ = poolHeat_ + 0.02f;
  stump_ = s, plume_.reset();
}

/// It sits on the tip and sinks over it as it fills.
LavaLamp::Body LavaLamp::knobOf(const Stump& s) const {
  Body b{.id = s.knob, .at = s.base, .velocity = {0, 0.02f, 0}, .volume = std::max(s.knobVolume, 1e-9f), .heat = s.heat, .stretch = kKnob, .age = kRoll};
  const float up = b.up();
  b.at.y = s.top + up * (0.85f - 0.45f * std::min(s.knobVolume / std::max(s.knobMost, 1e-9f), 1.0f)) + 0.35f * up * (1 - s.neck);
  return b;
}

void LavaLamp::leave(float h) {
  if (!stump_) return;
  Stump& s = *stump_;
  s.age += h;
  switch (s.does) {
    case Stump::Does::Stands:
      s.top += h * 0.03f * height() * std::max(1 - s.age / s.stands, 0.0f);
      if (s.age >= s.stands) s.does = s.knobMost > 0 ? Stump::Does::Drips : Stump::Does::Sinks, s.age = 0;
      return;
    case Stump::Does::Drips: {
      const float fill = std::min({s.knobMost / 2.2f * h, s.knobMost - s.knobVolume, std::max(pool_ - 1.2f * usual(), 0.0f)});
      s.knobVolume += fill, pool_ -= fill;
      if (s.knobVolume > 0.6f * s.knobMost || s.age > 4) s.neck -= h / 1.1f;
      if (s.neck > 0) return;
      if (s.knobVolume > 0) bodies_.push_back(knobOf(s)), bodies_.back().volume = s.knobVolume;
      s.knobVolume = 0, s.does = Stump::Does::Sinks, s.age = 0;
      return;
    }
    case Stump::Does::Sinks:
      if (s.age >= kSink) stump_.reset();
  }
}

void LavaLamp::move(Body& b, float h) {
  const Wax::Drive& d = wax_.drive;
  if (b.merging) {
    // The deeper it is in the pool, the faster it gives it its wax.
    const float up = b.up(), under = std::clamp((poolTop() - (b.at.y - up)) / std::max(2 * up, 1e-4f), 0.0f, 1.0f);
    float drain = b.volume * h * (0.15f + 0.9f * under);
    if (b.volume - drain < 0.03f * usual()) drain = b.volume;
    b.volume -= drain, pool_ += drain;
    poolHeat_ += (b.heat - poolHeat_) * std::min(drain / std::max(pool_, 1e-6f), 1.0f);
    b.velocity.y += h * (-0.04f - 2 * b.velocity.y);
    b.velocity.x *= std::max(1 - 2 * h, 0.0f), b.velocity.z *= std::max(1 - 2 * h, 0.0f);
    b.at = b.at + b.velocity * h;
    b.stretching += h * (6 * (0.55f - b.stretch) - 3 * b.stretching);
    b.stretch = std::clamp(b.stretch + h * b.stretching, 0.3f, 1.8f);
    return contain(b);
  }
  b.age += h;
  // The liquid is under the crossover everywhere, or a blob would find a height
  // to stay at; and warmest at the top, where they hang a while.
  const float ceiling = wax_.hi.y - 0.02f * height();
  const float around = d.crossover - 0.07f + 0.05f * std::clamp((b.at.y - wax_.lo.y) / height(), 0.0f, 1.0f);
  b.heat += h * 0.05f * 0.34f * half() / std::max(b.across(), 1e-3f) * (around - b.heat);
  const bool capped = b.at.y + b.up() >= ceiling - 0.01f * height();
  if (capped) b.heat += h * 0.02f * d.cooling * (d.room - b.heat);
  const float drag = std::max(d.liquidDrag, 0.2f);
  b.velocity.y += h * (d.buoyancy * (b.heat - d.crossover) - drag * b.velocity.y);
  b.velocity.x += h * (random(-0.02f, 0.02f) - drag * b.velocity.x), b.velocity.z += h * (random(-0.02f, 0.02f) - drag * b.velocity.z);
  b.at = b.at + b.velocity * h;
  // An egg while it moves, round at rest, a lens under the cap.
  const float shape = capped ? 0.72f : 1 + 0.22f * std::min(std::abs(b.velocity.y) / 0.12f, 1.0f);
  b.stretching += h * (5 * (shape - b.stretch) - 2 * b.stretching);
  b.stretch = std::clamp(b.stretch + h * b.stretching, 0.35f, 1.8f);
  const float up = b.up();
  if (b.at.y + up > ceiling) b.at.y = ceiling - up, b.velocity.y = std::min(b.velocity.y, 0.0f);
  contain(b);
  if (b.at.y - up > poolTop()) return;
  if (b.velocity.y <= 0 && b.heat < d.crossover + 0.02f) b.merging = true;
  else b.at.y = poolTop() + up, b.velocity.y = std::max(b.velocity.y, 0.0f);
}

/// It only just touches the glass.
void LavaLamp::contain(Body& b) const {
  const Vec3 c = middle();
  const Vec3 out{b.at.x - c.x, 0, b.at.z - c.z};
  const float far = length(out), room = std::max(glass(b.at.y) - 0.9f * b.across(), 0.0f);
  if (far <= room || far <= 1e-6f) return;
  const Vec3 way = out * (1 / far);
  b.at.x = c.x + way.x * room, b.at.z = c.z + way.z * room;
  if (const float outward = dot(b.velocity, way); outward > 0) b.velocity = b.velocity - way * outward;
}

/// They push each other apart, and become one when they lie together for long:
/// not a larger one than two, or a slab would grow under the cap.
void LavaLamp::press(float h) {
  std::set<size_t> gone;
  for (size_t i = 0; i < bodies_.size(); ++i)
    for (size_t j = i + 1; j < bodies_.size(); ++j) {
      Body &a = bodies_[i], &b = bodies_[j];
      if (a.merging || b.merging || gone.contains(i) || gone.contains(j)) continue;
      const float reach = (std::cbrt(a.volume * 3 / (4 * kPi)) + std::cbrt(b.volume * 3 / (4 * kPi))) * 1.1f;
      Vec3 apart = b.at - a.at;
      apart.y /= std::max(0.5f * (a.stretch + b.stretch), 0.3f);
      const float far = std::max(length(apart), 1e-5f);
      if (far >= reach) continue;
      a.touching += h, b.touching += h;
      const float both = a.volume + b.volume;
      if (a.touching > 9 && b.touching > 9 && both <= 2 * usual()) {
        const bool first = a.volume >= b.volume;
        Body &keep = first ? a : b, &other = first ? b : a;
        const float t = other.volume / both;
        keep.at = mix(keep.at, other.at, t), keep.velocity = mix(keep.velocity, other.velocity, t), keep.heat = mix(keep.heat, other.heat, t);
        keep.volume = both, keep.touching = 0;
        gone.insert(first ? j : i);
        continue;
      }
      const Vec3 n = apart * (1 / far);
      const float push = (reach - far) * 0.5f * std::min(h * 8, 1.0f), share = b.volume / both;
      a.at = a.at - n * (push * share), b.at = b.at + n * (push * (1 - share));
      if (const float closing = dot(b.velocity - a.velocity, n); closing < 0) a.velocity = a.velocity + n * (closing * 0.5f), b.velocity = b.velocity - n * (closing * 0.5f);
    }
  for (Body& b : bodies_) b.touching = std::max(b.touching - h * 0.5f, 0.0f);
  for (const size_t i : gone | std::views::reverse) bodies_.erase(bodies_.begin() + ptrdiff_t(i));
}

// MARK: Drawing it

std::vector<WaxBone> LavaLamp::wanted() const {
  std::vector<WaxBone> out;
  const Vec3 c = middle();
  const Vec3 floor{c.x, wax_.lo.y, c.z};
  const float wide = glass(wax_.lo.y), deep = poolTop() - wax_.lo.y;
  // Half of the pool's lens is under the floor, which closes it.
  out.push_back(ball(kPool, floor, wide * 1.15f, std::max(deep * 1.25f, 0.01f), poolHeat_));
  out.push_back(ball(kCore, floor, wide * 0.45f, std::max(deep * 1.45f, 0.01f), coreHeat_));
  if (playing_)
    for (const std::string& name : playing_->clip.bones()) {
      const auto pose = playing_->released.contains(name) ? std::nullopt : playing_->clip.pose(name, playing_->t);
      if (!pose) continue;
      WaxBone b{playing_->ids.at(name), placeOf(pose->at), placeOf(pose->to), pose->radii, pose->squash, pose->heat ? wax_.drive.crossover + *pose->heat : coreHeat_};
      for (float& r : b.radii) r *= playing_->unit;
      out.push_back(b);
    }
  // A trumpet: it flares into the pool and curves in to its neck.
  const auto stem = [&](uint32_t id, Vec3 base, Vec3 head, float top, float foot, float tip, float heat) {
    const float bottom = poolTop() - 0.3f * deep, length = std::max(top - bottom, 0.0f);
    WaxBone b{id, {base.x, bottom, base.z}, {head.x, bottom + length, head.z}, {}, 1, heat};
    for (int i = 0; i < 4; ++i) b.radii[size_t(i)] = tip + (foot - tip) * (1 - float(i) / 3) * (1 - float(i) / 3);
    out.push_back(b);
    out.push_back(ball(id + 1, {base.x, poolTop(), base.z}, foot * 1.4f, std::min(foot * 0.6f, 0.25f * length + 1e-3f), heat));
  };
  // The rim that a young head rolls up under itself.
  const auto roll = [&](const Body& b, float amount) {
    if (amount > 0.02f) out.push_back(ball(b.id + 1, b.at - Vec3{0, b.up() * 0.55f * amount, 0}, b.across() * (1 + 0.08f * amount), b.up() * (1 - 0.45f * amount), b.heat));
  };
  if (plume_) {
    const Body& head = plume_->head;
    out.push_back(ball(head.id, head.at, head.across(), head.up(), head.heat));
    roll(head, std::clamp((head.at.y - head.up() - poolTop()) / plume_->height, 0.0f, 1.0f));
    stem(plume_->stem, plume_->base, head.at, head.at.y - 0.6f * head.up(), stemAt(*plume_, false), stemAt(*plume_, true), head.heat);
  }
  if (stump_) {
    const Stump& s = *stump_;
    float top = s.top, tip = s.tip, foot = s.foot;
    if (s.does == Stump::Does::Stands) {
      const float e = smooth(std::min(s.age / kSnap, 1.0f));
      top = mix(s.topThen, s.top, e), tip = mix(s.tipThen, s.tip, e);
    } else if (s.does == Stump::Does::Drips) {
      tip *= 0.25f + 0.75f * s.neck;
    } else {
      const float left = 1 - std::min(s.age / kSink, 1.0f);
      top = poolTop() + (s.top - poolTop()) * left * left, tip *= left, foot *= left;
    }
    stem(s.stem, s.base, s.base, top, foot, tip, s.heat);
    if (s.knobVolume > 0) {
      const Body k = knobOf(s);
      out.push_back(ball(k.id, k.at, k.across(), k.up(), k.heat));
    }
  }
  for (const Body& b : bodies_) {
    out.push_back(ball(b.id, b.at, b.across(), b.up(), b.heat));
    if (const float left = 1 - b.age / kRoll; !b.merging && left > 0) roll(b, left * left);
  }
  // What it is at in a lamp is a narrow band; how it glows is all of it.
  for (WaxBone& b : out) b.glow = std::clamp((b.glow - (wax_.drive.crossover - 0.07f)) / 0.22f, 0.0f, 1.0f);
  return out;
}

}  // namespace forge
