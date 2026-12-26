#pragma once
// How things of a world are written down to be sent. One description of each,
// `io`, both writes and reads it. What is read came from somebody else: it is
// never more than there are bytes for, and `good` says whether it made sense.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "forge/simulation.hpp"

namespace forge::net {

static_assert(std::endian::native == std::endian::little);

using Bytes = std::vector<uint8_t>;

class Writer {
 public:
  static constexpr bool kReads = false;
  Bytes bytes;

  void raw(const void* from, size_t n) {
    const auto* p = static_cast<const uint8_t*>(from);
    bytes.insert(bytes.end(), p, p + n);
  }
  void whole(uint64_t v) {
    for (; v >= 128; v >>= 7) bytes.push_back(uint8_t(v) | 128);
    bytes.push_back(uint8_t(v));
  }
};

class Reader {
 public:
  static constexpr bool kReads = true;
  bool good = true;

  explicit Reader(std::span<const uint8_t> from) : left_(from) {}
  size_t left() const { return left_.size(); }
  /// All of it was read, and it made sense.
  bool done() const { return good && left_.empty(); }

  void raw(void* to, size_t n) {
    if (n > left_.size()) return fail(to, n);
    if (n) std::memcpy(to, left_.data(), n);  // nothing may be nowhere
    left_ = left_.subspan(n);
  }
  uint64_t whole() {
    uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
      uint8_t b = 0;
      raw(&b, 1);
      v |= uint64_t(b & 127) << shift;
      if (!(b & 128)) return v;
    }
    good = false;
    return 0;
  }
  void fail(void* to = nullptr, size_t n = 0) {
    good = false;
    left_ = {};
    if (n) std::memset(to, 0, n);
  }

 private:
  std::span<const uint8_t> left_;
};

template <class A, class T>
  requires(std::is_floating_point_v<T>)
void io(A& a, T& v) {
  a.raw(&v, sizeof v);
  if constexpr (A::kReads)
    if (!std::isfinite(v)) v = 0, a.good = false;
}
template <class A>
void io(A& a, uint8_t& v) { a.raw(&v, 1); }
template <class A>
void io(A& a, bool& v) {
  uint8_t b = v;
  io(a, b);
  v = b != 0;
}
/// Small ones are short.
template <class A, class T>
  requires(std::is_integral_v<T> && std::is_unsigned_v<T> && sizeof(T) > 1)
void io(A& a, T& v) {
  if constexpr (A::kReads) {
    const uint64_t read = a.whole();
    v = T(read);
    if (v != read) a.good = false;
  } else {
    a.whole(v);
  }
}
template <class A, class T>
  requires(std::is_integral_v<T> && std::is_signed_v<T>)
void io(A& a, T& v) {
  uint64_t zigzag = (uint64_t(int64_t(v)) << 1) ^ uint64_t(int64_t(v) >> 63);
  io(a, zigzag);
  if constexpr (A::kReads) v = T(int64_t(zigzag >> 1) ^ -int64_t(zigzag & 1));
}
template <class A, class T>
  requires(std::is_enum_v<T>)
void io(A& a, T& v) {
  auto n = std::underlying_type_t<T>(v);
  io(a, n);
  v = T(n);
}

/// What is read has to be something a world can hold: the solver and the
/// ground stop the program for what is not.
template <class A>
void needs(A& a, bool good) {
  if constexpr (A::kReads) a.good &= good;
}
constexpr double kFarthest = 1e9, kLongest = 1e6;
template <class A, class V>
  requires(std::is_same_v<V, Vec3> || std::is_same_v<V, PackedVec3>)
