#pragma once
// The engine LavaForge starts: a world that goes by whole ticks, somebody who
// walks in it, and the picture of it. The app and the agent ask the same of
// it, on its one thread (Loop).
#include <deque>
#include <future>
#include <set>
#include <utility>

#include "arranger.hpp"
#include "brush.hpp"
#include "builder.hpp"
#include "forge/client/view.hpp"
#include "forge/net/remote.hpp"
#include "scripts.hpp"

namespace forge {

/// Who shows the frames and hears of what happens. Without one the engine
/// draws only what it is asked for.
class Display {
 public:
  virtual ~Display() = default;
  /// New buffers, `count` of them; throws when they are not taken.
  virtual void attach(uint32_t target, uint32_t generation, const std::vector<LFBufferInfo>& buffers) = 0;
  /// `fence`: a sync_file that is now its own, or -1 when the frame is done.
  /// Engine::released gives the buffer back.
  virtual void present(uint32_t target, uint32_t generation, uint32_t slot, int fence) = 0;
  /// Another world, or it was paused, or somebody walks.
  virtual void sceneChanged() = 0;
  virtual void aimed(uint8_t at) = 0;
  /// The thing that is chosen is somewhere else now.
  virtual void moved(int node, const Item& to) = 0;
  /// Where the clip is that is looked at; none when that is over.
  virtual void playing(int node, const std::optional<LavaLamp::At>& at) = 0;
  /// Somebody wants to change what a touchscreen shows.
  virtual void designing(PartRef screen) = 0;
  /// Or a controller's program.
  virtual void programming(PartRef controller) = 0;
  /// While one flies: m/s, metres over the ground, and whose.
  virtual void flew(float speed, float height, const std::string& world) = 0;
  /// After each frame: since the one before, and what drawing took, ms.
  virtual void drew(double frame, double draw) = 0;
  /// For the user.
  virtual void notice(const std::string& text) = 0;
};

class Engine {
 public:
  explicit Engine(std::filesystem::path parts) : parts_(std::move(parts)) {}
  ~Engine();
  void setDisplay(Display* display) { display_ = display; }

  // What cannot be done throws a std::runtime_error, for the user to read.

  /// The GPU's name.
  std::string start(const std::string& renderNode, const std::vector<uint64_t>& modifiers, bool rayTracing);
  /// By another renderer, and the world goes on in that. It takes as long as a
  /// save and opening it. Throws, and then all is as it was.
  void setRayTracing(bool on);
  /// As it was asked for, which not every GPU can.
  bool rayTracing() const { return rayTracing_; }
  /// Samples for each pixel (MSAA), up to so many: 1, 2, 4 or 8.
  void setSamples(uint32_t count);
  uint32_t samples() const { return samples_; }
  void resize(uint32_t width, uint32_t height);
  void released(uint32_t target, uint32_t generation, uint32_t slot);
  /// Shows what one of the scene's cameras sees in a second picture, for as
  /// long as there is that camera; -1 for none.
  void preview(int node);
  int previewed() const { return previewed_; }
  /// One clip of a lava lamp, to look at.
  void show(int node, LavaLamp::Show how, const std::string& clip, float time);

  /// Once a frame: the ticks that are due after `delta` seconds, and a
  /// picture if anybody is there to see it.
  void frame(double delta);

  using Done = std::function<void(const std::string& error)>;
  /// Opened beside the frames, as a planet takes seconds. The world there is
  /// goes on until then, and stays when that fails.
  void openScene(const std::filesystem::path& scene, Done done);
  void openSave(const std::filesystem::path& folder, Done done);
  /// Into a world that others are in, by an invitation (forge/net/quic.hpp).
  /// `content`: folders with the files that worlds are made of.
  void connect(const std::filesystem::path& invitation, const std::string& name, std::vector<std::filesystem::path> content, Done done);
  /// What goes there: connections are the program's business. It is asked on
  /// a thread of its own, and throws.
  struct Way {
    std::unique_ptr<net::Link> link;
    /// What the server knows one by.
    net::Bytes key;
  };
  using Road = std::function<Way(const std::filesystem::path& invitation)>;
  void setRoad(Road road) { road_ = std::move(road); }
  void close();
  /// Done at the next tick where all of it agrees.
  void save(const std::filesystem::path& folder, Done done);
  /// Into a scene of the editor, at once: the ticks it takes until the water
  /// is where it can be written are run here. Throws why it could not.
  void saveScene(const std::filesystem::path& scene);

