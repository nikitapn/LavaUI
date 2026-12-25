#include "forge/geology.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "lava_forge_cms.h"

namespace forge {

namespace {
/// How wide the areas are that have one trap or none, m.
constexpr double kArea = 2000;
constexpr double kLowest = -3000, kHighest = 3000;
/// A core is looked at this often, m.
constexpr double kLook = 0.1;

/// A number from 0 to 1 that is always the same for the same four.
double dice(uint32_t seed, int64_t x, int64_t y, int64_t z) {
  uint64_t h = seed * 0x9e3779b97f4a7c15ull;
  for (const int64_t v : {x, y, z}) {
    h ^= uint64_t(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h = (h ^ h >> 30) * 0xbf58476d1ce4e5b9ull, h = (h ^ h >> 27) * 0x94d049bb133111ebull, h ^= h >> 31;
  }
  return double(h >> 11) * 0x1p-53;
}
}  // namespace

const char* nameOf(Rock rock) {
  constexpr std::array<const char*, kRocks> kNames{"soil", "clay", "sandstone", "shale", "limestone", "granite", "OIL", "IRON ORE", "COPPER ORE"};
  return size_t(rock) < kNames.size() ? kNames[size_t(rock)] : "rock";
}

Geology::Geology(uint32_t seed, double radius, bool airless) : seed_(seed), radius_(radius), bare_(airless) {
  if (bare_) return;
  // Each of its own thickness, or two cores could not be told to be of the
  // same layers. Shale lies on sandstone often: that is what holds oil.
  Rock last = Rock::Granite;
  int64_t n = 0;
  for (double at = kLowest; at < kHighest; ++n) {
    const double which = dice(seed_, n, 1, 0), thick = dice(seed_, n, 2, 0);
    Rock is = last == Rock::Sandstone && which < 0.7 ? Rock::Shale
              : which < 0.4                          ? Rock::Sandstone
              : which < 0.7                          ? Rock::Limestone
              : which < 0.85                         ? Rock::Clay
                                                     : Rock::Shale;
    if (is == last) is = last == Rock::Sandstone ? Rock::Limestone : Rock::Sandstone;
    layers_.push_back({at, is});
    at += 3 + 17 * thick * thick + (is == Rock::Sandstone ? 5 : 0);
    last = is;
  }
}

double Geology::height(DVec3 p) const { return radius_ > 0 ? length(p) - radius_ : p.y; }

/// Gentle ups and downs from -1 to 1, so many metres from one to the next.
double Geology::hills(DVec3 p, double wide, uint32_t which) const {
  const DVec3 at = p * (1 / wide);
  const std::array<double, 3> cell{std::floor(at.x), std::floor(at.y), std::floor(at.z)};
  const auto smooth = [](double t) { return t * t * t * (t * (t * 6 - 15) + 10); };
  const std::array<double, 3> f{smooth(at.x - cell[0]), smooth(at.y - cell[1]), smooth(at.z - cell[2])};
  double sum = 0;
  for (int i = 0; i < 8; ++i) {
    const int x = i & 1, y = i >> 1 & 1, z = i >> 2 & 1;
    sum += (x ? f[0] : 1 - f[0]) * (y ? f[1] : 1 - f[1]) * (z ? f[2] : 1 - f[2]) *
           dice(seed_ ^ which, int64_t(cell[0]) + x, int64_t(cell[1]) + y, int64_t(cell[2]) + z);
  }
  return sum * 2 - 1;
}

std::vector<Geology::Trap> Geology::near(DVec3 place) const {
  std::vector<Trap> out;
  if (bare_) return out;
  const auto level = [&](DVec3 p) { return radius_ > 0 ? normalized(p) * radius_ : DVec3{p.x, 0, p.z}; };
  const DVec3 here = level(place) * (1 / kArea);
  const int64_t cx = int64_t(std::floor(here.x)), cy = int64_t(std::floor(here.y)), cz = int64_t(std::floor(here.z));
  for (int64_t x = cx - 1; x <= cx + 1; ++x)
    for (int64_t y = cy - 1; y <= cy + 1; ++y)
      for (int64_t z = cz - 1; z <= cz + 1; ++z) {
        const auto roll = [&](uint32_t what) { return dice(seed_ + what * 0x51ed270bu, x, y, z); };
        // The areas are cubes, of which only a shell as thick as one counts.
        const DVec3 at = DVec3{double(x) + roll(1), double(y) + roll(2), double(z) + roll(3)} * kArea;
        if (roll(4) > 0.6 || std::abs(height(at)) > kArea / 2) continue;
        out.push_back({level(at), 150 + 150 * roll(5), 35 + 30 * roll(6), roll(7), roll(8)});
      }
  return out;
}

std::optional<double> Geology::reservoir(const Trap& trap, double ground) const {
  constexpr double kLeast = 60, kBest = 95, kMost = 130;
  std::optional<double> best;
  double off = 1e9;
  for (size_t i = 0; i + 1 < layers_.size(); ++i) {
    if (layers_[i].is != Rock::Sandstone || layers_[i + 1].is != Rock::Shale) continue;
    const double deep = ground - (layers_[i + 1].from + bend(trap.middle));
    if (deep > kLeast && deep < kMost && std::abs(deep - kBest) < off) off = std::abs(deep - kBest), best = layers_[i + 1].from;
  }
  return best;
}

std::vector<Geology::Lode> Geology::lodes(DVec3 place) const {
  /// How wide the areas are that have one vein or none, m.
  constexpr double kApart = 220;
  std::vector<Lode> out;
  const auto level = [&](DVec3 p) { return radius_ > 0 ? normalized(p) * radius_ : DVec3{p.x, 0, p.z}; };
  const DVec3 here = level(place) * (1 / kApart);
  const int64_t cx = int64_t(std::floor(here.x)), cy = int64_t(std::floor(here.y)), cz = int64_t(std::floor(here.z));
  for (int64_t x = cx - 1; x <= cx + 1; ++x)
    for (int64_t y = cy - 1; y <= cy + 1; ++y)
      for (int64_t z = cz - 1; z <= cz + 1; ++z) {
        const auto roll = [&](uint32_t what) { return dice(seed_ ^ (0x0fe0u + what * 0x2545f491u), x, y, z); };
        // Only a shell as thick as one area counts, as for the traps.
        const DVec3 at = DVec3{double(x) + roll(1), double(y) + roll(2), double(z) + roll(3)} * kApart;
        if (roll(4) > 0.55 || std::abs(height(at)) > kApart / 2) continue;
        Lode& lode = out.emplace_back(Lode{{x, y, z}, level(at), {}});
        for (uint32_t i = 0; i < lode.rolls.size(); ++i) lode.rolls[i] = roll(5 + i);
      }
  return out;
}

Vein Geology::vein(const Lode& lode, DVec3 ground, Vec3 up, bool* open) const {
  const auto& r = lode.rolls;
  constexpr double kPi = std::numbers::pi;
  const Vec3 side = normalized(cross(std::abs(up.x) < 0.9f ? Vec3{1, 0, 0} : Vec3{0, 0, 1}, up)), front = cross(up, side);
  const double way = r[0] * 2 * kPi, lean = (r[1] - 0.5) * 1.2;
  const Vec3 along = normalized(side * float(std::cos(way)) + front * float(std::sin(way)));
  const Vec3 flat = normalized(cross(along, up));
  Vein v;
  v.along = along, v.across = normalized(flat * float(std::cos(lean)) + up * float(std::sin(lean)));
  v.halfLength = float(32 + 45 * r[2]), v.halfHeight = float(24 + 26 * r[3]), v.halfThick = float(0.7 + 0.8 * r[4]);
  // Half of them can be seen at the top of the ground, and the rest is found
  // with a drill, or by luck.
  const bool shows = r[5] < 0.5;
  v.middle = ground - DVec3(up) * (shows ? v.halfHeight * 0.65 : v.halfHeight + 8 + 60 * (r[5] - 0.5));
  v.seed = uint32_t(r[6] * 4294967295.0), v.is = r[7] < 0.62 ? Rock::Iron : Rock::Copper;
  if (open) *open = shows;
  return v;
}

LFCmsVein toC(const Vein& v) {
  return {{v.middle.x, v.middle.y, v.middle.z}, {v.along.x, v.along.y, v.along.z}, {v.across.x, v.across.y, v.across.z}, v.halfLength, v.halfHeight, v.halfThick, v.seed, v.is == Rock::Copper ? 2u : 1u};
}

double Vein::share(DVec3 at) const {
  const LFCmsVein vein = toC(*this);
  const double p[3] = {at.x, at.y, at.z};
  return double(lf_cms_vein_share(&vein, p));
}

bool Vein::sound() const {
  return std::isfinite(middle.x + middle.y + middle.z) && std::abs(length(along) - 1) < 1e-3f && std::abs(length(across) - 1) < 1e-3f && std::abs(dot(along, across)) < 1e-3f && halfLength > 1 && halfLength < 1000 &&
         halfHeight > 1 && halfHeight < 1000 && halfThick > 0 && halfThick < 20 && (is == Rock::Iron || is == Rock::Copper);
}

double Geology::bend(DVec3 place) const {
  const DVec3 here = radius_ > 0 ? normalized(place) * radius_ : DVec3{place.x, 0, place.z};
  double up = 12 * hills(here, 1500, 0x0b1du) + 2 * hills(here, 300, 0x5afeu);
  for (const Trap& t : near(place)) {
    const double far = length(here - t.middle) / t.wide;
    up += t.high * std::exp(-far * far / 2);
  }
  return up;
}

Rock Geology::at(DVec3 place, double under) const {
  if (under < 0.8 + 0.5 * hills(place, 40, 0x5011u)) return Rock::Soil;
  if (bare_) return Rock::Granite;
  if (under < 3 + 2 * hills(place, 60, 0xc1a9u)) return Rock::Clay;
  const double h = height(place) - bend(place);
  const auto over = std::ranges::upper_bound(layers_, h, {}, &Layer::from);
  return over == layers_.begin() ? Rock::Granite : std::prev(over)->is;
}

void Geology::log(DVec3 top, double to, std::vector<Bed>& beds, const std::function<std::optional<Rock>(DVec3)>& ore) const {
  const DVec3 up = radius_ > 0 ? normalized(top) : DVec3{0, 1, 0};
  // Counted in looks, or a log that grew bit by bit would differ from one made
  // at once.
  int look = beds.empty() ? 0 : int(std::lround(double(beds.back().to) / kLook));
  for (; (look + 1) * kLook <= to + 1e-6; ++look) {
    const double under = (look + 0.5) * kLook;
    const DVec3 there = top - up * under;
    Rock is = at(there, under);
    if (const auto other = ore ? ore(there) : std::nullopt) is = *other;
    if (beds.empty() || beds.back().is != is) {
      if (beds.size() == kMostBeds) return;
      beds.push_back({is, 0});
    }
    beds.back().to = float((look + 1) * kLook);
  }
}

}  // namespace forge