void io(A& a, V& v) {
  io(a, v.x), io(a, v.y), io(a, v.z);
  needs(a, std::max({std::abs(v.x), std::abs(v.y), std::abs(v.z)}) <= kLongest);
}
template <class A>
void io(A& a, DVec3& v) {
  io(a, v.x), io(a, v.y), io(a, v.z);
  needs(a, std::max({std::abs(v.x), std::abs(v.y), std::abs(v.z)}) <= kFarthest);
}
template <class A>
void io(A& a, Quat& q) {
  io(a, q.x), io(a, q.y), io(a, q.z), io(a, q.w);
  needs(a, std::abs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1) < 0.01f);
}
template <class A>
void io(A& a, Pose& p) { io(a, p.at), io(a, p.turn); }
template <class A>
void io(A& a, EntityId& id) { io(a, id.index), io(a, id.generation); }

/// How many of something that takes a byte or more each.
template <class A>
size_t count(A& a, size_t n) {
  uint64_t all = n;
  io(a, all);
  if constexpr (A::kReads)
    if (all > a.left()) a.fail(), all = 0;
  return size_t(all);
}
template <class A>
void io(A& a, std::string& s) {
  const size_t n = count(a, s.size());
  if constexpr (A::kReads) s.resize(n);
  a.raw(s.data(), n);
}
template <class A>
void io(A& a, Bytes& b) {
  const size_t n = count(a, b.size());
  if constexpr (A::kReads) b.resize(n);
  a.raw(b.data(), n);
}
template <class A, class T>
void io(A& a, std::vector<T>& v) {
  const size_t n = count(a, v.size());
  if constexpr (A::kReads) {
    v.clear();
    for (size_t i = 0; i < n && a.good; ++i) io(a, v.emplace_back());
  } else {
    for (T& each : v) io(a, each);
  }
}
template <class A, class T>
void io(A& a, std::optional<T>& v) {
  bool has = v.has_value();
  io(a, has);
  if constexpr (A::kReads) has ? void(v.emplace()) : v.reset();
  if (v) io(a, *v);
}
template <class A, class... T>
void io(A& a, std::variant<T...>& v) {
  uint8_t kind = uint8_t(v.index());
  io(a, kind);
  if constexpr (A::kReads) {
    size_t i = 0;
    if (!((i++ == kind ? (v.template emplace<T>(), true) : false) || ...)) return a.fail();
  }
  std::visit([&](auto& of) { io(a, of); }, v);
}

// MARK: Rounded, for what is sent all the time

/// To a millimetre.
template <class A>
void near(A& a, DVec3& v) {
  const auto one = [&a](double& x) {
    int64_t mm = std::isfinite(x) && std::abs(x) < 1e14 ? std::llround(x * 1000) : 0;
    io(a, mm);
    x = double(mm) / 1000;
  };
  one(v.x), one(v.y), one(v.z);
  needs(a, std::max({std::abs(v.x), std::abs(v.y), std::abs(v.z)}) <= kFarthest);
}
/// Each part to a 32767th of `most`, and no more than that.
template <class A>
void within(A& a, float& v, float most) {
  int16_t n = int16_t(std::lround(std::clamp(std::isfinite(v) ? v / most : 0.0f, -1.0f, 1.0f) * 32767));
  a.raw(&n, 2);
  v = float(n) / 32767 * most;
}
template <class A>
void within(A& a, Vec3& v, float most) { within(a, v.x, most), within(a, v.y, most), within(a, v.z, most); }
/// Directions and turns have a length of one.
template <class A>
void unit(A& a, Vec3& v) {
  within(a, v, 1);
  const float n = length(v);
  v = n > 0.1f ? v / n : Vec3{0, 0, 1};
}
template <class A>
void unit(A& a, Quat& q) {
  within(a, q.x, 1), within(a, q.y, 1), within(a, q.z, 1), within(a, q.w, 1);
  const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  q = n > 0.1f ? Quat{q.x / n, q.y / n, q.z / n, q.w / n} : Quat{};
}

/// Faster than anything goes that is no ship, m/s, and spins, rad/s.
constexpr float kFastest = 200, kSpins = 60;