  void setPaused(bool paused);
  bool paused() const { return paused_; }
  /// So many at once, while it is paused, with the water on time.
  void tick(uint32_t count);

  /// The world that is shown, here or elsewhere, or none.
  Shown* shown() { return remote_ ? static_cast<Shown*>(remote_.get()) : world_.get(); }
  /// The one that runs here. Of one that runs elsewhere others decide.
  Simulation* world() { return world_.get(); }
  net::Remote* remote() { return remote_.get(); }
  View* view() { return view_.get(); }
  const std::string& name() const { return name_; }
  const std::filesystem::path& path() const { return path_; }
  /// What of the scene is not in the world.
  const std::vector<std::string>& skipped() const { return skipped_; }
  /// Changes the worlds of the scene that is open: it is put away, changed and
  /// opened again, with all that is in it. What it was can be had back.
  /// Several to one world that come soon after each other are one.
  void reworld(const Reworld& how, const std::string& what);
  /// As it will be, while it is on its way.
  const std::optional<Reworld>& toCome() const { return toCome_; }
  std::shared_ptr<Shelf> putAway();
  /// Opens that instead of what is open. `then` is told before the app is.
  void takeOut(std::shared_ptr<Shelf> shelf, std::function<void()> then, Done done = {});
  /// The picture round everything, where there is no sky.
  void surround(const std::string& file);
  /// An empty floor.
  void newScene(Done done = {});
  bool opening() const { return opening_.valid() || joining_ || coming_.valid(); }

  /// By whoever sits here: at once where the world is ours, and else as who
  /// they are there. `then` hears how it went, and what was built.
  using Heard = std::function<void(Outcome, PartRef)>;
  void act(const Action& action, Heard then, WorldId on = 0);
  void say(const std::string& text) {
    if (display_) display_->notice(text);
    else std::fprintf(stderr, "%s\n", text.c_str());
  }
  Builder& builder() { return builder_; }
  Brush& brush() { return brush_; }
  Arranger& arranger() { return arranger_; }
  ScriptHost& scripts() { return scripts_; }
  /// Light to see by over flat ground.
  bool studio() const { return studio_; }
  void setStudio(bool on) { studio_ = on, changed(); }
  /// The last thing done with the tool in hand.
  void undo();
  void redo();
  /// Over the picture, 1 by 1 from the top left: for the tool in hand.
  /// `moved`: so many points since it went down.
  void hover(float x, float y);
  void pointerDown(float x, float y);
  void pointerMove(float x, float y);
  void pointerUp(float x, float y, float moved);
  /// Something was changed from here: one that stands still shows it, and the
  /// app is told, unless `tell` says not.
  void changed(bool tell = true);
  float aspect() const { return float(std::max(width_, 1u)) / float(std::max(height_, 1u)); }
  Vec3 upAt(DVec3 at, WorldId on) const;
  /// Somebody can do something with it by hand.
  bool usable(const PartSpot& part) const;
  /// And does: switches it, opens it, presses what is there, or has the app
  /// show its program.
  void work(const PartSpot& part, DVec3 from, Vec3 ray);

  /// Before the next tick. `then` hears how it went after it.
  void ask(EntityId player, const Action& action, std::function<void(const Result&)> then = {});
  /// What they hold down until told otherwise.
  void steer(EntityId player, Input input);
  EntityId join(DVec3 at, Vec3 heading, WorldId on);
  void leave(EntityId player);
  EntityId crate(DVec3 at, float size, float density, WorldId on);
  /// On its feet there, its nose along `heading`.
  EntityId ship(DVec3 at, Vec3 heading, WorldId on);

