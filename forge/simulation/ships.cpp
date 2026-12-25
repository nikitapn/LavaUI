// Ships, and who and what flies along in them. In flight those have no bodies:
// they keep their place in the cabin, and are loose again once it stands.
#include <algorithm>
#include <utility>

#include "flying.hpp"
#include "world.hpp"

namespace forge {

EntityId Simulation::World::ship(Land& in, const ShipSpec& spec, EntityId as, const LooseState* state) {
  LooseSpec of;
  for (const ship::Hull& hull : ship::hulls()) of.hull.insert(of.hull.end(), hull.begin(), hull.end());
  of.pose = spec.pose, of.density = spec.density, of.friction = ship::kFriction, of.awake = spec.awake;
  if (!(spec.density > 0)) return {};
  const EntityId id = loose(in, of, as, state, true);
  if (id) registry.emplace<Ship>(directory.find(id)).flight.turn = registry.get<Loose>(directory.find(id)).state.pose.turn;
  return id;
}

/// Its body, in the world it is in now, with how it is.
bool Simulation::World::embody(entt::entity e, bool awake) {
  Loose& loose = registry.get<Loose>(e);
  Land& in = on(e);
  const LooseState& s = loose.state;
  double at[3];
  float turn[4], v[3];
  put(at, s.pose.at), put(turn, s.pose.turn);
  const uint32_t count = uint32_t(loose.spec.hull.size());
  loose.body = loose.isShip ? forge::addShip(in.physics, s, loose.spec.density, awake)
                            : lf_loose_add(in.physics, &loose.spec.hull.data()->x, &count, 1, loose.spec.density, loose.spec.friction, at, turn, awake);
  if (!loose.body) return false;
  if (awake) {
    put(v, s.velocity), lf_loose_set_velocity(in.physics, loose.body, v);
    put(v, s.spin), lf_loose_set_spin(in.physics, loose.body, v);
  }
  lf_loose_set_tag(in.physics, loose.body, tagOf(e));
  LFLoose is;
  if (!lf_loose_get(in.physics, loose.body, &is)) return false;
  loose.mass = is.mass, loose.reach = is.reach, loose.middle = vec(is.middle);
  return true;
}

void Simulation::World::disembody(entt::entity e) {
  Land& in = on(e);
  if (const Pinned* pinned = registry.try_get<Pinned>(e)) in.ground->unpin(pinned->at, pinned->reach);
  registry.remove<Pinned, Awake>(e);
  std::erase(in.lapped, e);
  if (const uint64_t body = std::exchange(registry.get<Loose>(e).body, 0)) lf_physics_remove(in.physics, body);
}

// MARK: Aboard

void Simulation::World::seat(entt::entity ship, entt::entity e, const Pose& seat, bool helm) {
  Ship& s = registry.get<Ship>(ship);
  if (!registry.all_of<Aboard>(e)) s.aboard.push_back(e);
  Vec3 middle;
  if (Loose* loose = registry.try_get<Loose>(e)) {
    middle = loose->state.pose.turn.inverse().turn(Vec3(loose->middle - loose->state.pose.at));
    disembody(e);
    loose->state.aboard = id(ship), loose->state.asleep = true, loose->state.spin = {};
  }
  registry.emplace_or_replace<Aboard>(e, ship, seat, helm, middle);
  if (helm) s.pilot = e;
  follow(ship);
}

/// Where they are, and as fast as the ship goes.
void Simulation::World::alight(entt::entity e) {
  const entt::entity ship = registry.get<Aboard>(e).ship;
  Ship& s = registry.get<Ship>(ship);
  std::erase(s.aboard, e);
  if (s.pilot == e) s.pilot = entt::null;
  registry.remove<Aboard>(e);
  if (Loose* loose = registry.try_get<Loose>(e)) {
    loose->state.aboard = {}, loose->state.asleep = false;
    registry.emplace<Awake>(e);
    embody(e, true);
    next.loose.push_back({id(e), loose->state});
    return;
  }
  Walking& w = registry.get<Player>(e).walk;
  const DVec3 at = w.at();
  const Vec3 v = w.velocity();
  w.body = {};
  put(w.body.position, at), put(w.body.velocity, v);
  w.up = on(e).up(at);
}

/// Everybody and everything aboard goes with it.
void Simulation::World::follow(entt::entity ship) {
  const LooseState& is = registry.get<Loose>(ship).state;
  for (const entt::entity e : registry.get<Ship>(ship).aboard) {
    const Aboard& a = registry.get<Aboard>(e);
    registry.get<On>(e).on = is.on;
    const Pose at = ship::outside(is.pose, a.seat);
    if (Loose* loose = registry.try_get<Loose>(e)) {
      if (loose->state.pose == at && loose->state.velocity == is.velocity && loose->state.on == is.on) continue;
      loose->state.pose = at, loose->state.velocity = is.velocity, loose->state.on = is.on;
      loose->middle = at.at + DVec3(at.turn.turn(a.middle));
      next.loose.push_back({id(e), loose->state});
      continue;
    }
    Player& p = registry.get<Player>(e);
    Walking& w = p.walk;
    p.wet.reset();
    w.body = {};
    w.body.on_ground = 1;
    put(w.body.position, at.at), put(w.body.velocity, is.velocity);
    w.up = is.pose.turn.turn({0, 1, 0});
  }
}

/// What is in the cabin when it takes off stays where it lies in there: nothing
/// in it is thrown about by engines that no crate would survive.
void Simulation::World::takeOff(entt::entity ship) {
  rouse(ship);
  const Pose at = registry.get<Loose>(ship).state.pose;
  const auto inside = [&](DVec3 p) { return ship::inHold(Vec3(ship::within(at, {p, {}}).at)); };
  Ground::Box box{at.at, at.at};
  for (int i = 0; i < 8; ++i) {
    const auto pick = [i](int bit, float lo, float hi) { return i & bit ? hi : lo; };
    using namespace ship;
    const DVec3 p = outside(at, {DVec3{pick(1, kHoldLow.x, kHoldHigh.x), pick(2, kHoldLow.y, kHoldHigh.y), pick(4, kHoldLow.z, kHoldHigh.z)}, {}}).at;
    box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
    box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
  }
  auto found = touching(on(ship), box);
  std::ranges::sort(found, {}, [this](entt::entity e) { return id(e); });
  found.erase(std::ranges::unique(found).begin(), found.end());
  for (const entt::entity e : found) {
    const Loose& loose = registry.get<Loose>(e);
    if (loose.isShip || !inside(loose.middle)) continue;
    if (const HeldBy* held = registry.try_get<HeldBy>(e)) letGo(held->player, false);
    seat(ship, e, ship::within(at, loose.state.pose), false);
  }
  for (const entt::entity e : players) embark(e, ship);
}

/// Held in it, if that is where they are.
void Simulation::World::embark(entt::entity player, entt::entity ship) {
  if (registry.all_of<Aboard>(player) || registry.get<On>(player).on != registry.get<On>(ship).on) return;
  const Pose& at = registry.get<Loose>(ship).state.pose;
  const Walking& w = registry.get<Player>(player).walk;
  if (!ship::inHold(Vec3(ship::within(at, {w.at() + DVec3(w.up * 0.9f), {}}).at))) return;
  if (registry.all_of<Hold>(player)) letGo(player, false);
  seat(ship, player, {ship::within(at, {w.at(), {}}).at, {}}, false);
}

void Simulation::World::putDown(entt::entity ship) {
  const Ship& s = registry.get<Ship>(ship);
  for (const entt::entity e : std::vector(s.aboard))
    if (e != s.pilot) alight(e);
}

// MARK: A tick

void Simulation::World::fly() {
  for (const auto [e, ship, loose] : registry.view<Ship, Loose>().each()) {
    Flight& f = ship.flight;
    Land& in = on(e);
    std::optional<Helming> pilot;
    if (Player* p = ship.pilot == entt::null ? nullptr : &registry.get<Player>(ship.pilot))
      pilot = Helming{p->input.keys, std::exchange(p->yaw, 0), std::exchange(p->nod, 0)};
    const bool was = f.engines, tipped = dot(loose.state.pose.turn.turn({0, 1, 0}), in.up(loose.state.pose.at)) < 0.6f;
    if (!registry.all_of<Awake>(e) && !was && !pilot && !tipped) continue;
    f.body = loose.state;
    const std::optional<double> sea = in.water ? in.water->settings().sea : std::nullopt;
    forge::fly(f, pilot, {in.physics, loose.body, in.ground.get(), in.settings.planetRadius, sea}, loose.sea > -1);
    ++work.flown;
    if (f.engines != was) f.engines ? takeOff(e) : putDown(e);
  }
}

/// After the solver: gives over to another world what has come nearer to it,
/// and takes along what is aboard.
void Simulation::World::voyage() {
  std::vector<const WorldSettings*> all;
  for (const auto [e, ship, loose] : registry.view<Ship, Loose>().each()) {
    if (ship.flight.engines && sky && lands.size() > 1) {
      if (all.empty())
        for (const auto& in : lands) all.push_back(&in->settings);
      const double time = sky->at(double(tick));
      if (const auto next = nearer(*sky, time, all, {loose.state.pose.at, loose.state.on})) carryOver(e, *next, time);
    }
    if (!ship.aboard.empty()) follow(e);
    ship.flight.body = loose.state;
    const ShipState now = shipState(e);
    if (ship.told != now) next.ships.push_back({id(e), ship.told = now});
  }
}

/// The same place, way and speed, in that one's space.
void Simulation::World::carryOver(entt::entity e, const Nearer& to, double time) {
  Ship& ship = registry.get<Ship>(e);
  Loose& loose = registry.get<Loose>(e);
  disembody(e);
  const auto turned = [&](Vec3 v) { return Vec3(normalized(sky->turned(DVec3(v), to.from, to.to, time))) * length(v); };
  const auto turn = [&](Quat q) {
    const Vec3 right = turned(q.turn({1, 0, 0})), up = turned(q.turn({0, 1, 0}));
    return normalized(fromAxes(right, up, cross(right, up)));
  };
  LooseState& s = loose.state;
  s.velocity = Vec3(sky->carriedVelocity(DVec3(s.velocity), s.pose.at, to.from, to.to, time));
  s.pose = {to.at, turn(s.pose.turn)}, s.spin = turned(s.spin), s.on = to.on;
  ship.flight.turn = turn(ship.flight.turn), ship.flight.wish = turned(ship.flight.wish);
  registry.get<On>(e).on = to.on;
  registry.emplace<Awake>(e);
  embody(e, true);
  std::erase_if(next.loose, [id = id(e)](const auto& of) { return of.id == id; });
  next.loose.push_back({id(e), s});
}

ShipState Simulation::World::shipState(entt::entity e) const {
  const Ship& s = registry.get<Ship>(e);
  const Flight& f = s.flight;
  const auto rough = [](float v) { return std::round(v * 64) / 64; };
  return {s.pilot == entt::null ? EntityId{} : id(s.pilot), f.engines, f.landing, rough(f.push), rough(f.lift), std::round(float(f.height) * 10) / 10};
}

// MARK: Asked

Outcome Simulation::World::act(entt::entity player, const Helm& how) {
  const entt::entity e = directory.find(how.ship);
  Ship* ship = e == entt::null ? nullptr : registry.try_get<Ship>(e);
  if (!ship) return Outcome::NoSuchThing;
  if (registry.get<On>(e).on != registry.get<On>(player).on) return Outcome::TooFar;
  if (ship->pilot == player) return Outcome::Done;
  if (ship->pilot != entt::null) return Outcome::Taken;
  if (registry.all_of<Hold>(player)) return Outcome::HandsFull;
  if (const Aboard* a = registry.try_get<Aboard>(player)) {
    // Held in it: they need not walk there.
    if (a->ship != e) return Outcome::TooFar;
  } else {
    const Pose& at = registry.get<Loose>(e).state.pose;
    const Walking& w = registry.get<Player>(player).walk;
    const Vec3 head(ship::within(at, {w.head(), {}}).at);
    if (!ship::inHold(head) || head.z > 1.5f || dot(w.forward(), at.turn.turn({0, 0, -1})) < 0.4f) return Outcome::TooFar;
  }
  Player& p = registry.get<Player>(player);
  p.yaw = p.nod = 0;
  seat(e, player, {DVec3(ship::kHelm), {}}, true);
  return Outcome::Done;
}

Outcome Simulation::World::act(entt::entity player, const LeaveHelm&) {
  const Aboard* a = registry.try_get<Aboard>(player);
  if (!a || !a->helm) return Outcome::NotAtHelm;
  const entt::entity ship = a->ship;
  if (registry.get<Ship>(ship).flight.engines) return Outcome::Aloft;
  const Pose& at = registry.get<Loose>(ship).state.pose;
  alight(player);
  // Back from its desk.
  Walking& w = registry.get<Player>(player).walk;
  put(w.body.position, ship::outside(at, {DVec3(ship::kHelm + Vec3{0, 0.05f, 0.9f}), {}}).at);
  return Outcome::Done;
}

Outcome Simulation::World::act(entt::entity player, const SetDown& how) {
  const Aboard* a = registry.try_get<Aboard>(player);
  if (!a || !a->helm) return Outcome::NotAtHelm;
  Flight& f = registry.get<Ship>(a->ship).flight;
  f.landing = f.engines && how.on;
  return Outcome::Done;
}

}  // namespace forge