template <class A>
void io(A& a, LooseState& s) {
  static_assert(kMostWorlds <= 16);
  const float most = std::max({std::abs(s.velocity.x), std::abs(s.velocity.y), std::abs(s.velocity.z)});
  uint8_t head = uint8_t(s.asleep | s.on << 1 | (s.aboard ? 32 : 0) | (most > kFastest ? 64 : 0));
  io(a, head);
  s.asleep = head & 1, s.on = head >> 1 & 15;
  head & 32 ? io(a, s.aboard) : void(s.aboard = {});
  near(a, s.pose.at), unit(a, s.pose.turn);
  if (s.asleep) s.velocity = s.spin = {};
  else head & 64 ? io(a, s.velocity) : within(a, s.velocity, kFastest), within(a, s.spin, kSpins);
}
template <class A>
void io(A& a, PlayerState& s) {
  uint8_t flags = uint8_t(s.onGround | s.swimming << 1 | (s.holding ? 4 : 0) | (s.standing ? 8 : 0) | (s.aboard ? 16 : 0) | s.helm << 5 | uint8_t(s.carries) << 6);
  io(a, flags), io(a, s.on);
  needs(a, flags >> 6 <= uint8_t(InHand::Map));
  s.onGround = flags & 1, s.swimming = flags & 2, s.helm = flags & 32, s.carries = InHand(flags >> 6);
  near(a, s.at), within(a, s.velocity, kFastest), unit(a, s.up), unit(a, s.heading), within(a, s.pitch, 2);
  flags & 4 ? io(a, s.holding) : void(s.holding = {});
  flags & 8 ? io(a, s.standing) : void(s.standing = {});
  flags & 16 ? io(a, s.aboard) : void(s.aboard = {});
}
template <class A>
void io(A& a, ShipState& s) {
  uint8_t flags = uint8_t(s.engines | s.landing << 1 | (s.pilot ? 4 : 0));
  io(a, flags);
  s.engines = flags & 1, s.landing = flags & 2;
  flags & 4 ? io(a, s.pilot) : void(s.pilot = {});
  within(a, s.push, 1), within(a, s.lift, 1), io(a, s.height);
}
template <class A>
void io(A& a, MachineState& s) { io(a, s.on), io(a, s.open), io(a, s.set), io(a, s.flow), io(a, s.head), io(a, s.level), io(a, s.watts), io(a, s.hertz), io(a, s.pressure); }

/// As it is, to the last bit: whoever guesses ahead goes on from it.
template <class A>
void io(A& a, Gait& g) {
  uint8_t flags = uint8_t(g.onGround | g.swimming << 1 | (g.standing ? 4 : 0) | g.wet << 3 | (g.aboard ? 16 : 0) | g.helm << 5);
  io(a, flags), io(a, g.on);
  g.helm = flags & 32;
  g.onGround = flags & 1, g.swimming = flags & 2, g.wet = flags & 8;
  io(a, g.at), io(a, g.velocity), io(a, g.spring), io(a, g.climb);
  if (flags & 4) io(a, g.standing), io(a, g.carried);
  if (g.wet) io(a, g.over), io(a, g.flow);
  if (flags & 16) io(a, g.aboard), io(a, g.seat);
}
template <class A>
void io(A& a, Flight& f) {
  uint8_t flags = uint8_t(f.engines | f.landing << 1 | f.righting << 2);
  io(a, flags), io(a, f.keys), io(a, f.body.on);
  f.engines = flags & 1, f.landing = flags & 2, f.righting = flags & 4;
  io(a, f.body.pose), io(a, f.body.velocity), io(a, f.body.spin), io(a, f.turn), io(a, f.wish);
  io(a, f.height), io(a, f.still), io(a, f.push), io(a, f.lift);
}
/// Rounded: a client that guesses ahead has to guess with what was sent.
template <class A>
void io(A& a, Input& i) {
  constexpr uint16_t kSteers = 1 << 15;
  uint16_t keys = uint16_t(i.keys | (i.yaw != 0 || i.nod != 0 ? kSteers : 0));
  io(a, keys), unit(a, i.heading), within(a, i.pitch, 2);
  i.keys = keys & ~kSteers;
  keys & kSteers ? (within(a, i.yaw, 1), within(a, i.nod, 1)) : void(i.yaw = i.nod = 0);
}