  // The one who walks at this screen, and the camera.
  void setWalking(bool active);
  bool walking() const { return bool(me_); }
  EntityId me() const { return me_; }
  void setKeys(uint16_t keys);
  void setFlySpeed(float speed) { flySpeed_ = std::clamp(speed, 0.01f, 10000.0f); }
  /// The app holds the pointer: the middle of the picture aims.
  void setAiming(bool aiming);
  void button(uint8_t which, bool pressed);
  /// What the middle is on, as the app is told (WalkAim in the idl), and where
  /// on a touchscreen.
  uint8_t aimedAt() const { return aimedAt_; }
  const ScreenView::Touch& touch() const { return touch_; }
  /// Takes something out, or away again when it is that already; and at the
  /// receiver, the next beacon or the one before.
  void hold(Held::What what);
  void nextStation(int by);
  const Held& held() const { return held_; }
  /// The hand at a survey board: what it holds stays with it from one touch
  /// to the next, but not to another board.
  const MapHand& hand(EntityId board);
  /// The pointer there goes down, moves, or comes up.
  void onBoard(EntityId board, float x, float y, bool down);
  /// On the keyboard, at the board one works or the map one holds up. A new line
  /// draws the bearing, and a backspace takes a letter away.
  void type(std::string_view text);
  void offBoard();
  /// Has a controller run what is given, or what it has, or stop.
  void program(PartRef controller, bool run, std::string source, bool wipe = false);
  /// The laptop's own, which is only there in a world that runs here.
  void laptop(Program how);
  /// At what is chosen, or all of a world that is.
  void lookAtChosen();
  void ageWater(bool ages);
  bool ages() const { return ages_; }
  /// What a touchscreen shows from now on: by who walks, or else by who has
  /// the world.
  void design(PartRef screen, std::optional<ScreenLayout> layout);
  void orbit(float dx, float dy);
  void look(float dx, float dy);
  void pan(float dx, float dy);
  void zoom(float notches);
  void lookAt(DVec3 target, float distance);
  Camera& camera() { return camera_; }

  /// What of a sky is set. Nothing leaves it as it is.
  struct SkySettings {
    std::optional<double> dayMinutes, tiltDegrees, speed;
  };
  /// Gives the worlds a sky, or changes the one it has, whose hour stays; or
  /// takes it away.
  void setSky(bool enabled, const SkySettings& how);
  /// Goes to the nearest time when it is that hour where the camera is.
  void setHour(double hour);
  /// By the sun where the camera is. Nothing without a sky.
  std::optional<double> hour();
  /// From behind them, or their eyes at 0; nobody: the camera is let go of.
  void follow(EntityId player, float distance);

  /// A picture as a PNG once nothing newer is on its way to it, or after
  /// `patience` seconds.
  struct Picture {
    std::vector<uint8_t> png;
    uint32_t width = 0, height = 0;
    bool settled = true;
  };
  /// `preview`: of what the scene's camera sees, as it is.
  void takePicture(double patience, std::function<void(const Picture&, const std::string& error)> then, bool preview = false);
  uint32_t frames() const { return drawn_; }
  /// The slowest tick and frame since this was last asked, milliseconds.
  std::pair<double, double> slowest() { return {std::exchange(slowTick_, 0), std::exchange(slowFrame_, 0)}; }

 private:
  struct Opened {
    std::unique_ptr<Simulation> world;
    std::vector<std::string> skipped;
    std::string error;
    std::filesystem::path path;
    std::string name;
    std::optional<Camera> camera;
  };
  void begin(std::function<Opened()> open, Done done);
  /// Saves, and goes on until that is done. Throws `otherwise` and why.
  template <class To>
  void finish(const To& to, const std::string& otherwise);
  void adopt(Opened opened);
  void goThere();
  void change();
  void remake(std::shared_ptr<Shelf> before, std::shared_ptr<Shelf> after, const Reworld& how, const std::string& what);
  void step();
  void answer(const Changes& changes);
  Simulation& own();
  void moveCamera(float seconds);
  void lean(Vec3 up, float seconds);
  void turn(float dx, float dy);
  /// Those aboard look about in the ship, and turn with it.
  Input inputOf(EntityId player);
  void followHelm(const PlayerState& state, float between);
  EntityId helmAhead(const PlayerState& state);
  void aim();
  void moveCursor(float dx, float dy);
  void leaveScreen();
  void carryCamera();
  /// What a click does to a machine.
  std::optional<Action> turned(EntityId machine);
  /// What pictures are drawn into, by turns.
  struct Target {
    uint32_t width = 0, height = 0, generation = 0, last = 0;
    std::set<uint32_t> free{};
    std::optional<uint32_t> next() const;
  };
  void allocate(uint32_t which, uint32_t width, uint32_t height);
  void sample(View& view, uint32_t count);
  void draw();
  void drawPreview();
  void answerPictures(uint32_t slot);

