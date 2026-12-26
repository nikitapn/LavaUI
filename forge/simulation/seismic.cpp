// The thumper: a weight that falls on the ground, and a line of ears that hear
// it come back from the layers below.
#include <algorithm>
#include <array>
#include <cmath>

#include "world.hpp"

namespace forge {

namespace {
/// How far down it hears under each ear, m, and how far apart its looks are.
constexpr double kHears = 150, kLook = 2;
constexpr int kLooks = int(kHears / kLook);
constexpr double kEvery = 4;  ///< s from one blow to the next

/// 0 to 1, the same each time.
double noise(uint64_t n) {
  n = (n ^ n >> 30) * 0xbf58476d1ce4e5b9ull;
  n = (n ^ n >> 27) * 0x94d049bb133111ebull;
  return double((n ^ n >> 31) >> 11) * 0x1p-53;
}
}  // namespace

/// The rock under one ear. One a tick, or a tick would take too long.
void Simulation::World::listen(Land& in, DVec3 at, Thumper& t) {
  const size_t k = t.tops.size();
  if (k >= Section::kAcross || !in.ground) return;
  const DVec3 along(t.turn.turn({1, 0, 0}));
  const DVec3 over = at + along * ((double(k) + 0.5 - Section::kAcross / 2.0) * Section::kApart);
  const Vec3 up = in.up(over);
  const auto top = in.ground->along(over + DVec3(up) * 300.0, up * -1.0f);
  const Geology& rock = geology(in);
  t.tops.push_back(float(rock.height(top.value_or(over))));
  for (int i = 0; i < kLooks; ++i) t.rocks.push_back(uint8_t(rock.at(top.value_or(over) - DVec3(up) * ((i + 0.5) * kLook), (i + 0.5) * kLook)));
}

/// Every blow is heard a little wrong, and many of them together less so. No
/// number of them shows a thin layer, and none shows oil.
void Simulation::World::picture(Thumper& t) {
  if (t.thumps <= 0 || t.tops.size() < Section::kAcross) return;
  const auto [low, high] = std::ranges::minmax(t.tops);
  Section& is = t.is;
  is.top = high, is.tall = float((high - low + kHears) / Section::kDown);
  is.rocks.assign(Section::kAcross * Section::kDown, Section::kNothing);
  const double left = 1 / std::sqrt(double(t.thumps));
  const double aside = 0.2 + 3.2 * left, deeper = 1 + 14 * left;
  for (int c = 0; c < int(Section::kAcross); ++c)
    for (int r = 0; r < int(Section::kDown); ++r) {
      const double under = double(t.tops[size_t(c)]) - (double(high) - (r + 0.5) * double(is.tall));
      if (under < 0 || under >= kHears) continue;
      // What most of a few guesses say, or it would be all specks.
      constexpr int kGuesses = 7;
      std::array<uint8_t, kRocks> votes{};
      for (int g = 0; g < kGuesses; ++g) {
        const auto roll = [&](int what) { return noise(((uint64_t(t.thumps) * 64 + uint64_t(c)) * 64 + uint64_t(r)) * 64 + uint64_t(g * 4 + what)); };
        const int from = std::clamp(int(std::lround(c + (roll(0) + roll(1) - 1) * aside)), 0, int(Section::kAcross) - 1);
        const int look = std::clamp(int((under + (roll(2) + roll(3) - 1) * deeper) / kLook), 0, kLooks - 1);
        ++votes[t.rocks[size_t(from * kLooks + look)]];
      }
      is.rocks[size_t(c) * Section::kDown + size_t(r)] = uint8_t(std::ranges::max_element(votes) - votes.begin());
    }
}

void Simulation::World::thump(double seconds) {
  for (const auto [e, t, plumbing, machine] : registry.view<Thumper, Plumbing, Machine>().each()) {
    Land& in = on(e);
    const DVec3 at = plumbing.spec.at;
    const bool heard = t.tops.size() == Section::kAcross;
    if (heard && t.thumps > 0 && t.is.rocks.empty()) picture(t);  // after a save
    const Motor* motor = registry.try_get<Motor>(e);
    if (!machine.state.on || (motor && motor->speed < 0.9)) continue;
    if (t.thumps >= Thumper::kThumps) t.thumps = 0;  // once more, from the beginning
    t.waited += seconds;
    if (t.waited < kEvery || !heard) continue;
    t.waited = 0, ++t.thumps;
    picture(t);
    machine.state.head = float(t.thumps);
    if (t.thumps >= Thumper::kThumps) machine.state.on = false;
    // The ground gives way under it, less each time.
    if (t.thumps != 1 && t.thumps != 3 && t.thumps != 7) continue;
    const double deep = t.thumps == 1 ? 0.25 : t.thumps == 3 ? 0.45 : 0.6;
    constexpr double kRound = 2.5;
    const Vec3 up = in.up(at);
    const auto lies = in.ground->along(at + DVec3(up) * 1.5, up * -1.0f);
    if (lies && dot(at - *lies, DVec3(up)) < deep - 0.08) in.cuts.push_back({.at = at + DVec3(up) * (kRound - deep), .radius = float(kRound), .on = in.id, .keep = true});
  }
}

/// While there are ears that nobody asked yet.
void Simulation::World::listenOn() {
  for (const auto [e, t, plumbing, machine] : registry.view<Thumper, Plumbing, Machine>().each())
    if (t.tops.size() < Section::kAcross && (machine.state.on || t.thumps > 0)) listen(on(e), plumbing.spec.at, t);
}

std::optional<Section> Simulation::heard(EntityId id) const {
  const Thumper* t = world_->find<Thumper>(id);
  return t && !t->is.rocks.empty() ? std::optional(t->is) : std::nullopt;
}

}  // namespace forge