// MARK: What there is

template <class A>
void io(A& a, Vein& v) {
  io(a, v.middle), io(a, v.along), io(a, v.across), io(a, v.halfLength), io(a, v.halfHeight), io(a, v.halfThick), io(a, v.seed), io(a, v.is);
  needs(a, v.sound());
}
template <class A>
void io(A& a, Cut& c) {
  io(a, c.at), io(a, c.radius), io(a, c.add), io(a, c.on), io(a, c.shape), io(a, c.material), io(a, c.paint), io(a, c.keep);
  if (c.shape != Cut::Shape::Ball) io(a, c.turn);
  needs(a, c.radius > 0 && c.radius <= 4096 && c.shape <= Cut::Shape::Box && c.material <= 5);
}
template <class A>
void io(A&, PersonSpec&) {}
template <class A>
void io(A& a, LooseSpec& s) {
  io(a, s.pose), io(a, s.hull), io(a, s.density), io(a, s.friction), io(a, s.awake);
  needs(a, s.density > 0 && s.density < 1e5f && s.friction >= 0 && s.friction < 100 && s.hull.size() <= 256);
}
template <class A>
void io(A& a, MeshSpec& s) { io(a, s.vertices), io(a, s.indices), io(a, s.pose); }
template <class A>
void io(A& a, BlocksSpec::Block& b) { io(a, b.middle), io(a, b.half), io(a, b.stopsWater); }
template <class A>
void io(A& a, BlocksSpec& s) { io(a, s.pose), io(a, s.blocks); }
template <class A>
void io(A& a, PartRef& p) { io(a, p.construct), io(a, p.part); }
template <class A>
void io(A& a, Cell& c) {
  for (int& v : c) io(a, v), needs(a, v >= -kGridEnd && v <= kGridEnd);
}
template <class A>
void io(A& a, Grid& g) { io(a, g.pose), io(a, g.cell), needs(a, g.cell >= 0.01f && g.cell <= 100); }
/// Few kinds, many pieces: each kind is named once.
template <class A>
void io(A& a, PiecesSpec& s) {
  io(a, s.construct), io(a, s.grid);
  std::vector<std::string> kinds;
  if constexpr (!A::kReads)
    for (const Piece& p : s.pieces)
      if (std::ranges::find(kinds, p.kind) == kinds.end()) kinds.push_back(p.kind);
  io(a, kinds);
  const size_t n = count(a, s.pieces.size());
  if constexpr (A::kReads) s.pieces.clear();
  for (size_t i = 0; i < n; ++i) {
    if constexpr (A::kReads) {
      if (!a.good) return;
      s.pieces.emplace_back();
    }
    Piece& p = s.pieces[i];
    uint32_t kind = uint32_t(std::ranges::find(kinds, p.kind) - kinds.begin());
    io(a, p.part), io(a, kind), io(a, p.cell), io(a, p.rot), io(a, p.material), needs(a, p.rot < Turned::kWays);
    if constexpr (A::kReads) kind < kinds.size() ? void(p.kind = kinds[kind]) : a.fail();
  }
}
template <class A>
void io(A& a, GateSpec& s) { io(a, s.pose), io(a, s.half), io(a, s.rise); }
template <class A>
void io(A& a, PlumbingSpec& s) { io(a, s.is), io(a, s.at), io(a, s.head), io(a, s.oneWay), needs(a, s.is <= PlumbingSpec::Is::Board); }
template <class A>
void io(A& a, TurbineSpec& s) { io(a, s.pose), io(a, s.size), io(a, s.bore), io(a, s.height), io(a, s.volts), io(a, s.maxWatts), io(a, s.efficiency); }
template <class A>
void io(A& a, LampSpec& s) { io(a, s.at), io(a, s.volts), io(a, s.watts); }
template <class A>
void io(A& a, PoleSpec& s) { io(a, s.at); }
template <class A>
void io(A& a, TransformerSpec& s) { io(a, s.at), io(a, s.low), io(a, s.high), io(a, s.ohms), io(a, s.ironWatts); }
template <class A>
void io(A& a, CableSpec& s) { io(a, s.a), io(a, s.b), io(a, s.metres), io(a, s.aSide), io(a, s.bSide), io(a, s.from), io(a, s.to); }
template <class A>
void io(A& a, Surface& s) {
  io(a, s.color), io(a, s.opacity), io(a, s.emissive), io(a, s.metallic), io(a, s.roughness), io(a, s.checker), io(a, s.bends), io(a, s.thickness);
}
template <class A>
void io(A& a, Guise& l) {
  io(a, l.form), io(a, l.sides), io(a, l.surface);
  needs(a, l.form <= Guise::Form::Model);
}
template <class A>
void io(A& a, LightSpec& s) {
  Light& l = s.light;
  io(a, s.pose), io(a, l.kind), io(a, l.color), io(a, l.intensity), io(a, l.range), io(a, l.radius), io(a, l.inner), io(a, l.outer);
  needs(a, l.kind <= Light::Kind::Spot);
}
template <class A>
void io(A& a, CameraSpec& s) {
  Lens& l = s.lens;
  io(a, s.pose), io(a, l.fov), io(a, l.near), io(a, l.far), io(a, l.width), io(a, l.height), io(a, l.clear);
}
template <class A>
void io(A& a, WaxSpec& s) {
  Wax& w = s.wax;
  Wax::Drive& d = w.drive;
  io(a, s.pose), io(a, s.sides), io(a, s.surface), io(a, w.lo), io(a, w.hi), io(a, w.threshold), io(a, w.lamp), io(a, w.bulb), io(a, w.clips);
  for (uint32_t& n : w.cells) io(a, n), needs(a, n >= 2 && n <= 256);
  for (float* f : {&d.heater, &d.cooling, &d.room, &d.buoyancy, &d.crossover, &d.tension, &d.hotDrag, &d.viscosity, &d.liquidDrag, &d.diffusion, &d.cohesion}) io(a, *f);
  io(a, d.steps);
  needs(a, w.lo.x < w.hi.x && w.lo.y < w.hi.y && w.lo.z < w.hi.z);
}
template <class A>
void io(A& a, GroupSpec& s) { io(a, s.pose), io(a, s.sides); }
template <class A>
void io(A& a, SpringSpec& s) { io(a, s.at), io(a, s.flow); }

