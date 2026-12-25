#pragma once
// Lets others into a world: takes in what they hold down and ask for, and
// tells each of them what changed. The world goes on being stepped by whoever
// has it, who calls `before` and `after` round every tick.
//
// What is there and what is not, digging and answers go the sure way. How
// things are just now goes in packets that may be lost: each observer is owed
// the newest state of everything until a packet with it was seen, so that the
// last thing said of something that then lies still arrives too.
//
// They are told of what is near them (nearby.hpp). What they come away from is
// gone for them, and whole again when they come back. The world itself does not
// ask who is there: it goes on the same everywhere.
#include <deque>
#include <map>
#include <memory>
#include <set>

#include "forge/net/link.hpp"
#include "forge/net/messages.hpp"
#include "forge/net/nearby.hpp"

namespace forge::net {

class Host {
 public:
  struct Options {
    /// To each of them, all told.
    double bytesPerSecond = 256 << 10;
    /// Ticks from one round of fresh packets to the next: 20 a second.
    Tick every = 3;
    /// Where they come in, and looking which way.
    DVec3 spawn;
    Vec3 heading{0, 0, 1};
    WorldId on = 0;
    size_t most = 16;
    /// How far off they are told of water that runs, m.
    float waterReach = 160;
  };
  /// Somebody who was here, by the key they came with. It is a secret between
  /// the two of them.
  struct Person {
    Bytes key;
    std::string name;
    DVec3 at;
    Vec3 heading{0, 0, 1};
    float pitch = 0;
    WorldId on = 0;
    /// They were held in a ship, there in its space.
    EntityId aboard{};
    Vec3 seat{};
  };
  /// Reads the files the world is made of once, to say which they are.
  /// `known`: from `people` of an earlier one with this world.
  Host(Simulation& world, Options options, std::vector<Person> known = {});
  /// Everybody leaves.
  ~Host();
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;

  void welcome(std::unique_ptr<Link> link);
  /// Ahead of a tick: their inputs go in, and what they ask for is added to
  /// `requests`, in the order it is to be looked into.
  void before(std::vector<Request>& requests);
  /// After it. Changes of the world made between ticks are in there too.
  void after(const Changes& changes);

  /// Everybody who was here and can come back, and where they are or were.
  std::vector<Person> people() const;

  struct Guest {
    std::string name;
    /// Nobody yet while it still gets the world.
    EntityId player;
    /// What is on its way to them, and what they are owed.
    uint64_t unread = 0;
    size_t owed = 0;
    /// Things they know of.
    size_t known = 0;
    /// Packets there and back, ticks.
    float roundTrip = 0;
    uint32_t waiting = 0;
    uint64_t sent = 0;
  };
  std::vector<Guest> guests() const;

 private:
  struct Key {
    Kind kind;
    EntityId id;
    /// Of water, whose names are only its world's.
    WorldId on = 0;
    friend auto operator<=>(const Key&, const Key&) = default;
  };
  using TileName = std::pair<WorldId, uint64_t>;
  struct Owed {
    /// Of the newest state there is of it, and of the one last sent.
    Tick changed = 0, sent = 0;
    /// When it was sent.
    Tick at = 0;
  };
  struct Packet {
    uint32_t sequence;
    Tick at;
    std::vector<std::pair<Key, Tick>> holds;
  };
  struct Observer : Nearby::Watcher {
    std::unique_ptr<Link> link;
    std::string name;
    Bytes key;
    bool greeted = false, gone = false;
    /// When they were last heard of.
    Tick heardAt = 0;
    EntityId player;
    /// Where they will be, while they are not there yet.
    Spot expected;
    /// The last request of somebody they took over from, whose numbers theirs
    /// go on from.
    uint32_t askedBefore = 0, asked = 0;

    // The sure way: what waits, and how much was handed over and read.
    std::deque<Bytes> queue;
    uint64_t queued = 0, handed = 0, got = 0;
    /// It knows of a thing once it read so far.
    std::map<EntityId, uint64_t> since;

    std::map<Key, Owed> owed;
    /// Last version queued for each tile. Empty while waiting for them to
    /// acknowledge its removal. Tiles just out of reach can miss changes.
    std::map<TileName, std::optional<uint64_t>> water;
    std::deque<Packet> packets;
    uint32_t sequence = 0;
    Seen heard;

    std::map<uint32_t, Input> inputs;
    uint32_t input = 0;
    int starved = 0;
    float roundTrip = 6;
    double budget = 0;
    uint64_t sent = 0;
  };
  void listen(Observer& o, std::vector<Request>& requests);
  /// While they are in the world.
  std::optional<Person> person(const Observer& o) const;
  void leave(Observer& o);
  /// Whether somebody can stand there now.
  bool room(DVec3 at, WorldId on) const;
  void enter(Observer& o);
  /// Where somebody would come in: where they were, if that is still there.
  std::optional<Spot> placeOf(const Person& p) const;
  /// As others are told of it.
  std::optional<LooseState> looseOf(EntityId id) const;
  std::optional<PlayerState> playerOf(EntityId id) const;
  Spot placeOf(const Observer& o) const;
  void put(EntityId id);
  /// Tells them of what came near, the nearest first, and of what is gone.
  void meet(Observer& o);
  void greet(Observer& o, const Hello& hello);
  void heed(Observer& o, const Steps& steps);
  void feed(Observer& o);
  void say(Observer& o, const Bytes& message);
  void owe(Observer& o, Key key, Tick changed);
  void tell(Observer& o);
  /// Whether there is any.
  bool takeWater();
  void tellWater(Observer& o);
  double farOff(const Observer& o, const Key& key) const;
  Added::One described(EntityId id) const;
  bool write(Writer& w, const Observer& o, const Key& key) const;

  Simulation& world_;
  Options options_;
  /// What each of the worlds is made of.
  struct Files {
    std::optional<Content> recipe, planet;
  };
  std::vector<Files> files_;
  /// Of models, by their path.
  mutable std::map<std::string, std::optional<Content>> models_;
  std::optional<Content> parts_;
  Nearby nearby_;
  std::vector<std::unique_ptr<Observer>> observers_;
  /// The world counts all inputs in one line; theirs are only theirs.
  uint32_t inputs_ = 0;
  struct Tile {
    DVec3 middle;
    uint64_t version = 0;
    bool wet = false;
    Bytes bytes;
  };
  /// The water round them, as of its last step.
  std::map<TileName, Tile> water_;
  std::vector<uint64_t> waterAt_, riversAt_;
  std::map<Bytes, Person> people_;
  /// Players as others see them: which input that is counts for nobody else.
  std::map<EntityId, PlayerState> seen_;
  /// Loose things in a ship. They keep their place in it, and are told of once.
  std::map<EntityId, EntityId> stowed_;
};

/// Those of a world, in a file beside its save that is only for its owner.
bool writePeople(const std::filesystem::path& file, std::vector<Host::Person> people);
std::vector<Host::Person> readPeople(const std::filesystem::path& file, std::string& error);

/// The size and the hash of a file, to know it again.
std::optional<Content> contentOf(const std::filesystem::path& file);

}  // namespace forge::net