  std::filesystem::path parts_;
  Display* display_ = nullptr;
  // In this order: what a world draws on outlives it.
  std::unique_ptr<View> view_;
  std::unique_ptr<Simulation> world_;
  std::unique_ptr<net::Remote> remote_;
  std::string name_;
  std::filesystem::path path_;
  std::vector<std::string> skipped_;
  std::future<Opened> opening_;
  Done opened_;
  Road road_;
  std::optional<Reworld> toCome_;
  std::string toComeIs_;
  double toComeIn_ = 0;
  /// What the open world still has files in.
  std::shared_ptr<Shelf> shelf_;
  std::future<Way> coming_;
  /// It gets the world it is going to; the one there is goes on until then.
  std::unique_ptr<net::Remote> joining_;
  std::string there_, as_;
  std::vector<std::filesystem::path> content_;
  std::deque<Done> saved_;

  Builder builder_{*this};
  Brush brush_{*this};
  Arranger arranger_{*this};
  ScriptHost scripts_;
  std::string renderNode_;
  std::vector<uint64_t> modifiers_;
  bool rayTracing_ = false;
  uint32_t samples_ = LF_DEFAULT_SAMPLES;
  bool studio_ = true;
  bool ages_ = true;
  /// What the app has in its list is out of date, and when it was told last.
  bool listStale_ = false;
  double sinceList_ = 0;
  std::optional<Item> toldOf_;
  bool paused_ = false;
  double owed_ = 0;

  struct Steered {
    Input input;
    uint32_t requests = 0;
    /// The mouse at the helm, for the next tick.
    float yaw = 0, nod = 0;
    /// How the ship they are in was turned.
    std::optional<Quat> turned{};
  };
  std::map<EntityId, Steered> steered_;
  std::vector<Request> requests_;
  std::map<std::pair<EntityId, uint32_t>, std::function<void(const Result&)>> waiting_;

  Camera camera_;
  EntityId me_, followed_;
  uint16_t keys_ = 0;
  float flySpeed_ = 8;
  bool aiming_ = false;
  uint8_t aimedAt_ = 0;
  EntityId aimedThing_;
  /// It is a controller, whose program is for the app to show.
  bool aimedProgram_ = false;
  /// The touchscreen that is before them, or that they work: then the mouse
  /// moves a cursor there, and the keys nobody.
  ScreenView::Touch touch_;
  MapHand hand_;
  /// What they have in their hands, and the map's own hand. It stays with the
  /// map while that is folded.
  Held held_;
  EntityId heldBy_;
  float wheel_ = 0;
  MapHand mapHand_;
  bool mapUp_ = false, mapDown_ = false;
  float mapX_ = MapFace::kSheet / 2, mapY_ = MapFace::kSheet / 2;
  PartRef station_{};
  float cardSpins_ = 0, radialSpins_ = 0;
  /// They are free for it: nothing else is carried, steered or built.
  bool handy() const;
  void carry(Vec3 heading, Vec3 up, float seconds);
  void onPaper(bool down);
  void lowerMap();
  /// How far the camera has gone from where it was to before a board, 0 to 1.
  float leaning_ = 0;
  EntityId handAt_;
  float touchFar_ = 0;
  double pressed_ = 0;
  float distance_ = 4, room_ = 4;
  /// At the helm: from how far behind the ship one looks, or out of its window
  /// from nearer than 4 m, and which way aside.
  float helmFar_ = 15, helmYaw_ = 0, helmPitch_ = 0;
  bool atHelm_ = false;
  double sinceFlew_ = 0;

  double sinceLast_ = 0;
  Target targets_[2];
  uint32_t &width_ = targets_[0].width, &height_ = targets_[0].height;
  int previewed_ = -1;
  /// The lamp whose clip somebody looks at.
  int clipOf_ = -1;
  uint32_t clipTold_ = 0;
  struct Wanted {
    double patience;
    std::function<void(const Picture&, const std::string&)> then;
  };
  std::vector<Wanted> pictures_;
  uint32_t drawn_ = 0;
  double slowTick_ = 0, slowFrame_ = 0;
};

}  // namespace forge