template <class A>
void io(A& a, ShipSpec& s) { io(a, s.pose), io(a, s.density), io(a, s.awake), needs(a, s.density > 0 && s.density < 1e5f); }

template <class A>
void io(A& a, Helm& h) { io(a, h.ship); }
template <class A>
void io(A&, LeaveHelm&) {}
template <class A>
void io(A& a, SetDown& s) { io(a, s.on); }
template <class A>
void io(A& a, Lift& l) { io(a, l.thing); }
template <class A>
void io(A& a, LetGo& l) { io(a, l.throwing); }
template <class A>
void io(A& a, Switch& s) { io(a, s.machine), io(a, s.on); }
template <class A>
void io(A& a, Set& s) { io(a, s.machine), io(a, s.open); }
template <class A>
void io(A& a, Build& b) {
  io(a, b.construct), io(a, b.pose), io(a, b.kind), io(a, b.cell), io(a, b.rot), io(a, b.material);
  needs(a, b.kind.size() <= 64 && b.rot < Turned::kWays);
}
template <class A>
void io(A& a, Piece& p) { io(a, p.part), io(a, p.kind), io(a, p.cell), io(a, p.rot), io(a, p.material), needs(a, p.rot < Turned::kWays); }
template <class A>
void io(A& a, Assemble& m) {
  io(a, m.construct), io(a, m.pose), io(a, m.away), io(a, m.put);
  needs(a, m.away.size() <= kMostAtOnce && m.put.size() <= kMostAtOnce);
}
template <class A>
void io(A& a, ScreenLayout::Widget& w) {
  io(a, w.id), io(a, w.is), io(a, w.x), io(a, w.y), io(a, w.w), io(a, w.h), io(a, w.title), io(a, w.reads), io(a, w.shows), io(a, w.path);
  io(a, w.does), io(a, w.works), io(a, w.channel), io(a, w.value), io(a, w.lo), io(a, w.hi), io(a, w.unit), io(a, w.color);
}
template <class A>
void io(A& a, ScreenLayout& l) { io(a, l.title), io(a, l.widgets), needs(a, l.sound()); }
template <class A>
void io(A& a, Bed& b) { io(a, b.is), io(a, b.to), needs(a, size_t(b.is) < kRocks && std::isfinite(b.to)); }
template <class A>
void io(A& a, Section& s) {
  io(a, s.top), io(a, s.tall), io(a, s.rocks);
  needs(a, std::isfinite(s.top) && s.tall > 0 && s.tall < 1000 && s.rocks.size() == Section::kAcross * Section::kDown && std::ranges::all_of(s.rocks, [](uint8_t r) { return r < kRocks || r == Section::kNothing; }));
}
template <class A>
void io(A& a, Reading& r) {
  io(a, r.value), io(a, r.is), io(a, r.top), io(a, r.beds), io(a, r.section);
  needs(a, r.is <= Reading::Is::Nothing && std::isfinite(r.top) && r.beds.size() <= kMostBeds);
}
template <class A>
void io(A& a, ScreenState& s) { io(a, s.layout), io(a, s.readings), needs(a, s.readings.size() <= ScreenLayout::kMost); }
template <class A>
void io(A& a, Press& p) { io(a, p.machine), io(a, p.x), io(a, p.y); }
template <class A>
void io(A& a, MapPoint& p) { io(a, p.x), io(a, p.y); }
template <class A>
void io(A& a, MapPin& p) { io(a, p.id), io(a, p.at), io(a, p.is), io(a, p.label), needs(a, size_t(p.is) < MapPin::kKinds && p.label.size() <= MapPin::kLongest); }
template <class A>
void io(A& a, MapRay& r) { io(a, r.id), io(a, r.at), io(a, r.bearing), io(a, r.length); }
template <class A>
void io(A& a, std::array<int16_t, 2>& p) { io(a, p[0]), io(a, p[1]); }
template <class A>
void io(A& a, MapStroke& s) { io(a, s.id), io(a, s.color), io(a, s.points), needs(a, s.points.size() <= MapStroke::kMost); }
template <class A>
void io(A& a, MapErase& e) { io(a, e.id); }
template <class A>
void io(A& a, MapSheet& s) { io(a, s.id), io(a, s.next), io(a, s.origin), io(a, s.span), io(a, s.pins), io(a, s.rays), io(a, s.strokes), needs(a, s.sound()); }
template <class A>
void io(A& a, Draw& d) { io(a, d.board), io(a, d.edit), io(a, d.sheet); }
template <class A>
void io(A& a, TakeOut& t) { io(a, t.what), needs(a, t.what <= InHand::Map); }
template <class A>
void io(A& a, Station& s) { io(a, s.part), io(a, s.call), io(a, s.bearing), io(a, s.signal); }
template <class A>
void io(A& a, Design& d) { io(a, d.machine), io(a, d.layout); }
template <class A>
void io(A& a, Program& p) { io(a, p.machine), io(a, p.run), io(a, p.source), io(a, p.name), io(a, p.wipe), needs(a, p.source.size() <= kLongestProgram && (!p.name || p.name->size() <= 64)); }
template <class A>
void io(A& a, ProgramState& s) {
  io(a, s.is), io(a, s.source), io(a, s.why), io(a, s.console), io(a, s.scans), io(a, s.name);
  needs(a, s.is <= ProgramState::Is::Broken);
}
template <class A>
void io(A& a, Unbuild& u) { io(a, u.part); }
template <class A>
void io(A& a, Tie& t) { io(a, t.a), io(a, t.b), io(a, t.aSide), io(a, t.bSide), io(a, t.on); }

}  // namespace forge::net
