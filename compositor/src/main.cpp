#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <drm_fourcc.h>
#include <format>
#include <fstream>
#include <spawn.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <linux/input-event-codes.h>  // BTN_RIGHT
#include <cerrno>
#include <csignal>
#include <cstring>
#include <pthread.h>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <list>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

// The catalogue of keyboard layouts, which is xkb's to know: where the rules
// files live differs between distributions, and this is the API that answers
// without guessing. Separate library from xkbcommon proper, same project.
#include <xkbcommon/xkbregistry.h>

#include "appmenu.hpp"
#include "util/tracy.hpp"
#include "canvas_surface.hpp"
#include "clipboard.hpp"
#include "output_box.hpp"
#include "config.hpp"
#include "decoration.hpp"
#include "drag.hpp"
#include "frame_probe.hpp"
#include "game_probe.hpp"
#include "control_plane.hpp"
#include "png_file.hpp"
#include "uri_list.hpp"
#include "shell.hpp"
#include "screenshot_portal.hpp"
#include "startup_watchdog.hpp"
#include "backdrop_blur.hpp"
#include "background.hpp"
#include "focus_history.hpp"
#include "lock_auth.hpp"
#include "logind.hpp"
#include "window_memory.hpp"
#include "pointer_config.hpp"
#include "wlr.hpp"

extern "C" {
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
}
#include "render/png_encode.hpp"
#include "render/imported_dmabuf.hpp"

extern char **environ;

namespace {

/// What `CreateSurface` stamps on the 3D app switcher, and the name
/// `programPath` finds. Filtered out of the window list so a dock does not
/// offer to switch to the switcher, and skipped by `focusSurface` so the
/// previous window keeps the active title bar while the overlay has the
/// keyboard.
constexpr const char *kSwitcherAppId = "LavaSwitcher";
/// The launcher is a fill-screen overlay spawned per invocation. Remembering
/// it would reopen a "window" the user never placed.
constexpr const char *kLauncherAppId = "LavaLauncher";
/// File search: the same kind of overlay as the launcher, for the same
/// reasons — spawned per use, fill-screen, gone after one answer.
constexpr const char *kFindAppId = "LavaFind";

bool isTransientApp(const std::string &appId) {
  return appId == kSwitcherAppId || appId == kLauncherAppId || appId == kFindAppId;
}

/// `wlr_scene_output_build_state` into a buffer of our own, with the pointer
/// left out.
///
/// `build_state` ends by drawing every *software* cursor into whatever it
/// rendered, and an output has one whenever its hardware cursor was refused —
/// on a hybrid laptop that is the NVIDIA output on every frame, because its
/// cursor plane takes only LINEAR and its Vulkan renderer cannot draw one.
/// So frost picked up the pointer wherever it was over a plate, and a cropped
/// screenshot showed it on one screen and not the other. Hidden for the call
/// only: nothing here is committed, and the output's own buffers were never
/// drawn without it.
bool buildStateWithoutCursor(wlr_scene_output *sceneOutput,
                             wlr_output_state *state,
                             const wlr_scene_output_state_options *opts) {
  wlr_output *output = sceneOutput->output;
  std::vector<wlr_output_cursor *> hidden;
  wlr_output_cursor *cursor = nullptr;
  wl_list_for_each(cursor, &output->cursors, link) {
    if (cursor->enabled && cursor->visible &&
        output->hardware_cursor != cursor) {
      cursor->visible = false;
      hidden.push_back(cursor);
    }
  }
  const bool built = wlr_scene_output_build_state(sceneOutput, state, opts);
  for (wlr_output_cursor *each : hidden) each->visible = true;
  return built;
}

/// Tells the canvas buffers a render just read when that render is done.
///
/// Canvas draws each window into one shared buffer, in place, and the frame
/// after this one may be submitted while this composite is still sampling it.
/// Canvas waits for the buffer's implicit read fences before writing
/// (`DmabufImage::exportReaderFences`), and wlroots' Vulkan renderer hangs one
/// on every buffer it samples — but only when the pass has no signal timeline
/// of its own. This puts back what wlroots then leaves out, from the point
/// the pass signals instead.
///
/// Today that never happens, and only by accident: `Output` creates its scene
/// output before `wlr_output_init_render`, the scene finds no renderer, and
/// gives up on explicit sync for the output — so the state has no wait
/// timeline and this returns at once. Reorder those two and every real DRM
/// output gets a timeline, and without this the canvas buffers would carry no
/// read fences at all. Checked by doing exactly that, nested.
///
/// `written` is a buffer the render wrote that someone else reads next — a
/// frost capture, read by canvas through its write fences — and gets the
/// same point as a writer, which wlroots likewise skips under a timeline.
void fenceCanvasReaders(wlr_scene_output *sceneOutput,
                        const wlr_output_state &state,
                        wlr_buffer *written = nullptr) {
  if (state.wait_timeline == nullptr ||
      (state.committed & WLR_OUTPUT_STATE_BUFFER) == 0 ||
      state.buffer == nullptr) {
    return;
  }
  // A canvas buffer scanned out directly has the display as its reader, and
  // no render fence says when that stops. Not something this can mend.
  if (lava::DmabufBuffer::from(state.buffer) != nullptr) return;
  const int fence = wlr_drm_syncobj_timeline_export_sync_file(
      state.wait_timeline, state.wait_point);
  if (fence < 0) return;

  if (written != nullptr) {
    lava::attachDmabufFence(written, fence, DMA_BUF_SYNC_WRITE);
  }

  // Every canvas buffer on this output, rather than exactly the ones the pass
  // sampled: that list is private to the scene. Fencing one the pass skipped
  // costs its next frame a GPU wait of at most one composite; missing one is
  // the race this exists to close.
  struct Walk {
    wlr_box output;
    int fence;
  } walk{{sceneOutput->x, sceneOutput->y, 0, 0}, fence};
  wlr_output_effective_resolution(sceneOutput->output, &walk.output.width,
                                  &walk.output.height);
  wlr_scene_node_for_each_buffer(
      &sceneOutput->scene->tree.node,
      [](wlr_scene_buffer *node, int lx, int ly, void *data) {
        auto *walk = static_cast<Walk *>(data);
        if (lava::DmabufBuffer::from(node->buffer) == nullptr) return;
        const wlr_box box{
            lx, ly,
            node->dst_width > 0 ? node->dst_width : node->buffer->width,
            node->dst_height > 0 ? node->dst_height : node->buffer->height};
        wlr_box overlap{};
        if (!wlr_box_intersection(&overlap, &box, &walk->output)) return;
        lava::attachDmabufFence(node->buffer, walk->fence, DMA_BUF_SYNC_READ);
      },
      &walk);
  close(fence);
}

/// How long after a window is refused its application's remembered frame it
/// can still inherit it.
///
/// Qt re-creates the window it just mapped and destroys the old one a frame
/// or two later — 33 ms in the case this was written for — and those two
/// toplevels are one window. Anything slower is the application opening a
/// second window, which gets its own size and leaves the frame alone.
constexpr auto kPlacementGrace = std::chrono::milliseconds(750);

/// Placement tracing, off unless asked for: build with
/// `-DLAVA_PROBE_PLACEMENT` and grep the session log for `PROBE`.
///
/// Kept rather than deleted because window memory is decided across places
/// that cannot see each other — the first configure, the parent arriving,
/// the frame being placed, the holder being released — and the question is
/// always the same one: which of them had what, and when. Reconstructing
/// that from scratch is most of the work of answering it.
#ifdef LAVA_PROBE_PLACEMENT
#define LAVA_PROBE(fmt, ...) wlr_log(WLR_INFO, "PROBE " fmt, __VA_ARGS__)
#else
#define LAVA_PROBE(fmt, ...) ((void)0)
#endif

/// Dialogs, tool windows, splash screens: they share the parent's
/// `app_id` / WM_CLASS, so the last-frame cache would open them at the
/// parent's size (and maximized, if that is how the parent last sat).
bool x11IsTransient(const wlr_xwayland_surface *surface) {
  if (surface == nullptr) return false;
  if (surface->parent != nullptr || surface->modal) return true;
  static constexpr wlr_xwayland_net_wm_window_type kTypes[] = {
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_MENU,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO,
      WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DND,
  };
  for (auto type : kTypes) {
    if (wlr_xwayland_surface_has_window_type(surface, type)) return true;
  }
  return false;
}

/// Pid of a switcher we spawned and have not reaped. Stops Ctrl+Tab during
/// the ~200 ms to first frame from launching a second overlay.
std::atomic<pid_t> g_switcherPid{-1};

/// Pid of the lock screen we spawned and have not reaped, so a restart can
/// put away one that is still running but has stopped drawing.
std::atomic<pid_t> g_lockPid{-1};

/// A `wl_listener` that remembers what owns it.
///
/// wlroots hands a callback only the listener that fired. C gets back to the
/// owning struct with `wl_container_of`, which is `offsetof` — and `offsetof`
/// stops being portable the moment a struct holds anything like a `std::list`,
/// because it is no longer standard-layout. GCC allows it with a warning; the
/// standard calls it conditionally-supported.
///
/// Carrying the owner next to the listener costs a pointer and sidesteps the
/// question. `wl_listener` is the first member, so the cast back in `owner_of`
/// is the one reinterpret_cast that is actually well-defined.
template <typename T>
struct Listener {
  wl_listener listener{};
  T *owner = nullptr;

  void attach(wl_signal *signal, T *o, wl_notify_func_t notify) {
    owner = o;
    listener.notify = notify;
    wl_signal_add(signal, &listener);
  }
  /// Unhooks, and does nothing if there is nothing to unhook.
  ///
  /// The tolerance is what makes this usable from a shutdown path, which has
  /// to detach listeners without knowing how far startup got — Xwayland may
  /// have failed to start, and the two listeners it would have owned are then
  /// zero-initialised rather than linked into anything.
  void detach() {
    if (listener.link.next == nullptr) return;
    wl_list_remove(&listener.link);
    wl_list_init(&listener.link);
  }
};

template <typename T>
T *owner_of(wl_listener *listener) {
  return reinterpret_cast<Listener<T> *>(listener)->owner;
}

struct Server;
class SurfaceRegistry;
struct ClientSurface;

// ─── Foreign windows ───────────────────────────────────────────────────────

/// A window whose contents the compositor does not draw.
///
/// An xdg toplevel and an X11 window are the same shape from the frame's point
/// of view: something with a scene node, a size it can be asked to take, and a
/// way to be closed, activated and maximized. Everything around them — the
/// title bar, the stacking, the workspace, the drag — should not know which it
/// has, and this interface is what keeps that true. Adding X11 support without
/// it means writing the window management twice and watching the two copies
/// drift.
struct FramedWindow {
  virtual ~FramedWindow() = default;

  /// The scene node holding its pixels. Moving this moves the window.
  virtual wlr_scene_node *contentNode() = 0;
  /// The surface the seat focuses, or null while it is unmapped.
  virtual wlr_surface *focusSurface() = 0;

  /// "Please be this big." A request, not an instruction — see the frame's
  /// resize path, which adopts whatever the client actually commits.
  virtual void requestSize(uint32_t width, uint32_t height) = 0;
  /// "Please close." The client gets to argue, which killing it does not.
  virtual void requestClose() = 0;
  /// Draw yourself focused, or stop.
  virtual void activate(bool activated) = 0;

  /// Whether this window is blocking input to its parent — a modal dialog.
  ///
  /// Asked rather than stored, because both shells keep the answer somewhere
  /// this can read on demand and neither reports it in a way worth mirroring:
  /// `xdg_dialog_v1.set_modal` can arrive at any point in a dialog's life, and
  /// a cached copy would need a listener per dialog to stay honest. Every
  /// caller here asks during a raise or a focus change, which is late enough
  /// that "current" and "up to date" are the same thing.
  virtual bool isModal() const { return false; }
  /// Draw yourself maximized. Cosmetic — the compositor has already moved it.
  virtual void setMaximized(bool) {}
  /// Same, for fullscreen. The compositor has already covered the output.
  virtual void setFullscreen(bool) {}
  /// `_NET_WM_STATE_HIDDEN` / iconic. Cosmetic to the compositor — the
  /// scene node is already off — but an X11 client that asked to minimize
  /// will keep asking until the property says it did.
  virtual void setMinimized(bool) {}
  /// Told where it ended up. A Wayland window never learns its own position
  /// and does not need this; an X11 client keeps its own copy and draws its
  /// menus against it, so one that is moved without being told puts them in
  /// the wrong place.
  virtual void placed(int, int, uint32_t, uint32_t) {}

  /// Id the AppMenu registrar is keyed by for this window.
  ///
  /// The panel looks the focused window's menu up under this number when
  /// `org_kde_kwin_appmenu` did not supply a DBus address. Lava clients and
  /// native Wayland clients register under the compositor surface id
  /// (`frameId`). X11 clients call `RegisterWindow` with their XID — a
  /// different number — and looking the menu up under `frameId` is how a
  /// Qt5 Xwayland app (glogg) exports a menu nobody ever shows.
  virtual uint32_t appMenuWindowId() const { return frameId; }

  /// Unix pid of the client, or 0. Qt5 on Wayland registers its menu under
  /// `QWindow.winId()` (often `1`); the panel then matches by this pid.
  virtual uint32_t clientPid() const { return 0; }

  /// Which workspace it is on, and its frame, so the two stay in step.
  uint32_t workspace = 0;
  uint32_t frameId = 0;
};

uint32_t xdgParentFrameId(const wlr_xdg_toplevel *parent) {
  if (parent == nullptr || parent->base == nullptr) return 0;
  auto *tree = static_cast<wlr_scene_tree *>(parent->base->data);
  if (tree == nullptr || tree->node.data == nullptr) return 0;
  return static_cast<FramedWindow *>(tree->node.data)->frameId;
}

// ─── Workspaces ────────────────────────────────────────────────────────────

/// The desktop's workspaces: one scene tree each, one of them enabled.
///
/// Switching is two calls to `wlr_scene_node_set_enabled` rather than moving
/// windows between parents. That is not only cheaper — re-parenting every node
/// on a switch dirties the scene wholesale and throws away the damage tracking
/// that makes a switch cost one frame — it also means a window keeps its
/// stacking order, its position and its buffer across a switch without anybody
/// having to remember them.
///
/// A window belongs to exactly one of these. A panel belongs to none: see
/// `panels` below.
struct Workspaces {
  /// Alt+1 … Alt+9. Nine because that is how many the keyboard offers without
  /// a second modifier, and a fixed set means switching never allocates.
  static constexpr uint32_t kCount = 9;

  wlr_scene_tree *tree[kCount] = {};
  /// Panels are not members of a workspace — a panel is on all of them — so
  /// this tree is never disabled.
  wlr_scene_tree *panels = nullptr;
  /// The context menu, and nothing else. Above the panels because a menu
  /// that opened under the panel would be one the top of the screen cannot
  /// use — and a right-click near an edge is exactly where a menu goes.
  ///
  /// Its own tree rather than a raise within `panels`, so the ordering is a
  /// property of the scene rather than of whatever was raised last: a panel
  /// that redraws, a dock that reveals itself, or a toast arriving must not
  /// be able to come up over an open menu.
  wlr_scene_tree *menus = nullptr;
  /// Input method candidate windows — see `RelayPopup`. Not a member of a
  /// workspace either: the field being typed into is on the current one.
  wlr_scene_tree *inputPopups = nullptr;
  /// Whatever a client is dragging, while it is dragging one. Above even the
  /// panels: it hangs off the cursor, and the cursor is over everything.
  wlr_scene_tree *dragIcons = nullptr;
  /// The session lock: a black curtain over every output and the lock
  /// screen's surface on it. Over everything — the drag icon included,
  /// because a drag can be in flight when the lock arrives and what it
  /// carries is somebody's file name. Disabled unless locked.
  wlr_scene_tree *lock = nullptr;
  uint32_t current = 0;

  void init(wlr_scene_tree *root) {
    // Creation order is Z order, and this is the one place the scene's
    // top-level trees are ordered: the windows, the panels over them, and
    // the drag icon over both.
    for (auto *&t : tree) {
      t = wlr_scene_tree_create(root);
      wlr_scene_node_set_enabled(&t->node, false);
    }
    wlr_scene_node_set_enabled(&tree[current]->node, true);
    panels = wlr_scene_tree_create(root);
    // The context menu, over the panels it can be opened from.
    menus = wlr_scene_tree_create(root);
    // An input method's candidate list. Above the panels because it belongs
    // to whatever is being typed into and a panel must not cover the word
    // being chosen; below the drag icon, which is on the cursor.
    inputPopups = wlr_scene_tree_create(root);
    dragIcons = wlr_scene_tree_create(root);
    lock = wlr_scene_tree_create(root);
    wlr_scene_node_set_enabled(&lock->node, false);
  }

  wlr_scene_tree *currentTree() const { return tree[current]; }
};

static_assert(Workspaces::kCount == lava::FocusHistory::kWorkspaces);
static_assert(Workspaces::kCount == lava::kWorkspaceCount);

// ─── Output ────────────────────────────────────────────────────────────────

struct Output {
  Server *server;
  wlr_output *wlr;
  wlr_scene_output *scene_output;
  Listener<Output> frame;
  Listener<Output> request_state;
  Listener<Output> destroy;
  Listener<Output> commit;
  /// Only with `LAVA_SCANOUT_PROBE` — see `lava::GameProbe`.
  Listener<Output> present;
  /// The client covering this output, as `syncScanoutLock` found it, for the
  /// commit that follows in the same frame callback. Null outside it.
  wlr_surface *probeCovering = nullptr;

  /// Set by Print Screen only; cleared when the next committed buffer has
  /// been copied to the clipboard. The screenshot portal must not set this
  /// — `finishScreenshot` would replace Flameshot's later crop copy with
  /// the full frame (and a newer serial, so the crop is then ignored).
  bool pendingScreenshot = false;
  /// Whether `scene_output` is hooked to `scene_layout`. The constructor
  /// only attaches when the output starts enabled; enabling it later
  /// (Settings, SIGHUP) has to attach too, or the screen paints the same
  /// origin as the first one — i.e. it mirrors whether you asked it to.
  bool sceneAttached = false;
  /// Offscreen swapchain the backdrop captures render into, kept between
  /// them. It used to be created and destroyed per capture, which was fine
  /// while a capture only happened when a window moved; a frosted window over
  /// a playing video captures every frame, and allocating and freeing a
  /// swapchain's worth of dma-bufs at the display's rate is not.
  ///
  /// Dropped and rebuilt when the output changes size — a mode switch or a
  /// scale change — which `renderOutputBuffer` checks on every use.
  wlr_swapchain *captureChain = nullptr;

  /// On because it is the last screen standing, not because the config says
  /// so. Set by `Server::enforceOutputFloor` when every output is off — the
  /// laptop panel a user disabled in favour of an external monitor, after the
  /// monitor's cable came out — and cleared as soon as a screen that is on
  /// for its own sake comes back, which puts the config's answer back too.
  /// Never written to the config: it is the situation, not a preference.
  bool forcedOn = false;
  /// Whether `wlr_output_lock_attach_render` is held. See `syncScanoutLock`.
  bool compositeLocked = false;
  /// Turned off for idling by `Server::setScreensPowered`, and so the one to
  /// turn back on — as opposed to off because its config block says so.
  bool poweredDown = false;
  /// Whether a client owns this output's pixels outright — covering it, and
  /// fenced, so wlroots scanouts its buffer and nothing here composites a
  /// desktop onto this screen. Watched by `Server::syncImageSpeculation`.
  bool scanningOut = false;
  /// Consecutive frames the covering client has been fenced for. Reset by any
  /// frame that is not, which is what makes locking immediate and unlocking
  /// patient — see `syncScanoutLock`.
  uint32_t fencedFrames = 0;
  /// Half a second at 60 Hz: long enough that a surface swap cannot uncover
  /// the output for a frame, short enough that a game reaches scanout while
  /// it is still showing its loading screen.
  static constexpr uint32_t kFencedFramesToUnlock = 30;

  Output(Server *server, wlr_output *output);
  ~Output();

  /// Direct-scanout of a buffer with no acquire fence is how an X11 game in
  /// windowed-fullscreen paints garbage: the game is still writing the dmabuf
  /// the CRTC is reading, and NVIDIA never honours implicit sync. Windowed
  /// mode never scanouts — other windows are visible — which is why that
  /// looks fine.
  ///
  /// A fence is the whole answer, and it is asked of the buffer rather than of
  /// the client: `linux-drm-syncobj-v1` is advertised, wlroots hands a scanned
  /// out buffer's acquire timeline to the atomic commit as `IN_FENCE_FD`, and
  /// the CRTC then waits for the client's own GPU work by itself. So a fenced
  /// covering client — X11 or Wayland — is scanned out, and only an unfenced
  /// one is composited.
  ///
  /// This used to composite *every* covering X11 client, fenced or not, on the
  /// theory that the fence came and went from frame to frame and the flipping
  /// would jitter. It does not come and go: the protocol makes a buffer commit
  /// without an acquire point a protocol error. wlroots 0.19 does clear the
  /// state on a bufferless commit, which made it flap every few seconds, but
  /// `SurfaceWatch::keepAcquireFence` puts it back — so the fence on record is
  /// the fence of the buffer actually on screen. `LAVA_SCANOUT_PROBE=1` counts it; measured
  /// against a fullscreen X11 GL client on Xwayland 24.1 and NVIDIA 610, it is
  /// fenced on 100% of frames over minutes. What the theory cost was a
  /// full-screen composite, and a whole-output damage, on every frame of every
  /// fullscreen game.
  ///
  /// The lock is still asymmetric, because the two mistakes are not equally
  /// bad: an unfenced buffer locks on the spot, and it takes a run of
  /// `kFencedFramesToUnlock` fenced frames to let scanout back. A surface
  /// swapped out under an X11 window cannot flip the output for one frame.
  ///
  /// While composited the damage ring gets the whole frame: Xwayland often
  /// commits a reused buffer with a tiny damage region, and the other
  /// swapchain image then still holds the previous camera angle.
  void syncScanoutLock();

  /// Applies the config block for this connector: mode, scale, transform,
  /// enabled. Placement is `Server::applyArrangement`. Returns its entry
  /// in the output layout, or null if the config disabled it.
  wlr_output_layout_output *applyConfig();

  /// Puts this output at `(x, y)` in the layout and, the first time,
  /// hooks its scene output so it actually draws that region.
  void placeAt(int x, int y);

  static void on_frame(wl_listener *listener, void *data);
  static void on_request_state(wl_listener *listener, void *data);
  static void on_destroy(wl_listener *listener, void *data);
  static void on_commit(wl_listener *listener, void *data);
  static void on_present(wl_listener *listener, void *data);
};

// ─── Toplevel ──────────────────────────────────────────────────────────────

/// One application window.
///
/// The scene graph owns the pixels: `wlr_scene_xdg_surface_create` builds a
/// subtree for the surface and its children, and moving that subtree is what
/// moves the window. Nothing here draws.
struct Toplevel : FramedWindow {
  Server *server;
  wlr_xdg_toplevel *xdg_toplevel;
  wlr_scene_tree *scene_tree;

  Listener<Toplevel> map;
  Listener<Toplevel> unmap;
  Listener<Toplevel> commit;
  Listener<Toplevel> destroy;
  Listener<Toplevel> set_title;
  Listener<Toplevel> set_app_id;
  Listener<Toplevel> set_parent;
  Listener<Toplevel> request_maximize;
  Listener<Toplevel> request_fullscreen;
  Listener<Toplevel> request_minimize;
  Listener<Toplevel> request_move;
  Listener<Toplevel> request_resize;

  /// An xdg-activation request arrived before the first map. Honoured in
  /// `on_map` so a window that was created to take a call is raised even
  /// if something else grabbed focus in between. `pendingActivateGesture`
  /// carries the token's provenance — see `Server::activateSurface`.
  bool pendingActivate = false;
  bool pendingActivateGesture = false;

  Toplevel(Server *server, wlr_xdg_toplevel *toplevel);
  ~Toplevel();

  /// What the client says its window is, in its own coordinates. Not the
  /// surface size: a client may draw shadows outside its window, and framing
  /// those would put the title bar a centimetre away from the window.
  void geometry(uint32_t &width, uint32_t &height) const;

  wlr_scene_node *contentNode() override { return &scene_tree->node; }
  wlr_surface *focusSurface() override { return xdg_toplevel->base->surface; }
  uint32_t clientPid() const override {
    wlr_surface *s = xdg_toplevel != nullptr && xdg_toplevel->base != nullptr
                         ? xdg_toplevel->base->surface
                         : nullptr;
    if (s == nullptr || s->resource == nullptr) return 0;
    wl_client *client = wl_resource_get_client(s->resource);
    if (client == nullptr) return 0;
    pid_t pid = 0;
    wl_client_get_credentials(client, &pid, nullptr, nullptr);
    return static_cast<uint32_t>(pid);
  }
  void requestSize(uint32_t width, uint32_t height) override {
    wlr_xdg_toplevel_set_size(xdg_toplevel, static_cast<int32_t>(width),
                              static_cast<int32_t>(height));
  }
  void requestClose() override { wlr_xdg_toplevel_send_close(xdg_toplevel); }
  void activate(bool activated) override {
    wlr_xdg_toplevel_set_activated(xdg_toplevel, activated);
  }
  /// Null unless the client made an `xdg_dialog_v1` for this toplevel, which
  /// is the only thing in xdg-shell that says "modal" — the parent link on its
  /// own means a dialog, not a blocking one.
  bool isModal() const override {
    wlr_xdg_dialog_v1 *dialog =
        wlr_xdg_dialog_v1_try_from_wlr_xdg_toplevel(xdg_toplevel);
    return dialog != nullptr && dialog->modal;
  }
  void setMaximized(bool maximized) override {
    wlr_xdg_toplevel_set_maximized(xdg_toplevel, maximized);
  }
  void setFullscreen(bool fullscreen) override {
    wlr_xdg_toplevel_set_fullscreen(xdg_toplevel, fullscreen);
  }

  static void on_map(wl_listener *listener, void *data);
  static void on_unmap(wl_listener *listener, void *data);
  static void on_commit(wl_listener *listener, void *data);
  static void on_destroy(wl_listener *listener, void *data);
  static void on_set_title(wl_listener *listener, void *data);
  static void on_set_app_id(wl_listener *listener, void *data);
  static void on_set_parent(wl_listener *listener, void *data);
  static void on_request_maximize(wl_listener *listener, void *data);
  static void on_request_fullscreen(wl_listener *listener, void *data);
  static void on_request_minimize(wl_listener *listener, void *data);
  static void on_request_move(wl_listener *listener, void *data);
  static void on_request_resize(wl_listener *listener, void *data);
};

// ─── X11 windows ───────────────────────────────────────────────────────────

/// One X11 window, seen through XWayland.
///
/// X11 predates the idea that a window manager owns placement, so these arrive
/// already knowing where they want to be and how big — and they must be *told*
/// where they ended up, unlike a Wayland window which never learns its own
/// position. That is the whole difference in practice: the same frame, plus a
/// configure back to the client whenever the compositor moves it.
///
/// Two kinds arrive. Ordinary windows are framed like anything else.
/// Override-redirect ones — menus, tooltips, drag icons — have explicitly
/// asked the window manager to keep out; they are placed exactly where they
/// say and never decorated. Framing a dropdown menu is a classic way to make
/// an X11 application unusable.
struct XwaylandSurface : FramedWindow {
  Server *server;
  wlr_xwayland_surface *xsurface;
  wlr_scene_tree *scene_tree = nullptr;

  Listener<XwaylandSurface> associate;
  Listener<XwaylandSurface> dissociate;
  Listener<XwaylandSurface> map;
  Listener<XwaylandSurface> unmap;
  Listener<XwaylandSurface> destroy;
  Listener<XwaylandSurface> request_configure;
  Listener<XwaylandSurface> set_title;
  Listener<XwaylandSurface> set_class;
  Listener<XwaylandSurface> set_parent;
  Listener<XwaylandSurface> set_window_type;
  Listener<XwaylandSurface> request_move;
  Listener<XwaylandSurface> request_resize;
  Listener<XwaylandSurface> request_fullscreen;
  Listener<XwaylandSurface> request_maximize;
  Listener<XwaylandSurface> request_minimize;
  /// Whether `map`/`unmap` are attached. They can only be while a Wayland
  /// surface exists behind the X11 window, which is not its whole life.
  bool associated = false;
  /// Override-redirect launchers such as Rofi need an explicit exception to
  /// the normal "menus never take focus" rule. Remember what they displaced
  /// so closing the launcher returns the keyboard to the previous client.
  bool overrideFocused = false;
  uint32_t previousClientFocus = 0;

  XwaylandSurface(Server *server, wlr_xwayland_surface *surface);
  ~XwaylandSurface();

  bool overrideRedirect() const { return xsurface->override_redirect; }

  wlr_scene_node *contentNode() override { return &scene_tree->node; }
  wlr_surface *focusSurface() override { return xsurface->surface; }
  void requestSize(uint32_t width, uint32_t height) override {
    // X11 configures carry position as well as size, so both go every time —
    // there is no "resize only" request.
    wlr_xwayland_surface_configure(
        xsurface, static_cast<int16_t>(xsurface->x),
        static_cast<int16_t>(xsurface->y), static_cast<uint16_t>(width),
        static_cast<uint16_t>(height));
  }
  void requestClose() override { wlr_xwayland_surface_close(xsurface); }
  void activate(bool activated) override {
    wlr_xwayland_surface_activate(xsurface, activated);
  }
  /// `_NET_WM_STATE_MODAL`, which X11 has always had — so this half works
  /// whether or not the client speaks xdg-dialog.
  bool isModal() const override { return xsurface->modal; }
  void setMaximized(bool maximized) override {
    wlr_xwayland_surface_set_maximized(xsurface, maximized, maximized);
  }
  void setFullscreen(bool fullscreen) override {
    wlr_xwayland_surface_set_fullscreen(xsurface, fullscreen);
  }
  void setMinimized(bool minimized) override {
    wlr_xwayland_surface_set_minimized(xsurface, minimized);
  }
  /// Tells the client where it now is. Nothing else will: an X11 client keeps
  /// its own idea of its position and draws menus against it, so a window
  /// moved without being told puts its menus in the wrong place.
  void placed(int x, int y, uint32_t width, uint32_t height) override {
    wlr_xwayland_surface_configure(
        xsurface, static_cast<int16_t>(x), static_cast<int16_t>(y),
        static_cast<uint16_t>(width), static_cast<uint16_t>(height));
  }
  uint32_t appMenuWindowId() const override {
    return xsurface != nullptr ? static_cast<uint32_t>(xsurface->window_id)
                               : frameId;
  }
  uint32_t clientPid() const override {
    return xsurface != nullptr ? static_cast<uint32_t>(xsurface->pid) : 0;
  }

  /// Whether this compositor draws the frame. X11's answer to the same
  /// question xdg-decoration asks is the Motif hint, which is how a client
  /// that draws its own header — Chrome and the Electron applications — says
  /// so. Absent the hint an X11 window expects to be framed, which is the
  /// opposite of the Wayland default and the reason the two are asked
  /// separately.
  bool serverDecorated() const {
    return (xsurface->decorations &
            WLR_XWAYLAND_SURFACE_DECORATIONS_NO_TITLE) == 0;
  }

  static void on_associate(wl_listener *listener, void *data);
  static void on_dissociate(wl_listener *listener, void *data);
  static void on_map(wl_listener *listener, void *data);
  static void on_unmap(wl_listener *listener, void *data);
  static void on_destroy(wl_listener *listener, void *data);
  static void on_request_configure(wl_listener *listener, void *data);
  static void on_set_title(wl_listener *listener, void *data);
  static void on_set_class(wl_listener *listener, void *data);
  static void on_set_parent(wl_listener *listener, void *data);
  static void on_set_window_type(wl_listener *listener, void *data);
  /// Re-reads `WM_TRANSIENT_FOR` and `_NET_WM_WINDOW_TYPE` onto the frame.
  void refreshTransient();
  static void on_request_move(wl_listener *listener, void *data);
  static void on_request_resize(wl_listener *listener, void *data);
  static void on_request_fullscreen(wl_listener *listener, void *data);
  static void on_request_maximize(wl_listener *listener, void *data);
  static void on_request_minimize(wl_listener *listener, void *data);
};

// ─── Decoration negotiation ────────────────────────────────────────────────

/// One client's question: "who draws the title bar, you or me?"
///
/// Without an answer a client assumes it does, and the result is two title
/// bars — the compositor's, and the client's own drawn just below it. Saying
/// "server side" is what makes a window under this compositor look like the
/// others rather than like whichever toolkit it happens to use.
///
/// Answered when asked *and* when the decoration first appears, because a
/// client that never sends `set_mode` still needs telling.
///
/// The house style is server side, but only where the client has no opinion.
/// A client that explicitly asks for client side is asking because it draws a
/// header it cannot take apart — Chromium's tab strip is its title bar, and
/// Electron applications are the same — and answering "server side" at one of
/// those does not make it stop. It makes it draw its header *under* ours, so
/// the window ends up with two rows of window buttons and the user's title bar
/// is the one that does nothing. Overriding a stated preference cannot win
/// that argument; it can only make the result worse than either answer alone.
///
/// So: asked for client side, it gets client side and no frame. Anything else
/// — server side, or no preference at all — gets the compositor's frame.
struct ToplevelDecoration {
  wlr_xdg_toplevel_decoration_v1 *wlr;
  Listener<ToplevelDecoration> request_mode;
  Listener<ToplevelDecoration> commit;
  Listener<ToplevelDecoration> destroy;
  bool answered = false;

  explicit ToplevelDecoration(wlr_xdg_toplevel_decoration_v1 *decoration)
      : wlr(decoration) {
    wlr->data = this;
    request_mode.attach(&wlr->events.request_mode, this, on_request_mode);
    // A client creates the decoration object *before* its first commit, so at
    // this point the surface cannot be configured at all. Waiting for a commit
    // is the only reliable moment: a client that asked once, got no answer and
    // fell back to drawing its own is not going to ask again.
    commit.attach(&wlr->toplevel->base->surface->events.commit, this,
                  on_commit);
    destroy.attach(&wlr->events.destroy, this, on_destroy);
    apply();
  }
  ~ToplevelDecoration() {
    request_mode.detach();
    commit.detach();
    destroy.detach();
  }

  /// What we told this client, once we have told it. Read back by
  /// `Server::serverDecorated` when the window maps and the frame is built,
  /// so the answer and the frame cannot disagree.
  bool serverSide = true;

  void apply() {
    // Configuring a surface that has not had its first commit is a protocol
    // error.
    if (answered || !wlr->toplevel->base->initialized) return;
    serverSide = wlr->requested_mode !=
                 WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    wlr_xdg_toplevel_decoration_v1_set_mode(
        wlr, serverSide ? WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                        : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    answered = true;
    wlr_log(WLR_INFO, "decoration: %s for '%s'",
            serverSide ? "server side" : "client side (asked for it)",
            wlr->toplevel->app_id ? wlr->toplevel->app_id : "(none)");
  }

  static void on_request_mode(wl_listener *listener, void *) {
    owner_of<ToplevelDecoration>(listener)->apply();
  }
  static void on_commit(wl_listener *listener, void *) {
    owner_of<ToplevelDecoration>(listener)->apply();
  }
  static void on_destroy(wl_listener *listener, void *) {
    delete owner_of<ToplevelDecoration>(listener);
  }
};

/// One live `wl_surface`, watched for the single purpose of telling the frost
/// above it that the picture underneath changed.
///
/// Hooked at the compositor rather than on each shell, because a frame's
/// pixels do not always arrive on the surface a window is built around. An xdg
/// toplevel and an X11 window are already two paths, and a client that puts
/// video in a desynchronised subsurface commits on neither of them — Chromium
/// and mpv both can. One listener per surface catches all three, and resolving
/// the root surface is what maps a commit back to a window.
///
/// It also keeps the acquire fence of the buffer on screen, which wlroots 0.19
/// loses — see `keepAcquireFence`. That half depends on running *before* the
/// scene's own commit listener, and it does: this is attached at
/// `new_surface`, and every `wlr_scene_surface` is created later.
struct SurfaceWatch {
  Server      *server;
  wlr_surface *surface;
  Listener<SurfaceWatch> commit;
  Listener<SurfaceWatch> destroy;
  /// Only with `LAVA_SCANOUT_PROBE`: when the client *sent* each commit, which
  /// wlroots may hold until its acquire point exists.
  Listener<SurfaceWatch> clientCommit;
  /// The acquire point of the last commit that attached a buffer — a ref of
  /// our own, so the timeline outlives the surface state forgetting it.
  wlr_drm_syncobj_timeline *acquireTimeline = nullptr;
  uint64_t acquirePoint = 0;
  /// `LAVA_SCANOUT_PROBE`: waits for each applied buffer's acquire point to
  /// *signal* (wlroots only waited for it to exist), to time the client's GPU
  /// against its own commit. Several at once, because a client that pipelines
  /// commits the next frame before the last one's GPU work is done — and
  /// dropping the older wait would leave out exactly the slow frames.
  struct GpuWait {
    wlr_drm_syncobj_timeline_waiter waiter{};
    SurfaceWatch *watch = nullptr;
    bool active = false;
    int64_t appliedAtUs = 0;
  };
  std::array<GpuWait, 4> gpuWaits{};

  SurfaceWatch(Server *server, wlr_surface *surface)
      : server(server), surface(surface) {
    commit.attach(&surface->events.commit, this, on_commit);
    destroy.attach(&surface->events.destroy, this, on_destroy);
    if (lava::GameProbe::on()) {
      clientCommit.attach(&surface->events.client_commit, this,
                          on_client_commit);
    }
  }
  ~SurfaceWatch() {
    stopGpuWaits();
    lava::GameProbe::forget(surface);
    forgetAcquireFence();
    commit.detach();
    destroy.detach();
    clientCommit.detach();
  }

  /// wlroots 0.19 moves the `linux-drm-syncobj` state on *every* commit, so a
  /// bufferless one — a frame callback, a damage-only commit, both of which
  /// Xwayland sends while it paces a game — leaves the buffer still on screen
  /// with no acquire point. The scene re-reads that state on every commit and
  /// clears its wait timeline with it, so the next frame scans out (or
  /// composites) the buffer without waiting for the client's GPU work. Since
  /// the commit was applied as soon as the point *materialised*, not when it
  /// signalled, that work may not be done: a GPU-bound game is visibly read
  /// half-drawn, frames interleaved in bands, and one that finishes a frame
  /// well inside a refresh never shows it. It also made `syncScanoutLock`
  /// see an unfenced client every few seconds and flap between scanout and
  /// composite.
  ///
  /// Fixed upstream after 0.19 (wlroots fd870f6d, "ignore commits that did
  /// not attach a buffer"); on a wlroots with that fix the state is never
  /// empty here and this does nothing. Putting the point back is correct, not
  /// a guess: it is the fence of exactly the buffer still attached, and the
  /// next buffer commit's state move unrefs what we put there.
  void keepAcquireFence() {
    wlr_linux_drm_syncobj_surface_v1_state *state =
        wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    if (state == nullptr) {
      // No syncobj surface (any more): implicit sync, nothing to keep.
      forgetAcquireFence();
      return;
    }
    if ((surface->current.committed & WLR_SURFACE_STATE_BUFFER) != 0) {
      forgetAcquireFence();
      if (state->acquire_timeline != nullptr) {
        acquireTimeline = wlr_drm_syncobj_timeline_ref(state->acquire_timeline);
        acquirePoint = state->acquire_point;
      }
      return;
    }
    // `surface->buffer`, not `current.buffer`: wlroots drops the latter at the
    // end of every commit, so on a bufferless one it is always null here —
    // which is how the first version of this restored nothing at all.
    if (state->acquire_timeline == nullptr && acquireTimeline != nullptr &&
        surface->buffer != nullptr) {
      state->acquire_timeline = wlr_drm_syncobj_timeline_ref(acquireTimeline);
      state->acquire_point = acquirePoint;
    }
  }
  void stopGpuWaits() {
    for (GpuWait &wait : gpuWaits) {
      if (!wait.active) continue;
      wlr_drm_syncobj_timeline_waiter_finish(&wait.waiter);
      wait.active = false;
    }
  }
  void timeGpu() {
    if (!lava::GameProbe::watching(surface)) return;
    GpuWait *slot = nullptr;
    size_t inFlight = 0;
    for (GpuWait &wait : gpuWaits) {
      if (wait.active) {
        ++inFlight;
      } else if (slot == nullptr) {
        slot = &wait;
      }
    }
    // The frame before this one is still being drawn: the client committed
    // ahead of its GPU. Not a loss on its own — the flip waits on the fence.
    if (inFlight > 0) lava::GameProbe::gpuBehind(surface);
    if (slot == nullptr) return;  // four deep; the oldest will report
    const wlr_linux_drm_syncobj_surface_v1_state *state =
        wlr_linux_drm_syncobj_v1_get_surface_state(surface);
    if (state == nullptr || state->acquire_timeline == nullptr) return;
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    slot->watch = this;
    slot->appliedAtUs = int64_t(ts.tv_sec) * 1'000'000 + ts.tv_nsec / 1000;
    slot->active = wlr_drm_syncobj_timeline_waiter_init(
        &slot->waiter, state->acquire_timeline, state->acquire_point, 0,
        wl_display_get_event_loop(wl_client_get_display(
            wl_resource_get_client(surface->resource))),
        on_gpu_signalled);
  }
  static void on_gpu_signalled(wlr_drm_syncobj_timeline_waiter *waiter) {
    // `waiter` is the first member, so this is the slot.
    auto *wait = reinterpret_cast<GpuWait *>(waiter);
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t now = int64_t(ts.tv_sec) * 1'000'000 + ts.tv_nsec / 1000;
    wlr_drm_syncobj_timeline_waiter_finish(&wait->waiter);
    wait->active = false;
    lava::GameProbe::gpuSignalled(wait->watch->surface, now - wait->appliedAtUs);
  }

  void forgetAcquireFence() {
    if (acquireTimeline != nullptr) wlr_drm_syncobj_timeline_unref(acquireTimeline);
    acquireTimeline = nullptr;
    acquirePoint = 0;
  }

  static void on_commit(wl_listener *listener, void *);
  static void on_client_commit(wl_listener *listener, void *) {
    auto *watch = owner_of<SurfaceWatch>(listener);
    lava::GameProbe::clientCommit(
        watch->surface,
        (watch->surface->pending.committed & WLR_SURFACE_STATE_BUFFER) != 0);
  }
  static void on_destroy(wl_listener *listener, void *) {
    delete owner_of<SurfaceWatch>(listener);
  }
};

// ─── Keyboard ──────────────────────────────────────────────────────────────

struct Keyboard {
  Server *server;
  wlr_keyboard *wlr;
  Listener<Keyboard> modifiers;
  Listener<Keyboard> key;
  Listener<Keyboard> destroy;
  std::unordered_map<uint32_t, xkb_keysym_t> clientModifierPresses;

  Keyboard(Server *server, wlr_input_device *device);
  ~Keyboard();

  /// Compiles the configured layout and hands it to this keyboard. Called
  /// again on reload, which is what makes a layout change take effect without
  /// restarting — every client is sent the new keymap.
  void applyKeymap(const lava::KeyboardConfig &config);

  static void on_modifiers(wl_listener *listener, void *data);
  static void on_key(wl_listener *listener, void *data);
  static void on_destroy(wl_listener *listener, void *data);
};

/// A pointer device, kept so a settings change can reach the ones already
/// plugged in. The cursor needs no list — wlroots keeps that — but libinput's
/// settings are per device, and wlroots hands each device over exactly once.
struct PointerDevice {
  Server *server;
  wlr_input_device *device;
  Listener<PointerDevice> destroy;

  PointerDevice(Server *server, wlr_input_device *device);
  ~PointerDevice();

  static void on_destroy(wl_listener *listener, void *data);
};

// ─── Input method relay ────────────────────────────────────────────────────

struct InputMethodRelay;

/// One `zwp_text_input_v3` — a client saying "there is a text field here".
///
/// Wrapped rather than used bare because the protocol's `enter` is the
/// compositor's to send: wlroots tracks the object and its state, but has no
/// idea which surface has the keyboard, so nothing tells this client it is
/// being typed into until we do.
struct RelayTextInput {
  InputMethodRelay *relay = nullptr;
  wlr_text_input_v3 *wlr = nullptr;
  wl_list link{};

  Listener<RelayTextInput> enable;
  Listener<RelayTextInput> commit;
  Listener<RelayTextInput> disable;
  Listener<RelayTextInput> destroy;

  static void on_enable(wl_listener *listener, void *data);
  static void on_commit(wl_listener *listener, void *data);
  static void on_disable(wl_listener *listener, void *data);
  static void on_destroy(wl_listener *listener, void *data);
};

/// An input method's own surface — in practice the candidate list, the row of
/// characters "nihao" could become.
///
/// It is not an xdg popup and cannot be: the method is a separate client from
/// the window being typed into, so it has no parent surface to hang off. The
/// compositor places it instead, against the cursor rectangle the text field
/// reported, which is the only thing either side knows about where the caret
/// actually is.
struct RelayPopup {
  InputMethodRelay *relay = nullptr;
  wlr_input_popup_surface_v2 *wlr = nullptr;
  wlr_scene_tree *tree = nullptr;
  wl_list link{};

  Listener<RelayPopup> commit;
  Listener<RelayPopup> destroy;

  /// Puts it under the caret of the focused field, pulled back onto the
  /// output if it would hang off the edge. No-op while nothing is focused —
  /// there is then no caret to be under.
  void place();

  static void on_commit(wl_listener *listener, void *data);
  static void on_destroy(wl_listener *listener, void *data);
};

/// Carries typing between a client's text field and an input method.
///
/// wlroots implements both protocols and deliberately does not connect them:
/// `wlr_text_input_v3` knows what a client's text field wants, and
/// `wlr_input_method_v2` knows what fcitx5 or ibus produced, but which field
/// is focused and which method serves it is a compositor policy question, so
/// every compositor writes this piece. sway's is `input/text_input.c`; this
/// is the same shape, smaller because there is one seat.
///
/// The traffic runs both ways. Down: the focused field's surrounding text,
/// content type and change cause reach the method so it can be
/// context-sensitive. Up: the method's preedit, its committed string, and any
/// surrounding text it wants deleted reach the field. Keys reach the method
/// first — while it holds a grab, they never reach the client at all, which
/// is what lets typing "nihao" become 你好 rather than five Latin letters.
///
/// Nothing here is LavaUI's path. LavaUI clients take keys from GLFW, which
/// has no preedit API on any platform, so this serves the GTK, Qt and
/// Electron windows on the desktop — the ones that already know how.
struct InputMethodRelay {
  Server *server = nullptr;
  wlr_text_input_manager_v3 *textInputs = nullptr;
  wlr_input_method_manager_v2 *inputMethods = nullptr;

  /// The one input method in play. The protocol allows a client per seat and
  /// no more; a second is told `unavailable` rather than queued, because two
  /// methods competing for one keyboard has no sensible resolution.
  wlr_input_method_v2 *method = nullptr;
  /// Its keyboard grab, while it holds one. Non-null means keys go here and
  /// not to the focused client — see `Keyboard::on_key`.
  wlr_input_method_keyboard_grab_v2 *grab = nullptr;
  /// Whether the method has been told a field is active.
  ///
  /// Tracked here rather than read back off the text input at the moment it
  /// is needed, because at teardown the two disagree: a client disconnecting
  /// destroys its surface and its text input in an order nothing guarantees,
  /// and whichever arrives second finds the first already forgotten. Inferred
  /// from the text input, that left the method activated for a field that no
  /// longer existed — fcitx5 holding its candidate window over a closed
  /// window, and the next real field never activating because it already
  /// thought it had.
  bool methodActive = false;

  wl_list textInputList{};  // RelayTextInput.link
  wl_list popupList{};      // RelayPopup.link

  Listener<InputMethodRelay> new_text_input;
  Listener<InputMethodRelay> new_input_method;
  Listener<InputMethodRelay> keyboard_focus_change;
  Listener<InputMethodRelay> method_commit;
  Listener<InputMethodRelay> method_grab_keyboard;
  Listener<InputMethodRelay> method_new_popup;
  Listener<InputMethodRelay> method_destroy;
  Listener<InputMethodRelay> grab_destroy;

  void init(Server *server, wl_display *display);
  void detachListeners();

  /// The text input that currently has both the keyboard and its own
  /// `enable` — the only one whose state may reach the method.
  RelayTextInput *focused() const;
  /// Pushes the focused field's state down to the method, ending in `done`.
  void sendState(const RelayTextInput &input);
  /// Tells the method a field is live and hands it that field's state. Sends
  /// `activate` only on the transition, so a field committing twice does not
  /// look like two fields.
  void activate(const RelayTextInput &input);
  /// The inverse, and a no-op when nothing was activated — which is what
  /// makes it safe to call from every teardown path without any of them
  /// having to know what the others already did.
  void deactivate();
  /// Sends `leave` and, if it was the active one, deactivates the method.
  void leave(RelayTextInput &input);
  /// Re-places every candidate window. Called when the caret moves, which is
  /// on every commit from the focused field.
  void placePopups();
  /// Layout-space origin of the surface that currently has the keyboard, and
  /// whether one was found at all.
  bool focusedSurfaceOrigin(int &lx, int &ly) const;

  static void on_new_text_input(wl_listener *listener, void *data);
  static void on_new_input_method(wl_listener *listener, void *data);
  static void on_keyboard_focus_change(wl_listener *listener, void *data);
  static void on_method_commit(wl_listener *listener, void *data);
  static void on_method_grab_keyboard(wl_listener *listener, void *data);
  static void on_method_new_popup(wl_listener *listener, void *data);
  static void on_method_destroy(wl_listener *listener, void *data);
  static void on_grab_destroy(wl_listener *listener, void *data);
};

/// One client's idle-inhibit object. Effect only while its surface is
/// visible — a Teams call on another workspace must not keep this one
/// awake. The notifier is told in `Server::syncIdleInhibit`.
struct IdleInhibitor {
  Server *server = nullptr;
  wlr_idle_inhibitor_v1 *wlr = nullptr;
  Listener<IdleInhibitor> destroy;

  static void on_destroy(wl_listener *listener, void *data);
};

// ─── Server ────────────────────────────────────────────────────────────────

struct Server {
  wl_display *display = nullptr;
  wlr_backend *backend = nullptr;
  /// The logind/libseat session behind a DRM backend. Null when nested.
  wlr_session *session = nullptr;
  wlr_renderer *renderer = nullptr;
  wlr_allocator *allocator = nullptr;
  wlr_scene *scene = nullptr;
  wlr_output_layout *output_layout = nullptr;
  wlr_scene_output_layout *scene_layout = nullptr;

  /// What the desktop is painted with, under every window. Built first so its
  /// tree is the lowest in the scene — see `Background`.
  lava::Background wallpaper;

  wlr_xdg_shell *xdg_shell = nullptr;
  wlr_seat *seat = nullptr;
  wlr_cursor *cursor = nullptr;
  wlr_xcursor_manager *cursor_mgr = nullptr;

  /// Raw motion and pointer locking. Xwayland translates an X11 pointer grab
  /// into these protocols; without them a game's camera is driven by the
  /// finite desktop cursor and stops turning when that cursor reaches an edge.
  wlr_relative_pointer_manager_v1 *relativePointers = nullptr;
  wlr_pointer_constraints_v1 *pointerConstraints = nullptr;
  wlr_pointer_constraint_v1 *activePointerConstraint = nullptr;

  /// Front is the most recently raised foreign window. Not a complete
  /// focus history: Lava clients never join this list. See `focusHistory`.
  std::list<FramedWindow *> toplevels;
  /// Every X11 window, including override-redirect. `toplevels` only has the
  /// framed ones; a game that maps borderless still has to be visible here
  /// so a covering unfenced buffer can disable scanout.
  std::list<XwaylandSurface *> xwindows;
  /// Kept here because `wlr_seat` does not expose one, and seat capabilities
  /// have to be recomputed whenever a keyboard comes or goes.
  std::list<Keyboard *> keyboards;
  /// Every pointer, for `[mouse]` / `[touchpad]` changes.
  std::list<PointerDevice *> pointers;
  /// Every screen, so a config reload can re-apply itself to all of them.
  std::list<Output *> outputs;

  /// LavaUI client surfaces, and the channel their input goes back down.
  /// Both null until `main` builds them; a compositor without a control plane
  /// has neither, and every use below checks.
  SurfaceRegistry *surfaces = nullptr;
  lava::ControlPlane *control = nullptr;

  /// KDE Wayland AppMenu: foreign clients (Dolphin, modern Qt) point a
  /// surface at a dbusmenu export. Looked up when focus changes so the panel
  /// can import without an X11 window id.
  lava::AppMenuManager appmenu;
  /// Typing between a client's text field and an input method — see
  /// `InputMethodRelay`. Inert until `main` calls `init`, and inert for good
  /// on a machine with no input method running.
  InputMethodRelay inputMethod;
  /// An interactive move or resize in progress, and what it started from.
  ///
  /// Alt+drag rather than window edges: there are no decorations to grab yet,
  /// and a modifier drag works anywhere in the window — which is also what
  /// most compositors offer as the keyboard-friendly alternative. Left moves,
  /// right resizes.
  enum class Drag { None, Move, Resize };
  Drag drag = Drag::None;
  uint32_t dragSurface = 0;
  double dragStartX = 0, dragStartY = 0;
  int dragOriginX = 0, dragOriginY = 0;
  uint32_t dragOriginW = 0, dragOriginH = 0;
  /// Which sides a resize is pulling — see `edges`. Alt+right-drag sets the
  /// bottom-right corner, a grab on a window's border sets whichever it hit.
  uint32_t dragEdges = 0;
  /// Whether the client asked for this drag rather than the compositor
  /// starting it. The difference is who holds the press: a client that sent
  /// `xdg_toplevel.move` was given one and is waiting for its release, while a
  /// title-bar or Alt+drag never let the press out of the compositor. Sending
  /// the release to the wrong one of those is either a client stuck mid-press
  /// or a button fired that nobody clicked.
  bool dragFromClient = false;

  /// How many pointer buttons are down, and which went down last.
  ///
  /// Kept because a client asking to be moved has to be answered with "only
  /// if the user is actually holding a button" — `BeginMove` from an idle
  /// client would otherwise stick the window to the cursor. The button is
  /// remembered so the synthetic release that hands the pointer over names
  /// the one the client is waiting on.
  int pointerButtonsDown = 0;
  int32_t lastPressedButton = 0;

  /// Which client surface the pointer is currently over, so the one it leaves
  /// can be told. 0 when it is over none.
  uint32_t pointerOver = 0;

  /// Which client surface took the last press, so its release goes to the same
  /// place. 0 when the press landed somewhere else.
  ///
  /// Not the same as the focused surface, and the difference is the whole
  /// reason it exists: a panel takes presses without taking focus, so routing
  /// releases by focus delivered them to the window underneath.
  uint32_t pointerTarget = 0;

  /// Whether a foreign client is holding the pointer through a press it
  /// actually received. X11 calls this the implicit grab and does it in the
  /// server; Wayland leaves it to the compositor, and this one did not do
  /// it at all — so dragging a scrollbar out of its own window handed the
  /// motion to whatever was underneath and the scroll stopped dead.
  ///
  /// A Lava client needs no flag: `pointerTarget` already is one.
  bool pointerGrabbed = false;
  /// Layout-space origin of the surface holding the seat pointer, captured
  /// on the last motion that was free to choose a target. Motion during a
  /// grab is measured from here, because the cursor is by then somewhere
  /// the hit test would answer with a different surface — or with none.
  ///
  /// A surface that *moves* while grabbed drifts from this, which no drag
  /// this exists for can do: the compositor's own window drags take
  /// `update_drag` above and never reach here.
  double pointerGrabOriginX = 0;
  double pointerGrabOriginY = 0;

  /// Title-bar / client move that has not become a drag yet.
  ///
  /// A press on the bar, or a maximized window asking to be moved, must not
  /// restore the window until the pointer actually travels. A click on
  /// VS Code's tab strip is a move request; treating it as a drag is how
  /// a maximized window jumped off the work area. Double-click also
  /// needs the press to stay a click.
  bool pendingMove = false;
  bool pendingFromClient = false;
  uint32_t pendingSurface = 0;
  double pendingX = 0, pendingY = 0;
  uint32_t lastBarClickTime = 0;
  uint32_t lastBarClickSurface = 0;

  /// Remembers a move until the pointer leaves the slop, or the button
  /// comes up. `fromClient` means the client received the original press.
  void armInteractiveMove(ClientSurface &surface, bool fromClient);
  /// Starts the armed move if the pointer has travelled far enough.
  void flushPendingMove();

  /// Carries an in-progress drag to the pointer. True if one was live, which
  /// is the caller's signal that the motion belongs to the drag and not to
  /// whatever is under the cursor.
  bool update_drag();

  /// Puts the image `surface` asked for on the pointer, if the pointer is
  /// over it and nothing of the compositor's own has a better claim.
  ///
  /// For a client that changed its mind without the pointer moving — which is
  /// every `SetCursor`, since what prompts one is the pointer arriving
  /// somewhere it already is.
  void applyCursorFor(const ClientSurface &surface);
  /// A client's `CursorShape` on the real pointer, `hidden` included. The
  /// caller has already decided the pointer is that client's to set.
  void setClientCursor(uint32_t shape);

  /// The surface whose pointer lock is on, or 0. See `LockPointer` in the IDL.
  uint32_t pointerLock = 0;
  /// Where an absolute device — a tablet, a window this runs nested in — was
  /// last, to tell a locked surface how far it moved.
  double lockAbsX = 0, lockAbsY = 0;
  bool lockAbsKnown = false;
  /// The surface holding the pointer. Ends a lock whose surface has lost the
  /// keyboard, so ask here rather than reading `pointerLock`.
  ClientSurface *pointerLockHolder();
  void setPointerLock(ClientSurface &surface, bool on);
  /// Ends the lock and tells its surface, which did not ask for that.
  void breakPointerLock();
  void postLockedMotion(ClientSurface &surface, double dx, double dy);

  /// Starts an interactive move of a client-framed window, as a title bar
  /// press does for a decorated one. False when there is no button down to
  /// carry it. See `lava::Compositor::BeginMove`.
  bool beginInteractiveMove(ClientSurface &surface, bool fromClient = false);

  /// Starts an interactive resize pulling `edges`, as a drag on a window's
  /// border does. False when there is no button down to carry it.
  bool beginInteractiveResize(ClientSurface &surface, uint32_t edges,
                              bool fromClient = false);

  /// Starts a `wl_data_device` drag offering `paths` as `text/uri-list`,
  /// with `chip` drawn once and hung off the cursor. False when there is no
  /// button down to carry it, or the pointer already belongs to a move or
  /// another drag. See `StartDrag`.
  bool startFileDrag(ClientSurface &surface,
                     const std::vector<std::string> &paths,
                     const lava::CompositorHost::DragChip &chip);

  /// Whether this compositor draws the frame for `toplevel`.
  ///
  /// It does when the client asked through xdg-decoration, because the answer
  /// was "server side" and the client is drawing nothing itself. It does not
  /// when the client never asked at all: a toolkit with no xdg-decoration
  /// support — GTK is the one everybody meets — always draws its own header,
  /// so a bar from us would be the second one on the window. That is what the
  /// protocol means by leaving the mode client-side in the absence of a
  /// decoration object, and what KWin and Mutter do with the same silence.
  bool serverDecorated(wlr_xdg_toplevel *toplevel) const;

  /// The xdg-decoration manager, for the question above. Null before `main`
  /// creates it.
  wlr_xdg_decoration_manager_v1 *decorations = nullptr;

  /// `xdg_activation_v1`: a token from a click or a notification is how a
  /// client asks to be raised. Without this, Chromium's incoming-call window
  /// stays buried and Electron never gets the seat it thinks it just took.
  wlr_xdg_activation_v1 *activation = nullptr;
  /// `zwp_idle_inhibit_manager_v1`. A visible inhibitor pauses idle timers
  /// (and would skip DPMS / lock if this compositor had either).
  wlr_idle_inhibit_manager_v1 *idleInhibit = nullptr;
  /// `ext_idle_notifier_v1`. Chromium / Electron presence and swayidle
  /// listen here; `notifyIdleActivity` is the pulse, `set_inhibited` the
  /// pause.
  wlr_idle_notifier_v1 *idleNotify = nullptr;

  std::list<std::unique_ptr<IdleInhibitor>> idleInhibitors;

  /// Reset ext-idle-notify timers. Any real input — including a compositor
  /// binding — is activity.
  void notifyIdleActivity();
  /// Recompute whether a visible idle-inhibit is in force.
  void syncIdleInhibit();
  /// Tell the texture cache whether holding images on spec is worth it.
  ///
  /// It is not while every screen is being scanned out: a game owns the
  /// pixels, no desktop is being composited, so nothing can revive a dormant
  /// entry until one is again — and the game is the thing on this GPU that
  /// wants the memory. A second screen still showing the desktop is enough to
  /// keep the bet on, because that screen is still drawing from the cache.
  void syncImageSpeculation();
  /// Raise and unminimize; with `gesture`, also switch workspace and take
  /// the keyboard. Where an xdg-activation request lands, and the only
  /// thing that lands here — no other protocol asks to raise a window.
  ///
  /// `gesture` is whether a real user action is behind the request: a token
  /// minted against an input event on this seat. A token with no seat is
  /// not — any client can mint one of those at any moment — and it gets the
  /// raise without the rest. A parameter rather than a test inside, because
  /// the two are the whole of what this does and the caller is the only one
  /// that knows which it meant.
  void activateSurface(ClientSurface &surface, bool gesture);
  /// The window that owns this surface, walking to the root. Null for
  /// something we do not frame (a popup, a drag icon).
  ClientSurface *surfaceFromWl(wlr_surface *surface);

  /// Gives a window the keyboard and the active frame paint, whichever kind
  /// of window it is. Both halves matter and they are easy to do by halves:
  /// the workspace's keyboard target and the decoration's "this one is
  /// active" are separate pieces of state that must agree.
  void focusSurface(ClientSurface &surface);

  /// Hides a window and moves focus off it, so the keyboard does not go on
  /// pointing at something nobody can see.
  void minimizeSurface(ClientSurface &surface);

  /// Windows Win+D: hide every window on the cursor's monitor on this
  /// workspace, or bring back the ones that press hid. What a press does is
  /// decided by what is on that monitor now, not by what the last press did —
  /// anything visible is something to hide, however it got there.
  void toggleShowDesktop();

  /// Windows Win+M: put every window on this workspace away (or only those on
  /// `output` when non-null). One-way; the undo is Mod+Shift+M, which is
  /// `restoreAllWindows`.
  void hideAllWindows(wlr_output *output = nullptr);

  /// The output currently under the pointer, or nullptr if outside every output.
  wlr_output *cursorOutput() const;

  /// Windows Win+Shift+M: bring back every window this workspace has
  /// hidden, whether Mod+M, Mod+D, or a title-bar button put it there.
  void restoreAllWindows();

  /// Which client surface the keyboard goes to, per workspace, or 0.
  ///
  /// Separate from `wlr_seat`'s focus because a client surface is not a
  /// `wlr_surface` — it has no Wayland object for the seat to focus. Clicking
  /// one takes the keyboard away from any Wayland window, and clicking a
  /// Wayland window takes it back.
  ///
  /// Per workspace rather than one value, because a single one would survive a
  /// switch and leave the keyboard pointed at a window that is no longer on
  /// screen — every keystroke going somewhere the user cannot see.
  uint32_t focusedByWorkspace[Workspaces::kCount] = {};
  /// Who had the keyboard before the window that has it now, per
  /// workspace. Close and minimize consult this rather than stacking
  /// order — see `restoreFocus`.
  lava::FocusHistory focusHistory;
  Workspaces workspaces;

  /// Modifier that keeps the app switcher open (Ctrl, or the desktop mod).
  /// 0 when no switcher session is live. Release of this bit commits.
  uint32_t switcherHold = 0;
  /// Ctrl came up before CreateSurface. Dismiss the overlay on map rather
  /// than showing it after the user already let go.
  bool switcherDismissOnMap = false;

  void beginSwitcherSession(uint32_t holdMask);
  void dismissSwitcherOnMapIfNeeded(ClientSurface &surface);
  void onSwitcherHoldReleased();
  void injectSwitcherCommit();

  /// What the machine looks like: which GPU, which screens at which sizes,
  /// what the keyboard is. Re-read on SIGHUP — see `reload_config`.
  lava::Config config;
  std::string configPath;
  /// Running inside another compositor (inherited `WAYLAND_DISPLAY` /
  /// `DISPLAY`). Shortcuts then use Alt regardless of `mod-key`, so
  /// Super+Shift+S and the rest stay with the host.
  bool nested = false;

  uint32_t focusedSurface() const {
    return focusedByWorkspace[workspaces.current];
  }
  void setFocusedSurface(uint32_t id) {
    if (id != focusedByWorkspace[workspaces.current]) {
      // The held key belonged to the previous focus; do not keep stuffing
      // backspaces into whatever is about to take the keyboard.
      stopKeyRepeat();
    }
    focusedByWorkspace[workspaces.current] = id;
  }

  // ─── Key repeat for Lava clients ───────────────────────────────────────
  //
  // libinput delivers only real press and release. Wayland clients get
  // repeats from `wlr_seat` because they speak `wl_keyboard`; a Lava surface
  // does not, so without this timer a held Backspace would erase one cell
  // and stop. Rate and delay are the same numbers `wlr_keyboard_set_repeat_info`
  // already takes from `lava.conf`.

  /// Arm (or re-arm) repeat for a key just pressed into a client surface.
  void startKeyRepeat(uint32_t surfaceId, int glfwKey, int32_t mods,
                      std::string text);
  void stopKeyRepeat();
  static int on_key_repeat(void *data);

  wl_event_source *keyRepeatTimer = nullptr;
  uint32_t keyRepeatSurface = 0;
  int keyRepeatKey = 0;
  int32_t keyRepeatMods = 0;
  std::string keyRepeatText;

  /// Re-reads the config file and applies what can be applied while running.
  ///
  /// This is as close to a hot reload as a Wayland compositor gets. The binary
  /// cannot be swapped underneath a running session — every client holds a
  /// socket to *this* process, and neither libwayland nor wlroots has a way to
  /// hand those over, so restarting is a logout. What a reload can change is
  /// everything the config file describes about the machine: screen modes,
  /// positions, scale, the keyboard layout.
  ///
  /// What it cannot change is which GPU is in use. That is decided when the
  /// backend is created, before any of this exists, and moving it would mean
  /// re-importing every buffer in the compositor.
  void reloadConfig();

  /// Places every enabled output: stacked at the origin for mirror,
  /// side by side (or at saved non-overlapping positions) for extend.
  void applyArrangement();

  /// At least one screen is on, always. A config that disables the laptop
  /// panel is written with an external monitor in mind, and when that monitor
  /// is unplugged the session would otherwise go on running on no screen at
  /// all — with nothing left to reach Settings through. So when every output
  /// is off, one is turned on regardless of its block (a built-in panel
  /// first), and when a screen that is on by its own config returns, the
  /// stand-in goes back to what the config says.
  ///
  /// Deferred to idle rather than run inline: the DRM backend announces every
  /// connector one after another at startup, and deciding after the first
  /// one would light the panel for the instant before the monitor appears.
  void scheduleOutputFloor();
  void enforceOutputFloor();
  wl_event_source *outputFloorIdle = nullptr;
  /// Set on the way out, before the backend destroys every output — none of
  /// those is an unplug, and nothing should be turned on in reply.
  bool outputsTearingDown = false;

  /// Shows workspace `index` and hands it the keyboard. A no-op if it is
  /// already current, so a repeated shortcut costs nothing.
  void switchWorkspace(uint32_t index);
  /// Sends whatever has the keyboard to workspace `index`, and stays put.
  void moveFocusedToWorkspace(uint32_t index);
  /// The front window of a workspace, or null if it has none.
  FramedWindow *frontToplevel(uint32_t workspace);
  /// Our frame id for an X11 window, or 0 for one we do not frame.
  /// `WM_TRANSIENT_FOR` names a `wlr_xwayland_surface`, and the list of
  /// X11 windows is the only way back from one to a frame.
  uint32_t x11FrameId(const wlr_xwayland_surface *xsurface) const;
  /// Notes that `surface` now has the keyboard / the active frame.
  /// Panels and the switcher are ignored.
  void recordFocus(const ClientSurface &surface);
  /// After `exceptId` closed or hid: give this workspace the window that
  /// had focus just before it. Falls back to the topmost live window.
  void restoreFocus(uint32_t workspace, uint32_t exceptId);

  Listener<Server> new_output;
  Listener<Server> new_surface;
  Listener<Server> new_toplevel;
  Listener<Server> new_popup;
  Listener<Server> new_decoration;
  Listener<Server> new_xwayland_surface;
  Listener<Server> xwayland_ready;
  wlr_xwayland *xwayland = nullptr;
  Listener<Server> new_input;
  Listener<Server> cursor_motion;
  Listener<Server> cursor_motion_absolute;
  Listener<Server> cursor_button;
  Listener<Server> cursor_axis;
  Listener<Server> cursor_frame;
  Listener<Server> request_cursor;
  Listener<Server> new_pointer_constraint;
  Listener<Server> pointer_focus_change;
  Listener<Server> active_constraint_destroy;
  Listener<Server> request_set_selection;
  Listener<Server> set_selection;
  Listener<Server> request_set_primary_selection;
  Listener<Server> request_start_drag;
  Listener<Server> start_drag;
  Listener<Server> request_activate;
  Listener<Server> new_idle_inhibitor;

  /// Unhooks everything above, for shutdown.
  ///
  /// `wl_display_destroy` asserts that the globals it is tearing down have no
  /// listeners left — `wlr_xdg_shell` is the one that catches it first — so a
  /// compositor that just destroys the display aborts on the way out instead
  /// of returning from `main`. That costs nothing on a real logout and quite a
  /// lot when the session is a nested one being restarted every few minutes:
  /// the control plane's reference is never unlinked, because the destructor
  /// that unlinks it does not run.
  void detachListeners() {
    for (Listener<Server> *listener :
         {&new_output, &new_surface, &new_toplevel, &new_popup, &new_decoration,
          &new_xwayland_surface, &xwayland_ready, &new_input, &cursor_motion,
          &cursor_motion_absolute, &cursor_button, &cursor_axis, &cursor_frame,
          &request_cursor, &new_pointer_constraint, &pointer_focus_change,
          &active_constraint_destroy, &request_set_selection, &set_selection,
          &request_set_primary_selection, &request_start_drag, &start_drag,
          &request_activate, &new_idle_inhibitor, &lava_drag_destroy,
          &any_drag_destroy}) {
      listener->detach();
    }
    inputMethod.detachListeners();
  }

  static void on_new_output(wl_listener *listener, void *data);
  static void on_new_surface(wl_listener *listener, void *data);
  static void on_new_toplevel(wl_listener *listener, void *data);
  static void on_new_popup(wl_listener *listener, void *data);
  /// The box a popup may be placed in, in the coordinates its positioner
  /// uses — the work area translated so the parent window's origin is 0,0.
  wlr_box popupBounds(const wlr_xdg_popup &popup) const;
  static void on_new_decoration(wl_listener *listener, void *data);
  static void on_new_xwayland_surface(wl_listener *listener, void *data);
  static void on_xwayland_ready(wl_listener *listener, void *data);
  static void on_new_input(wl_listener *listener, void *data);
  static void on_cursor_motion(wl_listener *listener, void *data);
  static void on_cursor_motion_absolute(wl_listener *listener, void *data);
  static void on_cursor_button(wl_listener *listener, void *data);
  static void on_cursor_axis(wl_listener *listener, void *data);
  static void on_cursor_frame(wl_listener *listener, void *data);
  static void on_request_cursor(wl_listener *listener, void *data);
  static void on_new_pointer_constraint(wl_listener *listener, void *data);
  static void on_pointer_focus_change(wl_listener *listener, void *data);
  static void on_active_constraint_destroy(wl_listener *listener, void *data);
  void activatePointerConstraint(wlr_pointer_constraint_v1 *constraint);
  static void on_request_start_drag(wl_listener *listener, void *data);
  static void on_start_drag(wl_listener *listener, void *data);

  /// Reads the files being dragged and hands them to the client behind
  /// `onto`, at `x`,`y` in that surface's own coordinates.
  ///
  /// wlroots cannot deliver this for us. Its drop path needs a `wl_surface` to
  /// have taken the drag focus, and a Lava client does not have one — it draws
  /// through the control plane, so as far as Wayland is concerned the pointer
  /// is over the compositor itself. Which makes the compositor the drop
  /// target: it reads the offer off the source and passes the paths on.
  void beginDropRead(ClientSurface &onto, float x, float y);

  /// The same delivery, from `LAVA_TEST_DROP` rather than from a drag. See
  /// `on_test_drop`.
  void deliverTestDrop();
  /// Keeps the drag icon — a Wayland client's, or a Lava chip — under the
  /// cursor. Does nothing when nothing is being dragged.
  void moveDragIcon();
  /// Takes down the chip a Lava `StartDrag` hung on the cursor.
  void clearLavaDragChip();
  static void on_lava_drag_destroy(wl_listener *listener, void *data);

  /// The chip a Lava `StartDrag` hangs on the cursor, while that drag runs.
  ///
  /// A canvas surface of its own, drawn once when the drag starts and only
  /// moved after. Null for any other drag, and for a Lava drag that sent no
  /// chip.
  std::unique_ptr<lava::CanvasSurface> lavaDragChip;
  wlr_scene_buffer *lavaDragChipNode = nullptr;
  /// Where the chip's top-left sits relative to the cursor.
  float lavaDragChipX = 0.f;
  float lavaDragChipY = 0.f;
  /// Stands in for the Wayland client a drag needs and a Lava app is not —
  /// see `lava::init_drag_seat_client`. Lives as long as the seat.
  wlr_seat_client lavaDragSeatClient{};
  /// The running Lava drag's end, which is when its chip comes down.
  Listener<Server> lava_drag_destroy;

  /// The surface a drag offering files is over, as far as `DragOver` has told
  /// it — 0 for none. Kept so it can be told the drag has gone, whether by
  /// moving on to something else or by ending, wherever it ends.
  uint32_t dragOverSurface = 0;
  /// Tells `dragOverSurface` the drag has gone, and forgets it.
  void endDragOver();
  /// Any drag's end — a foreign client's as well as a Lava one's.
  Listener<Server> any_drag_destroy;
  static void on_any_drag_destroy(wl_listener *listener, void *data);
  static void on_request_set_selection(wl_listener *listener, void *data);
  static void on_set_selection(wl_listener *listener, void *data);
  static void on_request_activate(wl_listener *listener, void *data);
  static void on_new_idle_inhibitor(wl_listener *listener, void *data);
  static void on_request_set_primary_selection(wl_listener *listener,
                                               void *data);

  /// Deepest surface under a layout-space point, plus that point in the
  /// surface's own coordinates. Null when the cursor is over blank desktop.
  ///
  /// `out_window` is the window that owns the surface — an xdg toplevel or an
  /// X11 one, which is why it is a `FramedWindow` and not a `Toplevel`. Null
  /// for anything that owns its own stacking: a popup, an override-redirect
  /// X11 menu.
  wlr_surface *surface_at(double lx, double ly, double *sx, double *sy,
                          FramedWindow **out_window);

  void focus(FramedWindow *window);
  /// The inverse: nothing is focused, because the click landed on the desktop.
  void blurAll();
  void update_pointer_focus(uint32_t time_msec);
  void update_seat_capabilities();

  /// Sends one event to the client surface under the pointer.
  ///
  /// True when a surface took it, which is also the caller's signal not to
  /// hand the same event to a Wayland client: the two focus models are
  /// separate and an event belongs to exactly one of them.
  bool route_pointer(uint32_t kind, int32_t button, int32_t mods);
  /// The client surface the pointer was over hears it left, unless it is
  /// `nowOver`. See `route_pointer`, and the resize band, which takes the
  /// pointer from a surface without going through it.
  void leaveClientSurface(uint32_t nowOver);

  /// Print Screen: copy the output under the cursor onto the seat selection
  /// as a PNG. Tries an offscreen render first so the buffer is not the
  /// one the display is scanning out; falls back to the next committed
  /// frame if that cannot be read. See `Output::pendingScreenshot`.
  void requestScreenshot();
  /// Alt+Print Screen: the same picture, cropped to one window.
  ///
  /// Cropped out of a full render rather than read from the client's own
  /// buffer, so it works the same for a Lava surface as for a foreign one
  /// and comes back with the title bar the user is looking at. What it
  /// cannot do is see through anything sitting on top of the window —
  /// which is the honest answer for a screenshot.
  void requestWindowScreenshot(const ClientSurface &surface);
  bool captureOutputNow(Output *output, const wlr_box *crop = nullptr);
  bool finishScreenshot(wlr_buffer *buffer);
  Output *outputForScreenshot();
  /// The output showing `(x, y)` in layout space, or null.
  Output *outputAtPoint(int x, int y);
  bool renderOutputPng(Output *output, std::vector<uint8_t> &png,
                       uint32_t &width, uint32_t &height,
                       const wlr_box *crop = nullptr, int maxSide = 0);
  /// Ask the output for a new frame so the portal can read the committed
  /// buffer. Does not read GPU memory on this call.
  bool schedulePortalCapture();


  // ─── Context menu ────────────────────────────────────────────────────────
  //
  // Right-click on the desktop, or on the non-client area of a window. The
  // compositor decides what is on the menu — every item acts on something it
  // owns, and every checkmark is state only it can answer for — and a client
  // draws it. See `SubscribeMenu` in the IDL.

  /// The menu that is open, or the one that has been asked for.
  struct MenuSession {
    /// The request the client is answering, and the only serial a reply is
    /// accepted for. 0 when nothing is open or pending.
    uint32_t serial = 0;
    /// The window the menu is about, or 0 for the desktop. Re-checked when
    /// the reply arrives: a window can close while its menu is up.
    uint32_t target = 0;
    /// The surface that asked for this menu through `OpenMenu`, or 0 for one
    /// the compositor opened itself.
    ///
    /// It decides what the answer *is*. A menu of the compositor's own is a
    /// list of things it knows how to do, and the reply is carried out here;
    /// a client's menu is a list of things only that client understands, and
    /// the reply is posted back to it unread. See `applyMenuChoice`.
    uint32_t requester = 0;
    int anchorX = 0;
    int anchorY = 0;
    /// True once `ShowMenu` has placed it. Between the request and that call
    /// the client is still measuring and there is nothing on screen — but the
    /// session is live, so a second right-click supersedes rather than
    /// stacking.
    bool shown = false;
    /// What had the keyboard before, so it can be handed back.
    ///
    /// Two numbers because focus is two pieces of state: `previousFocus` is
    /// the Lava surface that had the keyboard, 0 when a foreign window did,
    /// and `previousFrame` is the frame that was painted active either way.
    /// Ids rather than a `wlr_surface *` deliberately — the window can close
    /// while its own menu is up, and a stale id resolves to nothing where a
    /// stale pointer resolves to a crash.
    uint32_t previousFocus = 0;
    uint32_t previousFrame = 0;
  };

  MenuSession menu;
  /// Monotonic, never reused: a reply naming a stale serial is a menu the
  /// user has already dismissed, and dropping it is the whole point of
  /// numbering them.
  uint32_t menuSerial = 0;

  /// Asks the menu client for a menu about `target` (0 = the desktop) at the
  /// pointer. False when there is no menu client, which is a desktop with no
  /// context menu rather than an error.
  bool openContextMenu(int x, int y, uint32_t target);
  uint32_t openClientMenu(uint32_t surfaceId, int32_t x, int32_t y,
                          const std::string &title,
                          const std::vector<lava::CompositorHost::MenuEntry> &items);

  /// Takes the menu off the screen and gives the keyboard back. Safe when
  /// nothing is open.
  void closeContextMenu();

  /// The client's answer: `chosen` is a `MenuAction`, or 0 for dismissed.
  void applyMenuChoice(uint32_t serial, uint32_t chosen);

  /// Whether a menu is on screen right now — what the pointer grab and the
  /// Escape key ask.
  bool menuIsOpen() const { return menu.serial != 0 && menu.shown; }

  std::unique_ptr<lava::ScreenshotPortal> screenshotPortal;

  // ─── Idle, screen power and the session lock ─────────────────────────────
  //
  // The lock is a state of the compositor, not a window. While `locked`:
  //
  //   * a black curtain over every output sits at the top of the scene
  //     (`Workspaces::lock`), so what is behind it is never drawn — whether or
  //     not the lock screen managed to start;
  //   * pointer and keyboard reach the lock screen's surface and nothing else,
  //     gated at the handlers rather than by focus, so no path that sets focus
  //     can hand a key to a window;
  //   * every binding is refused but the VT switch;
  //   * it ends only through `unlockSession`, which the password check and
  //     logind's `Unlock` call, and nothing a client can ask for.
  //
  // The lock screen itself is a LavaUI client started per lock with a token
  // in its environment. It collects a password and is told the answer.

  bool locked = false;
  /// The lock screen's surface, or 0 while it has none — not yet started,
  /// starting, or dead and about to be started again.
  uint32_t lockSurfaceId = 0;
  /// What `CreateLockSurface` must present. Fresh per start, empty unlocked.
  std::string lockToken;
  /// When the lock screen was last started, and how many times this lock.
  int64_t lockStartedAt = 0;
  uint32_t lockStarts = 0;
  /// Wrong passwords this lock, for the lock screen to show.
  uint32_t lockFailures = 0;
  /// What PAM said about the last attempt. See `LockState.message`.
  std::string lockMessage;
  /// The keyboard state the lock screen was last told, so a key that changes
  /// it — Caps Lock, Num Lock, the layout toggle — can be told again.
  bool lockToldCaps = false;
  bool lockToldNum = false;
  std::string lockToldLayout;
  /// The key or button that woke the screens, swallowed along with its
  /// release. 0 for none. A key pressed at a dark screen is a request to see
  /// it, not the first character of a password.
  uint32_t wakeKey = 0;
  uint32_t wakeButton = 0;
  /// A check is in flight; attempts until it answers are dropped.
  bool lockChecking = false;
  /// Bumped at every lock and unlock, so a PAM answer that arrives after the
  /// lock it was for has ended cannot end the next one.
  uint64_t lockGeneration = 0;
  std::string lockUser;
  /// The foreign window that had the keyboard when the lock began. A frame
  /// id, not a pointer: the window can close while the session is locked.
  uint32_t lockPreviousFrame = 0;
  wlr_scene_rect *lockCurtain = nullptr;
  /// Ticks once a second while locked, to restart a lock screen that died or
  /// never drew.
  wl_event_source *lockTimer = nullptr;
  /// Where the PAM worker hands its answer back to the loop.
  int lockAnswerFd[2] = {-1, -1};
  wl_event_source *lockAnswerSource = nullptr;

  /// Monotonic ms of the last real input, and the timer that compares it to
  /// the `[idle]` limits.
  int64_t lastActivityMs = 0;
  int64_t lockedAtMs = 0;
  wl_event_source *idleTimer = nullptr;
  /// Whether `syncIdleInhibit` last found a visible inhibitor.
  bool idleInhibited = false;
  /// Whether `setScreensPowered(false)` has the outputs off.
  bool screensOff = false;

  lava::Logind logind;
  /// Lets a delay inhibitor go once the curtain is on screen.
  wl_event_source *sleepRelease = nullptr;

  void initLock(wl_event_loop *loop);
  void lockSession(const char *why);
  void unlockSession(const char *why);
  /// Spawns the lock screen with a new token, putting away any previous one.
  void startLockScreen();
  void postLockState(uint32_t status);
  /// The lock screen subscribed; tell it where things stand.
  void lockClientJoined();
  /// A password from the lock screen. Starts a check unless one is running.
  void lockAttempt(uint32_t surfaceId, std::string password);
  void finishLockCheck(uint64_t generation, bool ok, std::string message);
  /// Tells the lock screen if Caps Lock, Num Lock or the layout changed.
  void syncLockIndicators();
  /// The lock screen's surface, and the cursor in its coordinates, when the
  /// cursor is on it.
  ClientSurface *lockSurfaceAtCursor(double &sx, double &sy);
  /// Pointer motion while locked: to the lock screen, or to nothing.
  void lockedPointerMotion();
  void lockedPointerButton(bool pressed, int32_t button);
  void lockedPointerAxis(float dx, float dy);

  void setScreensPowered(bool on);
  /// Re-arms `idleTimer` for whichever `[idle]` deadline comes next.
  void armIdleTimer();
  void idleTick();
  static int on_idle_timer(void *data);
  static int on_lock_timer(void *data);
  static int on_lock_answer(int fd, uint32_t mask, void *data);
  static int on_sleep_release(void *data);
};

// ─── Client surfaces ───────────────────────────────────────────────────────
//
// One surface is one LavaUI client's window: a canvas render target whose
// pixels a client's arena drives, shown by a scene node like any other buffer.
// Clients ask for them over the control plane and the compositor grants —
// it does not open windows and hope somebody attaches. That is the direction
// Wayland itself runs in, and for the same reason: the process that knows a
// window is wanted is the one with something to put in it.

/// One client's window: its content, and the frame around it.
///
/// `x, y` is the *frame* origin — the top-left of the title bar. The content
/// sits one bar below it. Everything that moves a window moves both, which is
/// the only reason they are one struct rather than two surfaces that happen to
/// be near each other.
struct ClientSurface {
  uint32_t id = 0;
  std::string title;

  /// The contents, when they are a LavaUI draw list: null for a Wayland
  /// window, whose pixels arrive as its own surface instead.
  std::unique_ptr<lava::CanvasSurface> canvas;
  wlr_scene_buffer *node = nullptr;

  /// Set when the contents are an ordinary Wayland client.
  ///
  /// A window is framed the same either way — the title bar, the buttons, the
  /// geometry, which workspace it is on and where it sits in the stack are all
  /// the compositor's, and none of them care where the pixels came from. What
  /// differs is only how the middle is filled and how a resize is asked for:
  /// a LavaUI surface is told its new size and redraws, a Wayland client is
  /// *asked* and answers with a new buffer when it is ready.
  ///
  /// Sharing the frame is the whole point. Two parallel implementations of
  /// dragging a title bar is how the two kinds of window drift apart.
  FramedWindow *window = nullptr;
  bool isForeign() const { return window != nullptr; }

  /// Whether a dialog is blocking this window's parent. Only a shell window
  /// can say so: a LavaUI client draws its dialogs inside its own surface,
  /// where the compositor has no windows to stack and nothing to answer for.
  bool isModal() const { return isForeign() && window->isModal(); }

  /// The non-client area. Its own surface, so a title change redraws a strip
  /// rather than the window, and hit testing stays a rectangle comparison.
  ///
  /// Null when the window has no frame — a panel, or a LavaUI client that
  /// asked for `WindowFrame::client` and draws its own controls. Everything
  /// that touches the bar therefore checks, and `decorated` is the one flag
  /// that says which world a window is in.
  std::unique_ptr<lava::CanvasSurface> bar;
  wlr_scene_buffer *barNode = nullptr;
  lava::DecorationHit hovered = lava::DecorationHit::Bar;

  /// What the application calls itself — an xdg-shell `app_id`, or what a
  /// lava client passed to `CreateSurface`. The identity a dock finds an icon
  /// by, and the one two windows of an application share; the title is not
  /// that, since it changes with the document.
  std::string appId;

  /// Dialog, tool window, or anything with a parent. Shares the
  /// parent's `appId`, so it must not inherit (or overwrite) the
  /// remembered frame for that name.
  bool transient = false;
  /// Frame id of the parent window, if we know one. Used to centre a
  /// dialog on whatever opened it.
  uint32_t parentId = 0;
  /// `WindowTraits.fixedFrame`: the app places this window and the user
  /// does not. Every gesture that moves, resizes, maximizes or fullscreens
  /// a window refuses it, and it takes and leaves no remembered frame —
  /// the client's own `SetMaximized` / `SetFullscreen` still apply.
  bool fixedFrame = false;

  /// When this window asked for its application's remembered frame and was
  /// refused because another window still held it. Default-constructed when
  /// it never asked. See `kPlacementGrace`.
  std::chrono::steady_clock::time_point placementDenied{};

  /// Where this surface takes pointer input, in its own coordinates. Empty
  /// means the whole surface, which is every window's answer and most panels'.
  /// See `SetInputRegion`.
  ///
  /// A list because the panel needs two disjoint rectangles at once — its
  /// strip across the top, and the notification cards at the right — whose
  /// union is the whole top of the screen. One rectangle could only describe
  /// that union, which is why a toast used to kill every click along the top
  /// edge.
  /// `lava::CompositorHost::InputRect` rather than a type of its own: the
  /// servant hands these straight through and a second declaration would be a
  /// conversion for nothing.
  using InputRect = lava::CompositorHost::InputRect;
  std::vector<InputRect> inputRects;

  /// The pointer image this client asked for, as a `CursorShape` ordinal.
  ///
  /// A preference, not a setting: it applies while the pointer is inside this
  /// surface and the compositor's own affordances — the resize band, the
  /// title bar — still win over it. See `SetCursor`.
  uint32_t cursorShape = 0;

  /// Whether `sx, sy` — already surface-local — is somewhere this surface
  /// accepts input. A dock is a full-width strip with a few icons in it, and
  /// the strip between them belongs to whatever is underneath.
  bool acceptsInput(double sx, double sy) const {
    if (inputRects.empty()) return true;
    for (const InputRect &r : inputRects) {
      // A zero extent is a rectangle nothing is inside — a shell's way of
      // saying "not this one" without rebuilding the list — and the
      // comparisons below already answer that, so it needs no special case.
      if (sx >= r.x && sy >= r.y && sx < r.x + static_cast<double>(r.w) &&
          sy < r.y + static_cast<double>(r.h)) {
        return true;
      }
    }
    return false;
  }

  /// The drop shadow: nine scene nodes onto one shared image.
  ///
  /// Behind the window rather than around it, which is what lets it exist at
  /// all for a Wayland client — a shadow falls on what is *under* a window and
  /// needs nothing from the window's own pixels, unlike rounding, which has to
  /// reshape them.
  ///
  /// It owns no pixels. A blurred rounded rectangle is the same picture at
  /// every size — corners that do not change, edges that are constant along
  /// their length, an interior that is one colour — so one tile is stretched
  /// over any window by `SurfaceRegistry::ShadowTile`, and what a window keeps
  /// is nine `wlr_scene_buffer`s pointing into it. The tree is what everything
  /// else moves, enables and reparents, exactly as it did the single node this
  /// replaces.
  ///
  /// Every window has one; the focused window's is drawn at full strength and
  /// the rest at `shadowInactive_` of it, as scene-buffer opacity over the same
  /// tile. The difference says which window is active in the place the user is
  /// already looking, instead of a tinted border they have to go and check.
  wlr_scene_tree *shadowTree = nullptr;
  std::array<wlr_scene_buffer *, 9> shadowSlices{};
  /// What the slices were last laid out for, so a move does not redo a resize's
  /// work. Width and height of the *window*; the tile's own numbers are its.
  uint32_t shadowW = 0;
  uint32_t shadowH = 0;
  float    shadowRadius = -1.f;

  /// Compositor frost under this window: the largest of its plates' blur
  /// radii (`SetBackdrop`), and what the rest of the compositor reads as
  /// "this surface is frosted". Each plate is blurred at its own. A canvas
  /// surface so the blur runs on the compositing Vulkan device (`BlurPass`),
  /// not a CPU box filter.
  float backdropBlurRadius = 0.f;
  /// Something behind this window's frost painted since it was captured.
  /// Only these are recaptured on a live pass — see `notePainted`.
  bool frostStale = false;
  /// Something in front of this frost moved, or this window did: recaptured
  /// on the next output frame, outside the live rate limit.
  bool frostMoved = false;
  /// One frosted rectangle: where it goes, and the plate it is drawn on.
  ///
  /// `w`/`h` of 0 means the whole surface, which is what a terminal wants. A
  /// panel dropdown fills them in so the empty 600pt of surface does not
  /// frost the desktop.
  struct FrostPlate {
    float x = 0.f;
    float y = 0.f;
    float w = 0.f;
    float h = 0.f;
    float corner = 0.f;
    /// How far its rim bends, in pixels; 0 is flat. A menu reads as glass;
    /// a terminal whose whole window is frosted just looks warped.
    float refraction = 0.f;
    /// The grain of frosted glass on this plate, 0…1.
    float frost = 0.f;
    /// This plate's blur radius.
    float radius = 0.f;
    /// The light its rim catches, 0…1.
    float rim = 0.f;
    /// How much larger the desktop under it is drawn; 1 is none.
    float magnification = 1.f;
    /// How much colour the frost keeps after the blur; 1 is unchanged.
    float saturation = 1.f;
    /// The margin of desktop captured left of and above the plate, which is
    /// where the plate sits in its canvas. See `frostCanvasBox`.
    int marginLeft = 0;
    int marginTop = 0;
    std::unique_ptr<lava::CanvasSurface> canvas;
    wlr_scene_buffer *node = nullptr;
    std::string key;
    /// Whether `node` carries a plate that was actually frosted. The key is
    /// named before the capture is attempted and the capture can fail (no
    /// dma-buf import, no readback), so the key alone does not answer it —
    /// and a window revealed onto a plate that was never drawn would put a
    /// slab of whatever the canvas last held under itself.
    bool ready = false;

    /// A rect of its own, rather than "the whole surface".
    bool regioned() const { return w > 0.f && h > 0.f; }
  };
  /// Empty when nothing is frosted. More than one when a popup has a second
  /// popup beside it: a menu and its fly-out submenu are two rectangles with
  /// desktop between them, and one plate cannot be both.
  std::vector<FrostPlate> frostPlates;

  /// Whether the compositor draws this window's non-client area.
  ///
  /// False costs the window nothing except the strip: it is still placed,
  /// stacked, maximized, moved and resized by the compositor, and asks for
  /// those through `BeginMove` / `ToggleMaximize` / `Minimize` instead of
  /// through buttons drawn here. The only geometric difference is that its
  /// content starts at the frame origin rather than a bar below it, which
  /// `contentY` is the single place that knows.
  bool decorated = true;

  int x = 0;
  int y = 0;
  uint32_t width = 0;
  uint32_t height = 0;

  /// Which workspace it is on. Assigned at creation, from whichever was
  /// current: `CreateSurface` has no say in it and should not — a client that
  /// could choose its workspace could also follow the user around.
  uint32_t workspace = 0;

  /// The smallest the client says this window may usefully be, in pixels;
  /// 0 means it has no opinion about that axis. See `SetMinSize`.
  uint32_t minWidth = 0;
  uint32_t minHeight = 0;
  /// False when the app asked for a fixed-size window (`SetResizable(false)`):
  /// still movable, but refuses edge resize, maximize, and fullscreen.
  bool resizable = true;

  /// Panels have no frame and are laid out by their edge, not by the user.
  bool panel = false;

  /// The surface a context menu is drawn into. See `CreateMenuSurface`.
  ///
  /// Not a panel with different furniture: a panel is docked to an edge and
  /// is always on screen, and this is neither. It lives in its own scene tree
  /// above them, it is hidden between menus, and while it is up the pointer
  /// belongs to it. What it shares with a panel is only what it is *not* —
  /// no title bar, not in the window list, not somewhere the user put a
  /// window.
  bool menu = false;

  /// A fly-out of the menu, not the menu itself. `menu` is also set, so it
  /// lives in the same tree and is refused by every "act on a window" path;
  /// this bit is what keeps `CreateMenuSurface`'s one surface — the one
  /// `SubscribeMenu` is about — distinct from the plates hung off it.
  bool submenu = false;

  /// The lock screen's surface. See `CreateLockSurface`.
  ///
  /// Its own tree, above every other, and out of every hit test: while the
  /// session is locked the pointer and keyboard reach it through
  /// `Server::lockedPointer` and the locked branch of `on_key` and through
  /// nothing else, and while it is unlocked there is no such surface.
  bool lock = false;

  /// Not a window: a panel, a menu or the lock screen. What every "act on a
  /// window" path refuses — minimize, maximize, move to a workspace, the
  /// window list, remembered placement.
  bool furniture() const { return panel || menu || lock; }

  /// A popup the panel drew itself (the volume slider, About) rather than
  /// the context-menu client. `menu` is what keeps it out of the window
  /// list and above the panels; this is what makes a press that misses it
  /// destroy it. The context menu has its own grab and is not one of these.
  bool popup = false;
  /// The rectangle in the parent's coordinates a popup hangs off, kept so a
  /// popup that changes size (`ResizePopup`) is placed by the same rule.
  int32_t popupAnchorX = 0;
  int32_t popupAnchorY = 0;
  uint32_t popupAnchorW = 0;
  uint32_t popupAnchorH = 0;

  /// Where this window sits among the others on its workspace.
  ///
  /// The desktop's rule is "the last thing clicked is in front", and these are
  /// the exceptions to it. Enforced by re-raising after every raise
  /// (`restackRanked`) rather than by a scene tree per rank: a workspace is
  /// one tree and windows move between workspaces, so that would be eighteen
  /// trees to keep two bits of ordering.
  ///
  /// Ordered, and the order *is* the type — `restackRanked` re-applies the
  /// ranks in it, lowest first, so each ends up above the one before.
  enum class StackRank : uint8_t {
    /// Everything the user opened. Raise order alone decides.
    Normal,
    /// "Always on top", from the window's own context menu. The user's
    /// choice, and it outranks focus.
    Pinned,
    /// The desktop's own momentary overlays: the application launcher and the
    /// app switcher. They cover the screen, they are gone by the next
    /// keystroke, and underneath a pinned window is the one place they must
    /// not be — a launcher you cannot see is one you are typing into blind.
    /// Not a client's to ask for; the compositor knows its own components
    /// (`isTransientApp`).
    Overlay,
  };

  StackRank rank = StackRank::Normal;

  /// Whether the *user* has pinned this window. Not true of an overlay, which
  /// is above pinned windows without being one — nothing offers to un-pin the
  /// launcher, and the context menu's checkmark must not claim it is pinned.
  bool alwaysOnTop() const { return rank == StackRank::Pinned; }
  /// Which edge, for a panel. Meaningless otherwise. Kept rather than inferred
  /// from the position, so the work area does not have to guess.
  uint32_t edge = 0;
  /// How much of a panel's thickness windows are laid out around, in pixels.
  /// 0 floats over them, which is what an overlay wants.
  ///
  /// A number rather than a flag, because the two stopped being the same
  /// thing: a panel with a menu on it grows to make room for an open dropdown
  /// while still reserving only its strip, so the windows underneath do not
  /// jump every time a menu opens. See `SetPanelThickness`.
  uint32_t reserved = 0;

  /// A panel whose canvas has been resized and whose *scene* has not caught
  /// up yet. See `setPanelThickness`.
  bool pendingPanelGeometry = false;
  /// When it started waiting — a client that never reports a serial still
  /// gets its geometry, on the same deadline a held window gets revealed on.
  std::chrono::steady_clock::time_point panelGeometrySince{};
  /// Frost asked for while the geometry above was held, applied with it. A
  /// client sends its plates as it draws, so the frame drawn for the new size
  /// names them in the new size's coordinates — measured from the old origin,
  /// the dock's plate was cropped from where the preview had been.
  std::optional<std::vector<lava::CompositorHost::FrostRect>> heldFrost;

  /// Where a maximized or fullscreen window came from, so restoring is exact.
  bool maximized = false;
  /// Covers the output, including the panel. Distinct from maximize: a
  /// maximized window leaves the work area, a fullscreen one does not.
  bool fullscreen = false;
  /// Keep displaying the old rectangle until the client presents a layout
  /// that has seen the proposed size. Only then move it and hide the shell.
  struct FullscreenRequest {
    bool on;
    uint32_t width;
    uint32_t height;
    uint32_t serial;
    std::chrono::steady_clock::time_point deadline;
  };
  std::optional<FullscreenRequest> pendingFullscreen;
  /// Same atomic hold for a programmatic `ResizeSurface` (e.g. LavaCalc
  /// switching between Basic, Scientific, and Programmer layouts): keep the
  /// old frame, shadow, and frost on screen until the client presents a frame
  /// laid out for the new size.
  struct ResizeRequest {
    uint32_t width;
    uint32_t height;
    uint32_t serial;
    std::chrono::steady_clock::time_point deadline;
  };
  std::optional<ResizeRequest> pendingResize;
  bool deferredWhileOccluded = false;
  /// The client published a frame that has not been drawn yet, and the
  /// newest input serial among those it presented since the last one that
  /// was. Drawn at the next output frame, not on arrival — see `present`.
  bool presentPending = false;
  uint32_t presentSerial = 0;
  /// Serial of the newest `Resize` sent to this surface's client. A frame
  /// presented at or past it was laid out for the size the surface is now —
  /// what a panel's held geometry waits for. See `commitPanelGeometry`.
  uint32_t resizeSerial = 0;
  /// Drawn by `flushPresents` this output frame, so the animation step that
  /// follows need not draw it again — that render already advanced it.
  bool drawnThisFrame = false;
  /// `arenaFramesTaken` when the first undrawn `Present` arrived. A draw for
  /// some other reason in between — a resize, a restyle — takes the frame
  /// itself; this is how `drawPresented` knows it was taken, not missing.
  uint64_t presentMark = 0;
  int restoreX = 0;
  int restoreY = 0;
  uint32_t restoreW = 0;
  uint32_t restoreH = 0;

  /// Hidden, but alive: the client keeps its surface, its arena and its input
  /// stream, and the scene simply stops drawing it. See `Minimize`.
  bool minimized = false;

  /// Content node is off until the first `Present`. CreateSurface puts an
  /// empty buffer in the scene; showing it is a flash of desktop-through-
  /// a-hole (or a black slab) before the client has drawn. The switcher
  /// is the case that made this load-bearing.
  bool awaitingFirstFrame = false;
  /// A frame has been rendered from the arena; half of what a reveal needs.
  bool firstFrameRendered = false;
  /// The size this client asked for at `CreateSurface`. It lays out for that
  /// size until the opening `Resize` reaches it, so this is what says whether
  /// the frames it has drawn so far can be right. 0 for a panel, which is
  /// told its geometry and never asked for one.
  uint32_t askedWidth = 0;
  uint32_t askedHeight = 0;
  /// Serial of the opening `Resize`, until a frame arrives that was laid out
  /// with it; 0 once one has (or once the window never needed one, or once
  /// the deadline gave up waiting).
  ///
  /// The other half of a reveal. `applyInitialPlacement` usually resizes a
  /// window away from the size its client asked for, and a first frame drawn
  /// before that news arrives is laid out for the wrong rectangle — the app
  /// in one corner of a frame the compositor has already sized, desktop
  /// showing through the rest.
  ///
  /// The frame answers for itself: `Present` carries the newest input its
  /// client had consumed when it drew, so a frame at or past this serial is
  /// one that knew what size it was. An `InputAck` would not do — the client
  /// acks on *reading* an event and lays out afterwards, so the frame
  /// published just before an ack is still one drawn without it.
  uint32_t revealSerial = 0;
  /// When to stop waiting. A client that never answers, or answers and never
  /// redraws, must still end up on screen; see `sweepRevealDeadlines`. Zero
  /// once the hold has been resolved one way or the other.
  std::chrono::steady_clock::time_point revealDeadline{};

  /// Whether the compositor title bar is on screen.
  ///
  /// A maximized window gives the bar up: the panel already names it, and a
  /// 32 px strip under the panel is just a second title. Fullscreen does
  /// the same, and covers the panel too. Restoring puts the bar back.
  /// `decorated` is still the lasting choice (who draws the chrome); this
  /// is only whether that chrome is showing *now*.
  bool showsBar() const { return decorated && !maximized && !fullscreen; }

  /// Where the content starts — below the bar, or at the frame origin when
  /// there is no bar to be below.
  int contentY() const {
    return showsBar() ? y + lava::Decoration::kHeight : y;
  }

  /// Total height on screen, frame included. What a resize drag works in, and
  /// what an edge is measured from.
  int frameHeight() const {
    return static_cast<int>(height) +
           (showsBar() ? lava::Decoration::kHeight : 0);
  }

  /// Whether `lx, ly` (layout space) is inside the content, and where in it.
  bool hit(double lx, double ly, double &sx, double &sy) const {
    sx = lx - x;
    sy = ly - contentY();
    return sx >= 0 && sy >= 0 && sx < width && sy < height;
  }

  /// Whether `lx, ly` is on the title bar, and where along it. Always false
  /// for a window that has none — which is what keeps every bar path below
  /// from needing to ask twice.
  bool hitBar(double lx, double ly, double &sx, double &sy) const {
    if (!showsBar()) return false;
    sx = lx - x;
    sy = ly - y;
    return sx >= 0 && sy >= 0 && sx < width &&
           sy < lava::Decoration::kHeight;
  }
};

/// Puts a canvas surface's buffer on its scene node: the one way one of ours
/// reaches the screen.
///
/// Three things have to be said together, and saying any two of them is a bug
/// that only shows up sometimes:
///
///   * **the buffer**, again on every frame, because the contents changed even
///     though the buffer did not;
///   * **the crop**, because an exported buffer is allocated in steps and is
///     normally larger than the window it carries (see
///     `Application::exportCapacity`) — the frame lands in its top-left
///     corner, and past that corner is whatever the last larger frame left
///     behind. The source box says which part to sample; the destination size
///     says to draw it at its own size rather than stretched over the whole
///     buffer;
///   * **the fence**, because the frame may still be being drawn. Canvas used
///     to block until the GPU had finished before it returned — on the event
///     loop, where it cost every other client the same milliseconds — and now
///     hands over the point that will be signalled instead. Waiting is the
///     scene's job from here.
///
/// And **the damage**: which part of the buffer changed since it was last
/// shown, which canvas works out by comparing what each frame submitted (see
/// `canvas::FrameDamage`). Without it the scene recomposites the whole window
/// on the output for every frame — a terminal's whole rectangle for a caret
/// blink. Taken on every call, because it drains: a frame whose damage was
/// taken and dropped is pixels the output never hears about.
///
/// Returns the extents of what was damaged, in surface pixels — empty when
/// nothing changed — for anyone who cares whether *these* pixels moved, which
/// is what the frost behind other windows wants to know.
///
/// On a scaled output the buffer is bigger than the window by the output's
/// scale (`CanvasSurface::setScale`): the source box and the damage are in
/// buffer pixels, the destination size and the opaque region in layout
/// pixels, and the scene does the conversion between them — 1:1, because the
/// output it is drawn on has exactly that scale.
wlr_box show_surface(wlr_scene_buffer *node, lava::CanvasSurface &surface) {
  if (node == nullptr) return {};
  const lava::CanvasSurface::FrameFence fence = surface.frameFence();

  static thread_local std::vector<canvas::DamageRect> rects;
  const bool partial = surface.takeDamage(rects) &&
                       // A buffer the node is not showing yet holds none of the
                       // pixels outside the damage.
                       node->buffer == surface.buffer();
  pixman_region32_t damage;
  pixman_region32_init(&damage);
  wlr_box extents{0, 0, static_cast<int>(surface.width()),
                  static_cast<int>(surface.height())};
  const float scale = surface.scale();
  if (partial) {
    for (const canvas::DamageRect &r : rects) {
      pixman_region32_union_rect(&damage, &damage, r.x, r.y,
                                 static_cast<unsigned>(r.width),
                                 static_cast<unsigned>(r.height));
    }
    const pixman_box32_t *box = pixman_region32_extents(&damage);
    // Back to surface pixels, outward, for the caller.
    const int x0 = static_cast<int>(std::floor(box->x1 / scale));
    const int y0 = static_cast<int>(std::floor(box->y1 / scale));
    const int x1 = static_cast<int>(std::ceil(box->x2 / scale));
    const int y1 = static_cast<int>(std::ceil(box->y2 / scale));
    extents = pixman_region32_not_empty(&damage)
                  ? wlr_box{x0, y0, x1 - x0, y1 - y0}
                  : wlr_box{};
  }
  const wlr_scene_buffer_set_buffer_options options{
      .damage = partial ? &damage : nullptr,
      .wait_timeline = fence.timeline,
      .wait_point = fence.point,
  };
  wlr_scene_buffer_set_buffer_with_options(node, surface.buffer(), &options);
  pixman_region32_fini(&damage);

  const wlr_fbox source{
      .x = 0,
      .y = 0,
      .width = static_cast<double>(surface.bufferWidth()),
      .height = static_cast<double>(surface.bufferHeight()),
  };
  wlr_scene_buffer_set_source_box(node, &source);
  wlr_scene_buffer_set_dest_size(node, static_cast<int>(surface.width()),
                                 static_cast<int>(surface.height()));

  // ...and **the opaque region**, a fourth thing that has to be said with the
  // rest of them.
  //
  // A canvas surface is exported as ARGB8888 with premultiplied alpha and the
  // scene has no way to know that most of one is a solid slab, so without this
  // it blends every pixel of every Lava window and draws everything behind
  // them to have something to blend against. Saying which part cannot let
  // light through lets it skip both.
  //
  // Shrunk to the frame rather than the buffer: an exported image is allocated
  // in steps and is normally larger than the window it carries, and the slack
  // past `width()`/`height()` is whatever the last larger frame left there —
  // the same reason the source box exists a few lines up.
  //
  // Re-stated every frame because the claim is per frame: the client rebuilds
  // it from its own backdrop each time, so a window that fades itself out
  // stops being opaque without anyone having to remember to retract anything.
  pixman_region32_t opaque;
  pixman_region32_init(&opaque);
  float ox = 0.f, oy = 0.f, ow = 0.f, oh = 0.f;
  if (surface.opaqueBounds(ox, oy, ow, oh)) {
    const int x0 = std::max(0, static_cast<int>(std::ceil(ox)));
    const int y0 = std::max(0, static_cast<int>(std::ceil(oy)));
    const int x1 = std::min(static_cast<int>(surface.width()),
                            static_cast<int>(std::floor(ox + ow)));
    const int y1 = std::min(static_cast<int>(surface.height()),
                            static_cast<int>(std::floor(oy + oh)));
    if (x1 > x0 && y1 > y0) {
      pixman_region32_union_rect(&opaque, &opaque, x0, y0,
                                 static_cast<unsigned>(x1 - x0),
                                 static_cast<unsigned>(y1 - y0));
    }
  }
  // An empty region is the honest answer for a frame that claimed nothing, and
  // is also what restores the default — so the unset case needs no branch.
  wlr_scene_buffer_set_opaque_region(node, &opaque);
  pixman_region32_fini(&opaque);
  return extents;
}

// ─── Scene-graph input regions ─────────────────────────────────────────────
//
// `SetInputRegion` is how a panel or dock says "only this rectangle is mine".
// The Lava hit path (`hitTest` / `acceptsInput`) has always honoured it. The
// *scene* did not: `wlr_scene_node_at` walks buffers top-down and treats every
// opaque-or-not canvas node as a hard occluder. A panel that is 600 px tall
// so menus can paint into it — with only the top 32 px accepting input — was
// still a 600 px scene buffer above every window, so `surface_at` returned
// null for GTK and friends and the seat never got `pointer.enter`. No enter,
// no clicks. Shadows had the same shape of bug on a smaller scale: a blur
// ring around the focused window that sat above every window behind it.
//
// `point_accepts_input` is wlroots' hook for this. Returning false makes the
// hit walk continue underneath, which is exactly "these pixels are not input".

/// Content of a Lava surface: honour `SetInputRegion` (whole surface when
/// unset). `node.data` is the owning `ClientSurface`.
bool content_point_accepts_input(wlr_scene_buffer *buffer, double *sx,
                                 double *sy) {
  auto *surface = static_cast<ClientSurface *>(buffer->node.data);
  if (surface == nullptr) return true;
  return surface->acceptsInput(*sx, *sy);
}

/// Never: decorations that only *look* like they occupy space (shadows).
bool never_point_accepts_input(wlr_scene_buffer *, double *, double *) {
  return false;
}

/// Wires a content buffer to its surface's input region. Safe to call more
/// than once; the region itself is read live from the surface.
void bind_content_input(wlr_scene_buffer *node, ClientSurface *surface) {
  if (node == nullptr || surface == nullptr) return;
  node->node.data = surface;
  node->point_accepts_input = content_point_accepts_input;
}

void bind_never_input(wlr_scene_buffer *node) {
  if (node == nullptr) return;
  node->point_accepts_input = never_point_accepts_input;
}

/// Which sides of a window a resize drag is pulling. A bitmask because a
/// corner is two of them, and there is no third thing an edge can be.
namespace edges {
constexpr uint32_t kLeft = 1u;
constexpr uint32_t kRight = 2u;
constexpr uint32_t kTop = 4u;
constexpr uint32_t kBottom = 8u;
}  // namespace edges

/// wlroots' edge bits in ours. The two disagree — `WLR_EDGE_*` is
/// top/bottom/left/right and `edges::` is left/right/top/bottom — and a
/// straight cast would turn a client dragging its top edge into a resize from
/// the left. Written out rather than reordered to match, because the four
/// constants above are also what the control plane sends to LavaUI clients.
inline uint32_t fromWlrEdges(uint32_t wlr) {
  uint32_t out = 0;
  if (wlr & WLR_EDGE_LEFT) out |= edges::kLeft;
  if (wlr & WLR_EDGE_RIGHT) out |= edges::kRight;
  if (wlr & WLR_EDGE_TOP) out |= edges::kTop;
  if (wlr & WLR_EDGE_BOTTOM) out |= edges::kBottom;
  return out;
}

/// What a layout-space pointer resolved to, walking the window stack top-down.
///
/// Bars and contents of a single window are both rectangles in the same plane
/// as every other window. Testing "any title bar under this point" without
/// asking whether a higher window's content covers that point first is how a
/// click on the active window ends up on the inactive window's non-client
/// strip and raises it.
enum class SurfaceHitKind {
  None,
  /// Compositor-owned title bar.
  Bar,
  /// LavaUI client content — input goes through the control plane.
  ClientContent,
  /// Wayland/X11 content — occludes what is behind; input goes through the seat.
  ForeignContent,
};

struct SurfaceHit {
  ClientSurface *surface = nullptr;
  SurfaceHitKind kind = SurfaceHitKind::None;
  double sx = 0;
  double sy = 0;
};

/// A number for a config file: no trailing zeros, no exponent, no locale.
///
/// `1` rather than `1.000000`, because this is written into a file people
/// read and edit, and a scale of 1 written as 1.000000 is a compositor
/// showing its floating point.
std::string format_float(double value) {
  std::string text = std::format("{:.3f}", value);
  const auto lastNonZero = text.find_last_not_of('0');
  if (lastNonZero != std::string::npos) {
    text.erase(text[lastNonZero] == '.' ? lastNonZero : lastNonZero + 1);
  }
  return text;
}

/// "1920x1080@74.973", or "preferred" when no size was asked for.
std::string format_mode(const lava::OutputConfig &output) {
  if (!output.hasMode()) return "preferred";
  std::string text =
      std::to_string(output.width) + "x" + std::to_string(output.height);
  // Written in Hz because that is how a monitor is sold, and stored in mHz
  // because that is what modes are matched in — see `parseMode`.
  if (output.refresh > 0) text += "@" + format_float(output.refresh / 1000.0);
  return text;
}

/// The `wl_output_transform` names the config parser accepts.
std::string format_transform(int32_t transform) {
  switch (transform) {
  case WL_OUTPUT_TRANSFORM_90: return "90";
  case WL_OUTPUT_TRANSFORM_180: return "180";
  case WL_OUTPUT_TRANSFORM_270: return "270";
  case WL_OUTPUT_TRANSFORM_FLIPPED: return "flipped";
  case WL_OUTPUT_TRANSFORM_FLIPPED_90: return "flipped-90";
  case WL_OUTPUT_TRANSFORM_FLIPPED_180: return "flipped-180";
  case WL_OUTPUT_TRANSFORM_FLIPPED_270: return "flipped-270";
  default: return "normal";
  }
}

/// What to call a screen in a list, when "DP-3" is not enough to tell two
/// connectors apart. Empty when the display says nothing about itself.
std::string describe_output(const wlr_output &output) {
  if (output.description != nullptr && output.description[0] != '\0') {
    return output.description;
  }
  std::string text;
  if (output.make != nullptr && output.make[0] != '\0') text = output.make;
  if (output.model != nullptr && output.model[0] != '\0') {
    if (!text.empty()) text += ' ';
    text += output.model;
  }
  return text;
}

/// The compositor's shortcuts, from the table the key handler dispatches
/// through. Defined next to that table, near the bottom of this file.
void collect_key_bindings(std::vector<lava::CompositorHost::BindingEntry> &out,
                          const char *modName = "Alt");
/// Canonical form of `KeyboardConfig::modKey`: "alt" or "super".
std::string normalize_mod_key(const std::string &value);
/// WLR modifier bit for the configured shortcut mod.
/// Which modifier the compositor's own shortcuts answer to.
///
/// `nested` forces Alt, and does it here rather than by editing
/// `config.keyboard.modKey`: overwriting the loaded value made `GetKeyboard`
/// report something the config file did not say, so the settings app drew the
/// wrong radio button and could not be argued out of it.
uint32_t shortcut_mod_mask(const lava::KeyboardConfig &keyboard, bool nested);

/// Every layout this machine's xkb offers, from libxkbregistry.
void collect_keyboard_layouts(
    std::vector<lava::CompositorHost::LayoutEntry> &out);

/// Packs one DRM fourcc pixel into RGBA8. Unknown formats are treated as
/// ARGB8888 (B,G,R,A in memory), which is what almost every Wayland client
/// actually commits.
void drmPixelToRgba(uint32_t format, const uint8_t *src, uint8_t *dst) {
  switch (format) {
  case DRM_FORMAT_ABGR8888:
  case DRM_FORMAT_XBGR8888:
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
    dst[3] = format == DRM_FORMAT_XBGR8888 ? 255 : src[3];
    break;
  case DRM_FORMAT_RGBA8888:
  case DRM_FORMAT_RGBX8888:
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
    dst[3] = format == DRM_FORMAT_RGBX8888 ? 255 : src[3];
    break;
  case DRM_FORMAT_BGRA8888:
  case DRM_FORMAT_BGRX8888:
    dst[0] = src[2];
    dst[1] = src[1];
    dst[2] = src[0];
    dst[3] = format == DRM_FORMAT_BGRX8888 ? 255 : src[3];
    break;
  case DRM_FORMAT_ARGB8888:
  case DRM_FORMAT_XRGB8888:
  default:
    dst[0] = src[2];
    dst[1] = src[1];
    dst[2] = src[0];
    dst[3] = format == DRM_FORMAT_XRGB8888 ? 255 : src[3];
    break;
  }
}

bool encodeForeignRgba(const uint8_t *src, int width, int height, int stride,
                       uint32_t format, int32_t maxSide,
                       std::vector<uint8_t> &outPng, uint32_t &outW,
                       uint32_t &outH) {
  if (src == nullptr || width < 1 || height < 1 || stride < width * 4) {
    return false;
  }
  std::vector<uint8_t> rgba(static_cast<size_t>(width) *
                            static_cast<size_t>(height) * 4);
  for (int y = 0; y < height; ++y) {
    const uint8_t *row = src + static_cast<size_t>(y) * stride;
    uint8_t *dst = rgba.data() + static_cast<size_t>(y) * width * 4;
    for (int x = 0; x < width; ++x) {
      drmPixelToRgba(format, row, dst);
      row += 4;
      dst += 4;
    }
  }
  int encW = 0, encH = 0;
  if (!canvas::encodeRgbaPng(rgba.data(), width, height, width * 4, maxSide,
                             outPng, encW, encH)) {
    return false;
  }
  outW = static_cast<uint32_t>(encW);
  outH = static_cast<uint32_t>(encH);
  return true;
}

/// Reads a foreign (Wayland / X11) window's last committed buffer into a PNG.
///
/// Two paths, cheapest first: a CPU map when the buffer exposes one (shm,
/// some dmabufs), then a GPU readback through the scene texture. Either can
/// fail — a client that has not committed, a format we do not unpack, a
/// vulkan renderer that cannot read its own textures — and the caller then
/// draws an icon instead of a poster.
bool captureForeign(const ClientSurface &surface, int32_t maxSide,
                    std::vector<uint8_t> &outPng, uint32_t &outW,
                    uint32_t &outH) {
  if (!surface.isForeign() || surface.window == nullptr) return false;
  wlr_surface *wl = surface.window->focusSurface();
  if (wl == nullptr || wl->buffer == nullptr) return false;

  wlr_client_buffer *client = wl->buffer;
  // The client buffer, never `client->source`, though the two carry the same
  // pixels: `wlr_client_buffer` forwards both data-ptr access and dmabuf
  // export straight through to its source.
  //
  // The source is the client's own `wl_buffer`, and `wlr_buffer_unlock` emits
  // `events.release` on *any* transition to zero locks — not only one undoing
  // a lock wlroots itself took. shm buffers sit at zero between frames:
  // wlroots uploads them into a texture on commit and releases them at once so
  // the client can reuse the memory, keeping only a weak pointer. Locking one
  // here and dropping it again therefore sends a *second* `wl_buffer.release`
  // for a frame the client already had back and has very likely redrawn into
  // — GTK3 frees the cairo surface behind it twice and aborts on the
  // reference count. dmabuf clients never showed this, because their texture
  // holds a lock of its own and ours was never the last one.
  wlr_buffer *frame = &client->base;
  wlr_buffer_lock(frame);

  bool ok = false;
  void *data = nullptr;
  uint32_t format = 0;
  size_t stride = 0;
  if (wlr_buffer_begin_data_ptr_access(frame, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                       &data, &format, &stride)) {
    ok = encodeForeignRgba(static_cast<const uint8_t *>(data), frame->width,
                           frame->height, static_cast<int>(stride), format,
                           maxSide, outPng, outW, outH);
    wlr_buffer_end_data_ptr_access(frame);
  }

  if (!ok && client->texture != nullptr) {
    wlr_texture *texture = client->texture;
    uint32_t readFormat = wlr_texture_preferred_read_format(texture);
    if (readFormat == 0) readFormat = DRM_FORMAT_ARGB8888;
    const int width = static_cast<int>(texture->width);
    const int height = static_cast<int>(texture->height);
    if (width > 0 && height > 0) {
      std::vector<uint8_t> pixels(static_cast<size_t>(width) *
                                  static_cast<size_t>(height) * 4);
      wlr_texture_read_pixels_options opts{};
      opts.data = pixels.data();
      opts.format = readFormat;
      opts.stride = static_cast<uint32_t>(width * 4);
      if (wlr_texture_read_pixels(texture, &opts)) {
        ok = encodeForeignRgba(pixels.data(), width, height, width * 4,
                               readFormat, maxSide, outPng, outW, outH);
      }
    }
  }

  wlr_buffer_unlock(frame);
  return ok;
}

/// PNG of a compositor output buffer: the last presented frame, wallpaper
/// and decorations and every window together.
///
/// Same two paths as `captureForeign`. A GBM/Vulkan swapchain almost never
/// maps, so the useful one is a texture readback. `maxSide` is 0 — Print
/// Screen is a 1:1 copy, not a poster.
/// `crop`, when given, is a rectangle in buffer pixels: the encode reads a
/// window out of the frame rather than the whole thing. Free, because
/// `encodeForeignRgba` already takes a stride — the crop is an offset into
/// the first row and a smaller width and height, with the row pitch of the
/// full buffer left alone.
bool encodeBufferPng(wlr_buffer *buffer, wlr_renderer *renderer,
                     std::vector<uint8_t> &outPng, uint32_t &outW,
                     uint32_t &outH, const wlr_box *crop = nullptr,
                     int maxSide = 0) {
  if (buffer == nullptr || renderer == nullptr) return false;
  wlr_buffer_lock(buffer);

  // Clamped against the buffer rather than trusted: the rectangle comes
  // from layout space, and a window hanging off the edge of its output
  // would otherwise read past the end of the last row.
  const auto clip = [&](int w, int h, int &x0, int &y0, int &cw, int &ch) {
    x0 = 0;
    y0 = 0;
    cw = w;
    ch = h;
    if (crop == nullptr) return true;
    x0 = std::clamp(crop->x, 0, w);
    y0 = std::clamp(crop->y, 0, h);
    cw = std::min(crop->width, w - x0);
    ch = std::min(crop->height, h - y0);
    return cw > 0 && ch > 0;
  };

  bool ok = false;
  void *data = nullptr;
  uint32_t format = 0;
  size_t stride = 0;
  if (wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                       &data, &format, &stride)) {
    int x0 = 0, y0 = 0, cw = 0, ch = 0;
    if (clip(buffer->width, buffer->height, x0, y0, cw, ch)) {
      const auto *src = static_cast<const uint8_t *>(data) +
                        static_cast<size_t>(y0) * stride +
                        static_cast<size_t>(x0) * 4;
      ok = encodeForeignRgba(src, cw, ch, static_cast<int>(stride), format,
                             maxSide, outPng, outW, outH);
    }
    wlr_buffer_end_data_ptr_access(buffer);
  }

  if (!ok) {
    wlr_texture *texture = wlr_texture_from_buffer(renderer, buffer);
    if (texture != nullptr) {
      uint32_t readFormat = wlr_texture_preferred_read_format(texture);
      if (readFormat == 0) readFormat = DRM_FORMAT_ARGB8888;
      const int width = static_cast<int>(texture->width);
      const int height = static_cast<int>(texture->height);
      if (width > 0 && height > 0) {
        std::vector<uint8_t> pixels(static_cast<size_t>(width) *
                                    static_cast<size_t>(height) * 4);
        wlr_texture_read_pixels_options opts{};
        opts.data = pixels.data();
        opts.format = readFormat;
        opts.stride = static_cast<uint32_t>(width * 4);
        if (wlr_texture_read_pixels(texture, &opts)) {
          int x0 = 0, y0 = 0, cw = 0, ch = 0;
          if (clip(width, height, x0, y0, cw, ch)) {
            const uint8_t *src = pixels.data() +
                                 static_cast<size_t>(y0) * width * 4 +
                                 static_cast<size_t>(x0) * 4;
            ok = encodeForeignRgba(src, cw, ch, width * 4, readFormat,
                                   maxSide, outPng, outW, outH);
          }
        }
      }
      wlr_texture_destroy(texture);
    }
  }

  wlr_buffer_unlock(buffer);
  return ok;
}

/// Every client surface, and the control plane's view of the compositor.
///
/// Implements `lava::CompositorHost`, so the servant calls land here — always
/// on the Wayland event loop thread, because the POA hops there first. Nothing
/// in this class takes a lock, and that is why.
class SurfaceRegistry : public lava::CompositorHost {
 public:
  void bind(lava::CanvasRenderer *renderer, Workspaces *workspaces) {
    renderer_ = renderer;
    workspaces_ = workspaces;
    if (renderer_ != nullptr) {
      renderer_->setSurfaceTextureResolver(this, &posterResolveThunk);
    }
  }

  /// The seat and the pointer live on `Server`, and a client asking to be
  /// moved or hidden needs both — the drag it starts is the same one a title
  /// bar starts, and the focus it gives up is the same focus a click takes.
  void bind(Server *server) { server_ = server; }

  /// Arms the timer that carries renderer-owned animations along.
  void start(wl_event_loop *loop) {
    animation_ = wl_event_loop_add_timer(loop, on_animation, this);
    blink_ = wl_event_loop_add_timer(loop, on_blink, this);
    // The trailing edge of a settings burst — see `save`.
    saveTimer_ = wl_event_loop_add_timer(loop, on_save_timer, this);
    placements_ = lava::WindowMemory::load(
        lava::WindowMemory::defaultPath(server_ && server_->nested));
    // Periodic, not per-move: the map lives in memory and this is what
    // survives a crash. Shutdown flushes again. On the loop rather than
    // a thread — the file is tiny and a second thread would only add a
    // lock around every remember.
    placementTimer_ = wl_event_loop_add_timer(loop, on_placement_timer, this);
    if (placementTimer_ != nullptr) {
      wl_event_source_timer_update(placementTimer_, kPlacementFlushMs);
    }
    // Armed on demand for a first frame or a fullscreen geometry change.
    revealTimer_ = wl_event_loop_add_timer(loop, on_reveal_timer, this);
  }

  /// Snapshots every live window and writes if the map changed. The
  /// timer and SIGTERM both come through here.
  void flushPlacements() {
    for (const auto &surface : surfaces_) rememberPlacement(*surface);
    placements_.flush();
  }
  void bind(lava::ControlPlane *control) { control_ = control; }
  lava::ControlPlane *control() const { return control_; }

  ClientSurface *find(uint32_t id) {
    for (auto &s : surfaces_) {
      if (s->id == id) return s.get();
    }
    return nullptr;
  }

  /// The application's window, brought to this workspace and activated:
  /// what a key that opens a *single-window* app should do the second time
  /// it is pressed. Brought here rather than followed, because the key is a
  /// request for the app on the screen being looked at. False when the app
  /// has no window, which is the caller's cue to start it.
  bool bringAppHere(const std::string &appId) {
    ClientSurface *surface = findByAppId(appId);
    if (surface == nullptr || surface->panel || surface->furniture()) return false;
    if (workspaces_ != nullptr) moveToWorkspace(*surface, workspaces_->current);
    return activateWindow(surface->id);
  }

  uint32_t bringInstanceHere(const std::string &appId) override {
    ClientSurface *surface = findByAppId(appId);
    if (surface == nullptr || surface->furniture()) return 0;
    return bringAppHere(appId) ? surface->id : 0;
  }

  ClientSurface *findByAppId(const std::string &appId) {
    if (appId.empty()) return nullptr;
    for (auto &s : surfaces_) {
      if (s->appId == appId) return s.get();
    }
    return nullptr;
  }

  /// The window that owns this Wayland surface (root, so a subsurface of
  /// Chromium still resolves). Null for popups and anything we do not frame.
  ClientSurface *findByWlSurface(wlr_surface *surface);

  /// Whether anything this window is made of may be drawn: its content, its
  /// title bar, its shadow, its frost plate.
  ///
  /// A window is four nodes in three trees, each enabled by a rule of its own
  /// — `syncBar`, `applyShadow`, `captureBackdrop` — and every one of those
  /// rules used to ask only whether the window was minimized. So the reveal
  /// hold, which is the second way a whole window can be off screen, covered
  /// the content node and nothing else: a held window still put its bar, its
  /// shadow and a blurred picture of the desktop behind it on screen, and the
  /// plate is why what flashed looked like somebody else's window.
  ///
  /// One question with one answer, asked wherever a node of a window's frame
  /// is switched on. See `revealIfReady`, which is where they all come up.
  bool frameShown(const ClientSurface &surface) const {
    return !surface.minimized && !surface.awaitingFirstFrame;
  }

  /// Whether a surface is on screen right now.
  ///
  /// Every hit test goes through this. The scene graph already refuses to draw
  /// a disabled tree, but it cannot help the tests below — those walk our own
  /// list, and without this a window on another workspace would still take the
  /// pointer, invisibly, from underneath the one the user can see.
  bool visible(const ClientSurface &surface) const {
    // The menu first, and *before* `frameShown`, because for a menu the node
    // is the whole answer: `placeMenu` and `hideMenu` are the only things
    // that enable it, and reading the flag rather than keeping a second bool
    // beside it is what stops the two drifting. A hidden menu that went on
    // answering hit tests would be a dead rectangle wherever the last one
    // stood, now at the top of the walk.
    //
    // The ordering is not tidiness. `frameShown` used to get a vote here, and
    // `placeMenu` enables the node without asking it — so one `hideDesktop`
    // over the menu surface left `minimized` set for the rest of the session,
    // and every menu after it was *drawn* and invisible to the pointer. The
    // guards on `setMinimized` and `hideable` stop that state arising; this
    // stops it mattering if some other path ever invents it.
    //
    // Not a member of a workspace, either: the menus tree is never disabled,
    // so a menu opened on workspace 3 is on screen on workspace 3. It is
    // created with `workspace = 0`, and the test below would have made it
    // unclickable everywhere else.
    if (surface.menu || surface.lock) {
      return surface.node != nullptr && surface.node->node.enabled;
    }
    // A window still holding its first frame is one of those: it occupies its
    // rectangle in this list while the user can see straight through it, and
    // a click there belongs to whatever it is not covering yet.
    if (!frameShown(surface)) return false;
    // Hidden, not gone: a fullscreen window on this panel's output owns that
    // output, and the panel staying clickable on top of a game is how
    // fullscreen failed to be fullscreen.
    if (surface.panel && fullscreenCoversPanel(surface)) return false;
    return surface.panel || workspaces_ == nullptr ||
           surface.workspace == workspaces_->current;
  }

  /// True when this window owns an output the way a fullscreen game does:
  /// either it asked (`_NET_WM_STATE_FULLSCREEN` / xdg fullscreen), or it is
  /// an undecorated foreign window sitting exactly on an output — CS:GO's
  /// "windowed fullscreen" is the second, and it never sends the property.
  bool coversItsOutput(const ClientSurface &surface) const {
    if (surface.fullscreen) return true;
    if (!surface.isForeign() || surface.showsBar()) return false;
    int ox = 0, oy = 0;
    uint32_t ow = 0, oh = 0;
    outputBoxAt(surface.x + static_cast<int>(surface.width) / 2,
                surface.y + surface.frameHeight() / 2, ox, oy, ow, oh);
    return surface.x == ox && surface.y == oy && surface.width == ow &&
           surface.frameHeight() == static_cast<int>(oh);
  }

  /// True when a frontmost fullscreen (including an undecorated X11 window
  /// sized exactly to an output) completely hides this surface.
  bool fullyOccluded(const ClientSurface &surface) const {
    // Neither the panels nor the menu: both live in a tree above every
    // workspace, so nothing on a workspace is in front of them however much
    // of the output it covers. Saying otherwise costs a menu its frames —
    // `present` throws them away and `stepAnimations` defers its hover
    // repaints — which is a menu over a fullscreen window that shows the
    // *previous* menu and does not light up under the pointer.
    if (!visible(surface) || surface.furniture()) return false;
    for (const auto &front : surfaces_) {
      if (front.get() == &surface) return false;
      if (!visible(*front) || front->workspace != surface.workspace) continue;
      if (!coversItsOutput(*front)) continue;
      if (front->x <= surface.x && front->y <= surface.y &&
          front->x + static_cast<int>(front->width) >=
              surface.x + static_cast<int>(surface.width) &&
          front->y + front->frameHeight() >=
              surface.y + surface.frameHeight()) return true;
    }
    return false;
  }

  /// Sends a window to another workspace.
  ///
  /// Re-parenting, which a switch deliberately avoids — but here the window is
  /// genuinely changing which tree it belongs to, and it happens once per
  /// keystroke rather than once per switch.
  void moveToWorkspace(ClientSurface &surface, uint32_t index) {
    if (workspaces_ == nullptr || index >= Workspaces::kCount) return;
    // The menu belongs to no workspace — it is drawn from a tree of its own
    // and closed by every switch. Sending it to workspace 3 would reparent it
    // out of that tree and into the stacking order of ordinary windows.
    if (surface.furniture() || surface.workspace == index) return;
    surface.workspace = index;
    // A Wayland/X11 window has no canvas node — its pixels live on
    // `window->contentNode()`, which `Server::moveFocusedToWorkspace`
    // already reparents. Dereferencing `node` here is how sending a
    // game to another workspace used to take the compositor with it.
    if (surface.node != nullptr) {
      wlr_scene_node_reparent(&surface.node->node, workspaces_->tree[index]);
    }
    if (surface.barNode != nullptr) {
      wlr_scene_node_reparent(&surface.barNode->node, workspaces_->tree[index]);
    }
    if (surface.shadowTree != nullptr) {
      wlr_scene_node_reparent(&surface.shadowTree->node,
                              workspaces_->tree[index]);
      placeShadow(surface);
    }
    if (!surface.frostPlates.empty()) {
      for (auto &plate : surface.frostPlates) {
        if (plate.node == nullptr) continue;
        wlr_scene_node_reparent(&plate.node->node, workspaces_->tree[index]);
      }
      placeBackdrop(surface);
    }
    scheduleBackdropRefresh();
    // The pointer is not going with it, so nothing on its frame is hovered any
    // more — and a button left lit would still be lit when it comes back.
    hoverBar(surface, lava::DecorationHit::Bar);
    announceWindows();
    syncShellForFullscreen();
  }

  /// Topmost hit under a layout-space point. Front of `surfaces_` is topmost.
  ///
  /// Walks each window's bar, then its content, before the next window — so a
  /// content rectangle occludes every bar (and every content) behind it. That
  /// is the Z-order the scene graph already draws; hit testing has to match it.
  ///
  /// The context menu is tested before panels, and panels before windows,
  /// whatever order the list is in — because that is where the scene puts
  /// them (`Workspaces::init`): three trees, stacked, that `raise` never
  /// reorders. The list therefore says nothing about where any of them is,
  /// and the passes have to.
  ///
  /// Both exceptions were found the same way, by something being visibly on
  /// top and not answering the pointer. A panel grown to hold an open dropdown
  /// is a tall rectangle under the window in front of it, so every row below
  /// the window's top edge answered to the *window*. The menu was worse,
  /// because it is on top of everything: a context menu over a foreign window
  /// drew above it and hovered nothing, while the same menu over bare desktop
  /// worked — which reads as a stacking bug and is a hit-testing one.
  SurfaceHit hitTest(double lx, double ly) const {
    if (SurfaceHit hit = hitTestPass(lx, ly, HitLayer::Menu);
        hit.surface != nullptr) {
      return hit;
    }
    if (SurfaceHit hit = hitTestPass(lx, ly, HitLayer::Panel);
        hit.surface != nullptr) {
      return hit;
    }
    return hitTestPass(lx, ly, HitLayer::Window);
  }

 private:
  /// Which of the scene's stacked trees a surface lives in. Declared in the
  /// order they are stacked, topmost first, which is the order `hitTest`
  /// walks them in.
  /// `Lock` is never walked: see `ClientSurface::lock`.
  enum class HitLayer : uint8_t { Lock, Menu, Panel, Window };

  static HitLayer layerOf(const ClientSurface &surface) {
    if (surface.lock) return HitLayer::Lock;
    if (surface.menu) return HitLayer::Menu;
    if (surface.panel) return HitLayer::Panel;
    return HitLayer::Window;
  }

  SurfaceHit hitTestPass(double lx, double ly, HitLayer layer) const {
    for (const auto &s : surfaces_) {
      if (layerOf(*s) != layer || !visible(*s)) continue;
      double sx = 0, sy = 0;
      // Within one window the bar is drawn above the content.
      if (s->hitBar(lx, ly, sx, sy)) {
        return {s.get(), SurfaceHitKind::Bar, sx, sy};
      }
      if (s->hit(lx, ly, sx, sy) && s->acceptsInput(sx, sy)) {
        return {s.get(),
                s->isForeign() ? SurfaceHitKind::ForeignContent
                               : SurfaceHitKind::ClientContent,
                sx, sy};
      }
    }
    return {};
  }

 public:

  /// Updates every window's bar hover for a pointer at `lx, ly`.
  ///
  /// True when the pointer is over a bar, which is also the caller's signal to
  /// stop: a title bar is the compositor's and the window under it should not
  /// also see the motion.
  bool hoverFrames(double lx, double ly) {
    const SurfaceHit top = hitTest(lx, ly);
    for (auto &surface : surfaces_) {
      if (!visible(*surface)) continue;
      lava::DecorationHit hit = lava::DecorationHit::Bar;
      const bool on =
          top.kind == SurfaceHitKind::Bar && top.surface == surface.get();
      if (on) {
        hit = lava::Decoration::hitTest(static_cast<float>(top.sx),
                                        static_cast<float>(top.sy),
                                        surface->width);
      }
      // Windows the pointer is *not* over have their highlight cleared, which
      // is what stops a button staying lit after the cursor leaves it.
      hoverBar(*surface, on ? hit : lava::DecorationHit::Bar);
    }
    return top.kind == SurfaceHitKind::Bar;
  }

  /// Topmost window whose bar is under a layout-space point, with nothing
  /// higher in the stack covering that point.
  ClientSurface *frameAt(double lx, double ly, double &sx, double &sy) {
    const SurfaceHit top = hitTest(lx, ly);
    if (top.kind != SurfaceHitKind::Bar) return nullptr;
    sx = top.sx;
    sy = top.sy;
    return top.surface;
  }

  /// Topmost *window* under a point, of either kind.
  ///
  /// Separate from `at` because the two questions differ: `at` asks "who
  /// should receive this pointer event", which a Wayland window answers
  /// through the seat instead; this asks "which window is here", which is what
  /// a compositor-level gesture like Alt+drag needs.
  ClientSurface *windowAt(double lx, double ly) {
    const SurfaceHit top = hitTest(lx, ly);
    // Neither the furniture: Alt+drag must not move the panel, and it must
    // not move an open menu either.
    if (top.surface == nullptr || top.surface->furniture()) {
      return nullptr;
    }
    return top.surface;
  }

  /// Topmost LavaUI content under a layout-space point.
  ///
  /// Foreign (Wayland) content is deliberately absent: its pointer input goes
  /// through the seat. It still occludes via `hitTest`, so a window behind a
  /// Wayland client is not reachable here either.
  ClientSurface *at(double lx, double ly, double &sx, double &sy) {
    const SurfaceHit top = hitTest(lx, ly);
    if (top.kind != SurfaceHitKind::ClientContent) return nullptr;
    sx = top.sx;
    sy = top.sy;
    return top.surface;
  }

  /// A window whose edge is within grabbing distance of `lx, ly`, and which
  /// edges those are.
  ///
  /// The zone is *outside* the window rather than a margin cut out of it: a
  /// window with no title bar has no spare pixels to give up, and an app whose
  /// own scrollbar sits four pixels from the edge should not find the last
  /// four of them belonging to the compositor. Nothing is drawn there — the
  /// band is over whatever is behind the window.
  ///
  /// **Stacking decides, not whether anything is there.** The band is at its
  /// window's depth: it wins over windows *behind* that window and loses to
  /// anything in front of it. The first version answered only where the hit
  /// test found nothing at all, which made the band exist over bare desktop
  /// and nowhere else — a window sitting on top of another could not be
  /// resized by its corner, because the corner's band was over the window
  /// underneath. That refusal was guarding against the right thing (a band
  /// taking a click from a window the user was pointing at) with the wrong
  /// test: a window in front is walked first and stops the search, so its
  /// pixels still belong to it.
  ClientSurface *borderAt(double lx, double ly, uint32_t &outEdges) {
    outEdges = 0;
    const SurfaceHit top = hitTest(lx, ly);
    // The panels and menus are above every window, so nothing under them has
    // a band there. Their own edges are not the user's to drag.
    if (top.surface != nullptr && layerOf(*top.surface) != HitLayer::Window) {
      return nullptr;
    }
    // Front to back, the order `hitTestPass` walks — the list is the stack.
    for (const auto &s : surfaces_) {
      if (!visible(*s) || layerOf(*s) != HitLayer::Window) continue;
      // The window the point is on. It is in front of every band after it,
      // and its own interior is its own.
      if (s.get() == top.surface) return nullptr;
      // A maximized window has already been given the work area and would
      // fight the next thing that re-applied it; fullscreen has no edges.
      if (s->maximized || s->fullscreen || !s->resizable || s->fixedFrame) {
        continue;
      }
      const double x0 = s->x, y0 = s->y;
      const double x1 = x0 + s->width, y1 = y0 + s->frameHeight();
      if (lx < x0 - kGrab || lx > x1 + kGrab) continue;
      if (ly < y0 - kGrab || ly > y1 + kGrab) continue;

      uint32_t hit = 0;
      if (lx <= x0) hit |= edges::kLeft;
      if (lx >= x1) hit |= edges::kRight;
      if (ly <= y0) hit |= edges::kTop;
      if (ly >= y1) hit |= edges::kBottom;
      // Inside on both axes, yet not what the hit test found: the window's
      // input region leaves this point out. That is a hole the window cut on
      // purpose, not an edge.
      if (hit == 0) continue;
      outEdges = hit;
      return s.get();
    }
    return nullptr;
  }

  /// Hides a window without ending it, or brings it back.
  ///
  /// The scene node is disabled rather than reparented or destroyed: the
  /// client goes on owning its surface and its arena, keeps publishing frames
  /// if it feels like it, and none of them are drawn. `visible` is what keeps
  /// the pointer out — a hidden window that still hit-tested would take clicks
  /// from whatever the user can actually see.
  void setMinimized(ClientSurface &surface, bool minimized) {
    // Furniture, both of them. A menu is shown by `showMenu` and hidden by
    // `closeContextMenu`, and nothing else may touch whether it is on screen:
    // `placeMenu` enables the node without consulting `minimized`, so a
    // minimized menu is one that draws and refuses the pointer. That is not
    // hypothetical — `hideDesktop` reached this surface, and every context
    // menu for the rest of that session came up dead.
    if (surface.furniture()) return;
    if (surface.minimized == minimized) {
      if (surface.isForeign()) surface.window->setMinimized(minimized);
      return;
    }
    surface.minimized = minimized;
    if (surface.isForeign()) {
      wlr_scene_node_set_enabled(surface.window->contentNode(), !minimized);
      surface.window->setMinimized(minimized);
    } else if (surface.node != nullptr) {
      // Not `!minimized`: a window un-minimized while it is still holding its
      // first frame is still holding it.
      wlr_scene_node_set_enabled(&surface.node->node, frameShown(surface));
    }
    syncBar(surface);
    if (surface.shadowTree != nullptr) {
      wlr_scene_node_set_enabled(&surface.shadowTree->node, false);
    }
    // Nothing on a hidden window's frame is hovered, and a button left lit
    // would still be lit when it comes back.
    hoverBar(surface, lava::DecorationHit::Bar);
    if (minimized) {
      minimizedOrder_.push_back(surface.id);
      // The window node is off; the frost plates are siblings and would
      // otherwise keep blurring the desktop where the terminal was.
      for (auto &plate : surface.frostPlates) {
        if (plate.node != nullptr) {
          wlr_scene_node_set_enabled(&plate.node->node, false);
        }
      }
    } else {
      std::erase(minimizedOrder_, surface.id);
    }
    // Either way, not only for a frosted window coming back: this window was
    // behind, or is now behind, whatever else is frosted. The dock's plate
    // kept the picture of a window Mod+D had put away until something
    // unrelated asked for a refresh. Nothing to recapture costs nothing.
    scheduleBackdropRefresh();
    if (bulk_ == 0) {
      announceWindows();
      syncShellForFullscreen();
    }
    wlr_log(WLR_INFO, "window %u: %s", surface.id,
            minimized ? "minimized" : "restored");
  }

  /// Holds the shell notifications back while a whole workspace is put away
  /// or brought out, so it hears the new window set once instead of once per
  /// window. Mod+D over ten windows otherwise builds and broadcasts ten full
  /// snapshots, and the panel draws every intermediate state on the way to
  /// the one the user asked for.
  class BulkChange {
   public:
    explicit BulkChange(SurfaceRegistry &registry) : registry_(registry) {
      ++registry_.bulk_;
    }
    ~BulkChange() {
      if (--registry_.bulk_ != 0) return;
      registry_.announceWindows();
      registry_.syncShellForFullscreen();
    }
    BulkChange(const BulkChange &) = delete;
    BulkChange &operator=(const BulkChange &) = delete;

   private:
    SurfaceRegistry &registry_;
  };

  /// The windows Mod+D and Mod+M act on: this workspace's real ones, optionally
  /// restricted to a single output. Panels and the context menu are the
  /// desktop's own furniture, and the Alt+Tab overlay is a transient that puts
  /// itself away.
  bool hideable(const ClientSurface &surface,
                wlr_output *output = nullptr) const {
    if (surface.furniture()) return false;
    if (surface.appId == kSwitcherAppId) return false;
    if (workspaces_ != nullptr && surface.workspace != workspaces_->current) {
      return false;
    }
    if (output != nullptr) {
      wlr_output *on = surfaceOutput(surface);
      if (on != nullptr && on != output) return false;
    }
    return true;
  }

  /// Drops any per-output Mod+D memory for an output that is going away.
  void forgetOutput(wlr_output *output) { desktopHidden_.erase(output); }

  /// Hide every visible window on the current workspace (or on `output` when
  /// non-null). Remembers them per output so `restoreDesktop` can put the same
  /// set back.
  void hideDesktop(wlr_output *output = nullptr) {
    BulkChange batch(*this);
    std::vector<uint32_t> toHide;
    if (output != nullptr) {
      auto &bucket = desktopHidden_[output];
      bucket.clear();
      for (const auto &s : surfaces_) {
        if (!hideable(*s, output) || s->minimized) continue;
        bucket.push_back(s->id);
        toHide.push_back(s->id);
      }
    } else {
      desktopHidden_.clear();
      for (const auto &s : surfaces_) {
        if (!hideable(*s) || s->minimized) continue;
        desktopHidden_[surfaceOutput(*s)].push_back(s->id);
        toHide.push_back(s->id);
      }
    }
    // Back-most first, so the window that was in front is the last one onto
    // `minimizedOrder_` and the first back off it: whatever the user was
    // looking at is what a restore puts in front of them again.
    for (auto it = toHide.rbegin(); it != toHide.rend(); ++it) {
      if (ClientSurface *s = find(*it)) setMinimized(*s, true);
    }
  }

  /// Bring back what `hideDesktop` hid on `output` (or across all outputs when
  /// null). Returns the window that was in front, or 0 if there was nothing to
  /// restore.
  uint32_t restoreDesktop(wlr_output *output = nullptr) {
    BulkChange batch(*this);
    uint32_t front = 0;
    auto restoreBucket = [&](const std::vector<uint32_t> &ids) {
      for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
        ClientSurface *s = find(*it);
        // Closed while hidden, brought back another way, or moved to another
        // workspace or monitor since — restoring that last one would put a
        // window the user cannot see back on a desktop they did not ask about.
        if (s == nullptr || !s->minimized || !hideable(*s, output)) continue;
        setMinimized(*s, false);
        front = *it;
      }
    };
    if (output != nullptr) {
      auto it = desktopHidden_.find(output);
      if (it == desktopHidden_.end()) return 0;
      const std::vector<uint32_t> ids = std::move(it->second);
      desktopHidden_.erase(it);
      restoreBucket(ids);
      return front;
    }
    auto all = std::move(desktopHidden_);
    desktopHidden_.clear();
    for (const auto &[out, ids] : all) {
      (void)out;
      restoreBucket(ids);
    }
    return front;
  }

  /// Un-hide every minimized window on this workspace, back-most first.
  /// Returns the one that should end up focused — the window put away most
  /// recently — or null if the workspace had none hidden.
  ClientSurface *restoreAllMinimized() {
    BulkChange batch(*this);
    // Closed while hidden — dropped here, since nothing else walks this.
    std::erase_if(minimizedOrder_,
                  [this](uint32_t id) { return find(id) == nullptr; });
    // A copy, because `setMinimized` erases from `minimizedOrder_` as it goes.
    const std::vector<uint32_t> ids(minimizedOrder_.begin(),
                                    minimizedOrder_.end());
    ClientSurface *front = nullptr;
    for (uint32_t id : ids) {
      ClientSurface *s = find(id);
      if (s == nullptr || !hideable(*s)) continue;
      setMinimized(*s, false);
      front = s;
    }
    desktopHidden_.clear();
    return front;
  }

  /// Whether the desktop is bare on `output` (or across all outputs when null):
  /// nothing on this workspace but the wallpaper and the panels.
  ///
  /// Asked of the windows rather than remembered in a flag, because a flag
  /// set by `hideDesktop` goes stale the moment one window comes back by some
  /// other route — the panel, Mod+Shift+M, or simply a new window opening —
  /// and the next Mod+D would then restore where it should hide. A desktop
  /// with something on it is one to hide, whoever put that there.
  bool desktopShown(wlr_output *output = nullptr) const {
    for (const auto &s : surfaces_) {
      if (hideable(*s, output) && !s->minimized) return false;
    }
    return true;
  }

  bool empty() const { return surfaces_.empty(); }

  /// The smallest a window is allowed to get. Public because a resize drag
  /// lives on `Server` and has to stop at the same number this does.
  static constexpr uint32_t minSurface() { return kMinSurface; }

  // ─── CompositorHost ──────────────────────────────────────────────────────

  int registerFont(const std::string &path, uint32_t pixelSize26_6,
                   uint32_t faceIndex, uint32_t rasterFlags) override {
    // Straight to the device, which exists before any surface does — that is
    // the whole reason the renderer and the surfaces are separate objects.
    // The atlas is device-wide, so a face registered by one client is already
    // rasterised for the next, and the id means the same thing to both.
    return renderer_ ? renderer_->registerFont(path, pixelSize26_6, faceIndex,
                                               rasterFlags)
                     : -1;
  }

  int registerImage(const std::string &key, const std::string &path,
                    uint32_t maxPixelSize, canvas::ImageTurn turn,
                    uint32_t &outWidth, uint32_t &outHeight) override {
    // Straight to the device for the same reason a font is: the texture cache
    // is device-wide, so an asset one client names is already resident for the
    // next, and the id means the same thing to both.
    return renderer_ ? renderer_->registerImage(key, path, maxPixelSize, turn,
                                                outWidth, outHeight)
                     : -1;
  }

  int registerImageData(const std::string &key, const uint8_t *bytes,
                        size_t byteCount, uint32_t maxPixelSize,
                        uint32_t &outWidth, uint32_t &outHeight) override {
    return renderer_ ? renderer_->registerImageData(key, bytes, byteCount,
                                                    maxPixelSize, outWidth,
                                                    outHeight)
                     : -1;
  }

  int reviveImage(const std::string &key, uint32_t &outWidth,
                  uint32_t &outHeight) override {
    return renderer_ ? renderer_->reviveImage(key, outWidth, outHeight) : 0;
  }

  int uploadImage(const std::string &key, const canvas::DecodedImage &decoded,
                  uint32_t &outWidth, uint32_t &outHeight) override {
    return renderer_ ? renderer_->uploadImage(key, decoded, outWidth, outHeight)
                     : -1;
  }

  void releaseImage(const std::string &key) override {
    if (renderer_) renderer_->releaseImage(key);
  }

  void discardImage(const std::string &key) override {
    if (renderer_) renderer_->discardImage(key);
  }

  void videoTarget(std::string &renderNode,
                   std::vector<uint64_t> &modifiers) override {
    if (renderer_) renderer_->videoTarget(renderNode, modifiers);
  }

  uint32_t attachVideoBuffer(int fd, uint32_t width, uint32_t height,
                             uint32_t fourcc, uint64_t modifier,
                             uint32_t offset, uint32_t stride) override {
    if (!renderer_) {
      close(fd);
      return 0;
    }
    canvas::DmabufImport src{};
    src.width = width;
    src.height = height;
    src.drmFormat = fourcc;
    src.modifier = modifier;
    src.planeCount = 1;
    src.fd[0] = fd;
    src.offset[0] = offset;
    src.stride[0] = stride;
    return renderer_->attachVideoBuffer(src);
  }

  int showVideoBuffer(uint32_t handle, uint32_t &outWidth,
                      uint32_t &outHeight) override {
    return renderer_ ? renderer_->showVideoBuffer(handle, outWidth, outHeight)
                     : -1;
  }

  void detachVideoBuffer(uint32_t handle) override {
    if (renderer_) renderer_->detachVideoBuffer(handle);
  }

  /// Files released over a surface, waiting for the client to ask.
  ///
  /// A queue rather than a slot, so two quick drops are two drops, and bounded
  /// so a client that never collects cannot grow the compositor. Cleared with
  /// the surface: paths meant for a window that has gone are not for whatever
  /// opens next.
  void queueDrop(uint32_t surfaceId, std::vector<std::string> paths) {
    if (paths.empty()) return;
    std::vector<std::string> &waiting = drops_[surfaceId];
    if (waiting.size() >= kMaxQueuedDrops) return;
    waiting.insert(waiting.end(), std::make_move_iterator(paths.begin()),
                   std::make_move_iterator(paths.end()));
  }

  std::vector<std::string> takeDroppedPaths(uint32_t surfaceId) override {
    auto it = drops_.find(surfaceId);
    if (it == drops_.end()) return {};
    std::vector<std::string> out = std::move(it->second);
    drops_.erase(it);
    return out;
  }

  /// Whether the texture cache may hold released images on spec.
  /// `Server::syncImageSpeculation` decides; this only forwards.
  void setImageSpeculation(bool allowed) {
    if (renderer_) renderer_->setImageSpeculation(allowed);
  }

  /// Periodic VRAM dump under `LAVA_VRAM_STATS`. Called once per output frame;
  /// the interval and the decision to print at all live in canvas.
  void reportVramIfDue() {
    if (renderer_) renderer_->reportVramIfDue();
  }

  /// The GPU report, with every canvas window named.
  ///
  /// Naming is the whole value added here. One window on screen is up to four
  /// canvas windows — the contents, the title bar, the drop shadow and the
  /// frost under it — and they are wildly different sizes: a frost surface is
  /// output-sized where the contents are window-sized. A report that said
  /// "window 7: 128 MiB" would send the reader looking for a client that owns
  /// none of it.
  canvas::GpuReport gpuReport() override {
    canvas::GpuReport report;
    if (renderer_ == nullptr) return report;
    report = renderer_->gpuReport();

    std::unordered_map<uint32_t, std::string> names;
    const auto name = [&](const std::unique_ptr<lava::CanvasSurface> &surface,
                          const ClientSurface &owner, const char *role) {
      if (!surface) return;
      std::string label = owner.title.empty() ? owner.appId : owner.title;
      if (label.empty()) label = "surface " + std::to_string(owner.id);
      names[surface->canvasWindowId()] =
        label + " (" + role + ", surface " + std::to_string(owner.id) + ")";
    };
    for (const auto &surface : surfaces_) {
      name(surface->canvas, *surface, "contents");
      name(surface->bar, *surface, "title bar");
      for (const auto &plate : surface->frostPlates) {
        name(plate.canvas, *surface, "backdrop frost");
      }
    }
    // One tile serves every window, so it is named after the shape it holds
    // rather than after any of them.
    for (const auto &tile : shadowTiles_) {
      if (!tile.surface) continue;
      names[tile.surface->canvasWindowId()] =
        "drop shadow tile (radius " +
        std::to_string(static_cast<int>(tile.radius)) + ", shared)";
    }
    for (canvas::GpuWindowReport &window : report.windows) {
      if (auto found = names.find(window.id); found != names.end()) {
        window.title = found->second;
      }
    }
    return report;
  }

  /// Writes the atlas pages to `dir` as PNGs, filling in their paths.
  size_t dumpAtlases(const std::string &dir, canvas::GpuReport &report) {
    return renderer_ ? renderer_->dumpAtlases(dir, report) : 0;
  }

  std::vector<std::string> dumpAtlasImages(const std::string &directory,
                                           std::string &outError) override {
    if (renderer_ == nullptr) {
      outError = "this compositor has no canvas device";
      return {};
    }
    // The report is what says which pages exist; dumping fills in where each
    // one went. Built here rather than taken from the caller so a dump cannot
    // be asked to write pages that have since been replaced by a growth.
    canvas::GpuReport report = gpuReport();
    if (report.atlases.empty()) return {};  // nothing to write is not an error
    const size_t written = dumpAtlases(directory, report);
    std::vector<std::string> paths;
    for (const canvas::GpuAtlasPage &page : report.atlases) {
      if (!page.pngPath.empty()) paths.push_back(page.pngPath);
    }
    if (written == 0) {
      outError = "no page could be read back or written";
    }
    return paths;
  }

  uint32_t createSurface(const std::string &arenaId, uint32_t width,
                         uint32_t height, const std::string &title,
                         bool decorated, const std::string &appId,
                         bool dialog, uint32_t parentId, bool alwaysOnTop,
                         bool fixedFrame) override {
    if (workspaces_ == nullptr) return 0;
    // On whichever workspace is current, because that is where the user was
    // when they asked for it.
    const uint32_t id = openSurface(arenaId, width, height, title,
                                    workspaces_->currentTree(),
                                    workspaces_->current, decorated);
    if (ClientSurface *opened = find(id)) {
      opened->appId = appId;
      // The desktop's own momentary overlays go above the windows the user
      // pinned. Decided here, from the compositor's own list of what those
      // are, rather than asked for: a client that could choose to outrank
      // "always on top" would make the setting a suggestion.
      if (isTransientApp(appId)) {
        opened->rank = ClientSurface::StackRank::Overlay;
      } else if (alwaysOnTop) {
        // Pinned, the rank the user's own "Always on Top" gives — so the
        // menu's checkmark tells the truth and the user can take it back.
        // Stacked by the focus below, which raises and re-ranks.
        opened->rank = ClientSurface::StackRank::Pinned;
      }
      opened->fixedFrame = fixedFrame;
      // A new overlay must not reuse posters from the last Alt+Tab.
      if (appId == kSwitcherAppId) invalidatePosters();
      // Before placement, which is what reads it: a dialog neither takes its
      // application's remembered frame nor, on closing, leaves its own.
      if (dialog) {
        opened->transient = true;
        opened->parentId = find(parentId) != nullptr ? parentId : 0;
      }
      applyInitialPlacement(*opened);
    }
    // A window that opens is the window the user is now looking at, and it
    // should not need a click to become so. It matters more than it used to:
    // focus is what a panel's global menu follows, so a window that opened
    // unfocused would show its title bar as active — it is on top — while the
    // menu on the panel still belonged to whatever was there before.
    if (id != 0 && server_ != nullptr) {
      if (ClientSurface *surface = find(id)) server_->focusSurface(*surface);
    }
    // Now that it has its identity and its focus: one announcement describing
    // the window as it actually is.
    announceWindows();
    return id;
  }

  /// See `CreatePopupSurface`. A window that hangs off an icon: no frame,
  /// no focus, and a press that misses it is the close.
  uint32_t createPopupSurface(const std::string &arenaId, uint32_t width,
                              uint32_t height, const std::string &title,
                              uint32_t parentId, int32_t anchorX,
                              int32_t anchorY, uint32_t anchorW,
                              uint32_t anchorH) override {
    if (workspaces_ == nullptr || workspaces_->menus == nullptr) return 0;
    ClientSurface *parent = find(parentId);
    if (parent == nullptr) return 0;
    // The menus tree, above the panels: a popup under the panel's own
    // transparent surface would be drawn and then covered by it, and a
    // click on the slider would land on the panel.
    const uint32_t id = openSurface(arenaId, width, height, title,
                                    workspaces_->menus, 0, false);
    if (id == 0) return 0;
    ClientSurface *opened = find(id);
    if (opened == nullptr) return 0;
    opened->appId = parent->appId;
    opened->menu = true;
    opened->popup = true;
    opened->parentId = parentId;
    opened->popupAnchorX = anchorX;
    opened->popupAnchorY = anchorY;
    opened->popupAnchorW = anchorW;
    opened->popupAnchorH = anchorH;
    placePopup(*opened, *parent, anchorX, anchorY, anchorW, anchorH);
    wlr_log(WLR_INFO, "popup: surface %u '%s' of %u at %d,%d %ux%u", id,
            title.c_str(), parentId, opened->x, opened->y, opened->width,
            opened->height);
    return id;
  }

  /// See `ResizePopup`. The new size, then the same placement as at open:
  /// a card that grows past the bottom of the work area flips above its
  /// anchor rather than hanging off the screen.
  void resizePopup(uint32_t id, uint32_t width, uint32_t height) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr || !surface->popup) return;
    const ClientSurface *parent = find(surface->parentId);
    if (parent == nullptr) return;
    // The work area caps it, as it does a menu: a card taller than the
    // screen scrolls inside the height it was given.
    const WorkArea area = workAreaAt(parent->x + surface->popupAnchorX,
                                     parent->y + surface->popupAnchorY);
    if (area.height > 0 && height > area.height) height = area.height;
    if (width == surface->width && height == surface->height) return;
    resizeSurface(*surface, width, height);
    placePopup(*surface, *parent, surface->popupAnchorX, surface->popupAnchorY,
               surface->popupAnchorW, surface->popupAnchorH);
    wlr_log(WLR_DEBUG, "popup: surface %u now %ux%u at %d,%d", id,
            surface->width, surface->height, surface->x, surface->y);
  }

  /// Just below the anchor, which is a rectangle in the parent's own
  /// coordinates. Off the right edge, the popup's right lines up with the
  /// anchor's — a speaker at the end of the panel — and off the bottom it
  /// flips above the anchor instead of sliding up over the icon.
  void placePopup(ClientSurface &surface, const ClientSurface &parent,
                  int32_t anchorX, int32_t anchorY, uint32_t anchorW,
                  uint32_t anchorH) {
    // `LavaApp.SurfaceAnchor.leftOf` builds a pane beside a popup out of
    // this rule — below the anchor by kGap, left-aligned unless that runs
    // off the right. Change one, change the other.
    constexpr int kGap = 6;
    const int w = static_cast<int>(surface.width);
    const int h = static_cast<int>(surface.height);
    int x = parent.x + anchorX;
    int y = parent.y + anchorY + static_cast<int>(anchorH) + kGap;
    const WorkArea area = workAreaAt(parent.x + anchorX, parent.y + anchorY);
    const int right = area.x + static_cast<int>(area.width);
    const int bottom = area.y + static_cast<int>(area.height);
    if (x + w > right) {
      x = parent.x + anchorX + static_cast<int>(anchorW) - w;
    }
    if (y + h > bottom) {
      y = parent.y + anchorY - h - kGap;
    }
    x = std::max(area.x, std::min(x, std::max(area.x, right - w)));
    y = std::max(area.y, std::min(y, std::max(area.y, bottom - h)));
    moveSurface(surface, x, y);
  }

  /// A press landed at `lx, ly`. Every popup it missed is closed. True
  /// when the press missed all of them, which is the caller's cue to
  /// swallow it — delivering it as well would both dismiss the popup and
  /// activate whatever was underneath.
  ///
  /// A press inside one popup still dismisses the others, and is not
  /// swallowed: that popup is what the press was for — except the popups it
  /// hangs off. A pane opened beside a popup (the network window's list of
  /// networks) has that popup as its parent, and choosing in the pane is
  /// not leaving the window it came from.
  bool dismissPopups(double lx, double ly) {
    std::vector<uint32_t> keep;
    for (const auto &s : surfaces_) {
      if (!s->popup || !visible(*s)) continue;
      double sx = 0, sy = 0;
      if (!s->hit(lx, ly, sx, sy)) continue;
      for (const ClientSurface *walk = s.get(); walk != nullptr && walk->popup;
           walk = find(walk->parentId)) {
        keep.push_back(walk->id);
      }
    }
    const bool inside = !keep.empty();
    std::vector<uint32_t> close;
    for (const auto &s : surfaces_) {
      if (!s->popup || !visible(*s)) continue;
      if (std::find(keep.begin(), keep.end(), s->id) == keep.end()) close.push_back(s->id);
    }
    if (close.empty()) return false;
    for (uint32_t id : close) destroySurface(id);
    return !inside;
  }

  /// Frames a Wayland window: a title bar, a place in the stack, a workspace.
  ///
  /// Everything an ordinary application gets from this compositor comes from
  /// here. Without it a toplevel sits at the scene origin forever, because a
  /// Wayland client cannot place its own window and nothing else would.
  uint32_t adoptWindow(FramedWindow *window, const std::string &title,
                       uint32_t width, uint32_t height,
                       const std::string &appId, bool decorated = true,
                       bool transient = false, uint32_t parentId = 0);

  /// Where this window should sit, now that we know its `app_id`.
  ///
  /// A remembered frame (position, size, maximized) is restored for an
  /// ordinary window; a first launch is centred on the primary work area.
  /// Dialogs and tool windows keep the size they asked for, centred on
  /// their parent, and do not inherit its saved maximized state — being a
  /// child is what marks them, not sharing an `app_id` with something
  /// already on screen. Overlays (launcher, switcher) and panels are left
  /// alone.
  void applyInitialPlacement(ClientSurface &surface);

  /// Records the floating rectangle (and whether it was maximized) in
  /// memory. The file is flushed on a timer and at shutdown. Dialogs
  /// are skipped — they share the parent's identity and must not
  /// overwrite it.
  void rememberPlacement(const ClientSurface &surface);

  /// Size a Wayland toplevel should be configured to on its first commit,
  /// before it has a frame. `width`/`height` stay 0 when there is nothing
  /// to say — the client then picks its own default.
  bool hintToplevelConfigure(const std::string &appId, uint32_t &width,
                             uint32_t &height, bool &maximized,
                             bool transient = false) const;

  /// Whether a live window other than `except` owns this application's
  /// remembered frame.
  ///
  /// The frame is one slot per `app_id` and there is no way to tell an
  /// application's main window from the second one it opens — both are
  /// parentless and share the identity. So the slot is owned rather than
  /// consulted: the first ordinary window of an application takes it, and
  /// while that window lives no other window of the same name reads or
  /// writes it. Double Commander's copy-progress window is the second
  /// window, and this is what stops it opening at the file manager's size.
  bool placementHeld(const std::string &appId, uint32_t except = 0) const;
  /// Make this window its application's frame owner.
  void takePlacement(ClientSurface &surface);
  /// Give the frame up, and hand it to a window refused it moments ago —
  /// which is the toolkit re-creating this very window. See
  /// `kPlacementGrace`.
  void releasePlacement(ClientSurface &surface);
  /// Take the frame for a window that named itself after it was placed.
  ///
  /// Ownership is decided at placement, and a window with no `app_id` yet
  /// cannot own anything. Without this a toolkit that names itself late
  /// would be placed, run, close, and never write its frame back — the
  /// window would stop being remembered at all. Nothing moves: the window
  /// keeps where it was put, it only gains the right to record it.
  void claimPlacement(ClientSurface &surface);

  /// Topmost live window on `workspace` that can take the keyboard.
  ClientSurface *frontOnWorkspace(uint32_t workspace);

  /// Late parent / window-type. Recomputed rather than only set: a
  /// client that drops `WM_TRANSIENT_FOR`, or a tool window that turns
  /// into an ordinary one, earns its slot in window memory back.
  void setTransient(ClientSurface &surface, bool transient,
                    uint32_t parentId);

  /// A Wayland client committed at a new size.
  ///
  /// The frame follows the window rather than the other way round: a resize is
  /// a request, and the client is the authority on what it settled at.
  void toplevelResized(ClientSurface &surface, uint32_t width,
                       uint32_t height) {
    // Fullscreen already asked for the output size. A client that answers
    // with something else is still fullscreen — shrinking the frame would
    // show the desktop around a game that thought it owned the screen.
    if (surface.fullscreen) return;
    if (width == surface.width && height == surface.height) return;
    surface.width = width;
    surface.height = height;
    if (surface.bar &&
        surface.bar->resize(width, lava::Decoration::kHeight)) {
      show_surface(surface.barNode, *surface.bar);
    }
    drawBar(surface);
    // The client settled at a different size than we asked — a terminal
    // rounding to cells, or CSD chrome the geometry box does not include.
    // The dock's overlap answer follows the committed rectangle.
    if (control_ != nullptr) control_->postPanelAreas();
  }

  void setTitle(ClientSurface &surface, const std::string &title) {
    if (surface.title == title) return;
    surface.title = title;
    drawBar(surface);
    // A panel showing the active window's name is showing this string, and a
    // window that renames itself while focused — a browser changing tabs — is
    // the ordinary case rather than an odd one.
    if (control_ != nullptr && surface.id == focused_) {
      postActive(surface);
    }
    announceWindows();
  }

  /// Brings a window to the front of its workspace, frame and all — and its
  /// dialogs back over the top of it.
  ///
  /// The bar after the contents, or focusing a window would raise its own
  /// title bar out from under it — they are siblings in one tree, and "on top"
  /// is decided by order alone.
  ///
  /// The dialogs matter for one case in particular: a modal file chooser is
  /// holding its application's input, and a raise that buried it would leave
  /// the application on screen, focused, and ignoring every key and click —
  /// which reads as a hang rather than as a dialog waiting somewhere behind.
  /// So the child follows the parent up instead of the parent passing it.
  void raise(ClientSurface &surface) {
    // A panel is already above everything by its own tree, and a menu is
    // above the panels by its own — neither has a place in this ordering.
    if (surface.furniture()) return;
    raiseNodes(surface);
    bringToFront(surface);
    // After the parent, so they land over it, and breadth-first, so a
    // dialog's own dialog lands over the dialog.
    for (uint32_t id : descendantsOf(surface)) {
      ClientSurface *child = find(id);
      if (child == nullptr) continue;
      // A minimized modal is the frozen-application trap with an extra step:
      // the dialog still holds its parent's input, and now there is nothing on
      // screen to say so — raising the parent would put a window in front of
      // the user that ignores every key. So a modal comes back out with the
      // window it blocks.
      //
      // Only a modal one. A dialog the user deliberately put away is theirs to
      // leave away, and un-minimizing it on every raise of the parent would
      // make it impossible to keep it there.
      if (child->minimized && child->isModal()) setMinimized(*child, false);
      raiseNodes(*child);
      bringToFront(*child);
    }
    // Whatever the user pinned goes back over the top of it. Last, so it
    // wins over the raise that has just happened — which is the whole
    // meaning of the flag.
    restackRanked();
    syncShellForFullscreen();
  }

  /// Every window whose parent chain reaches `surface`, breadth-first.
  ///
  /// Ids rather than pointers because the caller reorders `surfaces_` as it
  /// walks the result, which would leave held pointers pointing into a list
  /// that has moved beneath them.
  ///
  /// A window already collected is never collected twice, which is also what
  /// makes a cycle terminate. xdg-shell rejects a parent loop as a protocol
  /// error, but nothing rejects one described across shells — an X11 window
  /// whose `WM_TRANSIENT_FOR` names a window that is transient for it — and
  /// an unguarded walk of that hangs the compositor rather than misdrawing.
  std::vector<uint32_t> descendantsOf(const ClientSurface &surface) const {
    std::vector<uint32_t> found;
    for (size_t head = 0;; ++head) {
      const uint32_t parent = head == 0 ? surface.id : found[head - 1];
      for (const auto &s : surfaces_) {
        // Furniture is stacked by its own tree and has no place here, and
        // `surface` itself is skipped so a window naming itself as its own
        // parent cannot be raised above the raise it is the subject of.
        if (s->parentId != parent || s->id == surface.id) continue;
        if (s->furniture()) continue;
        if (std::find(found.begin(), found.end(), s->id) != found.end()) {
          continue;
        }
        found.push_back(s->id);
      }
      if (head >= found.size()) break;
    }
    return found;
  }

  /// The dialog holding `surface`'s input, or null if nothing is.
  ///
  /// The deepest one, when a dialog has raised a dialog of its own: that is the
  /// one the user can actually type into, and the one in between is as blocked
  /// as the window at the bottom. `descendantsOf` is breadth-first, so the last
  /// modal it yields is the deepest — two modal siblings on one parent is
  /// already a client contradicting itself, and either answer is as good.
  ClientSurface *modalDescendantOf(const ClientSurface &surface) {
    ClientSurface *found = nullptr;
    for (uint32_t id : descendantsOf(surface)) {
      ClientSurface *child = find(id);
      if (child != nullptr && child->isModal()) found = child;
    }
    return found;
  }

  /// `surface` and every window that has to be put away with it.
  ///
  /// A modal dialog and the window it blocks are one task, and minimizing
  /// either end of that without the other leaves the desktop in a state the
  /// user cannot act on: the dialog alone belongs to a window nobody can see,
  /// and the parent alone sits on screen, focused, refusing every key. So both
  /// ends travel together — downwards to modal dialogs at any depth, upwards
  /// for as long as what we are standing on is itself modal.
  ///
  /// Modal links only. A tool palette or a non-blocking dialog is a window in
  /// its own right and the user may leave it wherever they like.
  std::vector<uint32_t> modalGroupOf(ClientSurface &surface) {
    std::vector<uint32_t> group{surface.id};
    for (uint32_t id : descendantsOf(surface)) {
      ClientSurface *child = find(id);
      if (child != nullptr && child->isModal()) group.push_back(id);
    }
    // Stopping on a member already collected is what bounds this: a parent
    // link that comes back around ends the walk instead of continuing it.
    for (ClientSurface *walk = &surface; walk != nullptr && walk->isModal();) {
      ClientSurface *parent = find(walk->parentId);
      if (parent == nullptr ||
          std::find(group.begin(), group.end(), parent->id) != group.end()) {
        break;
      }
      group.push_back(parent->id);
      walk = parent;
    }
    return group;
  }

  /// The scene half of a raise: this window's nodes to the top of their tree.
  ///
  /// Split out because `restackRank` needs exactly this and not the
  /// rest of `raise` — going back through `raise` would recurse into the
  /// restack it was called from.
  void raiseNodes(ClientSurface &surface) {
    if (surface.isForeign()) {
      wlr_scene_node_raise_to_top(surface.window->contentNode());
    } else if (surface.node != nullptr) {
      wlr_scene_node_raise_to_top(&surface.node->node);
    }
    // The bar after the contents, or focusing a window would raise its own
    // title bar out from under it — they are siblings in one tree, and "on
    // top" is decided by order alone.
    if (surface.barNode != nullptr) {
      wlr_scene_node_raise_to_top(&surface.barNode->node);
    }
    // The window went up; its shadow has to follow it rather than stay where
    // the old stacking left it, which would be behind whatever this window was
    // just raised over.
    placeShadow(surface);
    placeBackdrop(surface);
    scheduleBackdropRefresh();
  }

  /// The list half: front of the list is front of the stack, and the two must
  /// not disagree — the hit tests walk this list and would otherwise answer
  /// with a window that is visibly behind another.
  void bringToFront(ClientSurface &surface) {
    for (auto it = surfaces_.begin(); it != surfaces_.end(); ++it) {
      if (it->get() != &surface) continue;
      auto owned = std::move(*it);
      surfaces_.erase(it);
      surfaces_.push_front(std::move(owned));
      break;
    }
  }

  /// Puts the ranked windows back over everything, keeping their order within
  /// each rank.
  ///
  /// Run after every raise, because a raise is `raise_to_top` on one window
  /// and knows nothing about ranks. A desktop has one or two of these and
  /// usually none, so the usual cost is the walk that finds nothing.
  ///
  /// Lowest rank first, so the higher one is raised over it: the launcher
  /// opening in front of a pinned window is the whole reason there are two.
  void restackRanked() {
    restackRank(ClientSurface::StackRank::Pinned);
    restackRank(ClientSurface::StackRank::Overlay);
  }

  /// Ids rather than pointers, and bottom-most first: `bringToFront` reorders
  /// the list being walked, and raising them in list order would invert them.
  void restackRank(ClientSurface::StackRank rank) {
    std::vector<uint32_t> ranked;
    for (const auto &surface : surfaces_) {
      if (surface->rank == rank && !surface->furniture()) {
        ranked.push_back(surface->id);
      }
    }
    if (ranked.empty()) return;
    for (auto it = ranked.rbegin(); it != ranked.rend(); ++it) {
      if (ClientSurface *surface = find(*it)) {
        raiseNodes(*surface);
        bringToFront(*surface);
      }
    }
  }

  /// Pins a window above the rest of its workspace, or stops.
  ///
  /// Unpinning moves nothing. The window is simply no longer put back over
  /// whatever is raised next — dropping it down the stack here would be a
  /// second change nobody asked for, and the user can still see where they
  /// left it.
  void setAlwaysOnTop(ClientSurface &surface, bool onTop) {
    if (surface.furniture()) return;
    // An overlay is above the pinned windows already and nothing offers to
    // change that: the launcher has no title bar to right-click and is gone
    // before anyone could.
    if (surface.rank == ClientSurface::StackRank::Overlay) return;
    const ClientSurface::StackRank want =
        onTop ? ClientSurface::StackRank::Pinned
              : ClientSurface::StackRank::Normal;
    if (surface.rank == want) return;
    surface.rank = want;
    if (onTop) {
      raiseNodes(surface);
      bringToFront(surface);
    }
    restackRanked();
    syncShellForFullscreen();
    // The panel's Window menu draws a checkmark from this, and the change can
    // come from the title bar's menu as well as from that one.
    if (surface.id == focused_) postActive(surface);
  }

  /// Puts both of a window's nodes where its frame origin says they go.
  void place(ClientSurface &surface) {
    if (surface.barNode != nullptr) {
      wlr_scene_node_set_position(&surface.barNode->node, surface.x, surface.y);
    }
    if (surface.isForeign()) {
      wlr_scene_node_set_position(surface.window->contentNode(), surface.x,
                                  surface.contentY());
      surface.window->placed(surface.x, surface.contentY(), surface.width,
                             surface.height);
    } else if (surface.node != nullptr) {
      wlr_scene_node_set_position(&surface.node->node, surface.x,
                                  surface.contentY());
    }
    // Every move comes through here, and a move can cross onto a screen with
    // another scale.
    syncScale(surface);
  }

  /// Moves a window. Every node, because a frame, its content and the shadow
  /// under them are one window and only ever move together.
  void moveSurface(ClientSurface &surface, int x, int y) {
    const wlr_box was = paintedBounds(surface);
    surface.x = x;
    surface.y = y;
    place(surface);
    placeShadow(surface);
    placeBackdrop(surface);
    noteMoved(surface, was);
    // Geometry, which the window list does not carry — a dock that hides a strip
    // itself when something is in the way learns about it here and nowhere
    // else. Cheap when nobody has asked: see `postPanelAreas`.
    if (control_ != nullptr && !surface.panel) control_->postPanelAreas();
  }

  /// Fills the work area, or goes back to where the window came from.
  ///
  /// The previous frame is remembered rather than recomputed, so restoring
  /// puts a window back exactly where the user left it.
  void setMaximized(ClientSurface &surface, bool maximized) {
    if (surface.maximized == maximized) {
      // X11 still wants the property ack, the same as a no-op fullscreen.
      if (surface.isForeign()) surface.window->setMaximized(maximized);
      return;
    }
    // Fullscreen already owns the rectangle. Remember maximize for when
    // it ends, but do not pull a game off the output to fill the work area.
    if (surface.fullscreen) {
      surface.maximized = maximized;
      if (surface.isForeign()) surface.window->setMaximized(maximized);
      tellClientWindowState(surface);
      rememberPlacement(surface);
      return;
    }
    if (!maximized) {
      // Flag first: `showsBar` / `contentY` / `fillWorkArea` / rounding
      // all read it.
      surface.maximized = false;
      syncBar(surface);
      applyCorners(surface);
      const uint32_t wasW = surface.width;
      const uint32_t wasH = surface.height;
      moveSurface(surface, surface.restoreX, surface.restoreY);
      resizeSurface(surface, surface.restoreW, surface.restoreH);
      evictOntoLayout(surface);
      // Same rectangle as before: resize is a no-op, so the mask
      // change has to be drawn here or the window stays square.
      if (surface.width == wasW && surface.height == wasH) {
        restyleFrame(surface);
      }
      if (surface.isForeign()) surface.window->setMaximized(false);
      tellClientWindowState(surface);
      rememberPlacement(surface);
      wlr_log(WLR_INFO, "window %u: unmaximized", surface.id);
      return;
    }
    if (outputWidth_ == 0 || outputHeight_ == 0) return;
    surface.restoreX = surface.x;
    surface.restoreY = surface.y;
    surface.restoreW = surface.width;
    surface.restoreH = surface.height;
    surface.maximized = true;
    syncBar(surface);
    applyCorners(surface);
    const uint32_t wasW = surface.width;
    const uint32_t wasH = surface.height;
    fillWorkArea(surface);
    if (surface.width == wasW && surface.height == wasH) {
      restyleFrame(surface);
    }
    if (surface.isForeign()) surface.window->setMaximized(true);
    tellClientWindowState(surface);
    rememberPlacement(surface);
    wlr_log(WLR_INFO, "window %u: maximized", surface.id);
  }

  /// Covers the output, or goes back to maximize / the floating rectangle.
  ///
  /// The output, not the work area: fullscreen is what a game asked for when
  /// it said 1920×1080, and leaving the panel on top of it is how that
  /// request used to become a movable window of that size.
  void setFullscreen(ClientSurface &surface, bool fullscreen) {
    // A menu holds the keyboard focus while it is up (see `showMenu`), so the
    // fullscreen binding would otherwise land on the menu rather than on the
    // window it is about.
    if (surface.furniture()) return;
    if (surface.fullscreen == fullscreen) {
      // Protocol still wants an ack even when nothing moved.
      if (surface.isForeign()) surface.window->setFullscreen(fullscreen);
      return;
    }
    if (fullscreen) {
      if (outputWidth_ == 0 || outputHeight_ == 0) return;
      if (surface.minimized) setMinimized(surface, false);
      // Maximize already saved the floating rectangle. Overwriting it here
      // with the work-area size would restore a "maximized" window to
      // maximized instead of to where the user left it.
      if (!surface.maximized) {
        surface.restoreX = surface.x;
        surface.restoreY = surface.y;
        surface.restoreW = surface.width;
        surface.restoreH = surface.height;
      }
      surface.fullscreen = true;
      syncBar(surface);
      applyCorners(surface);
      const uint32_t wasW = surface.width;
      const uint32_t wasH = surface.height;
      fillOutput(surface);
      if (surface.width == wasW && surface.height == wasH) {
        restyleFrame(surface);
      }
      raise(surface);
      if (surface.isForeign()) surface.window->setFullscreen(true);
      tellClientWindowState(surface);
      wlr_log(WLR_INFO, "window %u: fullscreen", surface.id);
      return;
    }
    surface.fullscreen = false;
    syncBar(surface);
    applyCorners(surface);
    const uint32_t wasW = surface.width;
    const uint32_t wasH = surface.height;
    if (surface.maximized) {
      fillWorkArea(surface);
    } else {
      moveSurface(surface, surface.restoreX, surface.restoreY);
      resizeSurface(surface, surface.restoreW, surface.restoreH);
    }
    if (surface.width == wasW && surface.height == wasH) {
      restyleFrame(surface);
    }
    if (surface.isForeign()) surface.window->setFullscreen(false);
    tellClientWindowState(surface);
    syncShellForFullscreen();
    wlr_log(WLR_INFO, "window %u: left fullscreen", surface.id);
  }

  /// Corners and shadow for the current flags, then a redraw.
  ///
  /// Used when maximize flips but the rectangle does not: `resizeSurface`
  /// is a no-op in that case, and a flush window still has to become
  /// square (and drop its shadow) or a restored one round again.
  void restyleFrame(ClientSurface &surface) {
    applyCorners(surface);
    applyShadow(surface);
    if (surface.canvas && surface.canvas->redraw()) damage(surface);
  }

  /// A Lava client that draws its own chrome has to hide that strip when
  /// we would have dropped a title bar — including maximize from a key
  /// the client never saw. Resize already says the new size; this says
  /// why. Foreign windows have no Lava input stream.
  void tellClientWindowState(const ClientSurface &surface) {
    if (control_ == nullptr || !surface.canvas) return;
    // Both states drop the chrome; the client only needs to know whether
    // its title strip should be showing. A bitmask would be the next
    // verb, and nothing here has asked for one yet.
    control_->postInput(
        surface.id,
        static_cast<uint32_t>(canvas::InputEventKind::windowState), 0.f, 0.f,
        (surface.maximized || surface.fullscreen) ? 1 : 0, 0);
  }

  /// Title bar on screen only when the window is decorated *and* not
  /// maximized — and only when the window itself is showing. One place so the
  /// flags cannot disagree about whether the strip is visible.
  void syncBar(ClientSurface &surface) {
    if (surface.barNode == nullptr) return;
    wlr_scene_node_set_enabled(&surface.barNode->node,
                               surface.showsBar() && frameShown(surface));
  }

  /// Spreads a window over everything a panel has not claimed.
  ///
  /// The work area of the *window's* output, not the primary and not the
  /// layout union: maximizing a window on the laptop must not jump it to
  /// the external monitor just because that is where the panel lives.
  void fillWorkArea(ClientSurface &surface) {
    const WorkArea area = workAreaAt(surfaceCenterX(surface),
                                     surfaceCenterY(surface));
    moveSurface(surface, area.x, area.y);
    // The frame comes out of the height, and a window with no frame keeps all
    // of it — which is most of what an app gives up its title bar for.
    const uint32_t frame =
        surface.showsBar() ? static_cast<uint32_t>(lava::Decoration::kHeight)
                           : 0;
    resizeSurface(surface, area.width,
                  area.height > frame ? area.height - frame : area.height);
  }

  /// Spreads a window over its output, panel and all.
  void fillOutput(ClientSurface &surface) {
    int x = primaryX_;
    int y = primaryY_;
    uint32_t w = primaryWidth_;
    uint32_t h = primaryHeight_;
    outputBoxAt(surfaceCenterX(surface), surfaceCenterY(surface), x, y, w, h);
    moveSurface(surface, x, y);
    resizeSurface(surface, w, h);
  }

  /// Whether a fullscreen window on the current workspace owns `panel`'s
  /// output.
  ///
  /// Any such window on that output, not only the focused one: a game that is
  /// still fullscreen underneath a raised terminal is still a game that should
  /// not have a panel painted across it. A fullscreen window on *another*
  /// monitor leaves this panel alone.
  bool fullscreenCoversPanel(const ClientSurface &panel) const {
    wlr_output *panelOut = surfaceOutput(panel);
    for (const auto &s : surfaces_) {
      // `frameShown` rather than `!minimized`: a window that has not been
      // revealed yet covers nothing, and taking the panel down for one that
      // opens fullscreen would blank the strip before there was anything
      // over it.
      if (s->panel || !frameShown(*s) || !coversItsOutput(*s)) continue;
      if (workspaces_ != nullptr && s->workspace != workspaces_->current) {
        continue;
      }
      wlr_output *winOut = surfaceOutput(*s);
      if (panelOut != nullptr && winOut != nullptr && panelOut != winOut) {
        continue;
      }
      return true;
    }
    return false;
  }

  /// Hides each panel whose output is owned by a fullscreen window.
  ///
  /// Panels live in a tree created after the workspaces, so they draw on
  /// top of every window. Disabling their nodes is what makes fullscreen
  /// actually cover the screen rather than sit under the panel.
  ///
  /// The frost plates too: they are the panel's node's siblings, not its
  /// children, so a panel that frosts left a blurred strip of the desktop
  /// over the game when only its node went.
  void syncShellForFullscreen() {
    bool returned = false;
    for (auto &s : surfaces_) {
      if (!s->panel || s->node == nullptr) continue;
      const bool hide = fullscreenCoversPanel(*s);
      const bool show = !hide && frameShown(*s);
      returned |= show && !s->node->node.enabled && !s->frostPlates.empty();
      wlr_scene_node_set_enabled(&s->node->node, show);
      for (auto &plate : s->frostPlates) {
        if (plate.node == nullptr) continue;
        wlr_scene_node_set_enabled(&plate.node->node, show && plate.ready);
      }
    }
    // Back from under a game: the plate is a picture of the desktop as it
    // was when the game took the screen.
    if (returned) scheduleBackdropRefresh();
  }

  /// How big the primary output currently is. Used to size a fullscreen
  /// configure before the window has a frame (xdg initial commit).
  void outputSize(uint32_t &width, uint32_t &height) const {
    width = primaryWidth_;
    height = primaryHeight_;
  }

  /// Where a panel of this thickness starts.
  ///
  /// Origin is the *primary* box, not the layout union and not (0,0):
  /// unplugging the leftmost monitor leaves the laptop at x=1920, and a
  /// strip at the origin would sit in the hole. Spanning the union would
  /// paint the panel across every screen.
  std::pair<int, int> panelOrigin(const ClientSurface &panel,
                                  uint32_t thickness) const {
    return {panel.edge == kPanelRight
                ? primaryX_ + static_cast<int>(primaryWidth_) -
                      static_cast<int>(thickness)
                : primaryX_,
            panel.edge == kPanelBottom
                ? primaryY_ + static_cast<int>(primaryHeight_) -
                      static_cast<int>(thickness)
                : primaryY_};
  }

  /// Puts a panel back on the primary output's edge, at that edge's length.
  void layoutPanel(ClientSurface &panel) {
    const bool horizontal =
        panel.edge == kPanelTop || panel.edge == kPanelBottom;
    // A panel chose only its thickness; the length is the screen's to decide.
    const uint32_t thickness = horizontal ? panel.height : panel.width;
    resizeSurface(panel, horizontal ? primaryWidth_ : thickness,
                  horizontal ? thickness : primaryHeight_);
    const auto [x, y] = panelOrigin(panel, thickness);
    moveSurface(panel, x, y);
  }

  /// Puts the scene where the panel's new thickness says, now that the client
  /// has drawn a frame for it. The other half of `setPanelThickness`.
  void commitPanelGeometry(ClientSurface &panel) {
    panel.pendingPanelGeometry = false;
    // Before the move, which places the plates from these.
    if (panel.heldFrost) {
      auto held = std::move(*panel.heldFrost);
      panel.heldFrost.reset();
      applyBackdrop(panel, std::move(held));
    }
    if (!panel.canvas) return;
    panel.width = panel.canvas->width();
    panel.height = panel.canvas->height();
    const bool horizontal =
        panel.edge == kPanelTop || panel.edge == kPanelBottom;
    const auto [x, y] = panelOrigin(panel, horizontal ? panel.height
                                                      : panel.width);
    moveSurface(panel, x, y);
    // The crop follows the size, and `damage` right after this is what hands
    // the scene both at once — the new rectangle and the frame drawn for it.
    if (control_ != nullptr) control_->postPanelAreas();
  }

  /// Recomputes the layout union and the primary output's box.
  ///
  /// The union is what eviction uses — a window on the laptop is still
  /// on the desktop when the external is primary. The primary box is
  /// where the panel lives. Two monitors side by side are 1920+2560
  /// wide; unplugging the 1920 must shrink the union or a window that
  /// lived only there sits in the hole forever.
  void refreshFromLayout() {
    if (server_ == nullptr || server_->output_layout == nullptr) return;
    // Covering boxes, not wlroots' own: at a scale that does not divide the
    // mode, those end a device pixel short of the edge — see `coveringBox`.
    const wlr_box unionBox = lava::coveringUnion(server_->output_layout);
    if (unionBox.width <= 0 || unionBox.height <= 0) return;

    int px = unionBox.x;
    int py = unionBox.y;
    uint32_t pw = static_cast<uint32_t>(unionBox.width);
    uint32_t ph = static_cast<uint32_t>(unionBox.height);
    if (wlr_output *primary = resolvePrimaryOutput()) {
      const wlr_box box = lava::coveringBox(server_->output_layout, primary);
      if (box.width > 0 && box.height > 0) {
        px = box.x;
        py = box.y;
        pw = static_cast<uint32_t>(box.width);
        ph = static_cast<uint32_t>(box.height);
      }
    }
    setLayoutGeometry(unionBox.x, unionBox.y,
                      static_cast<uint32_t>(unionBox.width),
                      static_cast<uint32_t>(unionBox.height), px, py, pw, ph);
  }

  void setLayoutGeometry(int x, int y, uint32_t width, uint32_t height,
                         int primaryX, int primaryY, uint32_t primaryW,
                         uint32_t primaryH) {
    if (x == layoutX_ && y == layoutY_ && width == outputWidth_ &&
        height == outputHeight_ && primaryX == primaryX_ &&
        primaryY == primaryY_ && primaryW == primaryWidth_ &&
        primaryH == primaryHeight_) {
      return;
    }
    wlr_log(WLR_INFO,
            "layout: %ux%u at %d,%d primary %ux%u at %d,%d (was %ux%u at "
            "%d,%d primary %ux%u at %d,%d)",
            width, height, x, y, primaryW, primaryH, primaryX, primaryY,
            outputWidth_, outputHeight_, layoutX_, layoutY_, primaryWidth_,
            primaryHeight_, primaryX_, primaryY_);
    layoutX_ = x;
    layoutY_ = y;
    outputWidth_ = width;
    outputHeight_ = height;
    primaryX_ = primaryX;
    primaryY_ = primaryY;
    primaryWidth_ = primaryW;
    primaryHeight_ = primaryH;
    // Panels first: every one of them spans an edge that just changed
    // length or moved to another screen, and the work area is measured
    // from where they end up.
    for (auto &surface : surfaces_) {
      if (surface->panel) layoutPanel(*surface);
    }
    for (auto &surface : surfaces_) {
      if (surface->panel) continue;
      if (surface->fullscreen) fillOutput(*surface);
      else if (surface->maximized) fillWorkArea(*surface);
      else evictOntoLayout(*surface);
    }
    // A scale change resizes the output's box, which is how it gets here; the
    // windows on it may not have moved at all.
    for (auto &surface : surfaces_) syncScale(*surface);
    // Panels may have moved onto or off of an output with a fullscreen window.
    syncShellForFullscreen();
  }

  /// A window that lived entirely on an output that just vanished is
  /// moved onto the primary, rather than sitting in the hole.
  void evictOntoLayout(ClientSurface &surface) {
    if (surface.panel || surface.minimized) return;
    // The union, not the primary work area: a window on the laptop is
    // still on the desktop when the external is primary.
    const int x1 = surface.x + static_cast<int>(surface.width);
    const int y1 = surface.y + surface.frameHeight();
    const int ax1 = layoutX_ + static_cast<int>(outputWidth_);
    const int ay1 = layoutY_ + static_cast<int>(outputHeight_);
    if (x1 > layoutX_ && y1 > layoutY_ && surface.x < ax1 &&
        surface.y < ay1) {
      return;
    }
    const WorkArea area = workArea();
    moveSurface(surface, area.x + 32, area.y + 32);
  }

  /// Every appearance setting at once, from the config and again on reload.
  ///
  /// One call rather than four setters because they are read together and a
  /// window has to be redrawn once when any of them changes: a shadow's corner
  /// radius comes from the same number the window's own corners do, so setting
  /// them one at a time would draw an intermediate frame where the two
  /// disagreed.
  void setAppearance(float radius, float shadowBlur, float shadowOpacity,
                     float shadowOffsetY) {
    const bool same = cornerRadius_ == radius && shadowBlur_ == shadowBlur &&
                      shadowOpacity_ == shadowOpacity &&
                      shadowOffsetY_ == shadowOffsetY;
    if (same) return;
    cornerRadius_ = radius;
    shadowBlur_ = shadowBlur;
    shadowOpacity_ = shadowOpacity;
    shadowOffsetY_ = shadowOffsetY;
    // The tiles were drawn for the old numbers. Dropped before anything asks
    // for one, so the rebuild below hands every window the new shape.
    dropShadowTiles();
    for (auto &surface : surfaces_) {
      applyShadow(*surface);
      applyCorners(*surface);
      // Only the surfaces the compositor fills itself redraw from here; a
      // client's next frame carries its own content, and the mask is applied
      // to whatever that turns out to be.
      drawBar(*surface);
      if (surface->canvas && surface->canvas->redraw()) damage(*surface);
    }
  }

  /// One blurred rounded rectangle, stretched over every window that has a
  /// shadow.
  ///
  /// A shadow used to be a canvas surface the size of its window — a
  /// multisampled attachment, an exported dma-buf and a render every time the
  /// window moved — and eleven of them were what a desktop of eleven windows
  /// cost, for eleven pictures of the same thing at different sizes.
  ///
  /// It *is* the same thing. The falloff of a rounded rectangle depends only
  /// on the distance to it, so away from the corners the picture is constant
  /// along each edge and one colour in the middle: exactly the shape that
  /// nine-slices without approximating anything. What changes with the window
  /// is how far the edges are stretched, and stretching a constant is free.
  ///
  /// So the tile holds four true corners, four one-band-wide edges and a
  /// middle, and every window's shadow is nine `wlr_scene_buffer`s over it.
  /// `corner` is the part that must not stretch: the blur's reach plus the
  /// corner radius.
  struct ShadowTile {
    std::unique_ptr<lava::CanvasSurface> surface;
    /// How far the falloff reaches past the rectangle, and so how far outside
    /// its window a shadow is drawn.
    int pad = 0;
    /// Non-stretchable extent at each side: `pad + radius`.
    int corner = 0;
    /// Stretchable band between the corners, in the tile. More than one pixel
    /// so a source box can sit strictly inside it — a box flush against the
    /// corners would let a linear sample reach into them.
    int band = 0;
    /// What it was built for. A tile is rebuilt when any of these changes, and
    /// there is one per radius — rounded for Lava windows, square for foreign
    /// ones, whose corners nothing here can round.
    float radius = -1.f;
    float blur = -1.f;
    float opacity = -1.f;
  };

  /// The stretchable band, and the inset that keeps a linear sample inside it.
  static constexpr int kShadowBand = 8;
  static constexpr double kShadowInset = 2.0;

  /// Lets go of every tile, after taking them off the windows showing them.
  ///
  /// A tile is a canvas surface, and destroying one while a scene node still
  /// holds its buffer leaves the scene showing an image that has gone back to
  /// the export pool. So the slices are emptied first; each window lays itself
  /// out against the new tile on its next `applyShadow`, which is the call
  /// that follows this one.
  void dropShadowTiles() {
    for (auto &surface : surfaces_) {
      for (wlr_scene_buffer *slice : surface->shadowSlices) {
        if (slice != nullptr) wlr_scene_buffer_set_buffer(slice, nullptr);
      }
      surface->shadowW = 0;
      surface->shadowH = 0;
      surface->shadowRadius = -1.f;
    }
    shadowTiles_.clear();
  }

  /// The tile for `radius`, built if this is the first window to want it.
  /// Null only if the device could not give it a surface.
  ShadowTile *shadowTileFor(float radius) {
    if (renderer_ == nullptr || shadowBlur_ <= 0.f) return nullptr;
    for (auto &tile : shadowTiles_) {
      if (tile.radius == radius && tile.blur == shadowBlur_ &&
          tile.opacity == shadowOpacity_) {
        return tile.surface ? &tile : nullptr;
      }
    }
    // A tile that no longer matches the config is one no window may still be
    // showing — see `dropShadowTiles`. Reached only if something changed the
    // appearance without going through `setAppearance`.
    //
    // Only then: a tile for the *other* radius is not stale. Dropping it here
    // made the rounded and the square tile evict each other whenever a Lava
    // window and a foreign one were both on screen, which rebuilt a canvas
    // surface and blanked every window's shadow on each open, close and focus.
    const bool stale = std::any_of(
        shadowTiles_.begin(), shadowTiles_.end(), [&](const ShadowTile &t) {
          return t.blur != shadowBlur_ || t.opacity != shadowOpacity_;
        });
    if (stale) dropShadowTiles();

    ShadowTile tile;
    tile.radius = radius;
    tile.blur = shadowBlur_;
    tile.opacity = shadowOpacity_;
    // `pushShadow` grows its quad by the blur plus a pixel, and that pixel is
    // part of the picture — the falloff is still nonzero at the edge of the
    // reach, and cutting it off is a visible seam where the slices meet.
    tile.pad = static_cast<int>(std::ceil(shadowBlur_)) + 1;
    const int r = static_cast<int>(std::ceil(radius));
    tile.band = kShadowBand;
    tile.corner = tile.pad + r;
    const uint32_t side =
        static_cast<uint32_t>(tile.corner * 2 + tile.band);

    tile.surface = renderer_->createSurface(side, side);
    if (!tile.surface) return nullptr;

    // The rectangle casting it: two corner radii plus the band, so every
    // corner is whole and the straight runs between them are the band.
    canvas::DrawCommand command{};
    command.kind = static_cast<uint32_t>(canvas::DrawCommandKind::shadow);
    command.x = static_cast<float>(tile.pad);
    command.y = static_cast<float>(tile.pad);
    command.w = static_cast<float>(r * 2 + tile.band);
    command.h = static_cast<float>(r * 2 + tile.band);
    command.aux = radius;
    command.param = static_cast<uint32_t>(shadowBlur_);
    // Black at the configured opacity. RGBA8 little-endian, so the alpha is
    // the top byte — see the colours in `Decoration`.
    const uint32_t alpha =
        static_cast<uint32_t>(std::clamp(shadowOpacity_, 0.f, 1.f) * 255.f);
    command.color = alpha << 24;

    const std::vector<canvas::DrawCommand> commands{command};
    const std::vector<canvas::GlyphInstance> glyphs;
    tile.surface->renderList(commands, glyphs);
    wlr_log(WLR_INFO,
            "shadow tile %ux%u for radius %.0f, blur %.0f — shared by every "
            "window",
            side, side, radius, shadowBlur_);

    shadowTiles_.push_back(std::move(tile));
    return &shadowTiles_.back();
  }

  /// Builds, moves and resizes a window's shadow.
  ///
  /// One function rather than the four the bar needs, because a shadow has no
  /// state of its own worth tracking: it is entirely a function of the
  /// window's rectangle, the config, and whether the window is focused. Called
  /// whenever any of those changes, and cheap when nothing did — nothing is
  /// drawn here at all, and the slices are re-laid-out only when the size or
  /// the radius actually differs.
  void applyShadow(ClientSurface &surface) {
    // Furniture gets none, the same as a panel: a context menu is drawn with
    // its own plate and corner radius, and it is never the window a shadow is
    // there to lift off the desktop. The parent above makes a menu's shadow
    // merely wrong rather than fatal; this is why it should not exist.
    const bool wanted =
        shadowBlur_ > 0.f && !surface.furniture() &&
        !surface.maximized && !coversItsOutput(surface) &&
        renderer_ != nullptr && workspaces_ != nullptr &&
        (surface.id == focused_ || shadowInactive_ > 0.f) &&
        frameShown(surface);
    if (!wanted) {
      if (surface.shadowTree != nullptr) {
        wlr_scene_node_set_enabled(&surface.shadowTree->node, false);
      }
      return;
    }

    // The silhouette this shadow falls under — square for a foreign window,
    // whose corners nothing here can round. A rounded shadow under a square
    // window shows as a wedge of dark poking past the corner.
    const float radius = frameIsRoundable(surface) ? cornerRadius_ : 0.f;
    ShadowTile *tile = shadowTileFor(radius);
    if (tile == nullptr) return;

    if (surface.shadowTree == nullptr) {
      // Beside the window's own node, whichever tree that is. Naming the
      // workspace here is what aborted the compositor: the context menu is
      // drawn from the menus tree, so its shadow was created in a workspace
      // and `placeShadow` then asked wlroots to stack two nodes with
      // different parents — `wlr_scene_node_place_below`'s one assertion.
      wlr_scene_node *content = contentNodeOf(surface);
      if (content == nullptr || content->parent == nullptr) return;
      surface.shadowTree = wlr_scene_tree_create(content->parent);
      if (surface.shadowTree == nullptr) return;
      for (wlr_scene_buffer *&slice : surface.shadowSlices) {
        slice = wlr_scene_buffer_create(surface.shadowTree, nullptr);
        if (slice == nullptr) continue;
        // A shadow is drawn around the window but must not own the pointer —
        // otherwise the blur ring steals clicks from whatever sits under it.
        bind_never_input(slice);
      }
      surface.shadowW = 0;  // force the layout below
    }

    const uint32_t frameH = static_cast<uint32_t>(surface.frameHeight());
    if (surface.shadowW != surface.width || surface.shadowH != frameH ||
        surface.shadowRadius != radius) {
      layoutShadow(surface, *tile, surface.width, frameH);
      surface.shadowW = surface.width;
      surface.shadowH = frameH;
      surface.shadowRadius = radius;
    }
    // One tile for both strengths: the weaker shadow is the same picture
    // composited at lower opacity, so focus changing costs no draw at all.
    const float opacity = surface.id == focused_ ? 1.f : shadowInactive_;
    for (wlr_scene_buffer *slice : surface.shadowSlices) {
      if (slice != nullptr) wlr_scene_buffer_set_opacity(slice, opacity);
    }
    wlr_scene_node_set_enabled(&surface.shadowTree->node, true);
    placeShadow(surface);
  }

  /// How strong an unfocused window's shadow is, as a fraction of the focused
  /// one's. Separate from `setAppearance` because it is a `lava.conf` setting
  /// only — the settings app's appearance call does not carry it.
  void setInactiveShadow(float fraction) {
    const float next = std::clamp(fraction, 0.f, 1.f);
    if (shadowInactive_ == next) return;
    shadowInactive_ = next;
    for (auto &surface : surfaces_) applyShadow(*surface);
  }

  /// Points the nine slices at their parts of the tile and stretches them.
  ///
  /// Dest sizes are the shadow's footprint — the window grown by the tile's
  /// reach on every side — cut into a fixed corner, a stretched middle and a
  /// fixed corner along each axis. The middle is what absorbs every size a
  /// window can be.
  void layoutShadow(ClientSurface &surface, ShadowTile &tile, uint32_t winW,
                    uint32_t winH) {
    const int paintedW = static_cast<int>(winW) + tile.pad * 2;
    const int paintedH = static_cast<int>(winH) + tile.pad * 2;
    // A window narrower than two corners has nowhere to put a middle. Rather
    // than refuse it a shadow, the corners are squeezed — wlroots scales the
    // slice — which is wrong by a fraction of a pixel on a window nobody has.
    const int cw = std::min(tile.corner, (paintedW - 1) / 2);
    const int ch = std::min(tile.corner, (paintedH - 1) / 2);
    if (cw < 1 || ch < 1) return;
    const int midW = paintedW - cw * 2;
    const int midH = paintedH - ch * 2;

    // Source: the corners at their own size, and the band's middle for
    // anything stretched. Inset, because a linear sample at the end of a
    // stretched run reaches half a texel past the box it was given.
    const double srcCorner = static_cast<double>(tile.corner);
    const double srcFar = static_cast<double>(tile.corner + tile.band);
    const double srcBand = static_cast<double>(tile.corner) + kShadowInset;
    const double srcBandSize =
        static_cast<double>(tile.band) - kShadowInset * 2.0;

    const struct {
      double sx, sy, sw, sh;
      int dx, dy, dw, dh;
    } slices[9] = {
        {0, 0, srcCorner, srcCorner, 0, 0, cw, ch},
        {srcBand, 0, srcBandSize, srcCorner, cw, 0, midW, ch},
        {srcFar, 0, srcCorner, srcCorner, cw + midW, 0, cw, ch},
        {0, srcBand, srcCorner, srcBandSize, 0, ch, cw, midH},
        {srcBand, srcBand, srcBandSize, srcBandSize, cw, ch, midW, midH},
        {srcFar, srcBand, srcCorner, srcBandSize, cw + midW, ch, cw, midH},
        {0, srcFar, srcCorner, srcCorner, 0, ch + midH, cw, ch},
        {srcBand, srcFar, srcBandSize, srcCorner, cw, ch + midH, midW, ch},
        {srcFar, srcFar, srcCorner, srcCorner, cw + midW, ch + midH, cw, ch},
    };

    const lava::CanvasSurface::FrameFence fence = tile.surface->frameFence();
    const wlr_scene_buffer_set_buffer_options options{
        .damage = nullptr,
        .wait_timeline = fence.timeline,
        .wait_point = fence.point,
    };
    for (size_t i = 0; i < surface.shadowSlices.size(); ++i) {
      wlr_scene_buffer *slice = surface.shadowSlices[i];
      if (slice == nullptr) continue;
      const auto &s = slices[i];
      if (s.dw < 1 || s.dh < 1) {
        wlr_scene_node_set_enabled(&slice->node, false);
        continue;
      }
      wlr_scene_buffer_set_buffer_with_options(slice, tile.surface->buffer(),
                                               &options);
      const wlr_fbox source{s.sx, s.sy, s.sw, s.sh};
      wlr_scene_buffer_set_source_box(slice, &source);
      wlr_scene_buffer_set_dest_size(slice, s.dw, s.dh);
      wlr_scene_node_set_position(&slice->node, s.dx, s.dy);
      wlr_scene_node_set_enabled(&slice->node, true);
    }
  }

  /// The node a surface's own pixels are on: the scene buffer for one of
  /// ours, the toplevel's content node for a foreign window.
  ///
  /// The shadow and the frost are stacked directly against this, and
  /// `wlr_scene_node_place_below` asserts when the two are not siblings — so
  /// this is also the answer to which tree either of them must be created in.
  /// Reading the parent off the node beats naming a tree: a surface that
  /// lives outside the workspaces (a panel, the context menu) then needs no
  /// case of its own, and the next tree somebody adds needs none either.
  static wlr_scene_node *contentNodeOf(const ClientSurface &surface) {
    if (surface.isForeign()) return surface.window->contentNode();
    return surface.node != nullptr ? &surface.node->node : nullptr;
  }

  /// Puts the shadow under its window, in position and in the stack.
  void placeShadow(ClientSurface &surface) {
    if (surface.shadowTree == nullptr) return;
    const ShadowTile *tile = nullptr;
    for (const auto &candidate : shadowTiles_) {
      if (candidate.radius == surface.shadowRadius) tile = &candidate;
    }
    if (tile == nullptr) return;
    // The tile's reach out from the window, and the offset that makes it read
    // as a shadow rather than a glow. The offset is a translation of the whole
    // picture, which is why it is applied here and not drawn into the tile.
    wlr_scene_node_set_position(
        &surface.shadowTree->node, surface.x - tile->pad,
        surface.y - tile->pad + static_cast<int>(shadowOffsetY_));
    // Below this window's own nodes and nothing else's: `lower_to_bottom`
    // would put it under every other window too, so a shadow would fall behind
    // the window it belongs in front of.
    if (wlr_scene_node *content = contentNodeOf(surface)) {
      wlr_scene_node_place_below(&surface.shadowTree->node, content);
    }
  }

  void placeBackdrop(ClientSurface &surface) {
    wlr_scene_node *content = contentNodeOf(surface);
    wlr_scene_node *lowest = nullptr;
    for (auto &plate : surface.frostPlates) {
      if (plate.node == nullptr) continue;
      const wlr_box box = frostBox(surface, plate);
      // The canvas holds a margin of desktop round the plate.
      wlr_scene_node_set_position(&plate.node->node, box.x - plate.marginLeft,
                                  box.y - plate.marginTop);
      // Each one lands directly under the content, so the last placed ends up
      // the lowest of them. Plates do not overlap each other in any layout
      // that has more than one — a menu and its fly-out sit side by side —
      // so their order among themselves says nothing.
      if (content != nullptr) {
        wlr_scene_node_place_below(&plate.node->node, content);
      }
      lowest = &plate.node->node;
    }
    if (surface.shadowTree != nullptr && lowest != nullptr) {
      wlr_scene_node_place_below(&surface.shadowTree->node, lowest);
    }
  }

  void clearBackdrop(ClientSurface &surface) {
    for (auto &plate : surface.frostPlates) discardPlate(plate);
    surface.frostPlates.clear();
  }

  /// Takes the plates off screen and keeps them. The window is going out of
  /// sight, not giving its frost up, and the next capture brings them back.
  void hidePlates(ClientSurface &surface) {
    for (auto &plate : surface.frostPlates) {
      if (plate.node != nullptr) {
        wlr_scene_node_set_enabled(&plate.node->node, false);
      }
    }
  }

  /// Which scene tree a surface is drawn from, lowest first. The trees stack
  /// in this order and nothing reorders them, so a surface in a higher one
  /// is in front of every surface in a lower one.
  static int stackLayer(const ClientSurface &surface) {
    if (surface.lock) return 3;
    if (surface.menu) return 2;
    if (surface.panel) return 1;
    return 0;
  }

  /// Hands one plate's node, canvas and image back. The rect it was for is the
  /// caller's to keep or drop — `setBackdropBlur` keeps the geometry and
  /// throws the pixels away when a plate changes size.
  void discardPlate(ClientSurface::FrostPlate &plate) {
    if (plate.node != nullptr) {
      wlr_scene_node_destroy(&plate.node->node);
      plate.node = nullptr;
    }
    plate.canvas.reset();
    plate.ready = false;
    if (renderer_ != nullptr && !plate.key.empty()) {
      // Discarded, not released: this snapshot's key names a generation that
      // will never come round again, so keeping it warm keeps 8 MiB of a
      // screen that has already changed.
      renderer_->discardImage(plate.key);
      plate.key.clear();
    }
  }

  void scheduleBackdropRefresh() {
    backdropBlurDirty_ = true;
    if (server_ == nullptr) return;
    for (Output *output : server_->outputs) {
      if (output->wlr != nullptr && output->wlr->enabled) {
        wlr_output_schedule_frame(output->wlr);
      }
    }
  }

  void setNodeEnabled(wlr_scene_node *node, bool on) {
    if (node != nullptr) wlr_scene_node_set_enabled(node, on);
  }

  /// The rectangle one frost plate covers, in layout space. Empty when the
  /// window has no frost worth capturing.
  ///
  /// A plate's `w`/`h` of 0 means the whole frame — see
  /// `ClientSurface::FrostPlate`.
  wlr_box frostBox(const ClientSurface &surface,
                   const ClientSurface::FrostPlate &plate) const {
    const int frameW = static_cast<int>(surface.width);
    const int frameH = surface.frameHeight();
    if (surface.backdropBlurRadius <= 0.f || frameW < 1 || frameH < 1) {
      return wlr_box{};
    }
    if (!plate.regioned()) {
      return wlr_box{surface.x, surface.y, frameW, frameH};
    }
    return wlr_box{surface.x + static_cast<int>(std::lround(plate.x)),
                   surface.y + static_cast<int>(std::lround(plate.y)),
                   std::max(1, static_cast<int>(std::lround(plate.w))),
                   std::max(1, static_cast<int>(std::lround(plate.h)))};
  }

  /// Everything this window frosts, as one box. For "did anything behind it
  /// paint" — a question about the window, not about any one plate.
  wlr_box frostBounds(const ClientSurface &surface) const {
    wlr_box all{};
    for (const auto &plate : surface.frostPlates) {
      const wlr_box box = frostBox(surface, plate);
      if (box.width < 1 || box.height < 1) continue;
      if (all.width < 1) {
        all = box;
        continue;
      }
      const int x2 = std::max(all.x + all.width, box.x + box.width);
      const int y2 = std::max(all.y + all.height, box.y + box.height);
      all.x = std::min(all.x, box.x);
      all.y = std::min(all.y, box.y);
      all.width = x2 - all.x;
      all.height = y2 - all.y;
    }
    return all;
  }

  /// A Wayland or X11 client painted. Resolves the surface to the window that
  /// owns it — the pixels may have arrived on a subsurface — and hands it to
  /// `notePainted`.
  void noteClientContent(wlr_surface *root) {
    if (root == nullptr) return;
    for (const auto &owned : surfaces_) {
      if (owned->isForeign() && owned->window != nullptr &&
          owned->window->focusSurface() == root) {
        notePainted(*owned);
        return;
      }
    }
  }

  /// `source` painted something new. Marks the frost stale for every window
  /// whose plate that window is inside of.
  ///
  /// **Nothing else notices content.** Every other trigger above is
  /// *structural* — a window moved, resized, was raised, was minimized,
  /// changed workspace — and a film playing behind a frosted terminal is none
  /// of those. So the plate captured the last time the terminal itself was
  /// touched stayed on screen, and the frost froze on one frame of the film
  /// until the window was nudged.
  ///
  /// Called from both frame paths, because a window's pixels arrive by one of
  /// two completely separate routes: a foreign client commits a `wl_surface`
  /// (`SurfaceWatch`), and a Lava client publishes into an arena (`present`).
  /// Only doing the first would have left the frost frozen over our own
  /// animating windows.
  ///
  /// This is also the only trigger that is rate limited, and the asymmetry is
  /// the point: a drag has to track the pointer exactly, whereas the plate is
  /// a heavily low-passed picture of the desktop and resampling it at half the
  /// film's rate is not visible in it. See `kLiveFrostInterval`.
  ///
  /// The overlap test is what keeps an idle desktop idle. Without it every
  /// clock tick in the panel, and every frame of a video on another workspace,
  /// would cost a full offscreen composite of the output per frosted window.
  ///
  /// `changed` narrows it to the part that actually moved, in layout
  /// coordinates, when the caller knows: a spinner in one corner of a big
  /// window should not refrost a window that only overlaps the other corner.
  ///
  /// And only a window *behind* the frosted one counts. One in front of it
  /// paints over the frost rather than under it, so nothing it does can
  /// change the picture the plate is of — but an X11 window covering a
  /// frosted terminal used to refrost it at 30 Hz for every blink of its own
  /// caret. `surfaces_` is front-first among the workspace windows, which is
  /// what the walk below reads; furniture is drawn from trees above every
  /// workspace, so it is in front of any window and behind none.
  ///
  /// Marks each frosted window it reaches rather than the desktop as a whole:
  /// a refresh used to recapture every frosted window on the screen because
  /// one of them had something move behind it, and each recapture is a full
  /// offscreen composite of the output.
  void notePainted(const ClientSurface &source,
                   const wlr_box *changed = nullptr) {
    if (server_ == nullptr) return;
    if (!visible(source)) return;
    if (changed != nullptr && wlr_box_empty(changed)) return;
    const wlr_box painted =
        changed != nullptr
            ? *changed
            : wlr_box{source.x, source.y, static_cast<int>(source.width),
                      source.frameHeight()};
    if (markFrostInFront(source, painted, false)) backdropContentDirty_ = true;
  }

  /// Flags the frost of every window in front of `source` whose plates reach
  /// into `box` — the windows whose picture of the desktop has `source` in it.
  /// `moved` picks the flag: a move is recaptured on the next frame, a paint
  /// at the live rate. True when anything was flagged.
  bool markFrostInFront(const ClientSurface &source, const wlr_box &box,
                        bool moved) {
    bool any = false;
    bool passedSource = false;
    for (const auto &owned : surfaces_) {
      if (owned.get() == &source) {
        passedSource = true;
        continue;
      }
      if (owned->backdropBlurRadius <= 0.f) continue;
      if (!visible(*owned) || owned->fullscreen) continue;
      // Furniture against furniture is left as it was: the menus and panels
      // trees order those, not this list, so neither can be ruled out.
      if (!owned->furniture() && (source.furniture() || passedSource)) {
        continue;
      }
      bool &flag = moved ? owned->frostMoved : owned->frostStale;
      if (flag) continue;
      const wlr_box frost = frostBounds(*owned);
      wlr_box hit{};
      if (frost.width > 0 && wlr_box_intersection(&hit, &frost, &box)) {
        flag = true;
        any = true;
      }
    }
    return any;
  }

  /// What a window puts on screen: its frame and the shadow around it.
  wlr_box paintedBounds(const ClientSurface &surface) const {
    wlr_box box{surface.x, surface.y, static_cast<int>(surface.width),
                surface.frameHeight()};
    if (surface.shadowTree == nullptr) return box;
    for (const auto &tile : shadowTiles_) {
      if (tile.radius != surface.shadowRadius) continue;
      const int dy = static_cast<int>(shadowOffsetY_);
      box.x -= tile.pad;
      box.y -= tile.pad - std::min(dy, 0);
      box.width += 2 * tile.pad;
      box.height += 2 * tile.pad + std::abs(dy);
      break;
    }
    return box;
  }

  /// `surface` moved from `was`. Its own frost is a picture of somewhere else
  /// now, and the frost of the windows in front of it had it in the old place
  /// or will have it in the new one — nobody else's changed. A structural
  /// refresh here recaptured every frosted window on the screen on every
  /// motion event of a drag: one full composite of the output each, and with
  /// ten frosted terminals that was more than a frame's worth of GPU.
  ///
  /// Furniture and anything not on screen keep the structural pass: a panel
  /// moves when it changes size, rarely, and a hidden window's plates are
  /// recaptured when it is shown anyway.
  void noteMoved(ClientSurface &surface, const wlr_box &was) {
    if (surface.furniture() || !visible(surface)) {
      scheduleBackdropRefresh();
      return;
    }
    bool any = surface.backdropBlurRadius > 0.f;
    if (any) surface.frostMoved = true;
    any |= markFrostInFront(surface, was, true);
    any |= markFrostInFront(surface, paintedBounds(surface), true);
    if (!any) return;
    backdropMoveDirty_ = true;
    if (server_ == nullptr) return;
    for (Output *output : server_->outputs) {
      if (output->wlr != nullptr && output->wlr->enabled) {
        wlr_output_schedule_frame(output->wlr);
      }
    }
  }

  /// Hide this window (not the others), render the output it sits on,
  /// crop + frost, put the plate back under it.
  void captureBackdrop(ClientSurface &surface) {
    if (surface.backdropBlurRadius <= 0.f || server_ == nullptr ||
        renderer_ == nullptr) {
      clearBackdrop(surface);
      return;
    }
    // A menu between openings is hidden, not minimized: its node is off and
    // nothing else says so. Capturing it would put the plate back up where
    // the last menu stood — and the restore below would switch the menu's
    // own node back on with it, since `frameShown` knows nothing of menus.
    //
    // An anchored popup still held for its first frame is off for a
    // different reason, and has a place already (`CreatePopupSurface`
    // positions it): its plate is captured now, before the reveal, so the
    // popup comes up frosted. See `applyBackdrop`.
    const bool heldPopup = surface.popup && surface.awaitingFirstFrame;
    // A panel a fullscreen window has taken down is in the same position as a
    // minimized window: nothing to be a picture for. And it has to stop here
    // rather than below, because below puts the surface's node back on with
    // `frameShown`, which knows nothing of fullscreen — every recapture
    // after a game went fullscreen brought the whole panel back over it.
    const bool shellHidden = surface.panel && fullscreenCoversPanel(surface);
    if (surface.minimized || surface.fullscreen || shellHidden ||
        (surface.menu && !visible(surface) && !heldPopup)) {
      hidePlates(surface);
      return;
    }

    // Which output each plate is on, resolved before anything is hidden. A
    // plate whose middle is off every output has nothing to be a picture of.
    std::vector<std::pair<size_t, Output *>> work;
    for (size_t i = 0; i < surface.frostPlates.size(); ++i) {
      const wlr_box box = frostBox(surface, surface.frostPlates[i]);
      if (box.width < 1 || box.height < 1) continue;
      Output *on = outputUnder(box.x + box.width / 2, box.y + box.height / 2);
      if (on == nullptr || on->wlr == nullptr) continue;
      work.push_back({i, on});
    }
    if (work.empty()) return;

    setNodeEnabled(surface.node != nullptr ? &surface.node->node : nullptr,
                   false);
    setNodeEnabled(surface.barNode != nullptr ? &surface.barNode->node : nullptr,
                   false);
    for (auto &plate : surface.frostPlates) {
      setNodeEnabled(plate.node != nullptr ? &plate.node->node : nullptr, false);
    }
    setNodeEnabled(
        surface.shadowTree != nullptr ? &surface.shadowTree->node : nullptr,
        false);
    if (surface.isForeign() && surface.window != nullptr) {
      setNodeEnabled(surface.window->contentNode(), false);
    }

    // Everything stacked *above* this window comes down too, and that is the
    // whole meaning of the word backdrop: the plate is a picture of what is
    // behind the window, and a window in front of it is not behind it.
    //
    // Leaving them in showed each one twice — once sharp, drawn on top where
    // it belongs, and once blurred underneath, bleeding through wherever the
    // frosted window is translucent. A dialog over a terminal left a ghost of
    // itself in the glass, and the panel strip left a smear along the top of
    // any window that reached under it.
    //
    // Restored from what was actually on rather than from the rules that
    // decide it: those rules live in half a dozen places (`showsBar`,
    // `applyShadow`, the reveal hold, the minimize path) and re-deriving them
    // here would be a second copy to keep in step. The window being captured
    // is the exception below — its plate has to stay off until it is redrawn.
    std::vector<wlr_scene_node *> lifted;
    const auto hideIfShown = [&lifted](wlr_scene_node *node) {
      if (node == nullptr || !node->enabled) return;
      wlr_scene_node_set_enabled(node, false);
      lifted.push_back(node);
    };
    bool reachedSelf = false;
    for (const auto &owned : surfaces_) {
      if (owned.get() == &surface) {
        reachedSelf = true;
        continue;
      }
      if (!visible(*owned)) continue;
      // Z order is two rules, not one. Each tree is above the one before it
      // whatever the list says — menus over panels over workspaces — and
      // within a tree the front of the list is the front of the stack (see
      // `raise`). A frosted popup that treated the panel as above it had a
      // plate with no panel in it, and the windows raised since the menu
      // surface was created came out of the context menu's frost.
      const int ownedLayer = stackLayer(*owned);
      const int selfLayer = stackLayer(surface);
      const bool above = ownedLayer != selfLayer ? ownedLayer > selfLayer
                                                 : !reachedSelf;
      if (!above) continue;
      hideIfShown(owned->node != nullptr ? &owned->node->node : nullptr);
      hideIfShown(owned->barNode != nullptr ? &owned->barNode->node : nullptr);
      for (auto &plate : owned->frostPlates) {
        hideIfShown(plate.node != nullptr ? &plate.node->node : nullptr);
      }
      hideIfShown(owned->shadowTree != nullptr ? &owned->shadowTree->node
                                               : nullptr);
      if (owned->isForeign() && owned->window != nullptr) {
        hideIfShown(owned->window->contentNode());
      }
    }

    // One offscreen composite per output, however many plates read from it.
    // Two plates side by side on the same screen — a menu and its submenu —
    // are two crops of the same picture, and rendering the output twice for
    // them would double the cost of every frame a fly-out is open on.
    //
    // And only the part of it the plates are crops of. A terminal's plate is a
    // fraction of a 2560x1600 output, and rendering the rest of the screen for
    // it was most of what a capture cost.
    std::vector<std::pair<Output *, wlr_buffer *>> shots;
    for (const auto &[index, on] : work) {
      const bool have = std::any_of(
          shots.begin(), shots.end(),
          [on = on](const auto &shot) { return shot.first == on; });
      if (have) continue;
      pixman_region32_t region;
      pixman_region32_init(&region);
      for (const auto &[other, at] : work) {
        if (at != on) continue;
        const wlr_box src = plateSourceBox(surface, surface.frostPlates[other],
                                           *on);
        // A pixel of slack for the rounding in `plateSourceBox`.
        pixman_region32_union_rect(&region, &region, src.x - 1, src.y - 1,
                                   src.width + 2, src.height + 2);
      }
      shots.push_back({on, renderOutputBuffer(on, &region)});
      pixman_region32_fini(&region);
    }
    for (wlr_scene_node *node : lifted) wlr_scene_node_set_enabled(node, true);
    // `frameShown` rather than `!minimized`, and this is the re-derivation the
    // note above warns about getting wrong: a window whose first frame is
    // still held is hidden for a second reason, and putting its content node
    // back on because it is not minimized cancelled the hold outright. The
    // window that asks for frost is exactly the window being captured here,
    // so every frosted window revealed itself one output frame after it
    // opened, whatever it had drawn by then.
    if (surface.node != nullptr) {
      setNodeEnabled(&surface.node->node, frameShown(surface));
    }
    syncBar(surface);
    if (surface.isForeign() && surface.window != nullptr) {
      setNodeEnabled(surface.window->contentNode(), frameShown(surface));
    }
    // Shadow comes back through applyShadow's own rules.
    applyShadow(surface);

    // Beside the window's own node, whichever tree that is. A panel lives in
    // the panel tree above every workspace and the context menu in the menus
    // tree above that; parenting either one's frost to a workspace would put
    // the plate *behind* the windows it is meant to frost, and `place_below`
    // cannot reach across trees at all — it asserts.
    wlr_scene_node *own = contentNodeOf(surface);
    wlr_scene_tree *parent =
        own != nullptr ? own->parent : static_cast<wlr_scene_tree *>(nullptr);

    for (const auto &[index, on] : work) {
      if (parent == nullptr) break;
      wlr_buffer *captured = nullptr;
      for (const auto &shot : shots) {
        if (shot.first == on) captured = shot.second;
      }
      if (captured == nullptr) continue;

      ClientSurface::FrostPlate &plate = surface.frostPlates[index];
      const wlr_box frostRect = frostBox(surface, plate);
      const wlr_box canvasRect = frostCanvasBox(surface, plate, *on);
      const int frostW = canvasRect.width;
      const int frostH = canvasRect.height;
      plate.marginLeft = frostRect.x - canvasRect.x;
      plate.marginTop = frostRect.y - canvasRect.y;

      const wlr_box src = plateSourceBox(surface, plate, *on);
      const int srcX = src.x;
      const int srcY = src.y;
      const int srcW = std::max(1, std::min(src.width, captured->width - srcX));
      const int srcH = std::max(1, std::min(src.height, captured->height - srcY));

      const uint32_t destW = static_cast<uint32_t>(frostW);
      const uint32_t destH = static_cast<uint32_t>(frostH);
      if (!plate.canvas) {
        plate.canvas = renderer_->createSurface(destW, destH);
        if (!plate.canvas) continue;
        plate.node = wlr_scene_buffer_create(parent, plate.canvas->buffer());
        if (plate.node == nullptr) {
          plate.canvas.reset();
          continue;
        }
        bind_never_input(plate.node);
      } else if (plate.canvas->resize(destW, destH)) {
        show_surface(plate.node, *plate.canvas);
      }

      // One name for the life of the plate, and the same image under it every
      // time. `refreshDmabufTexture` overwrites that image rather than
      // allocating another, which is what this used to do: a generation in the
      // key, a fresh 5 MiB texture per capture, and the old one discarded —
      // thirty times a second for as long as anything moved behind the window.
      // A week-old session had done it 1.4 million times for a single
      // terminal. The index is in the name because a surface can hold several.
      plate.key = "frost:" + std::to_string(surface.id) + ":" +
                  std::to_string(index);
      const float frost = frostCornerRadius(surface, plate);
      // No window mask: the canvas is the plate plus a margin, and the
      // composite cuts the frost to the plate's own outline.
      plate.canvas->setCornerRadius(0.f, false, false);
      plate.canvas->setFrostRect(plate.marginLeft, plate.marginTop, frostRect.width,
                                 frostRect.height);

      // Prefer a GPU import of the capture: same DRM node, the other
      // VkDevice. The CPU path is the fallback when the buffer is shm or
      // the modifier will not import as a blit source.
      bool frosted = false;
      wlr_dmabuf_attributes attribs{};
      if (srcX >= 0 && srcY >= 0 && wlr_buffer_get_dmabuf(captured, &attribs)) {
        frosted = plate.canvas->frostFromDmabuf(
            attribs, srcX, srcY, srcW, srcH, plate.radius, plate.key, frost,
            plate.refraction, plate.frost, plate.rim, plate.magnification,
            plate.saturation);
      }
      if (!frosted) {
        // The CPU path uploads through the ordinary texture cache, which would
        // hand back the picture already sitting under this name. Only the
        // dma-buf path knows how to overwrite in place, so the fallback drops
        // the entry and pays for a new image — as every capture used to.
        renderer_->discardImage(plate.key);
        std::vector<uint8_t> raw;
        const bool read = srcX >= 0 && srcY >= 0 &&
                          lava::readBufferRgba(server_->renderer, captured,
                                               srcX, srcY, srcW, srcH, raw);
        frosted = read && plate.canvas->frostFromRgba(
                              raw.data(), static_cast<uint32_t>(srcW),
                              static_cast<uint32_t>(srcH),
                              plate.radius, plate.key, frost,
                              plate.refraction, plate.frost, plate.rim,
                              plate.magnification, plate.saturation);
      }
      if (!frosted) continue;
      plate.ready = true;
      show_surface(plate.node, *plate.canvas);
      // Captured, not shown, while the window is held. The plate is a picture
      // of the desktop, so a frosted window that put one up before it had
      // drawn showed a blurred copy of whatever was behind it — a browser
      // window in the shape of a terminal, which is what the flash on launch
      // actually was.
      //
      // Worth capturing anyway: the client is a few milliseconds from its
      // first frame and the plate is then ready to come up with it, rather
      // than the window arriving as clear glass and frosting a frame later.
      wlr_scene_node_set_enabled(&plate.node->node, frameShown(surface));
    }

    for (const auto &shot : shots) {
      if (shot.second != nullptr) wlr_buffer_unlock(shot.second);
    }
    placeBackdrop(surface);
  }

  /// A plate's frost box grown by the blur's reach, clipped to `on`: what is
  /// captured and blurred. Blurred to its own edge only, a plate repeated its
  /// edge row into its last rows, and a colour running along under it showed
  /// as a strip of that colour inside the glass. With the margin the blur at
  /// the edge mixes in what is really there, as a browser's backdrop-filter
  /// does; the composite still cuts it to the plate.
  wlr_box frostCanvasBox(const ClientSurface &surface,
                         const ClientSurface::FrostPlate &plate,
                         const Output &on) const {
    const wlr_box frost = frostBox(surface, plate);
    if (frost.width < 1 || frost.height < 1) return frost;
    wlr_box layoutBox{};
    wlr_output_layout_get_box(server_->output_layout, on.wlr, &layoutBox);
    // Kawase at this radius reaches about twice as far.
    const int margin = std::clamp(static_cast<int>(std::ceil(plate.radius * 2.f)), 0, 96);
    const int x0 = std::max(frost.x - margin, layoutBox.x);
    const int y0 = std::max(frost.y - margin, layoutBox.y);
    const int x1 = std::min(frost.x + frost.width + margin, layoutBox.x + layoutBox.width);
    const int y1 = std::min(frost.y + frost.height + margin, layoutBox.y + layoutBox.height);
    if (x1 <= x0 || y1 <= y0) return frost;
    return wlr_box{x0, y0, x1 - x0, y1 - y0};
  }

  /// Where in `on`'s buffer a plate is cropped from: its frost box with the
  /// blur's margin round it, clipped to the output and scaled to buffer
  /// pixels.
  wlr_box plateSourceBox(const ClientSurface &surface,
                         const ClientSurface::FrostPlate &plate,
                         const Output &on) const {
    const wlr_box frost = frostCanvasBox(surface, plate, on);
    wlr_box layoutBox{};
    wlr_output_layout_get_box(server_->output_layout, on.wlr, &layoutBox);
    const float scale = on.wlr->scale > 0.f ? on.wlr->scale : 1.f;
    const int ix = std::max(frost.x, layoutBox.x);
    const int iy = std::max(frost.y, layoutBox.y);
    const int ix2 = std::min(frost.x + frost.width, layoutBox.x + layoutBox.width);
    const int iy2 = std::min(frost.y + frost.height, layoutBox.y + layoutBox.height);
    return wlr_box{static_cast<int>(std::lround((ix - layoutBox.x) * scale)),
                   static_cast<int>(std::lround((iy - layoutBox.y) * scale)),
                   static_cast<int>(std::lround((ix2 - ix) * scale)),
                   static_cast<int>(std::lround((iy2 - iy) * scale))};
  }

  Output *outputUnder(int lx, int ly) const {
    if (server_ == nullptr || server_->output_layout == nullptr) return nullptr;
    wlr_output *at =
        wlr_output_layout_output_at(server_->output_layout, lx, ly);
    if (at == nullptr) return nullptr;
    for (Output *output : server_->outputs) {
      if (output->wlr == at && output->wlr->enabled) return output;
    }
    return nullptr;
  }

  /// One offscreen composite of `output`. The caller unlocks the buffer.
  ///
  /// With `region` (buffer pixels) only that much is drawn and the rest of
  /// the buffer is whatever an earlier capture left there; the output's damage
  /// ring is left alone, so its next real frame redraws only what changed.
  /// Without, the whole output, and the ring is spent — that render rotated
  /// it with a buffer the output never shows.
  wlr_buffer *renderOutputBuffer(Output *output,
                                 const pixman_region32_t *region = nullptr) {
    if (output == nullptr || output->wlr == nullptr ||
        server_ == nullptr || server_->allocator == nullptr) {
      return nullptr;
    }
    const int w = output->wlr->width;
    const int h = output->wlr->height;
    if (w <= 0 || h <= 0) return nullptr;

    const wlr_drm_format *fmt = nullptr;
    if (output->wlr->swapchain != nullptr) {
      fmt = &output->wlr->swapchain->format;
    } else {
      const wlr_drm_format_set *formats = wlr_output_get_primary_formats(
          output->wlr, server_->allocator->buffer_caps);
      if (formats != nullptr) {
        fmt = wlr_drm_format_set_get(formats, DRM_FORMAT_XRGB8888);
        if (fmt == nullptr) {
          fmt = wlr_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
        }
        if (fmt == nullptr && formats->len > 0) fmt = &formats->formats[0];
      }
    }
    if (fmt == nullptr) return nullptr;

    if (output->captureChain != nullptr &&
        (output->captureChain->width != w ||
         output->captureChain->height != h)) {
      wlr_swapchain_destroy(output->captureChain);
      output->captureChain = nullptr;
    }
    if (output->captureChain == nullptr) {
      output->captureChain =
          wlr_swapchain_create(server_->allocator, w, h, fmt);
    }
    if (output->captureChain == nullptr) return nullptr;

    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_scene_output_state_options opts{};
    opts.swapchain = output->captureChain;
    // A transformed output's buffer is not in layout orientation, and the
    // crop box is computed as though it were.
#ifdef LAVA_WLR_RENDER_REGION
    const bool partial =
        region != nullptr && output->wlr->transform == WL_OUTPUT_TRANSFORM_NORMAL;
    if (partial) opts.render_region = region;
#else
    const bool partial = false;
#endif
    const bool built = buildStateWithoutCursor(output->scene_output, &state,
                                               &opts);
    // Canvas reads the capture back through its write fences — see
    // `ImportedDmabuf::waitReady`.
    if (built) fenceCanvasReaders(output->scene_output, state, state.buffer);
    wlr_buffer *locked = nullptr;
    if (built && state.buffer != nullptr) {
      locked = state.buffer;
      wlr_buffer_lock(locked);
    }
    wlr_output_state_finish(&state);
    if (!partial) wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
    return locked;
  }

  /// "The window set changed" — to whatever shell is watching.
  ///
  /// Called from everywhere a dock would draw something different: a window
  /// opening, closing, renaming itself, taking focus, being minimized, or
  /// moving between workspaces. Cheap when nobody subscribed, which is the
  /// usual case — the control plane checks before building a snapshot.
  void announceWindows() {
    // Every reason to tell the shell the window set moved is a reason to
    // recheck whether a visible client is still holding idle off.
    if (server_ != nullptr) server_->syncIdleInhibit();
    if (control_ == nullptr) return;
    control_->postWindowList();
    // Every reason to announce the set is also a reason to recheck the
    // panels: a window that opened, closed, minimized or changed workspace
    // was in the way a moment ago or is now. Geometry-only changes — a drag,
    // a resize — do not come through here and are notified where they happen.
    control_->postPanelAreas();
  }

  /// Rounds a surface the way its place in the window says it should be.
  ///
  /// A decorated window is two surfaces stacked, so each rounds the pair of
  /// corners it actually owns and the seam between them stays straight. A
  /// frameless window is one surface and rounds all four. A panel or a
  /// maximized window rounds none: it is flush against an edge of the
  /// screen, and rounding the corners of something that is meant to look
  /// like part of the frame would just show the wallpaper through the gap.
  ///
  /// A **foreign window is square, bar included**, and that is a decision
  /// rather than a limitation left showing. Its content is the client's own
  /// buffer, composited by `wlr_scene`, which offers no way to reshape it —
  /// so rounding the bar above it would round two corners of a rectangle whose
  /// other two stay sharp, and the shadow behind it can match one end or the
  /// other but not both. Square all the way round is the version that looks
  /// finished. It stops being the answer the day foreign buffers are drawn
  /// through canvas, and that is the day this line changes.
  void applyCorners(ClientSurface &surface) {
    const float radius = cornerRadius_ * (frameIsRoundable(surface) ? 1.f : 0.f);
    if (surface.canvas) {
      const bool top = !surface.showsBar();
      surface.canvas->setCornerRadius(surface.panel ? 0.f : radius, top,
                                      !surface.panel);
    }
    if (surface.bar) {
      surface.bar->setCornerRadius(radius, true, false);
    }
    // The frost takes the outline's corners too — square frost under a
    // rounded window is a tab — but through its composite, which is given the
    // radius at capture (`frostWithTexture`): a mask on its canvas would round
    // the margin of desktop round the plate instead. So a new outline is a
    // new capture.
    if (!surface.frostPlates.empty()) {
      surface.frostMoved = true;
      scheduleBackdropRefresh();
    }
  }

  /// The radius a frost plate is cut to.
  ///
  /// A region plate (a menu dropdown) uses the corner the client named —
  /// the panel itself is square, and using that would leave a square plate
  /// under a rounded menu. A whole-surface plate uses the window's own
  /// radius, the same number `applyCorners` masks the content with.
  ///
  /// Two extra pixels on a window tuck the frost's antialiasing under an
  /// opaque fill, so it does not sit beside the window as a bright speck.
  /// Anything in the menus tree — a popup, the context menu, a fly-out —
  /// *is* the glass: those two pixels are a second curve, and through a
  /// translucent wash they show.
  float frostCornerRadius(const ClientSurface &surface,
                          const ClientSurface::FrostPlate &plate) const {
    const float window = frameIsRoundable(surface) ? cornerRadius_ : 0.f;
    const float corner = plate.regioned() ? plate.corner : window;
    if (corner <= 0.f) return 0.f;
    return surface.menu ? corner : corner + 2.f;
  }

  /// Whether this window's whole outline is the compositor's to shape.
  ///
  /// False for a Wayland client: the pixels in the middle are its own.
  /// False for a maximized window: it is flush to the work area, the
  /// same reason a panel is square.
  static bool frameIsRoundable(const ClientSurface &surface) {
    return !surface.isForeign() && !surface.panel && !surface.lock &&
           !surface.maximized && !surface.fullscreen;
  }

  /// Redraws the title bar. Cheap — a strip, from commands built here.
  void drawBar(ClientSurface &surface) {
    if (!surface.bar) return;
    decoration_.build(surface.title, surface.width, surface.hovered,
                      surface.id == focused_);
    if (surface.bar->renderList(decoration_.commands(), decoration_.glyphs())) {
      show_surface(surface.barNode, *surface.bar);
    }
  }

  /// Which window's bar is drawn as active. Not the seat's focus: a client
  /// surface is not a `wlr_surface` and the seat has no object for it.
  uint32_t focusedId() const { return focused_; }

  /// Whose bar is drawn active — a foreign window's frame included, which
  /// `Server::focusedSurface()` cannot express (it holds the *Lava* target,
  /// and is 0 whenever a foreign window has the keyboard).
  uint32_t focusedFrame() const { return focused_; }

  void setFocused(uint32_t id) {
    if (focused_ == id) return;
    const uint32_t previous = focused_;
    focused_ = id;
    if (ClientSurface *was = find(previous)) {
      drawBar(*was);
      applyShadow(*was);
    }
    ClientSurface *now = find(id);
    if (now != nullptr) {
      drawBar(*now);
      applyShadow(*now);
    }
    // The one place focus changes, so the one place anyone else can be told.
    // A panel with a global menu on it is the caller that needs this; there is
    // usually nobody subscribed and this costs a virtual call.
    //
    // A panel is never reported as the active window. `focusSurface` already
    // refuses to focus one, and this is the second half of the same rule: what
    // a panel wants to know is which *window* is active, and answering "you
    // are" would be both useless and, for a panel showing that window's menu,
    // actively wrong.
    if (control_ != nullptr && (now == nullptr || !now->panel)) {
      if (now != nullptr)
        postActive(*now);
      else
        control_->postActiveWindow(0, {}, {}, {});
    }
    announceWindows();
  }

  /// DBus address of this window's menu, from `org_kde_kwin_appmenu`.
  void menuAddress(const ClientSurface &surface, std::string &outService,
                   std::string &outPath) const {
    outService.clear();
    outPath.clear();
    if (!surface.isForeign() || server_ == nullptr || surface.window == nullptr)
      return;
    wlr_surface *fs = surface.window->focusSurface();
    if (fs == nullptr) return;
    lava::AppMenuAddress addr = server_->appmenu.addressFor(fs);
    outService = std::move(addr.service);
    outPath = std::move(addr.objectPath);
  }

  /// Number the panel should look the menu up under on the AppMenu registrar.
  ///
  /// Native Wayland clients that speak `org_kde_kwin_appmenu` fill
  /// `menuService` / `menuObjectPath` instead, and this value is unused.
  /// Everyone else — Lava clients, Qt5-on-Xwayland, GTK with
  /// appmenu-gtk-module — keys `RegisterWindow` by `appMenuWindowId()`.
  static uint32_t menuWindowId(const ClientSurface &surface) {
    if (surface.window != nullptr) {
      const uint32_t id = surface.window->appMenuWindowId();
      if (id != 0) return id;
    }
    return surface.id;
  }

  /// Tell every panel which window is focused and where its menu lives.
  void postActive(const ClientSurface &surface) {
    if (control_ == nullptr) return;
    std::string service, path;
    menuAddress(surface, service, path);
    const uint32_t registrarId = menuWindowId(surface);
    const uint32_t pid =
        surface.window != nullptr ? surface.window->clientPid() : 0;
    wlr_log(WLR_DEBUG,
            "menu: focus surface=%u registrar=%u pid=%u kde=%s %s title='%s'",
            surface.id, registrarId, pid, service.empty() ? "-" : service.c_str(),
            path.empty() ? "-" : path.c_str(), surface.title.c_str());
    control_->postActiveWindow(surface.id, surface.title, service, path, pid,
                               registrarId, surface.alwaysOnTop(),
                               surface.appId);
  }

  /// A surface's AppMenu address changed. If it is the focused window, re-post
  /// so the panel can open the menu that arrived after focus.
  void onAppMenuChanged(wlr_surface *surface) {
    if (control_ == nullptr || surface == nullptr) return;
    for (const auto &s : surfaces_) {
      if (!s->isForeign() || s->window == nullptr) continue;
      if (s->window->focusSurface() != surface) continue;
      if (s->id == focused_ && !s->panel) postActive(*s);
      return;
    }
  }

  /// Lights whichever control is under the pointer. True if it changed.
  bool hoverBar(ClientSurface &surface, lava::DecorationHit hit) {
    if (surface.hovered == hit) return false;
    surface.hovered = hit;
    drawBar(surface);
    return true;
  }

  /// Loads the face titles are drawn in, and registers it for the atlas.
  void initDecoration(const std::string &fontPath, float pixelSize) {
    if (!decoration_.loadFont(fontPath, pixelSize)) {
      wlr_log(WLR_ERROR, "decoration: no title face at '%s'", fontPath.c_str());
      return;
    }
    const int id = registerFont(fontPath, canvas::pixelSizeTo26_6(pixelSize), 0,
                                canvas::RasterFlags::of(canvas::FontHinting::Normal));
    if (id >= 0) decoration_.setFontId(static_cast<uint32_t>(id));
  }

  /// Resizes a surface and hands the scene its new buffer.
  ///
  /// Always a new buffer: a dmabuf's size and stride are fixed when it is
  /// allocated, so the scene node has to be pointed at a different one rather
  /// than told the old one changed shape.
  void resizeSurface(ClientSurface &surface, uint32_t width, uint32_t height) {
    // A floor, because zero is not a size and a drag can cross the origin.
    // Panels are exempt: a 32-pixel strip is a perfectly good panel, and there
    // is no drag that could shrink one by accident. A menu is exempt for the
    // same reason and it is not a nicety — a two-item menu is 60 pixels tall,
    // and the floor stretched it to 120, so the compositor answered the size
    // its client measured with a different one and the menu drew a plate with
    // half a menu in it.
    const uint32_t floor = surface.furniture() ? 1u : kMinSurface;
    width = width < floor ? floor : width;
    height = height < floor ? floor : height;

    if (surface.isForeign()) {
      // Asked, not told. A client is sent a size and answers with a
      // buffer when it is ready — possibly at a different size, if it has a
      // minimum or snaps to a character cell like a terminal does. The frame
      // takes the requested size now so the bar tracks the drag, and adopts
      // whatever the client actually commits.
      surface.window->requestSize(width, height);
      surface.width = width;
      surface.height = height;
      applyShadow(surface);
      scheduleBackdropRefresh();
      if (surface.bar &&
          surface.bar->resize(width, lava::Decoration::kHeight)) {
        show_surface(surface.barNode, *surface.bar);
      }
      drawBar(surface);
      // Same as the Lava path below. Maximize is move-then-resize: the
      // move posts with the *old* size (usually still clear of the dock)
      // and this is the step that actually covers the strip. Skipping
      // it is why a maximized VS Code left the dock up.
      if (control_ != nullptr) control_->postPanelAreas();
      return;
    }

    if (!surface.canvas->resize(width, height)) return;
    surface.width = width;
    surface.height = height;
    // A resize moves the centre, which is what picks the output.
    syncScale(surface);
    // The shadow is the window's rectangle blurred, so a new rectangle is a
    // new shadow. Rebuilt rather than stretched: a stretched one would soften
    // along one axis and not the other.
    applyShadow(surface);
    scheduleBackdropRefresh();
    // Usually the same buffer at a smaller or larger crop — a surface only
    // hands back a different one when the window outgrew it.
    show_surface(surface.node, *surface.canvas);
    // The bar spans the window, so it follows every width change.
    if (surface.bar && surface.bar->resize(width, lava::Decoration::kHeight)) {
      show_surface(surface.barNode, *surface.bar);
    }
    drawBar(surface);
    // The `Resize` the surface just queued for its client is sitting in the
    // renderer's queue; this is what forwards it, and what redraws the frame
    // already held into the new extent meanwhile.
    pump(surface);
    if (surface.canvas->redraw()) damage(surface);
    // A window that grew into the dock's strip is in the way of it now.
    if (control_ != nullptr && !surface.panel) control_->postPanelAreas();
  }

  uint32_t createPanel(const std::string &arenaId, uint32_t edge,
                       uint32_t thickness, bool reserve,
                       const std::string &title,
                       const std::string &appId) override {
    if (primaryWidth_ == 0 || primaryHeight_ == 0 || workspaces_ == nullptr) {
      wlr_log(WLR_ERROR, "panel: no output yet");
      return 0;
    }
    // A panel is given the length of its edge and chooses only its thickness.
    const bool horizontal = edge == kPanelTop || edge == kPanelBottom;
    const uint32_t w = horizontal ? primaryWidth_ : thickness;
    const uint32_t h = horizontal ? thickness : primaryHeight_;

    // Into the panel tree, which no workspace switch ever disables — a panel
    // that vanished on Alt+2 would be a strange sort of panel. Undecorated,
    // because there is nothing on a panel to drag, close or maximize.
    const uint32_t id =
        openSurface(arenaId, w, h, title, workspaces_->panels, 0, false);
    if (id == 0) return 0;
    ClientSurface *panel = find(id);
    panel->panel = true;
    // `openSurface` recorded the size *this* function worked out, which is
    // not a size the client ever named: `CreatePanel` carries a thickness and
    // an edge, and the length comes from the output. So a panel has no size
    // it could have laid out for, and its first frame is stale by definition
    // until the opening `Resize` reaches it.
    panel->askedWidth = 0;
    panel->askedHeight = 0;
    panel->edge = edge;
    panel->appId = appId;
    // A panel that reserves, reserves all of itself — the strip it draws is
    // the strip it is owed. Only `SetPanelThickness` can make the two differ,
    // and only for as long as something is open.
    panel->reserved = reserve ? thickness : 0;
    // `openSurface` applied corners while `panel` was still false, so it
    // used the desktop window radius. Re-apply now that this is known to be
    // a panel — flush to the screen edge, square corners (see applyCorners).
    applyCorners(*panel);

    layoutPanel(*panel);
    // Above ordinary windows, which is what "panel" mostly means to a user.
    wlr_scene_node_raise_to_top(&panel->node->node);
    // With the position it settled at, which is not the one `openSurface`
    // logged: a panel is placed by its edge, and that happens here.
    wlr_log(WLR_INFO, "panel %u: '%s' at %d,%d on edge %u, %u deep%s", id,
            title.c_str(), panel->x, panel->y, edge, thickness,
            reserve ? ", reserving" : "");
    // A panel that appears while a game is fullscreen must not draw on top
    // of it — the same rule as every other shell change.
    syncShellForFullscreen();
    return id;
  }


  // ─── Context menu ────────────────────────────────────────────────────────
  //
  // The surface a right-click opens. `CreateMenuSurface` in the IDL says why
  // it is its own kind rather than a window a client places for itself; what
  // is here is the surface half — creating it, sizing it to the menu the
  // client measured, putting it where the pointer was, and taking it away
  // again. Who is asked, what is on it and what an item does live on `Server`,
  // which is where the pointer and the window state already are.

  uint32_t createMenuSurface(const std::string &arenaId, uint32_t width,
                             uint32_t height,
                             const std::string &appId) override {
    if (workspaces_ == nullptr || workspaces_->menus == nullptr) return 0;
    // One per desktop. A client that lost track of its own surface gets the
    // one it already has rather than a second invisible surface that nothing
    // will ever show or close.
    if (ClientSurface *existing = find(menuSurfaceId_)) return existing->id;

    // Workspace 0 is a formality: this tree is not a workspace's and is never
    // disabled, so a menu opened on workspace 3 is still drawn.
    const uint32_t id = openSurface(arenaId, width, height, "Menu",
                                    workspaces_->menus, 0, false);
    if (id == 0) return 0;
    ClientSurface *surface = find(id);
    surface->menu = true;
    surface->appId = appId;
    // Not revealed by the ordinary first-frame path. A menu surface is shown
    // by `showMenu` and by nothing else; one that appeared when its client
    // first drew would be a rectangle in the corner of the screen for as long
    // as the process lived.
    surface->awaitingFirstFrame = false;
    surface->revealSerial = 0;
    surface->revealDeadline = {};
    if (surface->node != nullptr) {
      wlr_scene_node_set_enabled(&surface->node->node, false);
    }
    // Like a panel, it asked for nothing and is told everything: there is no
    // size it could have laid out for until a menu arrives.
    surface->askedWidth = 0;
    surface->askedHeight = 0;
    applyCorners(*surface);
    menuSurfaceId_ = id;
    wlr_log(WLR_INFO, "menu: surface %u for '%s' (arena %ux%u)", id,
            appId.c_str(), width, height);
    return id;
  }

  uint32_t createSubmenuSurface(const std::string &arenaId, uint32_t width,
                                uint32_t height) override {
    if (workspaces_ == nullptr || workspaces_->menus == nullptr) return 0;
    // Same tree as the root menu, and hidden the same way: a plate that
    // appeared at the cascade position while the client was still measuring
    // it would be a rectangle in the corner for a frame.
    const uint32_t id = openSurface(arenaId, width, height, "Menu",
                                    workspaces_->menus, 0, false);
    if (id == 0) return 0;
    ClientSurface *surface = find(id);
    surface->menu = true;
    surface->submenu = true;
    if (ClientSurface *root = find(menuSurfaceId_)) {
      surface->appId = root->appId;
    }
    surface->awaitingFirstFrame = false;
    surface->revealSerial = 0;
    surface->revealDeadline = {};
    if (surface->node != nullptr) {
      wlr_scene_node_set_enabled(&surface->node->node, false);
    }
    surface->askedWidth = 0;
    surface->askedHeight = 0;
    applyCorners(*surface);
    wlr_log(WLR_DEBUG, "menu: submenu surface %u (arena %ux%u)", id, width,
            height);
    return id;
  }

  bool isMenuSurface(uint32_t id) const override {
    for (const auto &s : surfaces_) {
      if (s->id == id) return s->menu;
    }
    return false;
  }

  uint32_t menuSurface() const { return menuSurfaceId_; }

  // ─── Session lock ────────────────────────────────────────────────────────
  //
  // The surface half of the lock: making the lock screen's surface and
  // putting it over the screen. Whether the session is locked, and what ends
  // it, is `Server`'s — see `Server::lockSession`.

  uint32_t createLockSurface(const std::string &arenaId, uint32_t width,
                             uint32_t height, const std::string &token,
                             std::string &outReason) override {
    if (server_ == nullptr || workspaces_ == nullptr ||
        workspaces_->lock == nullptr) {
      outReason = "no compositor to lock";
      return 0;
    }
    if (!server_->locked) {
      outReason = "the session is not locked";
      return 0;
    }
    // Compared in full, and the token is long and random: this is the check
    // that keeps any other client from drawing a password prompt over the
    // curtain and reading what is typed into it.
    if (token.empty() || token != server_->lockToken) {
      wlr_log(WLR_ERROR, "lock: refused a lock surface with the wrong token");
      outReason = "not the lock screen this lock started";
      return 0;
    }
    // A lock screen asking twice gets a fresh surface; the old one would be a
    // second, dead copy over the first.
    if (server_->lockSurfaceId != 0) destroySurface(server_->lockSurfaceId);

    const uint32_t id = openSurface(arenaId, width, height, "Lock",
                                    workspaces_->lock, 0, false);
    if (id == 0) {
      outReason = "no arena '" + arenaId + "'";
      return 0;
    }
    ClientSurface *surface = find(id);
    surface->lock = true;
    surface->appId = "LavaLock";
    // It asked for nothing it could lay out against: the output decides.
    surface->askedWidth = 0;
    surface->askedHeight = 0;
    applyCorners(*surface);
    // The screen the pointer is on, which is the one being looked at. The
    // other screens keep only the curtain.
    int x = primaryX_;
    int y = primaryY_;
    uint32_t w = primaryWidth_;
    uint32_t h = primaryHeight_;
    if (server_->cursor != nullptr) {
      outputBoxAt(static_cast<int>(server_->cursor->x),
                  static_cast<int>(server_->cursor->y), x, y, w, h);
    }
    moveSurface(*surface, x, y);
    resizeSurface(*surface, w, h);
    server_->lockSurfaceId = id;
    // It may have been started before the pointer last moved; whatever is
    // under it now is this surface, and it should hear so.
    server_->update_pointer_focus(0);
    wlr_log(WLR_INFO, "lock: surface %u at %d,%d %ux%u", id, x, y, w, h);
    return id;
  }

  bool isLockSurface(uint32_t id) const override {
    return server_ != nullptr && id != 0 && id == server_->lockSurfaceId;
  }

  void lockClientJoined(uint32_t surfaceId) override {
    if (!isLockSurface(surfaceId)) return;
    server_->lockClientJoined();
  }

  void idleSettings(uint32_t &outLockAfter, uint32_t &outScreenOffAfter,
                    uint32_t &outScreenOffLocked,
                    bool &outLockOnSuspend) const override {
    const lava::IdleConfig idle =
        server_ != nullptr ? server_->config.idle : lava::IdleConfig{};
    outLockAfter = idle.lockAfter;
    outScreenOffAfter = idle.screenOffAfter;
    outScreenOffLocked = idle.screenOffLocked;
    outLockOnSuspend = idle.lockOnSuspend;
  }

  void updateIdle(uint32_t lockAfter, uint32_t screenOffAfter,
                  uint32_t screenOffLocked, bool lockOnSuspend,
                  std::string &outError) override {
    if (server_ == nullptr) return;
    // The parser's ceiling, so the file and the running session agree.
    constexpr uint32_t kDay = 86400;
    lava::IdleConfig &idle = server_->config.idle;
    idle.lockAfter = std::min(lockAfter, kDay);
    idle.screenOffAfter = std::min(screenOffAfter, kDay);
    idle.screenOffLocked = std::min(screenOffLocked, kDay);
    if (idle.lockOnSuspend != lockOnSuspend) {
      idle.lockOnSuspend = lockOnSuspend;
      // The delay is what gives the lock time to reach the screen before a
      // suspend; nobody asking for that is a delay nobody should hold.
      if (lockOnSuspend) {
        server_->logind.takeSleepDelay();
      } else {
        server_->logind.releaseSleepDelay();
      }
    }
    server_->armIdleTimer();
    save({{"idle", "lock", formatDuration(idle.lockAfter)},
          {"idle", "screen-off", formatDuration(idle.screenOffAfter)},
          {"idle", "screen-off-locked", formatDuration(idle.screenOffLocked)},
          {"idle", "lock-on-suspend", lockOnSuspend ? "on" : "off"}},
         outError);
  }

  void lockSession() override {
    if (server_ != nullptr) server_->lockSession("requested");
  }

  void switchWorkspace(uint32_t index) override {
    if (server_ != nullptr) server_->switchWorkspace(index);
  }

  void toggleShowDesktop() override {
    if (server_ != nullptr) server_->toggleShowDesktop();
  }

  void workspaceNames(uint32_t &outCurrent,
                      std::vector<std::string> &outNames) const override {
    outCurrent = workspaces_ != nullptr ? workspaces_->current : 0;
    // Every workspace, named or not, so an index always has an entry: a
    // client asking about workspace 9 should not have to know the config
    // only went up to 2.
    outNames.assign(Workspaces::kCount, std::string{});
    if (server_ == nullptr) return;
    const auto &names = server_->config.workspaceNames;
    for (size_t i = 0; i < names.size() && i < outNames.size(); ++i)
      outNames[i] = names[i];
  }

  void setWorkspaceNames(const std::vector<std::string> &names,
                         std::string &outError) override {
    outError.clear();
    if (server_ == nullptr) return;
    std::vector<std::string> &kept = server_->config.workspaceNames;
    kept.resize(Workspaces::kCount);
    // Only the lines that change. A name cleared is written empty, which the
    // parser reads as no name; the line stays, as a setting turned off does.
    std::vector<lava::Setting> changed;
    for (size_t i = 0; i < Workspaces::kCount; ++i) {
      const std::string name =
          i < names.size() ? lava::cleanWorkspaceName(names[i]) : std::string{};
      if (name == kept[i]) continue;
      kept[i] = name;
      changed.push_back({"workspaces", std::to_string(i + 1), name});
    }
    if (!changed.empty()) save(std::move(changed), outError);
  }

  void pointerSettings(PointerState &out) const override {
    if (server_ == nullptr) return;
    out.mouse = server_->config.mouse;
    out.touchpad = server_->config.touchpad;
    out.scrollEasingMs = server_->config.render.scrollEasingMs;
    for (const PointerDevice *pointer : server_->pointers) {
      if (!lava::isConfigurable(pointer->device)) continue;
      (lava::isTouchpad(pointer->device) ? out.hasTouchpad : out.hasMouse) = true;
    }
    const char *override = std::getenv("LAVA_SCROLL_EASING");
    out.scrollEasingOverridden = override != nullptr && *override != '\0';
  }

  void setPointerSettings(const PointerState &settings,
                          std::string &outError) override {
    if (server_ == nullptr) return;
    lava::Config &config = server_->config;
    config.mouse = settings.mouse;
    config.touchpad = settings.touchpad;
    for (PointerDevice *pointer : server_->pointers) {
      lava::applyPointerConfig(pointer->device, config.mouse, config.touchpad);
    }
    // Every other setting on the page arrives with this one unchanged.
    if (config.render.scrollEasingMs != settings.scrollEasingMs) {
      config.render.scrollEasingMs = settings.scrollEasingMs;
      lava::CanvasRenderer::setScrollEasing(config.render.scrollEasingMs);
    }

    auto onOff = [](bool on) { return std::string(on ? "on" : "off"); };
    const lava::PointerConfig &m = config.mouse;
    const lava::PointerConfig &t = config.touchpad;
    save({{"mouse", "speed", lava::formatSpeed(m.speed)},
          {"mouse", "acceleration", m.accel},
          {"mouse", "natural-scroll", onOff(m.naturalScroll)},
          {"touchpad", "speed", lava::formatSpeed(t.speed)},
          {"touchpad", "acceleration", t.accel},
          {"touchpad", "natural-scroll", onOff(t.naturalScroll)},
          {"touchpad", "tap-to-click", onOff(t.tapToClick)},
          {"touchpad", "disable-while-typing", onOff(t.disableWhileTyping)},
          {"touchpad", "scroll", t.scroll},
          {"touchpad", "click", t.click.empty() ? "default" : t.click},
          {"render", "scroll-easing",
           config.render.scrollEasingMs == 0 ? "off"
                                             : std::to_string(config.render.scrollEasingMs)}},
         outError);
  }

  /// Seconds as `lava.conf` spells them for a person: `off`, `10m`, `90s`.
  static std::string formatDuration(uint32_t seconds) {
    if (seconds == 0) return "off";
    if (seconds % 60 == 0) return std::to_string(seconds / 60) + "m";
    return std::to_string(seconds) + "s";
  }

  void lockAttempt(uint32_t surfaceId, std::string password) override {
    if (server_ == nullptr) {
      lava::wipe(password);
      return;
    }
    server_->lockAttempt(surfaceId, std::move(password));
  }

  /// Sizes the menu to what its client measured, puts it at the anchor and
  /// shows it. Returns where it landed, so the caller can log it.
  ///
  /// The client has already drawn this menu at this size — it lays out,
  /// publishes, and only then calls `ShowMenu` — so there is no reveal to
  /// hold here and no frame from the previous menu to flash. That ordering is
  /// the client's contract and the reason this can simply enable the node.
  void placeMenu(ClientSurface &surface, int anchorX, int anchorY,
                 uint32_t width, uint32_t height) {
    // Unconstrained in the output the pointer is on, not the primary one: a
    // right-click on the second screen opens a menu on the second screen.
    const WorkArea area = workAreaAt(anchorX, anchorY);
    // A plate taller than the work area hangs off the bottom no matter how
    // it is flipped: flipping puts it above the anchor, and the clamp then
    // pins the top to the work area with the extra height still past the
    // bottom. The client was told this height (`MenuRequest.maxHeight`) and
    // scrolls; shortening here is what a client that did not is clipped by
    // instead of painted off the screen.
    uint32_t fittedW = width;
    uint32_t fittedH = height;
    if (area.height > 0 && fittedH > area.height) fittedH = area.height;
    if (area.width > 0 && fittedW > area.width) fittedW = area.width;
    if (fittedW != width || fittedH != height) {
      wlr_log(WLR_DEBUG, "menu: plate %ux%u capped to %ux%u", width, height,
              fittedW, fittedH);
    }
    resizeSurface(surface, fittedW, fittedH);
    const int w = static_cast<int>(surface.width);
    const int h = static_cast<int>(surface.height);
    const int right = area.x + static_cast<int>(area.width);
    const int bottom = area.y + static_cast<int>(area.height);

    // Flip before sliding, which is the rule `xdg_popup` unconstraining uses
    // and the one that keeps a menu off the pointer: a menu that ran past the
    // bottom is opened *above* the click rather than slid up over it, where
    // the first item would land under the cursor and the next click would
    // choose it by accident.
    int x = anchorX;
    if (x + w > right) x = anchorX - w;
    int y = anchorY;
    if (y + h > bottom) y = anchorY - h;
    // Slide is the fallback for a menu taller than the screen, which flipping
    // cannot help. Clamped low last so the top stays visible: the items a
    // user reads first are up there.
    x = std::min(x, right - w);
    y = std::min(y, bottom - h);
    x = std::max(x, area.x);
    y = std::max(y, area.y);

    moveSurface(surface, x, y);
    if (surface.node != nullptr) {
      wlr_scene_node_set_enabled(&surface.node->node, true);
      wlr_scene_node_raise_to_top(&surface.node->node);
    }
    damage(surface);
  }

  bool showMenu(uint32_t surfaceId, uint32_t serial, uint32_t width,
                uint32_t height) override;
  bool showSubmenu(uint32_t surfaceId, uint32_t parentId, uint32_t serial,
                   int32_t rowX, int32_t rowY, uint32_t rowW, uint32_t rowH,
                   uint32_t width, uint32_t height) override;
  uint32_t openClientMenu(
      uint32_t surfaceId, int32_t x, int32_t y, const std::string &title,
      const std::vector<lava::CompositorHost::MenuEntry> &items) override;
  void menuChosen(uint32_t serial, uint32_t chosen) override;
  void menuClientLeft(uint32_t surfaceId) override;

  /// Takes the menu off the screen. Safe when none is up.
  void hideMenu() {
    ClientSurface *surface = find(menuSurfaceId_);
    if (surface == nullptr || surface->node == nullptr) return;
    if (!surface->node->node.enabled) return;
    wlr_scene_node_set_enabled(&surface->node->node, false);
    // Its frost too. The plates are siblings of the node in the menus tree,
    // so switching the menu off leaves them up as a blurred rectangle where
    // it stood.
    hidePlates(*surface);
    damage(*surface);
    // What was behind it is behind nothing now, and a frosted panel samples
    // the desktop rather than its own window.
    scheduleBackdropRefresh();
  }

  /// Whether the pointer is inside the open menu or one of its fly-outs.
  ///
  /// The root plate alone is not the menu once a branch is open: a press on
  /// the branch is the menu's, and a press that misses every plate is the
  /// dismiss. A hidden plate — still measuring, or already taken down — does
  /// not count, which is what `visible` is for.
  bool menuHit(double lx, double ly) {
    auto inside = [&](const ClientSurface &s) {
      if (!visible(s)) return false;
      double sx = 0, sy = 0;
      return s.hit(lx, ly, sx, sy);
    };
    if (ClientSurface *root = find(menuSurfaceId_);
        root != nullptr && inside(*root)) {
      return true;
    }
    for (uint32_t id : submenus_) {
      if (ClientSurface *branch = find(id);
          branch != nullptr && inside(*branch)) {
        return true;
      }
    }
    return false;
  }

  /// Drops every fly-out. Safe when there are none.
  ///
  /// Destroyed rather than hidden: a branch is created for one opening and
  /// the client closes its window when the menu goes, but the compositor is
  /// the one that knows the menu is over, and a plate left hidden still owns
  /// a canvas. `std::list` keeps the caller's iterator valid across an erase
  /// of some other element, which is why this may run from inside
  /// `destroySurface` of the root menu.
  void closeSubmenus() {
    const std::vector<uint32_t> ids = submenus_;
    submenus_.clear();
    for (uint32_t id : ids) {
      if (find(id) != nullptr) destroySurface(id);
    }
  }

  /// Beside the row, overlapping it by two pixels so the pointer can cross.
  ///
  /// Right when that side has room, otherwise left — whichever fits, and the
  /// roomier of the two when neither does. Vertically level with the row,
  /// slid up so the plate stays in the work area. A submenu is read from its
  /// first item down, so it does not flip above the row the way the root
  /// menu flips above the click.
  void placeSubmenu(ClientSurface &child, const ClientSurface &parent,
                    int rowX, int rowY, uint32_t rowW, uint32_t /*rowH*/,
                    uint32_t width, uint32_t height) {
    constexpr int kOverlap = 2;
    const int anchorX = parent.x + rowX;
    const int anchorY = parent.y + rowY;
    const WorkArea area = workAreaAt(anchorX, anchorY);
    uint32_t fittedW = width;
    uint32_t fittedH = height;
    if (area.height > 0 && fittedH > area.height) fittedH = area.height;
    if (area.width > 0 && fittedW > area.width) fittedW = area.width;
    resizeSurface(child, fittedW, fittedH);

    const int w = static_cast<int>(child.width);
    const int h = static_cast<int>(child.height);
    const int right = area.x + static_cast<int>(area.width);
    const int bottom = area.y + static_cast<int>(area.height);
    const int rowRight = anchorX + static_cast<int>(rowW);
    const int roomRight = right - rowRight;
    const int roomLeft = anchorX - area.x;
    int x;
    if (roomRight >= w - kOverlap || roomRight >= roomLeft) {
      x = rowRight - kOverlap;
    } else {
      x = anchorX - w + kOverlap;
    }
    // Level with the row, a few pixels up so the first item sits on the row
    // that opened it rather than a step below. Then slid, never flipped:
    // the items a user reads first are the top of the branch.
    int y = anchorY - 4;
    if (y + h > bottom) y = bottom - h;
    if (y < area.y) y = area.y;
    if (x + w > right) x = right - w;
    if (x < area.x) x = area.x;

    moveSurface(child, x, y);
    if (child.node != nullptr) {
      wlr_scene_node_set_enabled(&child.node->node, true);
      wlr_scene_node_raise_to_top(&child.node->node);
    }
    damage(child);
    wlr_log(WLR_DEBUG, "menu: submenu %u of %u at %d,%d %ux%u", child.id,
            parent.id, child.x, child.y, child.width, child.height);
  }

  // ─── Window state ────────────────────────────────────────────────────────
  //
  // The other end of the buttons in `Decoration`. A client that draws its own
  // frame reaches the same code the compositor's strip does, which is what
  // stops the two kinds of window from acquiring two ideas of what "maximize"
  // means.

  bool beginMove(uint32_t id) override;

  bool startDrag(uint32_t id, const std::vector<std::string> &paths,
                 const DragChip &chip) override;

  /// A drag chip, drawn once into a surface of its own — see `StartDrag`.
  ///
  /// Null without a device, for an empty chip, or if it would not draw. A
  /// drag without a chip is still a drag, so none of those is an error.
  std::unique_ptr<lava::CanvasSurface> renderDragChip(const DragChip &chip) {
    if (renderer_ == nullptr || chip.commands.empty() || chip.width == 0 ||
        chip.height == 0) {
      return nullptr;
    }
    std::unique_ptr<lava::CanvasSurface> surface =
        renderer_->createSurface(chip.width, chip.height);
    if (!surface) return nullptr;
    canvas::DrawList list;
    list.commands = chip.commands.data();
    list.commandCount = chip.commands.size();
    list.glyphs = chip.glyphs.data();
    list.glyphCount = chip.glyphs.size();
    list.meshVertices = chip.meshVertices.data();
    list.meshVertexCount = chip.meshVertices.size();
    list.gradients = chip.gradients.data();
    list.gradientCount = chip.gradients.size();
    if (!surface->renderList(list)) return nullptr;
    return surface;
  }

  bool toggleMaximize(uint32_t id, bool &outMaximized) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    // A panel is placed by its edge and has nothing to restore to.
    if (!surface->furniture()) {
      setMaximized(*surface, !surface->maximized);
    }
    outMaximized = surface->maximized;
    return true;
  }

  bool setMaximized(uint32_t id, bool on) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    // Same refusal as the toggle: a panel, a menu or the lock is placed by
    // the compositor and has nothing to restore to.
    if (!surface->furniture()) setMaximized(*surface, on);
    return true;
  }

  bool minimize(uint32_t id) override;

  bool setAlwaysOnTop(uint32_t id, bool on) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    setAlwaysOnTop(*surface, on);
    return true;
  }

  /// The middle of the work area of the output the window is on, as a first
  /// launch places it. A maximized or fullscreen window is left where it is:
  /// it already fills the area this would centre it in.
  bool centerWindow(uint32_t id) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    if (surface->furniture() || surface->fixedFrame || surface->maximized ||
        surface->fullscreen) {
      return true;
    }
    const WorkArea area =
        workAreaAt(surfaceCenterX(*surface), surfaceCenterY(*surface));
    const int roomX =
        static_cast<int>(area.width) - static_cast<int>(surface->width);
    const int roomY =
        static_cast<int>(area.height) - surface->frameHeight();
    moveSurface(*surface, area.x + std::max(0, roomX) / 2,
                area.y + std::max(0, roomY) / 2);
    // Remembered, as the end of a drag is: centring is where the user put it.
    rememberPlacement(*surface);
    return true;
  }

  bool closeWindow(uint32_t id) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    if (surface->furniture()) return true;
    requestClose(*surface);
    return true;
  }

  bool setMinSize(uint32_t id, uint32_t minWidth, uint32_t minHeight) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    surface->minWidth = minWidth;
    surface->minHeight = minHeight;
    // Recorded, not acted on. This bounds what the *user* can drag the window
    // down to, which is what a minimum is for; a window that opened smaller
    // than its own minimum asked for that size explicitly and is left alone.
    //
    // Growing it here was the first version and is deliberately gone: the
    // resize goes out through the exported buffer, which at this point in a
    // surface's life is not yet in a state to take one, so the call returned
    // quietly having done nothing. A feature that works only sometimes and
    // says nothing when it does not is worse than one with a stated edge.
    return true;
  }

  bool setResizable(uint32_t id, bool resizable) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    surface->resizable = resizable;
    // A fixed-size window (e.g. LavaCalc opening in Basic mode after closing
    // in Scientific/Programmer mode) keeps its remembered position but must
    // open at the exact size it asked for in `CreateSurface`.
    if (!resizable && surface->awaitingFirstFrame && surface->askedWidth > 0 &&
        surface->askedHeight > 0 &&
        (surface->width != surface->askedWidth ||
         surface->height != surface->askedHeight)) {
      commitProgrammaticResize(*surface, surface->askedWidth,
                               surface->askedHeight);
      if (surface->resizeSerial != 0) {
        surface->revealSerial = surface->resizeSerial;
      }
    }
    return true;
  }

  void commitProgrammaticResize(ClientSurface &surface, uint32_t width,
                                uint32_t height) {
    const WorkArea area = workAreaAt(surface.x, surface.y);
    if (area.width > 0 && width > area.width) width = area.width;
    if (area.height > 0 && height > area.height) height = area.height;
    if (width == surface.width && height == surface.height) {
      if (surface.canvas && surface.canvas->redraw()) damage(surface);
      return;
    }
    resizeSurface(surface, width, height);
    // Keep the resized window inside the work area if growing pushed an edge out.
    if (area.width > 0 && area.height > 0) {
      int nx = surface.x;
      int ny = surface.y;
      const int right = area.x + static_cast<int>(area.width);
      const int bottom = area.y + static_cast<int>(area.height);
      if (nx + static_cast<int>(surface.width) > right) {
        nx = std::max(area.x, right - static_cast<int>(surface.width));
      }
      if (ny + static_cast<int>(surface.height) > bottom) {
        ny = std::max(area.y, bottom - static_cast<int>(surface.height));
      }
      if (nx != surface.x || ny != surface.y) {
        moveSurface(surface, nx, ny);
      }
    }
  }

  bool resizeSurfaceById(uint32_t id, uint32_t width,
                         uint32_t height) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    const WorkArea area = workAreaAt(surface->x, surface->y);
    if (area.width > 0 && width > area.width) width = area.width;
    if (area.height > 0 && height > area.height) height = area.height;
    if (width == 0 || height == 0) return true;
    if (!surface->canvas || !control_ || !frameShown(*surface)) {
      surface->pendingResize.reset();
      commitProgrammaticResize(*surface, width, height);
      return true;
    }
    const auto &pending = surface->pendingResize;
    if (pending && pending->width == width && pending->height == height) {
      return true;
    }
    if (!pending && surface->width == width && surface->height == height) {
      return true;
    }
    // Configure the client without resizing its exported canvas, frost, or
    // shadow yet — the old frame stays clean on screen until a frame laid out
    // at the new size arrives in `drawPresented`.
    const uint32_t serial = control_->postInput(
        id, static_cast<uint32_t>(canvas::InputEventKind::resize),
        width, height, 0, 0);
    if (serial == 0) {
      surface->pendingResize.reset();
      commitProgrammaticResize(*surface, width, height);
      return true;
    }
    surface->pendingResize = ClientSurface::ResizeRequest{
        width, height, serial,
        std::chrono::steady_clock::now() +
            std::chrono::milliseconds(kRevealHoldMs)};
    sweepRevealDeadlines();
    return true;
  }

  /// The floor for one axis: the client's own, never below the compositor's
  /// and never above what the work area can show — a minimum that does not
  /// fit on the screen is not a minimum anybody can honour.
  uint32_t minFor(const ClientSurface &surface, bool horizontal) const {
    const uint32_t asked = horizontal ? surface.minWidth : surface.minHeight;
    const WorkArea area = workAreaAt(surface.x, surface.y);
    const uint32_t available = horizontal ? area.width : area.height;
    uint32_t floor = std::max(asked, kMinSurface);
    if (available > 0) floor = std::min(floor, available);
    return std::max(floor, kMinSurface);
  }

  bool setPanelThickness(uint32_t id, uint32_t thickness,
                         uint32_t reserved) override {
    ClientSurface *panel = find(id);
    if (panel == nullptr || !panel->panel) return false;
    // A panel cannot be owed more than it occupies. Clamped rather than
    // refused: the caller's intent is plain, and the arithmetic below would
    // otherwise hand out a negative work area.
    panel->reserved = reserved > thickness ? thickness : reserved;
    const bool horizontal =
        panel->edge == kPanelTop || panel->edge == kPanelBottom;
    const uint32_t width = horizontal ? primaryWidth_ : thickness;
    const uint32_t height = horizontal ? thickness : primaryHeight_;

    // Resize the canvas now — the client cannot draw a taller frame until it
    // has the room — but leave the scene where it is until that frame lands.
    //
    // A bottom or right panel's origin is `screen - thickness`, so growing one
    // moves its top edge up the screen. The frame the client last published
    // was measured from the old edge, and a canvas draws from its top-left, so
    // applying the new geometry before a frame exists for it takes the *old*
    // picture along for the ride: the dock's plate, drawn at the bottom of a
    // 138pt surface, reappears 116px up a 254pt one — floating in mid-air,
    // exactly where the window shelf is about to open. One compositor frame of
    // it, but it lands at the moment the user is looking there, which is what
    // made opening a preview flash a copy of the dock above the dock.
    //
    // Held, there is nothing to see: the same pixels stay in the same place
    // until `present` swaps in a frame that was drawn for the new size, and
    // the two changes happen in one commit. See `commitPanelGeometry`.
    if (panel->canvas && (panel->width != width || panel->height != height)) {
      if (panel->canvas->resize(width, height)) {
        if (!panel->pendingPanelGeometry) {
          panel->panelGeometrySince = std::chrono::steady_clock::now();
        }
        panel->pendingPanelGeometry = true;
        // The `Resize` the client needs is queued by that call; this is what
        // sends it, and it is the whole reason the frame we are waiting for
        // will be drawn at all.
        pump(*panel);
      }
    } else {
      resizeSurface(*panel, width, height);
      layoutPanel(*panel);
    }
    // A bottom or right panel grows *into* the screen, so its origin moved;
    // `layoutPanel` has just put it back. What is left is everything that was
    // laid out against the old reservation — which is only the maximized
    // windows, since a maximized window is a promise about the work area
    // rather than a size the user chose.
    for (auto &surface : surfaces_) {
      if (surface->panel) continue;
      if (surface->fullscreen) fillOutput(*surface);
      else if (surface->maximized) fillWorkArea(*surface);
    }
    return true;
  }

  void windowList(uint32_t &outCurrentWorkspace,
                  std::vector<WindowEntry> &outWindows) const override {
    outCurrentWorkspace = workspaces_ != nullptr ? workspaces_->current : 0;
    outWindows.clear();
    for (const auto &surface : surfaces_) {
      // Panels are furniture, not windows. A dock listing itself, and the
      // panel beside it, would be a dock listing the desktop's own parts.
      if (surface->panel) continue;
      // The switcher is a regular surface (it needs the keyboard, which a
      // panel never gets) but it is not an application the user opened.
      if (surface->appId == kSwitcherAppId) continue;
      // Nor is the context menu, which is furniture the way a panel is — and
      // is invisible most of the time, so a dock listing it would show an
      // entry for a window nobody can point at.
      if (surface->menu || surface->lock) continue;
      WindowEntry entry;
      entry.surfaceId = surface->id;
      entry.title = surface->title;
      entry.appId = surface->appId;
      entry.workspace = surface->workspace;
      entry.minimized = surface->minimized;
      entry.focused = surface->id == focused_;
      entry.width = surface->width;
      entry.height = surface->height;
      outWindows.push_back(std::move(entry));
    }
  }

  bool activateWindow(uint32_t id) override;

  /// The window a cycle key should land on, or 0 when there is nowhere to go.
  ///
  /// `sameApp` is the difference between the two cycles the keyboard has: one
  /// walks this application's own windows — the stack the dock draws a badge
  /// for — and the other walks everything on the workspace.
  ///
  /// The ring is in **creation order**, which is what surface ids already are,
  /// and deliberately not the order `surfaces_` is kept in. That one is the
  /// stacking order and it changes every time a window is focused: a cycle
  /// following it would put the window you just left back at the front of the
  /// ring, so a third press would return to where the first started and the
  /// windows past the second could never be reached at all. Creation order
  /// does not move under the keys pressing it.
  ///
  /// Minimized windows are in the ring, because they are in the stack — the
  /// badge counts them, the dock's shelf shows them, and `activateWindow`
  /// restores whatever it lands on. A window you put away is still one of the
  /// ones you are cycling through.
  uint32_t cycleTarget(uint32_t from, bool forward, bool sameApp) const {
    const ClientSurface *anchor = nullptr;
    for (const auto &surface : surfaces_) {
      if (surface->id == from) anchor = surface.get();
    }
    const uint32_t workspace = anchor != nullptr ? anchor->workspace
                             : workspaces_ != nullptr ? workspaces_->current
                                                      : 0;
    // An application with no id is not an application: two windows that
    // both say nothing are not two windows of the same thing, and a stack
    // cycle through them would be a cycle through strangers.
    if (sameApp && (anchor == nullptr || anchor->appId.empty())) return 0;

    std::vector<uint32_t> ring;
    for (const auto &surface : surfaces_) {
      // The same three exclusions the window list makes, for the same
      // reasons — furniture is not somewhere the keyboard can go.
      if (surface->furniture()) continue;
      if (surface->appId == kSwitcherAppId) continue;
      if (surface->workspace != workspace) continue;
      if (sameApp && surface->appId != anchor->appId) continue;
      ring.push_back(surface->id);
    }
    if (ring.size() < 2) return 0;
    std::sort(ring.begin(), ring.end());

    const auto at = std::find(ring.begin(), ring.end(), from);
    if (at == ring.end()) return forward ? ring.front() : ring.back();
    const size_t index = static_cast<size_t>(at - ring.begin());
    const size_t next = forward ? (index + 1) % ring.size()
                                : (index + ring.size() - 1) % ring.size();
    return ring[next];
  }

  void setCursor(uint32_t id, uint32_t shape) override;
  bool lockPointer(uint32_t id, bool locked) override;

  bool setInputRegion(uint32_t id,
                      std::vector<ClientSurface::InputRect> rects) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    surface->inputRects = std::move(rects);
    // The Lava hit path reads these on every test. The scene path needs the
    // callback installed once; re-bind is cheap and covers a surface that was
    // somehow created without it.
    if (surface->node != nullptr) bind_content_input(surface->node, surface);
    return true;
  }

  bool setBackdrop(uint32_t id, std::vector<FrostRect> plates) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    // Rects in the coordinates of a size the scene does not show yet: kept
    // for `commitPanelGeometry`, the newest winning.
    if (surface->pendingPanelGeometry) {
      surface->heldFrost = std::move(plates);
      return true;
    }
    applyBackdrop(*surface, std::move(plates));
    return true;
  }

  void applyBackdrop(ClientSurface &surfaceRef, std::vector<FrostRect> rects) {
    ClientSurface *surface = &surfaceRef;
    const uint32_t id = surface->id;
    float radius = 0.f;
    for (const auto &rect : rects) radius = std::max(radius, rect.radius);
    const float next = std::clamp(radius, 0.f, 64.f);

    // Same radius over the same rectangles is the common case by a distance:
    // a client sends its frost every frame it draws, and a menu that is still
    // open is still the same menu.
    bool same = surface->backdropBlurRadius == next &&
                surface->frostPlates.size() == rects.size();
    for (size_t i = 0; same && i < rects.size(); ++i) {
      const auto &had = surface->frostPlates[i];
      same = had.x == rects[i].x && had.y == rects[i].y &&
             had.w == std::max(0.f, rects[i].w) &&
             had.h == std::max(0.f, rects[i].h) &&
             had.corner == std::max(0.f, rects[i].cornerRadius) &&
             had.refraction == rects[i].refraction &&
             had.frost == rects[i].frost && had.radius == rects[i].radius &&
             had.rim == rects[i].rim &&
             had.magnification == rects[i].magnification;
    }
    if (same) return;

    surface->backdropBlurRadius = next;
    if (next <= 0.f || rects.empty()) {
      clearBackdrop(*surface);
    } else {
      // The plates that survive keep their canvas and their scene node: a
      // menu whose submenu opened is the same plate at the same place, and
      // tearing it down to build the same thing again would flash the frost
      // off for a frame — which is the bug this list exists to fix.
      for (size_t i = rects.size(); i < surface->frostPlates.size(); ++i) {
        discardPlate(surface->frostPlates[i]);
      }
      surface->frostPlates.resize(rects.size());
      for (size_t i = 0; i < rects.size(); ++i) {
        auto &plate = surface->frostPlates[i];
        plate.x = rects[i].x;
        plate.y = rects[i].y;
        plate.w = std::max(0.f, rects[i].w);
        plate.h = std::max(0.f, rects[i].h);
        plate.corner = std::max(0.f, rects[i].cornerRadius);
        plate.refraction = std::clamp(rects[i].refraction, 0.f, 64.f);
        plate.frost = std::clamp(rects[i].frost, 0.f, 1.f);
        plate.radius = std::clamp(rects[i].radius, 0.f, 64.f);
        plate.rim = std::clamp(rects[i].rim, 0.f, 1.f);
        plate.magnification = std::clamp(rects[i].magnification, 1.f, 4.f);
        // Up to 3.9: what `canvas::encodeSaturation` can carry.
        plate.saturation = std::clamp(rects[i].saturation, 0.f, 3.9f);
      }
    }
    wlr_log(WLR_INFO, "surface %u: backdrop blur %.0f over %zu rect(s)", id,
            next, surface->frostPlates.size());
    scheduleBackdropRefresh();
    // A window still waiting for its first frame is captured now rather than
    // on the next output frame. A popup's plate is its root view's, sent just
    // before the frame that reveals it; captured a frame later, the popup
    // would come up clear and frost under the user's eyes. Held, the window
    // is not on screen, so the capture cannot contain it. A fly-out not yet
    // placed, or the resident menu, is refused by `captureBackdrop` itself.
    if (surface->awaitingFirstFrame && !surface->frostPlates.empty()) {
      captureBackdrop(*surface);
    }
  }

  void endSession() override {
    if (server_ == nullptr || server_->display == nullptr) return;
    wlr_log(WLR_INFO, "session: ended by a client");
    lava::arm_shutdown_watchdog();
    wl_display_terminate(server_->display);
  }

  /// Recaptures frosted plates when what is behind a window may have changed —
  /// either the window set moved (`backdropBlurDirty_`) or something behind a
  /// plate painted (`backdropContentDirty_`, rate limited). Cheap when nobody
  /// asked: no surface with a radius, nothing to do. Called from the output
  /// frame callback, before the composite.
  void refreshBackdropBlurs() {
    if (server_ == nullptr || workspaces_ == nullptr) return;
    bool live = false;
    if (backdropContentDirty_) {
      const auto now = std::chrono::steady_clock::now();
      if (now - lastLiveFrost_ >= kLiveFrostInterval) {
        lastLiveFrost_ = now;
        backdropContentDirty_ = false;
        live = true;
      } else {
        // Too soon, but the frame that painted may be the last one — a film
        // that just paused leaves its final frame on screen and commits
        // nothing more. Nothing else would wake us to catch up on it, so keep
        // the output awake for one more turn rather than dropping it.
        for (Output *output : server_->outputs) {
          if (output->wlr != nullptr && output->wlr->enabled) {
            wlr_output_schedule_frame(output->wlr);
          }
        }
      }
    }
    const bool structural = backdropBlurDirty_;
    const bool moved = backdropMoveDirty_;
    if (!structural && !live && !moved) return;
    backdropBlurDirty_ = false;
    backdropMoveDirty_ = false;
    bool anyFrost = false;
    for (auto &owned : surfaces_) {
      if (owned->backdropBlurRadius <= 0.f) continue;
      // A resident menu keeps its radius between openings. Hidden, it is not
      // a reason to hold a capture swapchain per output for the rest of the
      // session.
      if (owned->menu && !visible(*owned)) {
        hidePlates(*owned);
        continue;
      }
      anyFrost = true;
      // A structural pass takes everything; a live one only what painted
      // under, a move only what it passed. Both flags go with any capture:
      // a capture is a capture.
      const bool due = structural || owned->frostMoved ||
                       (live && owned->frostStale);
      if (!due) continue;
      owned->frostStale = false;
      owned->frostMoved = false;
      if (!owned->minimized) captureBackdrop(*owned);
    }
    // The last frosted window closed, or gave its radius up. Hand the capture
    // swapchains back rather than keep a screen's worth of buffers per output
    // alive for something nobody is going to ask for again. Only worth
    // checking on a structural pass — a live one has a frosted window by
    // definition.
    if (structural && !anyFrost) {
      for (Output *output : server_->outputs) {
        if (output->captureChain == nullptr) continue;
        wlr_swapchain_destroy(output->captureChain);
        output->captureChain = nullptr;
      }
    }
  }

  void appearance(float &outCornerRadius, float &outShadowBlur,
                  float &outShadowOpacity,
                  float &outShadowOffsetY) const override {
    outCornerRadius = cornerRadius_;
    outShadowBlur = shadowBlur_;
    outShadowOpacity = shadowOpacity_;
    outShadowOffsetY = shadowOffsetY_;
  }

  void systemTheme(std::string &outName) const override {
    if (server_ == nullptr) {
      outName = "dark";
      return;
    }
    outName = server_->config.theme.name;
  }

  void updateSystemTheme(const std::string &name,
                         std::string &outError) override {
    std::string taken = lava::canonicalThemeName(name);
    if (server_ != nullptr) server_->config.theme.name = taken;
    save({{"theme", "name", taken}}, outError);
    if (control_ != nullptr) control_->postSystemTheme();
  }

  // ─── Settings ────────────────────────────────────────────────────────────
  //
  // Apply, then save. The applying is what makes a slider worth having; the
  // saving is what makes it worth using. Both halves go through the same
  // paths a SIGHUP reload does — this is the same change, arriving by a
  // different route, and a second implementation of "put the config into
  // effect" is a second implementation to keep in step.

  std::string configPath() const override {
    return server_ != nullptr ? server_->configPath : lava::Config::defaultPath();
  }

  void updateAppearance(float cornerRadius, float shadowBlur,
                        float shadowOpacity, float shadowOffsetY,
                        std::string &outError) override {
    // The same limits the config parser applies, for the same reason: these
    // are what the renderer will actually draw, and a client should not have
    // to know them to avoid asking for nonsense.
    const auto clampInt = [](float value, int32_t low, int32_t high) {
      const int32_t rounded = static_cast<int32_t>(std::lround(value));
      return rounded < low ? low : (rounded > high ? high : rounded);
    };
    const int32_t radius = clampInt(cornerRadius, 0, 64);
    const int32_t blur = clampInt(shadowBlur, 0, 128);
    const int32_t offsetY = clampInt(shadowOffsetY, -128, 128);
    const float opacity =
        shadowOpacity < 0.f ? 0.f : (shadowOpacity > 1.f ? 1.f : shadowOpacity);

    if (server_ != nullptr) {
      server_->config.appearance.cornerRadius = radius;
      server_->config.appearance.shadowBlur = blur;
      server_->config.appearance.shadowOpacity = opacity;
      server_->config.appearance.shadowOffsetY = offsetY;
    }
    setAppearance(static_cast<float>(radius), static_cast<float>(blur), opacity,
                  static_cast<float>(offsetY));

    save({{"appearance", "corner-radius", std::to_string(radius)},
          {"appearance", "shadow-blur", std::to_string(blur)},
          {"appearance", "shadow-opacity", format_float(opacity)},
          {"appearance", "shadow-offset-y", std::to_string(offsetY)}},
         outError);
  }

  void background(std::string &outMode, uint32_t &outColor,
                  std::string &outPicture, std::string &outFit) const override {
    // Read off the live backdrop rather than off the config, so a picture that
    // was refused at startup reports the colour that is actually up. The two
    // agree in every other case; this is the one that matters.
    const lava::BackgroundConfig &background =
        server_ != nullptr ? server_->wallpaper.config()
                           : lava::BackgroundConfig{};
    outMode    = background.mode;
    outColor   = background.color;
    outPicture = background.picture;
    outFit     = background.fit;
  }

  void updateBackground(const std::string &mode, uint32_t color,
                        const std::string &picture, const std::string &fit,
                        std::string &outPictureError,
                        std::string &outError) override {
    if (server_ == nullptr) return;

    lava::BackgroundConfig wanted;
    wanted.mode    = lava::canonicalWallpaperMode(mode);
    wanted.color   = color & 0x00ffffffu;
    wanted.picture = picture;
    wanted.fit     = lava::canonicalWallpaperFit(fit);

    // Applied first, and only saved if it took. A path that does not decode
    // must not reach the config file: the next start would read it back, fail
    // again, and the desktop would come up wrong every time from then on.
    if (!server_->wallpaper.apply(wanted, outPictureError)) return;

    server_->config.background = server_->wallpaper.config();
    const lava::BackgroundConfig &saved = server_->config.background;
    save({{"background", "mode", saved.mode},
          {"background", "color", lava::formatWallpaperColor(saved.color)},
          {"background", "picture", saved.picture},
          {"background", "fit", saved.fit}},
         outError);
  }

  void keyboardSettings(KeyboardState &out) const override {
    if (server_ == nullptr) return;
    const lava::KeyboardConfig &keyboard = server_->config.keyboard;
    out.layout = keyboard.layout;
    out.variant = keyboard.variant;
    out.options = keyboard.options;
    out.model = keyboard.model;
    out.rules = keyboard.rules;
    out.repeatRate = keyboard.repeatRate;
    out.repeatDelay = keyboard.repeatDelay;
    out.modKey = keyboard.modKey.empty() ? "alt" : keyboard.modKey;
  }

  void setKeyboardSettings(const KeyboardState &settings,
                           std::string &outError) override {
    if (server_ == nullptr) return;
    lava::KeyboardConfig &keyboard = server_->config.keyboard;
    keyboard.layout = settings.layout;
    keyboard.variant = settings.variant;
    keyboard.options = settings.options;
    keyboard.model = settings.model;
    keyboard.rules = settings.rules;
    // Nonsense here would be a keyboard that repeats forever or not at all,
    // and neither is recoverable by typing.
    keyboard.repeatRate = std::clamp(settings.repeatRate, 0, 100);
    keyboard.repeatDelay = std::clamp(settings.repeatDelay, 100, 2000);
    // Stored and persisted whatever the session is. A nested compositor still
    // answers to Alt — `shortcut_mod_mask` sees to that — but it says so by
    // behaving that way, not by writing Alt over the choice in a `lava.conf`
    // it shares with the real session.
    keyboard.modKey = normalize_mod_key(settings.modKey);

    // Every connected client is sent the new keymap by wlroots as a side
    // effect, so this reaches applications that are already running.
    for (Keyboard *device : server_->keyboards) device->applyKeymap(keyboard);

    std::vector<lava::Setting> writes = {
        {"keyboard", "layout", keyboard.layout},
        {"keyboard", "variant", keyboard.variant},
        {"keyboard", "options", keyboard.options},
        {"keyboard", "model", keyboard.model},
        {"keyboard", "rules", keyboard.rules},
        {"keyboard", "repeat-rate", std::to_string(keyboard.repeatRate)},
        {"keyboard", "repeat-delay", std::to_string(keyboard.repeatDelay)},
    };
    writes.push_back({"keyboard", "mod-key", keyboard.modKey});
    save(writes, outError);
  }

  void keyboardLayouts(std::vector<LayoutEntry> &out) const override {
    collect_keyboard_layouts(out);
  }

  void keyBindings(std::vector<BindingEntry> &out) const override {
    // The live mod name, so the list matches what will actually fire — which
    // in a nested session is Alt whatever the config says.
    const char *mod =
        (server_ != nullptr && !server_->nested &&
         server_->config.keyboard.modKey == "super")
            ? "Super"
            : "Alt";
    collect_key_bindings(out, mod);
  }

  void outputList(std::vector<OutputEntry> &out) const override {
    if (server_ == nullptr) return;
    for (Output *output : server_->outputs) {
      OutputEntry entry;
      entry.name = output->wlr->name != nullptr ? output->wlr->name : "";
      entry.description = describe_output(*output->wlr);
      entry.enabled = output->wlr->enabled;
      entry.width = static_cast<uint32_t>(output->wlr->width);
      entry.height = static_cast<uint32_t>(output->wlr->height);
      entry.refresh = static_cast<uint32_t>(output->wlr->refresh);
      entry.scale = output->wlr->scale;
      entry.transform = static_cast<uint32_t>(output->wlr->transform);
      if (const wlr_output_layout_output *placed =
              wlr_output_layout_get(server_->output_layout, output->wlr)) {
        entry.x = placed->x;
        entry.y = placed->y;
      }
      out.push_back(std::move(entry));
    }
    // Mark the screen that is actually hosting the panel, not the
    // remembered name — that one may be unplugged.
    const std::string primary = effectivePrimaryName();
    for (OutputEntry &entry : out) {
      entry.primary = entry.enabled && !primary.empty() && entry.name == primary;
    }
  }

  bool outputModes(const std::string &name,
                   std::vector<ModeEntry> &out) const override {
    Output *output = findOutput(name);
    if (output == nullptr) return false;

    wlr_output_mode *mode = nullptr;
    wl_list_for_each(mode, &output->wlr->modes, link) {
      ModeEntry entry;
      entry.width = static_cast<uint32_t>(mode->width);
      entry.height = static_cast<uint32_t>(mode->height);
      entry.refresh = static_cast<uint32_t>(mode->refresh);
      entry.preferred = mode->preferred;
      entry.current = output->wlr->current_mode == mode;
      out.push_back(entry);
    }

    // EDID often lists the same size and rate twice — a 4:3 vs 16:9
    // picture-aspect flag, or reduced-blanking vs standard — and those
    // collapse to one `OutputMode` because that is everything the message
    // carries. Merging current/preferred so a collapsed pair still shows
    // as the one in use. Not an adjacent-after-sort unique: two modes can
    // share an area (1920×1080 and 1080×1920) and split a true duplicate.
    std::vector<ModeEntry> unique;
    unique.reserve(out.size());
    for (const ModeEntry &entry : out) {
      auto it = std::find_if(unique.begin(), unique.end(),
                             [&](const ModeEntry &seen) {
                               return seen.width == entry.width &&
                                      seen.height == entry.height &&
                                      seen.refresh == entry.refresh;
                             });
      if (it == unique.end()) {
        unique.push_back(entry);
      } else {
        it->current = it->current || entry.current;
        it->preferred = it->preferred || entry.preferred;
      }
    }
    out.swap(unique);

    // Biggest first, then fastest. A mode list in the order the display
    // happened to report it reads as random, and the one a person wants is
    // almost always at one end of that ordering.
    std::sort(out.begin(), out.end(), [](const ModeEntry &a, const ModeEntry &b) {
      const uint64_t areaA = uint64_t{a.width} * a.height;
      const uint64_t areaB = uint64_t{b.width} * b.height;
      if (areaA != areaB) return areaA > areaB;
      return a.refresh > b.refresh;
    });
    return true;
  }

  bool setOutput(const OutputChange &change, std::string &outError) override {
    Output *output = findOutput(change.name);
    if (output == nullptr || server_ == nullptr) return false;

    lava::OutputConfig &block = outputBlock(change.name);
    block.enabled = change.enabled;
    block.width = static_cast<int32_t>(change.width);
    block.height = static_cast<int32_t>(change.height);
    block.refresh = static_cast<int32_t>(change.refresh);
    block.scale = change.scale;
    block.x = change.x;
    block.y = change.y;
    block.transform = static_cast<int32_t>(change.transform);

    // The same call SIGHUP makes. A mode the display refuses falls back to its
    // preferred one in there rather than leaving a screen showing nothing —
    // the one failure a user cannot recover from without another machine.
    output->applyConfig();

    const std::string section = "output " + change.name;
    std::vector<lava::Setting> settings{
        {section, "enabled", block.enabled ? "true" : "false"},
        {section, "mode", format_mode(block)},
        {section, "scale", format_float(block.scale)},
        {section, "transform", format_transform(block.transform)},
    };
    // Mirror does not own positions — those are the last extend layout,
    // so switching back does not have to guess. Extend writes where the
    // screen actually landed, not what the request carried: enabling a
    // screen that was never placed used to send 0,0 and stack it on the
    // other one.
    if (lava::canonicalArrangement(server_->config.arrangement) != "mirror") {
      if (const wlr_output_layout_output *placed =
              wlr_output_layout_get(server_->output_layout, output->wlr)) {
        block.x = placed->x;
        block.y = placed->y;
        settings.push_back({section, "position",
                            std::to_string(block.x) + "," +
                                std::to_string(block.y)});
      }
    }
    save(std::move(settings), outError);
    return true;
  }

  bool setPrimaryOutput(const std::string &name,
                        std::string &outError) override {
    if (server_ == nullptr) return false;
    if (!name.empty() && findOutput(name) == nullptr) return false;
    server_->config.primaryOutput = name;
    refreshFromLayout();
    save({{"core", "primary-output", name}}, outError);
    return true;
  }

  std::string arrangement() const override {
    if (server_ == nullptr) return "extend";
    return lava::canonicalArrangement(server_->config.arrangement);
  }

  void setArrangement(const std::string &mode,
                      std::string &outError) override {
    if (server_ == nullptr) {
      outError = "no server";
      return;
    }
    server_->config.arrangement = lava::canonicalArrangement(mode);
    server_->applyArrangement();

    std::vector<lava::Setting> settings{
        {"core", "arrangement", server_->config.arrangement}};
    // Persist where extend put them, so the next start does not have
    // to guess. Mirror leaves the last extend positions alone.
    if (server_->config.arrangement == "extend") {
      for (Output *output : server_->outputs) {
        if (!output->wlr->enabled || output->wlr->name == nullptr) continue;
        const wlr_output_layout_output *placed =
            wlr_output_layout_get(server_->output_layout, output->wlr);
        if (placed == nullptr) continue;
        lava::OutputConfig &block = outputBlock(output->wlr->name);
        block.x = placed->x;
        block.y = placed->y;
        settings.push_back({"output " + block.name, "position",
                            std::to_string(block.x) + "," +
                                std::to_string(block.y)});
      }
    }
    save(std::move(settings), outError);
  }

  void activeWindow(uint32_t &outSurfaceId, std::string &outTitle,
                    std::string &outMenuService,
                    std::string &outMenuObjectPath, uint32_t &outPid,
                    uint32_t &outRegistrarId, bool &outAlwaysOnTop,
                    std::string &outAppId) const override {
    outSurfaceId = focused_;
    outTitle.clear();
    outAlwaysOnTop = false;
    outAppId.clear();
    outMenuService.clear();
    outMenuObjectPath.clear();
    outPid = 0;
    outRegistrarId = focused_;
    for (const auto &surface : surfaces_) {
      if (surface->id == focused_) {
        outTitle = surface->title;
        menuAddress(*surface, outMenuService, outMenuObjectPath);
        outRegistrarId = menuWindowId(*surface);
        outPid =
            surface->window != nullptr ? surface->window->clientPid() : 0;
        outAlwaysOnTop = surface->alwaysOnTop();
        outAppId = surface->appId;
        return;
      }
    }
    // Focused id with no surface behind it means the window went away between
    // the two; nothing is focused, and saying so is better than a stale name.
    if (outSurfaceId != 0 && outTitle.empty()) outSurfaceId = 0;
  }

  bool destroySurface(uint32_t id) override {
    for (auto it = surfaces_.begin(); it != surfaces_.end(); ++it) {
      if ((*it)->id != id) continue;
      if ((*it)->appId == kSwitcherAppId) invalidatePosters();
      else forgetPosters(id);
      std::erase(submenus_, id);
      // The menu surface going away is the menu client leaving, whether it
      // said so or its process ended. Anything on screen comes down with it,
      // and the id is not reused: the next client opens a fresh surface.
      if (id == menuSurfaceId_) {
        menuSurfaceId_ = 0;
        if (server_ != nullptr) server_->closeContextMenu();
      }
      // The lock screen's surface going is the lock screen gone — usually
      // because it was told it was done, otherwise because it died. The lock
      // itself stays; `on_lock_timer` starts another.
      if (server_ != nullptr && id == server_->lockSurfaceId) {
        server_->lockSurfaceId = 0;
      }
      // A window with a menu open about it is a window whose menu now names
      // nothing. Same close, one step removed.
      if (server_ != nullptr && server_->menu.target == id) {
        server_->closeContextMenu();
      }
      drops_.erase(id);
      rememberPlacement(**it);
      releasePlacement(**it);
      const uint32_t workspace = (*it)->workspace;
      const bool hadFocus =
          id == focused_ ||
          (server_ != nullptr && server_->focusedSurface() == id);
      if (server_ != nullptr && server_->pendingMove &&
          server_->pendingSurface == id) {
        server_->pendingMove = false;
      }
      std::erase(minimizedOrder_, id);
      // A Wayland window's contents are not ours to destroy — the scene tree
      // belongs to its `Toplevel`, which outlives the frame across an unmap.
      // Only the decoration we added comes down with it.
      if (!(*it)->isForeign() && (*it)->node != nullptr) {
        wlr_scene_node_destroy(&(*it)->node->node);
      }
      if ((*it)->barNode) wlr_scene_node_destroy(&(*it)->barNode->node);
      if ((*it)->shadowTree) wlr_scene_node_destroy(&(*it)->shadowTree->node);
      clearBackdrop(**it);
      scheduleBackdropRefresh();
      if ((*it)->isForeign()) (*it)->window->frameId = 0;
      surfaces_.erase(it);
      // A press whose surface went away before its release: nothing left to
      // deliver it to, and the id would otherwise resolve to whatever opened
      // next.
      if (server_ != nullptr && server_->pointerTarget == id) {
        server_->pointerTarget = 0;
      }
      // A menu this surface asked for outlives it otherwise: the menu client
      // is a different process and goes on drawing, and the grab would be
      // held for an answer that has nowhere to go.
      if (server_ != nullptr && server_->menu.requester == id) {
        server_->menu.requester = 0;
        server_->closeContextMenu();
      }
      // Before `surfaceGone`, so a panel hears "nothing is focused" rather
      // than going on showing the menu of a window that has been destroyed.
      if (id == focused_) {
        focused_ = 0;
        if (control_) control_->postActiveWindow(0, {}, {}, {});
      }
      if (control_) control_->surfaceGone(id);
      lava::FrameProbe::forget(id);
      wlr_log(WLR_INFO, "surface %u: gone", id);
      announceWindows();
      syncShellForFullscreen();
      if (server_ != nullptr) {
        server_->focusHistory.forget(id);
        if (server_->focusedByWorkspace[workspace] == id) {
          server_->focusedByWorkspace[workspace] = 0;
        }
        if (hadFocus && server_->workspaces.current == workspace) {
          server_->restoreFocus(workspace, id);
        }
      }
      return true;
    }
    return false;
  }

  /// Politely, for a Wayland window: a client that is asked to close gets to
  /// put up its "save your work?" dialog, which killing it does not.
  void requestClose(ClientSurface &surface) {
    if (surface.isForeign()) {
      surface.window->requestClose();
      return;
    }
    // A LavaUI client learns its window is gone by its stream ending — see
    // `SubscribeInput`. There is nothing to ask.
    destroySurface(surface.id);
  }

  bool surfaceExists(uint32_t id) const override {
    for (const auto &s : surfaces_) {
      if (s->id == id) return true;
    }
    return false;
  }

  bool panelCovered(uint32_t id) const override {
    const ClientSurface *panel = nullptr;
    for (const auto &s : surfaces_) {
      if (s->id == id) {
        panel = s.get();
        break;
      }
    }
    if (panel == nullptr || !panel->panel) return false;

    // The strip the panel *shows*, not the surface it was given. Those part
    // company for a panel that reserves less than it occupies — the menu bar
    // is 32 pixels of chrome on a 600-pixel surface it keeps for dropdowns —
    // and testing the surface would report that panel covered by any window in
    // the top third of the screen. A panel that reserves nothing is a dock,
    // and there the surface is the strip.
    const bool horizontal = panel->edge == 0 || panel->edge == 1;  // top/bottom
    const uint32_t along = horizontal ? panel->height : panel->width;
    const uint32_t strip = panel->reserved != 0
                               ? std::min(panel->reserved, along)
                               : along;
    // Which end of the surface the strip sits at: against its own edge.
    const bool atFarEnd = panel->edge == 1 || panel->edge == 3;  // bottom/right
    const int px0 =
        panel->x + (horizontal || !atFarEnd
                        ? 0
                        : static_cast<int>(panel->width - strip));
    const int py0 =
        panel->y + (!horizontal || !atFarEnd
                        ? 0
                        : static_cast<int>(panel->height - strip));
    const int px1 =
        px0 + static_cast<int>(horizontal ? panel->width : strip);
    const int py1 =
        py0 + static_cast<int>(horizontal ? strip : panel->height);

    for (const auto &s : surfaces_) {
      const ClientSurface &other = *s;
      if (other.id == id) continue;
      // Furniture is not a window: a dock does not hide from the panel, and
      // two panels that overlap have already agreed to. Nor from a menu or a
      // panel's popup — they are drawn above every panel, and the menu
      // surface outlives each menu, hidden, at the last one's frame. Counted,
      // a right-click near the dock (its own menu, always) left the dock
      // hidden behind a menu that was no longer there, until a menu opened
      // somewhere else moved the surface away.
      if (other.furniture()) continue;
      // Minimized is not on screen, and neither is another workspace's.
      if (other.minimized) continue;
      if (workspaces_ != nullptr && other.workspace != workspaces_->current) {
        continue;
      }

      // The frame, not the content: the title bar is part of the window and
      // a dock that ignored it would show itself under one.
      const int ox1 = other.x + static_cast<int>(other.width);
      const int oy1 = other.y + static_cast<int>(other.frameHeight());
      if (other.x < px1 && ox1 > px0 && other.y < py1 && oy1 > py0) {
        return true;
      }
    }
    return false;
  }

  /// Hands the renderer's conclusions to the client, and redraws the surface
  /// if the renderer changed something on its own.
  ///
  /// Called after every input event. The events that come out are the raw one
  /// plus whatever the scene decided — `NodeHover`, `NodeScroll`,
  /// `NodeAnimationDone` — which is what makes a hover cost no round trip and
  /// a scroll survive a stopped client.
  void pump(ClientSurface &surface) {
    if (!surface.canvas) return;  // a Wayland window draws itself
    // The events go out now — an app should hear about a click at the speed it
    // happened, not at the speed the screen refreshes.
    drain(surface);
    // The frame does not. Drawing here would put one unpaced frame in front of
    // every paced one, and buy nothing for it: a pointer event arriving in the
    // middle of a refresh interval is shown at the end of that interval either
    // way. On a touchpad emitting a hundred events a second, it was buying a
    // hundred renders a second whose only effect was to land at a different
    // phase than the ones around them. The repaint the renderer asked for is
    // still pending; `stepAnimations` takes it at the next vblank.
    animate();
  }

  /// Hands the renderer's conclusions to the client.
  void drain(ClientSurface &surface) {
    if (control_ == nullptr || !surface.canvas) return;
    canvas::InputEvent event{};
    while (surface.canvas->pollEvent(event)) {
      const uint32_t serial =
          control_->postInput(surface.id, event.kind, event.x, event.y,
                              event.button, event.mods);
      if (serial != 0 &&
          event.kind == static_cast<uint32_t>(canvas::InputEventKind::resize)) {
        surface.resizeSerial = serial;
      }
      lava::FrameProbe::input(surface.id);
    }
  }

  /// Keeps drawing while the renderer has something in flight of its own.
  ///
  /// A hover tint is *eased* in, not switched on — a highlight that appears
  /// between two frames reads as a flicker at the speed a pointer actually
  /// crosses a list. So the frame that answers a hover is the first of
  /// several, and nothing else will ask for the rest: the client published no
  /// new frame and does not know a fade is happening. Drawing once and
  /// stopping is what "clicks work but there is no hover" looks like.
  void animate() {
    // Asks the display for a frame rather than setting a clock of our own.
    //
    // A timer here is wrong however carefully it is tuned: 16 ms against a
    // 75 Hz panel is 62.5 content updates a second for 75 chances to show one,
    // so a quarter of the frames shown repeat the one before and the rest
    // arrive at a phase that walks steadily through the refresh interval. That
    // reads as judder even though every frame was cheap and none were late,
    // which is exactly the shape of "the numbers look fine and it looks bad".
    // Scheduling an output frame instead puts the step in `Output::on_frame`:
    // one per vblank, at whatever rate the panel actually runs, sampled at the
    // moment it will be scanned out.
    bool scheduled = false;
    if (server_ != nullptr) {
      for (Output *output : server_->outputs) {
        if (output->wlr == nullptr || !output->wlr->enabled) continue;
        wlr_output_schedule_frame(output->wlr);
        scheduled = true;
      }
    }
    // Nothing to pace against — a headless run with no output, or every screen
    // disabled. The timer stays as the fallback so an animation still finishes
    // rather than freezing halfway through an ease.
    if (!scheduled && animation_ != nullptr) {
      wl_event_source_timer_update(animation_, kFrameMs);
    }
  }

  /// Carries every renderer-owned animation forward one step and redraws the
  /// surfaces that moved. True while any of them still wants another frame.
  ///
  /// Called once per output frame. The redraws it does land in the buffers the
  /// commit that follows will pick up, so a step and the frame that shows it
  /// are the same vblank rather than consecutive ones.
  bool stepAnimations() {
    // Two screens mean two frame events per refresh, and the second would
    // charge every surface a full redraw for the microseconds since the first.
    // One step per display tick, no matter how many screens are watching.
    const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    if (lastStepAt_ != 0 && now - lastStepAt_ < kMinStepUs) return animating_;
    lastStepAt_ = now;

    bool again = false;
    for (auto &surface : surfaces_) {
      if (!surface->canvas) continue;
      // Keep the already rendered pixels while a fullscreen resize waits
      // for its layout. A video client may have moved on from the textures
      // that the old draw list references.
      if (surface->pendingFullscreen || surface->pendingResize) continue;
      if (fullyOccluded(*surface)) {
        if (surface->canvas->takeInternalRepaint()) {
          surface->deferredWhileOccluded = true;
        }
        continue;
      }
      // Nor into a panel holding its new size: the same old-layout-in-new-size
      // picture `drawPresented` refuses to show. Kept for after the commit,
      // and the step keeps running so the commit is not waited on for long.
      if (surface->pendingPanelGeometry) {
        if (surface->canvas->takeInternalRepaint()) {
          surface->deferredWhileOccluded = true;
        }
        again = true;
        continue;
      }
      if (surface->deferredWhileOccluded) {
        surface->deferredWhileOccluded = false;
        if (surface->canvas->redraw()) damage(*surface);
      }
      // Drawn already this vblank by `flushPresents`, whose repaint stepped the
      // scene and left its answer — "still fading" — in the flag. Taking it
      // here, with nothing to draw, threw that answer away: the next step
      // found no flag, and a hover tint froze wherever it was until some input
      // came along. A client that presents on hover, or simply while a fade is
      // running, hit it every time. Left for the next step to take.
      if (surface->drawnThisFrame) {
        drain(*surface);
        again = true;
        continue;
      }
      if (!surface->canvas->takeInternalRepaint()) continue;
      if (surface->canvas->redraw()) damage(*surface);
      drain(*surface);
      again = true;
    }
    animating_ = again;
    armBlinkTimer();
    return again;
  }

  /// Wakes the loop when the soonest caret on screen next flips.
  ///
  /// A caret is a `blinkRect`: its client drew it once and is not woken
  /// again, and the surface's renderer says when its next half begins. That
  /// is a deadline, not a running animation, so nothing schedules frames
  /// toward it — this timer does, by asking for an output frame when it
  /// fires, which keeps the flip on a vblank like every other renderer-owned
  /// change; `stepAnimations` then finds the surface due and redraws it.
  ///
  /// Armed after every step, which is after every redraw that could have
  /// moved a deadline. Hidden and covered surfaces are left out: a caret
  /// nobody can see is not worth a frame, and the surface catches up the
  /// next time anything draws it.
  void armBlinkTimer() {
    if (blink_ == nullptr) return;
    double soonest = -1.0;
    for (const auto &surface : surfaces_) {
      if (!surface->canvas || !visible(*surface) || fullyOccluded(*surface)) continue;
      const double deadline = surface->canvas->blinkDeadline();
      if (deadline >= 0.0 && (soonest < 0.0 || deadline < soonest)) soonest = deadline;
    }
    // 0 disarms a wl timer. A millisecond late rather than early, so the frame
    // it asks for does not land just short of the flip.
    const int ms = soonest < 0.0
                       ? 0
                       : std::max(1, static_cast<int>(std::ceil(soonest * 1000.0)) + 1);
    wl_event_source_timer_update(blink_, ms);
  }

  /// Tells wlroots the surface's contents changed, and when they will have
  /// finished changing. Same buffer, so without this it keeps showing the
  /// texture it already uploaded — see `show_surface`.
  /// Shows the surface's newest frame. Returns what changed in it, in layout
  /// coordinates — empty when nothing did. See `show_surface`.
  wlr_box damage(ClientSurface &surface) {
    if (!surface.canvas) return {};
    const int64_t started =
        lava::FrameProbe::on() ? lava::FrameProbe::now() : 0;
    wlr_box changed = show_surface(surface.node, *surface.canvas);
    lava::FrameProbe::record(surface.id, lava::FrameProbe::Stage::Scene,
                             started);
    if (wlr_box_empty(&changed)) return {};
    changed.x += surface.x;
    changed.y += surface.contentY();
    return changed;
  }

  /// A client published a frame. Noted here and drawn at the next output
  /// frame (`flushPresents`), not now.
  ///
  /// Drawing on arrival drew every frame a client published, and a client is
  /// not paced by the display: a terminal under load presented about a
  /// hundred times a second against a 60 Hz output, and the compositor
  /// rendered each one — some forty percent of its GPU work going into frames
  /// that were replaced before any composite read them. The arena is triple
  /// buffered, so a frame not drawn is simply superseded by the next; the one
  /// drawn is always the newest, rendered just before the composite that
  /// shows it, so nothing reaches the screen later than it did.
  void present(uint32_t id, uint32_t serial) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr || !surface->canvas) return;
    if (!surface->presentPending) {
      surface->presentMark = surface->canvas->arenaFramesTaken();
      surface->presentSerial = serial;
    } else {
      // Detached sends can arrive out of order. Keep the newest input
      // serial among the notifications for the arena frames we coalesce.
      surface->presentSerial = std::max(surface->presentSerial, serial);
    }
    surface->presentPending = true;
    animate();
  }

  /// Draws every frame `present` set aside, once per surface. Called from
  /// `Output::on_frame` ahead of the composite, and from the animation timer
  /// when there is no output to pace against. With two screens the first
  /// frame event takes them all, so a surface is drawn at the faster
  /// screen's rate — still never more than once per refresh of either.
  void flushPresents() {
    // Collected first: drawing can reveal a window, and a reveal can raise
    // it, which reorders `surfaces_` under a walk. Nothing here adds or
    // removes a surface, so the pointers stay good.
    pendingScratch_.clear();
    for (const auto &owned : surfaces_) {
      // Reset here rather than where it is read: the step that reads it can
      // skip a turn (two screens), and every step follows a flush.
      owned->drawnThisFrame = false;
      if (owned->presentPending) pendingScratch_.push_back(owned.get());
    }
    for (ClientSurface *surface : pendingScratch_) {
      surface->presentPending = false;
      surface->drawnThisFrame = true;
      drawPresented(*surface, surface->presentSerial);
    }
  }

  /// What `present` used to do on arrival: draw the newest frame and show it.
  /// A panel whose new size is waiting for a frame drawn for it, and has not
  /// had one yet — `serial` being the newest input the frame was laid out
  /// with. Past the deadline nothing is held: a client that reports no
  /// serials still gets its geometry.
  bool geometryHeld(const ClientSurface &surface, uint32_t serial) const {
    return surface.pendingPanelGeometry && serial < surface.resizeSerial &&
           std::chrono::steady_clock::now() - surface.panelGeometrySince <=
               std::chrono::milliseconds(kRevealHoldMs);
  }

  void drawPresented(ClientSurface &surfaceRef, uint32_t serial) {
    ClientSurface *surface = &surfaceRef;
    const uint32_t id = surface->id;
    if (!surface->canvas) return;
    if (surface->pendingFullscreen) {
      const auto request = *surface->pendingFullscreen;
      if (serial < request.serial) return;
      const auto [width, height] = fullscreenSize(*surface, request.on);
      if (width != request.width || height != request.height) {
        // The output or work area changed while the client was laying out.
        setSurfaceFullscreen(id, request.on);
        return;
      }
      if (surface->canvas->consumeArena()) commitFullscreen(*surface);
      return;
    }
    if (surface->pendingResize) {
      const auto request = *surface->pendingResize;
      if (serial < request.serial) return;
      if (surface->canvas->consumeArena()) {
        surface->pendingResize.reset();
        commitProgrammaticResize(*surface, request.width, request.height);
      }
      return;
    }
    if (fullyOccluded(*surface)) {
      if (surface->canvas->consumeArena()) surface->deferredWhileOccluded = true;
      return;
    }
    // Laid out for the size the panel had before it asked for another. The
    // canvas already has the new size and the scene still shows the old
    // picture at the old place (see `setPanelThickness`) — so drawing this
    // frame would draw the old layout into the new size, and showing it would
    // crop that at the old origin. A dock shrinking from its preview showed
    // the empty top of the taller layout: the whole dock gone for a frame.
    // Taken and dropped; the frame drawn for the new size is next.
    if (geometryHeld(*surface, serial)) {
      surface->canvas->consumeArena();
      return;
    }
    // Nothing new to draw is not always nothing presented: a resize or a
    // restyle that redrew this surface since the `Present` took the frame
    // already. What the frame commits — the reveal, a panel's new geometry,
    // the frost behind it — is still owed for it then.
    if (!surface->canvas->renderFromArena() &&
        surface->canvas->arenaFramesTaken() == surface->presentMark) {
      return;
    }
    if (surface->awaitingFirstFrame) {
      surface->firstFrameRendered = true;
      // The frame saying which input it was drawn with. At or past the
      // opening `Resize`, it was laid out knowing what size this window is —
      // which is the whole of what the hold is waiting to be told.
      if (serial >= surface->revealSerial) surface->revealSerial = 0;
      revealIfReady(*surface);
    }
    // A panel that was resized has been waiting for exactly this frame — the
    // first one drawn for its new thickness. Moving the scene here rather than
    // when the resize was asked for is what keeps the old picture still while
    // it is the only picture there is.
    //
    // Only for a frame laid out after the `Resize` that announced it, which
    // the frame's serial says. The panel animates, so it presents nearly
    // every frame, and the one drawn next after the resize is often one it
    // published before hearing of it — committed, that is the old picture at
    // the new origin: the dock's plate a hundred pixels up the screen for a
    // frame as the preview shelf opened. Drawing frames at the output's pace
    // made that likely: a frame presented just before the resize used to be
    // drawn on arrival, before the geometry was pending at all.
    if (surface->pendingPanelGeometry && !geometryHeld(*surface, serial)) {
      commitPanelGeometry(*surface);
    }
    const wlr_box changed = damage(*surface);
    // `notePainted` is guarded by `visible`, which now knows about the hold:
    // a window nobody can see yet cannot have changed what is behind anyone.
    // A frame that revealed the window was already shown by `revealIfReady`,
    // which drained its damage, so `changed` is empty here — and the reveal
    // has asked for the frost to be redone on its own account.
    notePainted(*surface, &changed);
    lava::FrameProbe::frame(id);
    lava::FrameProbe::report();
  }

  /// Puts a window on screen once its first frame was drawn for the size the
  /// window actually is.
  ///
  /// One frame does it, and it is the frame that says so: `Present` carries
  /// the newest input its client had consumed when it laid the frame out, so
  /// the first one at or past the opening `Resize` is by definition drawn at
  /// the size this window actually is. Nothing polls, and nothing has to
  /// reason about whether an ack overtook a frame on the way here.
  void revealIfReady(ClientSurface &surface) {
    if (!surface.awaitingFirstFrame) return;
    if (!surface.firstFrameRendered || surface.revealSerial != 0) return;
    surface.awaitingFirstFrame = false;
    surface.revealDeadline = {};
    wlr_scene_node_set_enabled(&surface.node->node, true);
    // The rest of the window comes up in the same breath. Each of these has a
    // rule of its own that has been answering "no" while the hold was on (see
    // `frameShown`), and nothing would call them again until the window was
    // touched — a revealed window with no bar and no shadow until the pointer
    // crossed it would be the same bug wearing different clothes.
    syncBar(surface);
    applyShadow(surface);
    for (auto &plate : surface.frostPlates) {
      if (plate.node != nullptr && plate.ready) {
        wlr_scene_node_set_enabled(&plate.node->node, true);
      }
    }
    // A window appearing changes what is behind every frosted window it is
    // now in front of — a frosted panel is above every window by definition,
    // so this is not only about windows that frost anything themselves.
    scheduleBackdropRefresh();
    // A window made fullscreen before its first frame (`fillScreen: .output`)
    // was refused the panel's place by `fullscreenCoversPanel` while it was
    // still held; this is the moment it starts covering anything.
    syncShellForFullscreen();
    damage(surface);
  }

  void holdReveal(uint32_t id, uint32_t serial) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr || !surface->awaitingFirstFrame) return;
    // This is the moment the client is first told what size it is, so any
    // frame it published before now was laid out for the size it asked for.
    // That is only wrong when the two differ — which they usually do, because
    // placement restores a remembered frame and the work area is a ceiling,
    // but not always: a window that got what it asked for has nothing to
    // redraw, would publish no frame carrying this serial, and must not be
    // made to wait for one.
    const bool sizeIsNews = surface->width != surface->askedWidth ||
                            surface->height != surface->askedHeight;
    surface->revealSerial = sizeIsNews ? serial : 0;
    surface->revealDeadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kRevealHoldMs);
    sweepRevealDeadlines();
  }

  /// Reveals anything that waited long enough, and re-arms for the next
  /// deadline still outstanding.
  ///
  /// The safety net, not the mechanism: an ack normally arrives in under a
  /// millisecond and the frame that follows it does the reveal. This is for
  /// the client that never answers — before `InputChannel` fired its hook on
  /// arming, *every* untouched window was that client — and for the one that
  /// answers and then draws nothing more, where a window held forever would
  /// be a worse bug than the one the hold exists to fix. Showing it late,
  /// with whatever it did draw, and saying so in the log is the honest
  /// failure.
  void sweepRevealDeadlines() {
    const auto now = std::chrono::steady_clock::now();
    int soonestMs = 0;
    std::vector<ClientSurface *> fullscreenDue;
    std::vector<ClientSurface *> resizeDue;
    const auto trackDeadline = [&](auto deadline) {
      const int left = std::max<int>(
          1, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                 deadline - now).count()));
      soonestMs = soonestMs == 0 ? left : std::min(soonestMs, left);
    };
    for (const auto &surface : surfaces_) {
      if (surface->pendingFullscreen) {
        const auto deadline = surface->pendingFullscreen->deadline;
        if (now >= deadline) fullscreenDue.push_back(surface.get());
        else trackDeadline(deadline);
      }
      if (surface->pendingResize) {
        const auto deadline = surface->pendingResize->deadline;
        if (now >= deadline) resizeDue.push_back(surface.get());
        else trackDeadline(deadline);
      }
      // Every window still holding, not only those still short of an ack: the
      // ack can land while the frame it was supposed to vouch for has not
      // been drawn yet, and that wait needs the same ceiling over it.
      if (!surface->awaitingFirstFrame) continue;
      if (surface->revealDeadline == std::chrono::steady_clock::time_point{}) {
        continue;
      }
      if (now >= surface->revealDeadline) {
        surface->revealDeadline = {};
        surface->revealSerial = 0;
        revealIfReady(*surface);
        wlr_log(WLR_INFO,
                "window %u: %s after %d ms — no frame came back at the size "
                "the client was given",
                surface->id,
                surface->awaitingFirstFrame
                    ? "still held, having drawn nothing at all"
                    : "shown on the hold's deadline",
                kRevealHoldMs);
        continue;
      }
      trackDeadline(surface->revealDeadline);
    }
    // Applying fullscreen can raise a window and reorder surfaces_.
    for (auto *surface : fullscreenDue) {
      wlr_log(WLR_INFO, "window %u: fullscreen layout wait timed out",
              surface->id);
      commitFullscreen(*surface);
    }
    for (auto *surface : resizeDue) {
      if (!surface->pendingResize) continue;
      const auto req = *surface->pendingResize;
      surface->pendingResize.reset();
      wlr_log(WLR_INFO, "window %u: programmatic resize wait timed out",
              surface->id);
      commitProgrammaticResize(*surface, req.width, req.height);
    }
    if (soonestMs > 0 && revealTimer_ != nullptr) {
      wl_event_source_timer_update(revealTimer_, soonestMs);
    }
  }

  float surfaceScale(uint32_t id) const override {
    for (const auto &s : surfaces_) {
      if (s->id == id) return s->canvas ? s->canvas->scale() : 1.f;
    }
    return 1.f;
  }

  void surfaceSize(uint32_t id, float &outW, float &outH) const override {
    outW = 0.f;
    outH = 0.f;
    for (const auto &s : surfaces_) {
      if (s->id != id) continue;
      outW = static_cast<float>(s->width);
      outH = static_cast<float>(s->height);
      return;
    }
  }

  void scrollUnclaimed(uint32_t id, float dx, float dy) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr || !surface->canvas) return;
    surface->canvas->scrollUnclaimed(dx, dy);
    // This is the one scroll that does not arrive as a pointer event, so
    // nothing has scheduled a frame for it. Every other input path pumps; a
    // notch a widget declined has to ask for its own, or the ease it just
    // aimed sits still until some unrelated event wakes the loop.
    animate();
  }

  void heartbeat(uint32_t id) override {
    if (shell_ == nullptr) return;
    // Resolved to an application here rather than in the supervisor: this is
    // the side that knows what a surface is. Every client sends these and only
    // the two the compositor started are watched, so the usual answer is that
    // nothing matches and nothing happens.
    const ClientSurface *surface = find(id);
    if (surface != nullptr) shell_->heartbeat(surface->appId);
  }

  void bind(lava::ShellSupervisor *shell) { shell_ = shell; }

  /// Bind a compositor surface to a sampled texture for `ImageSurface`.
  ///
  /// GPU import of the window's last dma-buf when we can; CPU readback
  /// only when the buffer will not import. Cached per (surface, maxSide)
  /// for the current switcher session so a frame does not re-import
  /// twenty windows. The cache dies with the overlay — a second Alt+Tab
  /// must see the windows as they are now, not as they were last time.
  static int posterResolveThunk(void *ctx, uint32_t surfaceId,
                                uint32_t maxSide) {
    return static_cast<SurfaceRegistry *>(ctx)->posterTexture(surfaceId,
                                                              maxSide);
  }

  /// A name no poster has worn before.
  ///
  /// The generation is what makes a *discarded* poster safe to replace: the
  /// cache drops entries and re-imports the same window at the same size —
  /// once per switcher session, and once per dock preview — and reusing the
  /// string would hand the TextureManager a key it has just been told to
  /// forget. Counted per entry rather than per session so a single window
  /// refreshing does not need the whole map to turn over.
  std::string mintPosterKey(uint32_t surfaceId, uint32_t maxSide) {
    return "poster:" + std::to_string(++posterGen_) + ":" +
           std::to_string(surfaceId) + ":" + std::to_string(maxSide);
  }

  int posterTexture(uint32_t surfaceId, uint32_t maxSide) {
    if (renderer_ == nullptr || surfaceId == 0) return 0;
    const uint64_t cacheKey =
        (static_cast<uint64_t>(surfaceId) << 32) | maxSide;
    if (const auto it = posters_.find(cacheKey); it != posters_.end()) {
      return it->second.texture;
    }
    ClientSurface *surface = find(surfaceId);
    if (surface == nullptr) return 0;

    const std::string texKey = mintPosterKey(surfaceId, maxSide);
    int id = 0;

    if (surface->canvas) {
      if (wlr_buffer *buf = surface->canvas->buffer()) {
        wlr_buffer_lock(buf);
        id = renderer_->importBufferTexture(buf, texKey, maxSide);
        wlr_buffer_unlock(buf);
      }
      if (id <= 0) {
        std::vector<uint8_t> png;
        uint32_t pw = 0, ph = 0;
        if (surface->canvas->capturePng(0, 0, 0, 0,
                                        static_cast<int32_t>(maxSide), png, pw,
                                        ph) &&
            !png.empty()) {
          uint32_t ow = 0, oh = 0;
          id = renderer_->registerImageData(texKey, png.data(), png.size(),
                                            maxSide, ow, oh);
        }
      }
    } else if (surface->isForeign() && surface->window != nullptr) {
      wlr_surface *wl = surface->window->focusSurface();
      if (wl != nullptr && wl->buffer != nullptr) {
        wlr_client_buffer *client = wl->buffer;
        // Not `client->source`: locking the client's own buffer and letting
        // go would hand it a spurious `wl_buffer.release`. See `captureForeign`.
        wlr_buffer *frame = &client->base;
        wlr_buffer_lock(frame);
        id = renderer_->importBufferTexture(frame, texKey, maxSide);
        if (id <= 0) {
          std::vector<uint8_t> png;
          uint32_t pw = 0, ph = 0;
          if (captureForeign(*surface, static_cast<int32_t>(maxSide), png, pw,
                             ph) &&
              !png.empty()) {
            uint32_t ow = 0, oh = 0;
            id = renderer_->registerImageData(texKey, png.data(), png.size(),
                                              maxSide, ow, oh);
          }
        }
        wlr_buffer_unlock(frame);
      }
    }

    if (id > 0) posters_[cacheKey] = Poster{id, texKey};
    return id;
  }

  // Discard, not release: the generation in the key means nothing can ever
  // name this again, so the dormant set has nothing to bet on — see
  // `CanvasRenderer::discardImage`. Parking them instead cost a quarter of a
  // gigabyte of dead screenshots on a long session, one Alt+Tab at a time.
  void forgetPosters(uint32_t surfaceId) {
    for (auto it = posters_.begin(); it != posters_.end();) {
      if ((it->first >> 32) != surfaceId) {
        ++it;
        continue;
      }
      if (renderer_ != nullptr) renderer_->discardImage(it->second.key);
      it = posters_.erase(it);
    }
  }

  void invalidatePosters() {
    if (renderer_ != nullptr) {
      for (const auto &[cacheKey, poster] : posters_) {
        (void)cacheKey;
        renderer_->discardImage(poster.key);
      }
    }
    posters_.clear();
  }

  /// The screen as it is right now, without the window that asked for it.
  ///
  /// A screenshot tool cannot leave itself out on its own: by the time it can
  /// call anything its own window is already up, and a shot of the desktop
  /// with the shot tool in front of it is not a shot of the desktop. So the
  /// surface's nodes come off for the length of one offscreen composite — the
  /// same trick the frost capture plays, for the same reason — and go back on
  /// from what was actually enabled rather than from the rules that would
  /// decide it.
  std::string captureScreen(uint32_t surfaceId, bool includeSelf, int32_t x,
                            int32_t y, int32_t w, int32_t h,
                            int32_t maxSide) override {
    if (server_ == nullptr) return {};
    Output *target = server_->outputForScreenshot();
    if (target == nullptr) return {};

    std::vector<wlr_scene_node *> lifted;
    const auto hideIfShown = [&lifted](wlr_scene_node *node) {
      if (node == nullptr || !node->enabled) return;
      wlr_scene_node_set_enabled(node, false);
      lifted.push_back(node);
    };
    if (!includeSelf) {
      if (ClientSurface *self = find(surfaceId)) {
        hideIfShown(self->node != nullptr ? &self->node->node : nullptr);
        hideIfShown(self->barNode != nullptr ? &self->barNode->node : nullptr);
        for (auto &plate : self->frostPlates) {
          hideIfShown(plate.node != nullptr ? &plate.node->node : nullptr);
        }
        hideIfShown(self->shadowTree != nullptr ? &self->shadowTree->node
                                                : nullptr);
      }
    }

    std::vector<uint8_t> png;
    uint32_t outW = 0, outH = 0;
    const wlr_box box{x, y, w, h};
    const bool ok = server_->renderOutputPng(
        target, png, outW, outH, (w > 0 && h > 0) ? &box : nullptr, maxSide);

    for (wlr_scene_node *node : lifted) wlr_scene_node_set_enabled(node, true);

    if (!ok || png.empty()) return {};
    std::string path;
    if (!lava::writeTempPng(png, path)) return {};
    wlr_log(WLR_INFO, "screen capture: %ux%u PNG (%zu bytes) -> %s", outW, outH,
            png.size(), path.c_str());
    return path;
  }

  std::pair<uint32_t, uint32_t> fullscreenSize(const ClientSurface &surface,
                                               bool on) const {
    if (surface.fullscreen == on) return {surface.width, surface.height};
    if (on) {
      int x = primaryX_, y = primaryY_;
      uint32_t width = primaryWidth_, height = primaryHeight_;
      outputBoxAt(surfaceCenterX(surface), surfaceCenterY(surface), x, y,
                  width, height);
      return {width, height};
    }
    if (surface.maximized) {
      const auto area = workAreaAt(surfaceCenterX(surface), surfaceCenterY(surface));
      return {area.width, area.height};
    }
    return {surface.restoreW, surface.restoreH};
  }

  void commitFullscreen(ClientSurface &surface) {
    const bool on = surface.pendingFullscreen->on;
    surface.pendingFullscreen.reset();
    if (surface.fullscreen == on) {
      if (surface.canvas->redraw()) damage(surface);
      return;
    }
    setFullscreen(surface, on);
  }

  void setSurfaceFullscreen(uint32_t surfaceId, bool on) override {
    ClientSurface *surface = find(surfaceId);
    if (surface == nullptr || surface->furniture()) return;
    if (!surface->canvas || !control_ || !frameShown(*surface)) {
      setFullscreen(*surface, on);
      return;
    }
    const auto [width, height] = fullscreenSize(*surface, on);
    const auto &pending = surface->pendingFullscreen;
    if (pending && pending->on == on && pending->width == width &&
        pending->height == height) return;
    if (!pending && surface->fullscreen == on) {
      setFullscreen(*surface, on);
      return;
    }
    if (width == 0 || height == 0) return;

    // Configure the client without resizing its exported canvas yet. The
    // previous frame keeps its buffer, chrome and position while it waits.
    const uint32_t serial = control_->postInput(
        surfaceId, static_cast<uint32_t>(canvas::InputEventKind::resize),
        width, height, 0, 0);
    if (serial == 0) {
      surface->pendingFullscreen.reset();
      setFullscreen(*surface, on);
      return;
    }
    surface->pendingFullscreen = ClientSurface::FullscreenRequest{
        on, width, height, serial, std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(kRevealHoldMs)};
    sweepRevealDeadlines();
  }

  void forgetWindowPoster(uint32_t id) override { forgetPosters(id); }

  bool captureSurface(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h,
                      int32_t maxSide, std::vector<uint8_t> &outPng,
                      uint32_t &outW, uint32_t &outH) override {
    ClientSurface *surface = find(id);
    if (surface == nullptr) return false;
    if (surface->canvas) {
      return surface->canvas->capturePng(x, y, w, h, maxSide, outPng, outW,
                                         outH);
    }
    return captureForeign(*surface, maxSide, outPng, outW, outH);
  }

  // The seat's selection, not a drawer of our own — see `lava::Clipboard`.
  // Both of these run on the compositor's loop, because the servants are
  // dispatched there; `get` is the one that can wait, and is bounded.
  std::string clipboardText() const override {
    if (server_ == nullptr) return {};
    lava::Clipboard clipboard(server_->display, server_->seat);
    return clipboard.get();
  }

  std::vector<uint8_t> clipboardPng() const override {
    if (server_ == nullptr) return {};
    lava::Clipboard clipboard(server_->display, server_->seat);
    return clipboard.getPng();
  }

  void setClipboardText(const std::string &text) override {
    if (server_ == nullptr) return;
    lava::Clipboard clipboard(server_->display, server_->seat);
    clipboard.set(text);
  }

  void setClipboardImageFile(const std::string &path) override {
    if (server_ == nullptr || path.empty()) return;
    std::vector<uint8_t> png;
    if (!lava::readFileBytes(path, png) || png.empty()) {
      wlr_log(WLR_ERROR, "clipboard: cannot read '%s'", path.c_str());
      return;
    }
    lava::Clipboard clipboard(server_->display, server_->seat);
    clipboard.setImagePng(png);
  }

  std::string primarySelectionText() const override {
    if (server_ == nullptr) return {};
    lava::Clipboard clipboard(server_->display, server_->seat);
    return clipboard.getPrimary();
  }

  void setPrimarySelectionText(const std::string &text) override {
    if (server_ == nullptr) return;
    lava::Clipboard clipboard(server_->display, server_->seat);
    clipboard.setPrimary(text);
  }

 public:
  /// What is left of the output once reserving panels have taken their strip.
  struct WorkArea {
    int x = 0;
    int y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
  };

  /// Where a window may go without being covered by a panel.
  ///
  /// The primary output, because that is where a new window opens. Use
  /// `workAreaAt` for a window that already lives on another screen.
  ///
  /// Computed rather than cached, because it changes whenever a panel opens,
  /// closes or the output is resized, and there is no signal for the last one.
  /// A panel that did not ask to `reserve` is not in here — it floats over the
  /// windows, which is what a dock usually wants.
  WorkArea workArea() const {
    return workAreaIn(primaryX_, primaryY_, static_cast<int>(primaryWidth_),
                      static_cast<int>(primaryHeight_));
  }

  /// The work area of the output that contains `(x, y)`, or the primary
  /// if that point is in the gap between screens.
  WorkArea workAreaAt(int x, int y) const {
    int ox = primaryX_;
    int oy = primaryY_;
    uint32_t ow = primaryWidth_;
    uint32_t oh = primaryHeight_;
    outputBoxAt(x, y, ox, oy, ow, oh);
    return workAreaIn(ox, oy, static_cast<int>(ow), static_cast<int>(oh));
  }

  /// Subtracts reserved panels that actually sit on this rectangle.
  WorkArea workAreaIn(int x, int y, int w, int h) const {
    for (const auto &s : surfaces_) {
      if (!s->panel || s->reserved == 0) continue;
      const int sx1 = s->x + static_cast<int>(s->width);
      const int sy1 = s->y + s->frameHeight();
      if (sx1 <= x || sy1 <= y || s->x >= x + w || s->y >= y + h) continue;
      // What it *reserved*, not how thick it is: a panel that grew to hold an
      // open menu is still only owed its strip, and windows that jumped every
      // time a menu opened would be the most obvious bug on the desktop.
      const int claim = static_cast<int>(s->reserved);
      switch (s->edge) {
        case kPanelTop:
          y += claim;
          h -= claim;
          break;
        case kPanelBottom:
          h -= claim;
          break;
        case kPanelLeft:
          x += claim;
          w -= claim;
          break;
        case kPanelRight:
          w -= claim;
          break;
        default:
          break;
      }
    }
    // Panels thicker than the screen are a client's mistake, not a reason to
    // hand back a negative extent.
    const int floor = static_cast<int>(kMinSurface);
    return {x, y, static_cast<uint32_t>(w < floor ? floor : w),
            static_cast<uint32_t>(h < floor ? floor : h)};
  }

 private:
  /// Queues settings for the config file, and reports rather than throws.
  ///
  /// The change is already applied by the time this runs, so a failure here is
  /// "it will not survive a restart" and not "it did not happen" — see
  /// `SettingsWriteFailed` in the IDL for why those are different sentences.
  ///
  /// Rate-limited, because the caller is a slider. A drag sends a new radius
  /// every frame and each one is a legitimate change to apply; rewriting the
  /// config file sixty times a second to keep up is not. The first write in a
  /// burst goes out immediately — so a config that cannot be written at all
  /// says so on the first call rather than at the end of the drag — and the
  /// rest are merged and flushed once the drag stops.
  void save(std::vector<lava::Setting> settings, std::string &outError) {
    outError.clear();
    for (lava::Setting &setting : settings) {
      auto existing = std::find_if(
          pendingSave_.begin(), pendingSave_.end(),
          [&](const lava::Setting &queued) {
            return queued.section == setting.section && queued.key == setting.key;
          });
      if (existing != pendingSave_.end()) {
        existing->value = std::move(setting.value);
      } else {
        pendingSave_.push_back(std::move(setting));
      }
    }

    const int64_t now = now_ms();
    if (now - lastSaveMs_ >= kSaveIntervalMs) {
      flushSave(outError);
      return;
    }
    if (saveTimer_ != nullptr) {
      wl_event_source_timer_update(
          saveTimer_, static_cast<int>(kSaveIntervalMs - (now - lastSaveMs_)));
    }
  }

  void flushSave(std::string &outError) {
    if (pendingSave_.empty()) return;
    lastSaveMs_ = now_ms();
    const bool ok = lava::Config::write(configPath(), pendingSave_, outError);
    pendingSave_.clear();
    if (!ok) wlr_log(WLR_ERROR, "settings: not saved: %s", outError.c_str());
  }

  static int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t{ts.tv_sec} * 1000 + ts.tv_nsec / 1'000'000;
  }

  static int on_save_timer(void *data) {
    std::string ignored;
    static_cast<SurfaceRegistry *>(data)->flushSave(ignored);
    return 0;
  }

  /// Settings changed since the last write, one entry per section+key.
  std::vector<lava::Setting> pendingSave_;
  wl_event_source *saveTimer_ = nullptr;
  int64_t lastSaveMs_ = 0;
  static constexpr int64_t kSaveIntervalMs = 400;

  Output *findOutput(const std::string &name) const {
    if (server_ == nullptr) return nullptr;
    for (Output *output : server_->outputs) {
      if (output->wlr->name != nullptr && name == output->wlr->name) {
        return output;
      }
    }
    return nullptr;
  }

  /// The output that should host the panel: the configured name if that
  /// screen is still on, otherwise the one covering the layout origin.
  wlr_output *resolvePrimaryOutput() const {
    if (server_ == nullptr || server_->output_layout == nullptr) return nullptr;
    const std::string &wanted = server_->config.primaryOutput;
    if (!wanted.empty()) {
      if (Output *found = findOutput(wanted)) {
        if (found->wlr->enabled &&
            wlr_output_layout_get(server_->output_layout, found->wlr) !=
                nullptr) {
          return found->wlr;
        }
      }
    }
    // No preference, or the named one is gone: the screen at the origin,
    // which is where the panel sat before this existed. Read from the
    // layout, not `layoutX_`: that is still the previous box while
    // `refreshFromLayout` is computing the new one.
    wlr_box unionBox{};
    wlr_output_layout_get_box(server_->output_layout, nullptr, &unionBox);
    if (unionBox.width > 0 && unionBox.height > 0) {
      if (wlr_output *atOrigin = wlr_output_layout_output_at(
              server_->output_layout, static_cast<double>(unionBox.x) + 0.5,
              static_cast<double>(unionBox.y) + 0.5)) {
        return atOrigin;
      }
    }
    for (Output *output : server_->outputs) {
      if (output->wlr->enabled &&
          wlr_output_layout_get(server_->output_layout, output->wlr) !=
              nullptr) {
        return output->wlr;
      }
    }
    return nullptr;
  }

  std::string effectivePrimaryName() const {
    if (wlr_output *out = resolvePrimaryOutput()) {
      return out->name != nullptr ? out->name : "";
    }
    return {};
  }

  /// The output box containing `(x, y)`. Leaves the primary box in the
  /// out-params when that point is in a gap.
  void outputBoxAt(int x, int y, int &outX, int &outY, uint32_t &outW,
                   uint32_t &outH) const {
    if (server_ == nullptr || server_->output_layout == nullptr) return;
    wlr_output *output = wlr_output_layout_output_at(
        server_->output_layout, static_cast<double>(x), static_cast<double>(y));
    if (output == nullptr) return;
    const wlr_box box = lava::coveringBox(server_->output_layout, output);
    if (box.width <= 0 || box.height <= 0) return;
    outX = box.x;
    outY = box.y;
    outW = static_cast<uint32_t>(box.width);
    outH = static_cast<uint32_t>(box.height);
  }

  /// The scale of the output containing `(x, y)`, or of the primary output
  /// when that point is in a gap between screens. 1 with no outputs.
  float outputScaleAt(int x, int y) const {
    if (server_ == nullptr || server_->output_layout == nullptr) return 1.f;
    wlr_output *output = wlr_output_layout_output_at(
        server_->output_layout, static_cast<double>(x), static_cast<double>(y));
    if (output == nullptr) {
      output = wlr_output_layout_output_at(
          server_->output_layout,
          static_cast<double>(primaryX_) + primaryWidth_ / 2.0,
          static_cast<double>(primaryY_) + primaryHeight_ / 2.0);
    }
    return output != nullptr && output->scale > 0.f ? output->scale : 1.f;
  }

  /// What a new surface is drawn at: the primary output's scale, since that
  /// is where a window opens. `syncScale` corrects it if placement put it
  /// somewhere else.
  float primaryScale() const {
    return outputScaleAt(primaryX_ + static_cast<int>(primaryWidth_ / 2),
                         primaryY_ + static_cast<int>(primaryHeight_ / 2));
  }

  /// Draws a window's canvas surfaces at the scale of the output under its
  /// centre.
  ///
  /// The centre, as for the work area, so a window straddling two screens
  /// is sharp on the one that holds most of it and resampled on the other —
  /// one buffer cannot be both. Cheap when nothing changed, which is nearly
  /// every call: one output lookup per move.
  void syncScale(ClientSurface &surface) {
    const float scale =
        outputScaleAt(surfaceCenterX(surface), surfaceCenterY(surface));
    if (surface.canvas && surface.canvas->setScale(scale)) {
      wlr_log(WLR_DEBUG, "surface %u: drawn at scale %.2f", surface.id, scale);
      show_surface(surface.node, *surface.canvas);
      // The `Scale` and `Resize` the surface just queued go to the client;
      // meanwhile the frame it already sent is drawn again at the new scale,
      // so the window is the right size on screen before the client answers.
      pump(surface);
      if (surface.canvas->redraw()) damage(surface);
    }
    if (surface.bar && surface.bar->setScale(scale)) {
      show_surface(surface.barNode, *surface.bar);
      drawBar(surface);
    }
  }

  static int surfaceCenterX(const ClientSurface &surface) {
    return surface.x + static_cast<int>(surface.width / 2);
  }

  static int surfaceCenterY(const ClientSurface &surface) {
    return surface.y + surface.frameHeight() / 2;
  }

  /// The output under `surface`'s centre, or nullptr if outside every output.
  wlr_output *surfaceOutput(const ClientSurface &surface) const {
    if (server_ == nullptr || server_->output_layout == nullptr) return nullptr;
    return wlr_output_layout_output_at(server_->output_layout,
                                       surfaceCenterX(surface),
                                       surfaceCenterY(surface));
  }

  /// The config block for a connector, created if the file never had one.
  ///
  /// Never the `[output *]` fallback: a change made to one screen is about
  /// that screen, and writing it into the wildcard would apply it to every
  /// screen that has no block of its own.
  lava::OutputConfig &outputBlock(const std::string &name) {
    for (lava::OutputConfig &output : server_->config.outputs) {
      if (output.name == name) return output;
    }
    lava::OutputConfig created;
    created.name = name;
    server_->config.outputs.push_back(std::move(created));
    return server_->config.outputs.back();
  }

  /// The shared half of `createSurface` and `createPanel`: everything except
  /// which tree the nodes go in and which workspace owns them.
  uint32_t openSurface(const std::string &arenaId, uint32_t width,
                       uint32_t height, const std::string &title,
                       wlr_scene_tree *parent, uint32_t workspace,
                       bool decorated) {
    if (renderer_ == nullptr || parent == nullptr) return 0;

    // Before the clamp below, because the client is laying out for what it
    // asked for and not for what it is about to be given. See `askedWidth`.
    const uint32_t askedW = width;
    const uint32_t askedH = height;

    // A requested size is a request, and the screen is the limit on it. A
    // client asking for more than there is gets what there is: the alternative
    // is a window whose bottom and right are off the display, which is not
    // what anything means by asking for a big window. It is also how a client
    // says "fill the screen" without a call for it — the launcher asks for
    // 4K and gets the work area, whatever that is here.
    if (const WorkArea area = workArea(); area.width > 0 && area.height > 0) {
      // A decorated window's title bar sits above its content, so the content
      // that fits is the work area less the strip.
      const uint32_t bar = decorated ? lava::Decoration::kHeight : 0;
      const uint32_t limitH = area.height > bar ? area.height - bar : kMinSurface;
      width = std::min(width, area.width);
      height = std::min(height, std::max(limitH, kMinSurface));
    }

    auto surface = std::make_unique<ClientSurface>();
    surface->canvas = renderer_->createSurface(width, height, primaryScale());
    if (!surface->canvas) return 0;
    if (!surface->canvas->attachArena(arenaId)) {
      // The client creates the arena and the compositor attaches, so this
      // means the client asked before it had somewhere to draw.
      return 0;
    }
    surface->id = nextId_++;
    surface->askedWidth = askedW;
    surface->askedHeight = askedH;
    // So the surface's whole frame — the arena poll, the render, the scene
    // handover — reports under the number everything else calls it by.
    surface->canvas->setReportedId(surface->id);
    surface->width = width;
    surface->height = height;
    surface->workspace = workspace;
    // Placeholder only. `createSurface` overwrites this from
    // `applyInitialPlacement` once the app id is known; panels are laid
    // out by their edge. Kept on-screen so a window that somehow skips
    // both is still reachable.
    int peers = 0;
    for (const auto &s : surfaces_) {
      if (!s->panel && s->workspace == workspace) ++peers;
    }
    const WorkArea area = workArea();
    const int cascade = 40 + peers * 40;
    const int bar = decorated ? static_cast<int>(lava::Decoration::kHeight) : 0;
    const int roomX = static_cast<int>(area.width) - static_cast<int>(width);
    const int roomY =
        static_cast<int>(area.height) - static_cast<int>(height) - bar;
    const int x = area.x + std::clamp(cascade, 0, std::max(0, roomX));
    const int y = area.y + std::clamp(cascade, 0, std::max(0, roomY));
    surface->x = x;
    surface->y = y;

    surface->title = title;
    surface->decorated = decorated;
    if (decorated) {
      surface->bar = renderer_->createSurface(
          width, lava::Decoration::kHeight, surface->canvas->scale());
      if (!surface->bar) return 0;
    }

    surface->node = wlr_scene_buffer_create(parent, surface->canvas->buffer());
    if (surface->node == nullptr) return 0;
    show_surface(surface->node, *surface->canvas);
    // Invisible until the client has published a frame. The buffer at this
    // point is a clear — showing it is the flash the switcher was painting
    // over the desktop for a split second.
    wlr_scene_node_set_enabled(&surface->node->node, false);
    surface->awaitingFirstFrame = true;
    // Before the surface moves into the list: the pointer is stable, and
    // every later `SetInputRegion` is read through it — see the scene-graph
    // input region note above `content_point_accepts_input`.
    bind_content_input(surface->node, surface.get());
    if (surface->bar) {
      surface->barNode = wlr_scene_buffer_create(parent, surface->bar->buffer());
      if (surface->barNode == nullptr) return 0;
      show_surface(surface->barNode, *surface->bar);
      // A scene node is born enabled, and the strip is drawn the moment the
      // window is placed — so without this a server-framed window announced
      // itself with a title bar hanging over the desktop for as long as the
      // hold lasted. Held with the content, released with it.
      syncBar(*surface);
      // Title bars are fully clickable; leave the default accepts-all.
    }
    applyCorners(*surface);
    place(*surface);
    drawBar(*surface);

    const uint32_t id = surface->id;
    surfaces_.push_front(std::move(surface));
    scheduleBackdropRefresh();
    wlr_log(WLR_INFO, "surface %u: '%s' %ux%u at %d,%d on arena '%s'%s", id,
            title.c_str(), width, height, x, y, arenaId.c_str(),
            decorated ? "" : ", client-framed");
    // Deliberately silent: the caller is still deciding what this surface *is*
    // — whether it is a panel, what application it belongs to — and a shell
    // told about it now would draw a window with no name that turns into a
    // panel a moment later. `createSurface` announces when it has finished.
    return id;
  }

  /// Front is topmost. See `raise`, which is what keeps this in step with the
  /// scene graph's own order.
  std::list<std::unique_ptr<ClientSurface>> surfaces_;
  /// Minimized windows, oldest first — see `restoreAllMinimized`, which
  /// walks it in that order so the last one hidden comes back on top.
  std::vector<uint32_t> minimizedOrder_;
  /// Ids Mod+D hid, per output and in front-to-back order, so the next press
  /// on that monitor can put them back. Empty is the idle desktop; whether one
  /// *is* shown is `desktopShown(output)`, which asks the windows.
  std::unordered_map<wlr_output *, std::vector<uint32_t>> desktopHidden_;
  /// Nesting depth of `BulkChange`. Non-zero holds the shell notifications.
  int bulk_ = 0;
  /// The one canvas device. Every surface is a window on it, sharing its
  /// glyph atlas and texture cache.
  /// Enough that a hurried double drop is two drops, few enough that a client
  /// which never collects them costs nothing that matters.
  static constexpr size_t kMaxQueuedDrops = 16;
  std::unordered_map<uint32_t, std::vector<std::string>> drops_;

  lava::CanvasRenderer *renderer_ = nullptr;
  Workspaces *workspaces_ = nullptr;
  lava::ControlPlane *control_ = nullptr;
  Server *server_ = nullptr;
  /// Window corner radius in pixels, from the config. 0 is square.
  lava::ShellSupervisor *shell_ = nullptr;
  float cornerRadius_ = 0.f;
  /// Shadow reach in pixels; 0 turns shadows off. See `applyShadow`.
  float shadowBlur_ = 0.f;
  /// The shared shadow images, one per corner radius in use — see
  /// `ShadowTile`. Two at most: rounded, and square for foreign windows.
  std::vector<ShadowTile> shadowTiles_;
  float shadowOpacity_ = 0.35f;
  float shadowOffsetY_ = 4.f;
  /// An unfocused window's shadow, as a fraction of the focused one's.
  float shadowInactive_ = 0.45f;
  lava::Decoration decoration_;
  /// Whose bar is drawn active.
  uint32_t focused_ = 0;
  /// The one context-menu surface, or 0 when no menu client is running. Not
  /// reused after the client goes: `destroySurface` clears it, and the next
  /// client's `CreateMenuSurface` opens a fresh one.
  uint32_t menuSurfaceId_ = 0;
  /// Fly-outs of the open menu, in the order they were shown. Cleared when
  /// the menu comes down; the surfaces themselves are destroyed with it.
  std::vector<uint32_t> submenus_;
  uint32_t outputWidth_ = 0;
  uint32_t outputHeight_ = 0;
  /// Top-left of the output layout. Not always (0,0): unplugging the
  /// leftmost screen leaves the rest where they were.
  int layoutX_ = 0;
  int layoutY_ = 0;
  /// The screen the panel lives on. Distinct from the layout union so
  /// a window on another monitor is still "on the desktop".
  int primaryX_ = 0;
  int primaryY_ = 0;
  uint32_t primaryWidth_ = 0;
  uint32_t primaryHeight_ = 0;
  /// Set when a frosted window moved, resized, or asked for a new radius.
  bool backdropBlurDirty_ = false;
  /// Set by `notePainted` alone: something *behind* a frosted window painted.
  /// Kept apart from `backdropBlurDirty_` because only this one is rate
  /// limited — see the comment there.
  bool backdropContentDirty_ = false;
  /// Set by `noteMoved`: a window moved past some frost. Not rate limited —
  /// the plate of a window being dragged has to keep up with it.
  bool backdropMoveDirty_ = false;
  std::chrono::steady_clock::time_point lastLiveFrost_{};
  /// 30 Hz. A capture is a whole extra composite of the output, so the ceiling
  /// matters; 30 is where it stops being visible, because the thing being
  /// resampled has already had every high frequency blurred out of it.
  static constexpr auto kLiveFrostInterval = std::chrono::milliseconds(33);
  /// An imported window poster and the TextureManager name it was given.
  /// The name is kept rather than recomputed because it carries the
  /// generation this entry was minted with — see `mintPosterKey`.
  struct Poster {
    int texture = 0;
    std::string key;
  };
  /// `ImageSurface` posters, keyed by `(surfaceId << 32) | maxSide`. Dropped
  /// wholesale when the switcher opens or closes, per surface when a window
  /// goes away, and per surface on `ForgetWindowPoster`.
  std::unordered_map<uint64_t, Poster> posters_;
  uint32_t posterGen_ = 0;
  /// Never reused, so a stale id from a closed surface fails to resolve rather
  /// than quietly addressing whatever opened next.
  uint32_t nextId_ = 1;
  /// Last frame of each application. See `applyInitialPlacement`.
  lava::WindowMemory placements_;
  /// `app_id` -> the window that owns its remembered frame. Entries are not
  /// pruned eagerly; `placementHeld` checks the id is still a live window,
  /// so a stale one answers "not held" rather than wrongly refusing.
  std::unordered_map<std::string, uint32_t> placementHolder_;
  wl_event_source *placementTimer_ = nullptr;
  wl_event_source *revealTimer_ = nullptr;
  static constexpr int kPlacementFlushMs = 30 * 1000;

  /// How long a window waits for its client to confirm the size it was given
  /// before being shown anyway. Long enough to cover a cold client's first
  /// scheduling hop, short enough that a window that will never answer is not
  /// visibly missing — see `sweepRevealDeadlines`.
  static constexpr int kRevealHoldMs = 250;

  static int on_reveal_timer(void *data) {
    static_cast<SurfaceRegistry *>(data)->sweepRevealDeadlines();
    return 0;
  }

  static int on_placement_timer(void *data) {
    auto *self = static_cast<SurfaceRegistry *>(data);
    self->flushPlacements();
    if (self->placementTimer_ != nullptr) {
      wl_event_source_timer_update(self->placementTimer_, kPlacementFlushMs);
    }
    return 0;
  }

  /// Matches `PanelEdge` in the IDL, which is the authority. Named here so
  /// the compositor does not have to include the generated header just to
  /// compare an integer.
  static constexpr uint32_t kPanelTop = 0;
  static constexpr uint32_t kPanelBottom = 1;
  static constexpr uint32_t kPanelLeft = 2;
  static constexpr uint32_t kPanelRight = 3;

  /// Smaller than this and a window is not a window — and a drag that crosses
  /// its own origin would otherwise ask for a zero-sized buffer.
  static constexpr uint32_t kMinSurface = 120;

  /// How far outside its own edge a window can still be grabbed to resize.
  /// Wide enough to hit without aiming, narrow enough that two windows a few
  /// pixels apart do not overlap each other's band. See `borderAt`.
  static constexpr double kGrab = 6.0;

  /// One frame at ~60Hz. Only the fallback for a run with no output at all;
  /// a desktop with a screen paces on that screen — see `animate`.
  static constexpr int kFrameMs = 16;
  /// Closest two animation steps may be, whatever asks for them. Two outputs
  /// send two frame events per refresh and this is what keeps that from
  /// costing two redraws; 2 ms leaves headroom to 500 Hz.
  static constexpr int64_t kMinStepUs = 2000;
  wl_event_source *animation_ = nullptr;
  /// See `armBlinkTimer`.
  wl_event_source *blink_ = nullptr;
  /// `flushPresents`' list, kept so a frame does not allocate one.
  std::vector<ClientSurface *> pendingScratch_;
  int64_t lastStepAt_ = 0;
  bool animating_ = false;

  static int on_blink(void *data) {
    static_cast<SurfaceRegistry *>(data)->animate();
    return 0;
  }

  static int on_animation(void *data) {
    auto *self = static_cast<SurfaceRegistry *>(data);
    // Re-armed only while something wanted this frame. An idle desktop stops
    // asking, which is the difference between an animation and a busy loop.
    // A frame `present` set aside has to be drawn here when there is no
    // output whose frame event would have.
    self->flushPresents();
    if (self->stepAnimations()) self->animate();
    return 0;
  }
};


ClientSurface *SurfaceRegistry::frontOnWorkspace(uint32_t workspace) {
  for (auto &surface : surfaces_) {
    // The context menu is furniture the way a panel is, and it is furniture
    // that spends most of its life hidden at the top of the stack: offered as
    // the front window it wins every time, and it is never a window the user
    // can be sent back to.
    if (surface->furniture() || surface->minimized) continue;
    if (surface->workspace != workspace) continue;
    if (isTransientApp(surface->appId)) continue;
    return surface.get();
  }
  return nullptr;
}

void SurfaceRegistry::setTransient(ClientSurface &surface, bool transient,
                                   uint32_t parentId) {
  LAVA_PROBE("setTransient: window %u '%s' transient %d -> %d parent=%u",
             surface.id, surface.title.c_str(), surface.transient ? 1 : 0,
             transient ? 1 : 0, parentId);
  surface.transient = transient;
  surface.parentId = parentId;
}

ClientSurface *SurfaceRegistry::findByWlSurface(wlr_surface *surface) {
  if (surface == nullptr) return nullptr;
  wlr_surface *root = wlr_surface_get_root_surface(surface);
  for (auto &s : surfaces_) {
    if (!s->isForeign() || s->window == nullptr) continue;
    if (s->window->focusSurface() == root) return s.get();
  }
  return nullptr;
}

bool SurfaceRegistry::hintToplevelConfigure(const std::string &appId,
                                            uint32_t &width, uint32_t &height,
                                            bool &maximized,
                                            bool transient) const {
  width = 0;
  height = 0;
  maximized = false;
  if (appId.empty() || isTransientApp(appId) || transient) return false;
  // Same rule as `applyInitialPlacement`, one step earlier: a window that
  // will not be given the frame must not be sized to it either, or it
  // renders once at the wrong size before being placed at the right one.
  if (placementHeld(appId)) return false;
  const lava::WindowPlacement *saved = placements_.find(appId);
  if (saved == nullptr) return false;
  if (saved->maximized) {
    const WorkArea area =
        workAreaAt(saved->x + static_cast<int>(saved->width / 2),
                   saved->y + static_cast<int>(saved->height / 2));
    width = area.width;
    height = area.height;
    maximized = true;
    return true;
  }
  width = saved->width;
  height = saved->height;
  return true;
}

void SurfaceRegistry::rememberPlacement(const ClientSurface &surface) {
  // A menu is furniture like a panel: it is placed at the pointer every time
  // and never opens where it last was, so remembering a frame for it would
  // only be a line in the file nothing reads. A fixed window's frame is the
  // app's, not something the user left it at.
  if (surface.furniture() || surface.appId.empty() ||
      isTransientApp(surface.appId) || surface.transient ||
      surface.fixedFrame) {
    return;
  }
  // Only the owner writes. Otherwise the copy-progress window — which was
  // refused the frame on the way in — would still overwrite it on the way
  // out, and the file manager would reopen at the progress window's size.
  const auto owner = placementHolder_.find(surface.appId);
  if (owner == placementHolder_.end() || owner->second != surface.id) return;
  lava::WindowPlacement placement;
  if (surface.fullscreen || surface.maximized) {
    // The floating rectangle, not the work area: otherwise the next
    // unmaximize would restore a "maximized" window to maximized.
    placement.x = surface.restoreX;
    placement.y = surface.restoreY;
    placement.width = surface.restoreW;
    placement.height = surface.restoreH;
    placement.maximized = surface.maximized;
  } else {
    placement.x = surface.x;
    placement.y = surface.y;
    // A fixed-size window (e.g. a calculator with mode-driven widths) remembers
    // where the user placed it, not whichever mode width it happened to close in.
    if (!surface.resizable && surface.askedWidth > 0 &&
        surface.askedHeight > 0) {
      placement.width = surface.askedWidth;
      placement.height = surface.askedHeight;
    } else {
      placement.width = surface.width;
      placement.height = surface.height;
    }
    placement.maximized = false;
  }
  if (!placement.usable()) return;
  placements_.remember(surface.appId, placement);
}

bool SurfaceRegistry::placementHeld(const std::string &appId,
                                    uint32_t except) const {
  const auto it = placementHolder_.find(appId);
  if (it == placementHolder_.end() || it->second == except) return false;
  // The id is checked against the live set rather than trusted: a holder
  // that went away by some path that did not call `releasePlacement` must
  // not lock its application out of its own frame for the session.
  for (const auto &s : surfaces_) {
    if (s->id == it->second) return true;
  }
  return false;
}

void SurfaceRegistry::claimPlacement(ClientSurface &surface) {
  if (surface.furniture() || surface.transient || surface.fixedFrame) return;
  if (surface.appId.empty() || isTransientApp(surface.appId)) return;
  if (placementHeld(surface.appId, surface.id)) return;
  takePlacement(surface);
}

void SurfaceRegistry::takePlacement(ClientSurface &surface) {
  if (surface.appId.empty()) return;
  placementHolder_[surface.appId] = surface.id;
  surface.placementDenied = {};
}

void SurfaceRegistry::releasePlacement(ClientSurface &surface) {
  const auto it = placementHolder_.find(surface.appId);
  if (it == placementHolder_.end() || it->second != surface.id) return;
  placementHolder_.erase(it);

  // Whoever asked for this frame while this window held it, and asked just
  // now. That is the toolkit mapping the replacement before destroying the
  // original — the two are one window and the frame should follow. A window
  // that asked seconds ago is a second window the application opened on
  // purpose, and it keeps the size it chose.
  const auto now = std::chrono::steady_clock::now();
  ClientSurface *heir = nullptr;
  for (auto &other : surfaces_) {
    if (other.get() == &surface || other->appId != surface.appId) continue;
    if (other->transient || other->furniture()) continue;
    if (other->placementDenied == std::chrono::steady_clock::time_point{}) {
      continue;
    }
    if (now - other->placementDenied > kPlacementGrace) continue;
    if (heir == nullptr || other->placementDenied > heir->placementDenied) {
      heir = other.get();
    }
  }
  LAVA_PROBE("release: window %u '%s' gave up '%s'; heir=%u", surface.id,
             surface.title.c_str(), surface.appId.c_str(),
             heir != nullptr ? heir->id : 0);
  if (heir == nullptr) return;
  takePlacement(*heir);
  // Only re-place if there is something to re-place it to: with no saved
  // frame the heir is already where `applyInitialPlacement` put it, and
  // running it again would cascade a window the user can see.
  if (placements_.find(heir->appId) != nullptr) applyInitialPlacement(*heir);
}

void SurfaceRegistry::applyInitialPlacement(ClientSurface &surface) {
  if (surface.panel || isTransientApp(surface.appId)) return;

  const WorkArea primary = workArea();
  const int bar =
      surface.showsBar() ? static_cast<int>(lava::Decoration::kHeight) : 0;

  // Another window of the same application is not something to step off:
  // it shares the one remembered frame, so the 40 px would come back as
  // the new saved position and the app would walk down the screen a step
  // per launch. Two instances landing on top of each other is the honest
  // reading of one remembered frame per application.
  const auto nudge = [&](int &x, int &y) {
    constexpr int kStep = 40;
    for (int n = 0; n < 12; ++n) {
      bool occupied = false;
      for (const auto &other : surfaces_) {
        if (other.get() == &surface || other->panel) continue;
        if (other->workspace != surface.workspace) continue;
        if (!surface.appId.empty() && other->appId == surface.appId) continue;
        if (other->x == x && other->y == y) {
          occupied = true;
          break;
        }
      }
      if (!occupied) return;
      x += kStep;
      y += kStep;
    }
  };

  const auto clampTo = [&](int &x, int &y, uint32_t w, uint32_t h,
                           const WorkArea &area) {
    const int maxX = area.x + static_cast<int>(area.width) - static_cast<int>(w);
    const int maxY = area.y + static_cast<int>(area.height) - static_cast<int>(h) -
                     bar;
    x = std::clamp(x, area.x, std::max(area.x, maxX));
    y = std::clamp(y, area.y, std::max(area.y, maxY));
  };

  // A dialog shares its parent's identity, and restoring the saved frame
  // is how a viewer opened maximized at the file manager's size. But being
  // a child is not the only disqualification, because it is not the only
  // way to be the second window: Double Commander's copy-progress window
  // has no parent at all and still must not open at the file manager's
  // size. So the frame is owned rather than looked up — see
  // `placementHeld`. Counting windows outright cannot work, since a
  // toolkit re-creating the window it just mapped looks exactly like a
  // second one; that is what `kPlacementGrace` is for.
  const bool ordinary = !surface.transient && !surface.appId.empty();
  const bool held = ordinary && placementHeld(surface.appId, surface.id);
  if (ordinary && !held) {
    takePlacement(surface);
  } else if (held) {
    surface.placementDenied = std::chrono::steady_clock::now();
  }
  LAVA_PROBE("place: window %u '%s' app='%s' ordinary=%d held=%d",
             surface.id, surface.title.c_str(), surface.appId.c_str(),
             ordinary ? 1 : 0, held ? 1 : 0);
  const lava::WindowPlacement *saved =
      ordinary && !held ? placements_.find(surface.appId) : nullptr;

  if (saved == nullptr) {
    // Keep the size the client asked for. Centre on the parent if this
    // is a dialog, otherwise on the primary — a window the size of the
    // work area has no slack, so the centre is the origin.
    int x = 0;
    int y = 0;
    WorkArea area = primary;
    if (ClientSurface *parent = find(surface.parentId)) {
      area = workAreaAt(parent->x + static_cast<int>(parent->width / 2),
                        parent->y + parent->frameHeight() / 2);
      x = parent->x + (static_cast<int>(parent->width) -
                       static_cast<int>(surface.width)) /
                          2;
      y = parent->y + (parent->frameHeight() - surface.frameHeight()) / 2;
    } else {
      const int roomX =
          static_cast<int>(primary.width) - static_cast<int>(surface.width);
      const int roomY = static_cast<int>(primary.height) -
                        static_cast<int>(surface.height) - bar;
      x = primary.x + std::max(0, roomX) / 2;
      y = primary.y + std::max(0, roomY) / 2;
    }
    nudge(x, y);
    clampTo(x, y, surface.width, surface.height, area);
    moveSurface(surface, x, y);
    wlr_log(WLR_INFO, "window %u: centred at %d,%d %ux%u%s", surface.id, x, y,
            surface.width, surface.height,
            surface.transient ? " (dialog)" : " (first launch)");
    return;
  }

  if (saved->maximized) {
    // Park the floating rectangle on the surface so `setMaximized` copies
    // *that* into restore, not whatever cascade `openSurface` just used.
    // Clamp first: the screen it last sat on may be unplugged, and
    // unmaximizing into the hole is how a window vanishes.
    int rx = saved->x;
    int ry = saved->y;
    uint32_t rw = saved->width > 0 ? saved->width : surface.width;
    uint32_t rh = saved->height > 0 ? saved->height : surface.height;
    const WorkArea area =
        workAreaAt(rx + static_cast<int>(rw / 2),
                   ry + static_cast<int>(rh / 2));
    const uint32_t limitH =
        area.height > static_cast<uint32_t>(bar) ? area.height - bar
                                                 : kMinSurface;
    rw = std::min(rw, area.width);
    rh = std::min(rh, std::max(limitH, kMinSurface));
    if (rw < kMinSurface) rw = kMinSurface;
    if (rh < kMinSurface) rh = kMinSurface;
    clampTo(rx, ry, rw, rh, area);
    surface.x = rx;
    surface.y = ry;
    surface.width = rw;
    surface.height = rh;
    setMaximized(surface, true);
    wlr_log(WLR_INFO, "window %u: restored maximized (from %d,%d %ux%u)",
            surface.id, saved->x, saved->y, saved->width, saved->height);
    return;
  }

  uint32_t w = saved->width;
  uint32_t h = saved->height;
  int x = saved->x;
  int y = saved->y;
  const WorkArea area =
      workAreaAt(x + static_cast<int>(w / 2), y + static_cast<int>(h / 2));
  const uint32_t limitH =
      area.height > static_cast<uint32_t>(bar) ? area.height - bar : kMinSurface;
  w = std::min(w, area.width);
  h = std::min(h, std::max(limitH, kMinSurface));
  if (w < kMinSurface) w = kMinSurface;
  if (h < kMinSurface) h = kMinSurface;
  nudge(x, y);
  clampTo(x, y, w, h, area);
  if (w != surface.width || h != surface.height) {
    resizeSurface(surface, w, h);
  }
  moveSurface(surface, x, y);
  evictOntoLayout(surface);
  wlr_log(WLR_INFO, "window %u: restored at %d,%d %ux%u", surface.id, surface.x,
          surface.y, surface.width, surface.height);
}

uint32_t SurfaceRegistry::adoptWindow(FramedWindow *window,
                                     const std::string &title, uint32_t width,
                                     uint32_t height, const std::string &appId,
                                     bool decorated, bool transient,
                                     uint32_t parentId) {
  if (workspaces_ == nullptr) return 0;
  auto surface = std::make_unique<ClientSurface>();
  surface->id = nextId_++;
  surface->window = window;
  surface->title = title.empty() ? "Untitled" : title;
  surface->appId = appId;
  surface->transient = transient;
  surface->parentId = parentId;
  surface->width = width < kMinSurface ? kMinSurface : width;
  surface->height = height < kMinSurface ? kMinSurface : height;
  surface->workspace = window->workspace;
  // Load-bearing from here on rather than only a note: `contentY`, hit
  // testing and the corner rounding all place the window against its bar, and
  // a window with no bar left marked as having one is drawn 32 px below where
  // everything thinks it is. Nothing noticed while every adopted window was
  // decorated.
  surface->decorated = decorated;

  const WorkArea area = workArea();
  // Placeholder; `applyInitialPlacement` is the authority once the
  // identity is on the surface. A first launch centres, a remembered
  // one comes back where it was.
  surface->x = area.x;
  surface->y = area.y;

  // A client's default size knows nothing about this monitor — alacritty
  // opens at 1100 wide whether or not the screen is that big. Asked to fit
  // so a first-launch centre cannot park half the window off-screen.
  const uint32_t fitW = area.width > 80 ? area.width - 80 : area.width;
  const uint32_t fitH = area.height > 80 + lava::Decoration::kHeight
                            ? area.height - 80 - lava::Decoration::kHeight
                            : area.height;
  if (surface->width > fitW || surface->height > fitH) {
    surface->width = std::min(surface->width, fitW);
    surface->height = std::min(surface->height, fitH);
    window->requestSize(surface->width, surface->height);
  }

  // Undecorated if there is no canvas device to draw a bar with. The window
  // still gets a position and a workspace, which is most of what it needed.
  if (renderer_ != nullptr && decorated) {
    surface->bar = renderer_->createSurface(
        surface->width, lava::Decoration::kHeight, primaryScale());
    if (surface->bar) {
      surface->barNode = wlr_scene_buffer_create(
          workspaces_->tree[surface->workspace], surface->bar->buffer());
      show_surface(surface->barNode, *surface->bar);
    }
  }

  const uint32_t id = surface->id;
  window->frameId = id;
  applyCorners(*surface);
  applyInitialPlacement(*surface);
  place(*surface);
  drawBar(*surface);
  announceWindows();
  surfaces_.push_front(std::move(surface));
  wlr_log(WLR_INFO, "window %u: '%s' %ux%u on workspace %u%s", id,
          title.c_str(), surfaces_.front()->width, surfaces_.front()->height,
          window->workspace + 1, decorated ? "" : ", client-framed");
  return id;
}

// ─── X11 windows ───────────────────────────────────────────────────────────

XwaylandSurface::XwaylandSurface(Server *server, wlr_xwayland_surface *surface)
    : server(server), xsurface(surface) {
  workspace = server->workspaces.current;
  server->xwindows.push_front(this);
  // An X11 window exists before it has any Wayland surface behind it, and may
  // outlive several. `associate` is when one appears, and the only point at
  // which map and unmap can be listened for.
  associate.attach(&xsurface->events.associate, this, on_associate);
  dissociate.attach(&xsurface->events.dissociate, this, on_dissociate);
  destroy.attach(&xsurface->events.destroy, this, on_destroy);
  request_configure.attach(&xsurface->events.request_configure, this,
                           on_request_configure);
  set_title.attach(&xsurface->events.set_title, this, on_set_title);
  set_class.attach(&xsurface->events.set_class, this, on_set_class);
  set_parent.attach(&xsurface->events.set_parent, this, on_set_parent);
  set_window_type.attach(&xsurface->events.set_window_type, this,
                         on_set_window_type);
  // `_NET_WM_MOVERESIZE`, which is X11's version of the same conversation: a
  // client that draws its own header tells the window manager the user has
  // started dragging it, rather than moving itself.
  request_move.attach(&xsurface->events.request_move, this, on_request_move);
  request_resize.attach(&xsurface->events.request_resize, this,
                        on_request_resize);
  request_fullscreen.attach(&xsurface->events.request_fullscreen, this,
                            on_request_fullscreen);
  request_maximize.attach(&xsurface->events.request_maximize, this,
                          on_request_maximize);
  request_minimize.attach(&xsurface->events.request_minimize, this,
                          on_request_minimize);
}

XwaylandSurface::~XwaylandSurface() {
  server->xwindows.remove(this);
  if (associated) on_dissociate(&dissociate.listener, nullptr);
  associate.detach();
  dissociate.detach();
  destroy.detach();
  request_configure.detach();
  set_title.detach();
  set_class.detach();
  set_parent.detach();
  set_window_type.detach();
  request_move.detach();
  request_resize.detach();
  request_fullscreen.detach();
  request_maximize.detach();
  request_minimize.detach();
}

void XwaylandSurface::on_associate(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  if (self->associated) return;
  self->map.attach(&self->xsurface->surface->events.map, self, on_map);
  self->unmap.attach(&self->xsurface->surface->events.unmap, self, on_unmap);
  self->associated = true;
}

void XwaylandSurface::on_dissociate(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  if (!self->associated) return;
  self->map.detach();
  self->unmap.detach();
  self->associated = false;
}

void XwaylandSurface::on_map(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  Server *server = self->server;
  self->workspace = server->workspaces.current;
  self->scene_tree = wlr_scene_subsurface_tree_create(
      server->workspaces.currentTree(), self->xsurface->surface);
  if (self->scene_tree == nullptr) return;

  const char *title = self->xsurface->title;

  if (self->overrideRedirect()) {
    // A menu, tooltip or launcher. It has asked the window manager to keep
    // out, so it is placed exactly where it says and never framed. Most such
    // windows must not take focus, but X11 launchers such as Rofi cannot use
    // their traditional keyboard grab through Xwayland. wlroots classifies
    // the small subset that needs the compositor to hand it focus instead.
    wlr_scene_node_set_position(&self->scene_tree->node, self->xsurface->x,
                                self->xsurface->y);
    wlr_scene_node_raise_to_top(&self->scene_tree->node);
    if (!server->locked &&
        wlr_xwayland_surface_override_redirect_wants_focus(self->xsurface)) {
      self->previousClientFocus = server->focusedSurface();
      server->setFocusedSurface(0);
      if (server->surfaces != nullptr) server->surfaces->setFocused(0);
      wlr_xwayland_surface_activate(self->xsurface, true);
      if (wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat)) {
        wlr_seat_keyboard_notify_enter(
            server->seat, self->xsurface->surface, keyboard->keycodes,
            keyboard->num_keycodes, &keyboard->modifiers);
      }
      self->overrideFocused = true;
      wlr_log(WLR_INFO, "x11 override-redirect window given keyboard focus");
    }
    return;
  }

  // The back-pointer click-to-focus resolves through — `surface_at` walks up
  // from the surface it hit looking for exactly this, and an X11 window
  // without one is a window that cannot be raised by clicking inside it.
  //
  // Set here rather than beside the tree above, because an override-redirect
  // window must *not* have one: it is a menu, it decides its own stacking and
  // its own focus at map time, and resolving a click on it to a window to
  // raise would undo both.
  self->scene_tree->node.data = static_cast<FramedWindow *>(self);

  server->toplevels.push_front(self);
  if (server->surfaces != nullptr) {
    const uint32_t width = self->xsurface->width > 0
                               ? static_cast<uint32_t>(self->xsurface->width)
                               : 0;
    const uint32_t height = self->xsurface->height > 0
                                ? static_cast<uint32_t>(self->xsurface->height)
                                : 0;
    // X11's WM_CLASS is what a desktop file matches on, the same role
    // `app_id` plays for a Wayland client.
    const uint32_t parentId = server->x11FrameId(self->xsurface->parent);
    const uint32_t id = server->surfaces->adoptWindow(
        self, title ? title : "", width, height,
        self->xsurface->xclass ? self->xsurface->xclass : "",
        self->serverDecorated(), x11IsTransient(self->xsurface), parentId);
    if (ClientSurface *frame = server->surfaces->find(id)) {
      server->surfaces->raise(*frame);
      // Games often map already wanting `_NET_WM_STATE_FULLSCREEN`. Applying
      // it here, after the frame exists, is what turns that into covering
      // the output rather than a 1920×1080 window in the cascade.
      if (self->xsurface->fullscreen) {
        server->surfaces->setFullscreen(*frame, true);
      } else if (self->xsurface->maximized_horz ||
                 self->xsurface->maximized_vert) {
        server->surfaces->setMaximized(*frame, true);
      } else {
        // Borderless and already the output: hide the panel even though the
        // client never sent `_NET_WM_STATE_FULLSCREEN`.
        server->surfaces->syncShellForFullscreen();
      }
    }
  }
  server->focus(self);
  server->setFocusedSurface(0);
  if (self->xsurface->minimized && self->frameId != 0 &&
      server->surfaces != nullptr) {
    if (ClientSurface *frame = server->surfaces->find(self->frameId)) {
      server->minimizeSurface(*frame);
    }
  }
  wlr_log(WLR_INFO, "x11 window mapped: class=%s title=%s",
          self->xsurface->xclass ? self->xsurface->xclass : "(none)",
          title ? title : "(none)");
}

void XwaylandSurface::on_unmap(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  Server *server = self->server;
  if (self->overrideFocused) {
    self->overrideFocused = false;
    wlr_xwayland_surface_activate(self->xsurface, false);
    wlr_seat_keyboard_notify_clear_focus(server->seat);
    if (self->previousClientFocus != 0 && server->surfaces != nullptr &&
        server->surfaces->find(self->previousClientFocus) != nullptr) {
      server->setFocusedSurface(self->previousClientFocus);
      server->surfaces->setFocused(self->previousClientFocus);
    } else {
      server->focus(server->frontToplevel(server->workspaces.current));
    }
    self->previousClientFocus = 0;
  }
  server->toplevels.remove(self);
  if (self->frameId != 0 && server->surfaces != nullptr) {
    server->surfaces->destroySurface(self->frameId);
  }
  if (self->scene_tree != nullptr) {
    wlr_scene_node_destroy(&self->scene_tree->node);
    self->scene_tree = nullptr;
  }
  server->update_pointer_focus(0);
}

void XwaylandSurface::on_destroy(wl_listener *listener, void *) {
  delete owner_of<XwaylandSurface>(listener);
}

void XwaylandSurface::on_request_configure(wl_listener *listener, void *data) {
  auto *self = owner_of<XwaylandSurface>(listener);
  auto *event = static_cast<wlr_xwayland_surface_configure_event *>(data);

  // Before it is framed — or if it never will be — the client's own idea of
  // where it goes is the only one there is, so it gets exactly what it asked
  // for. Refusing here is how X11 splash screens end up in the corner.
  ClientSurface *frame =
      self->frameId != 0 && self->server->surfaces != nullptr
          ? self->server->surfaces->find(self->frameId)
          : nullptr;
  if (frame == nullptr) {
    wlr_xwayland_surface_configure(self->xsurface, event->x, event->y,
                                   event->width, event->height);
    return;
  }
  // Fullscreen owns both: a game that also sends a ConfigureRequest for
  // 1920×1080 at (0,0) is asking for the same thing, and honouring the
  // position as a move would pull it off fullscreen.
  if (frame->fullscreen) {
    wlr_xwayland_surface_configure(
        self->xsurface, 0, 0, static_cast<uint16_t>(frame->width),
        static_cast<uint16_t>(frame->height));
    return;
  }
  // Same for maximize: Steam (and most X11 toolkits) answer a maximize
  // configure by asking for their old size. Honouring that is how the
  // title-bar button looked like a no-op.
  if (frame->maximized) {
    wlr_xwayland_surface_configure(
        self->xsurface, static_cast<int16_t>(frame->x),
        static_cast<int16_t>(frame->contentY()),
        static_cast<uint16_t>(frame->width),
        static_cast<uint16_t>(frame->height));
    return;
  }
  // Framed: the size is the client's to ask for, the position is not.
  self->server->surfaces->resizeSurface(*frame, event->width, event->height);
  // A game that grows to the output after map is the same as one that
  // mapped that way — the panel has to get out.
  self->server->surfaces->syncShellForFullscreen();
}

void XwaylandSurface::on_set_title(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  if (self->frameId == 0 || self->server->surfaces == nullptr) return;
  if (ClientSurface *frame = self->server->surfaces->find(self->frameId)) {
    self->server->surfaces->setTitle(
        *frame, self->xsurface->title ? self->xsurface->title : "Untitled");
  }
}

void XwaylandSurface::on_set_class(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  if (self->frameId == 0 || self->server->surfaces == nullptr) return;
  if (ClientSurface *frame = self->server->surfaces->find(self->frameId)) {
    frame->appId = self->xsurface->xclass ? self->xsurface->xclass : "";
    self->server->surfaces->claimPlacement(*frame);
    self->server->surfaces->announceWindows();
  }
}

/// Both properties can be set at any time, and both can be taken back:
/// a client that clears `WM_TRANSIENT_FOR`, or moves from a utility type
/// to `_NET_WM_WINDOW_TYPE_NORMAL`, is an ordinary window again and its
/// frame is once more the one to remember for that `WM_CLASS`.
void XwaylandSurface::refreshTransient() {
  if (frameId == 0 || server->surfaces == nullptr) return;
  if (ClientSurface *frame = server->surfaces->find(frameId)) {
    server->surfaces->setTransient(*frame, x11IsTransient(xsurface),
                                   server->x11FrameId(xsurface->parent));
  }
}

void XwaylandSurface::on_set_parent(wl_listener *listener, void *) {
  owner_of<XwaylandSurface>(listener)->refreshTransient();
}

void XwaylandSurface::on_set_window_type(wl_listener *listener, void *) {
  owner_of<XwaylandSurface>(listener)->refreshTransient();
}

/// X11's move request. No serial to validate — `_NET_WM_MOVERESIZE` carries
/// none — so the guard is the one `beginInteractiveMove` already applies:
/// a button has to be down for a drag to be carrying anything.
void XwaylandSurface::on_request_move(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  Server *server = self->server;
  if (server->surfaces == nullptr || self->frameId == 0) return;
  if (ClientSurface *frame = server->surfaces->find(self->frameId)) {
    if (frame->maximized || frame->fullscreen) {
      server->armInteractiveMove(*frame, true);
    } else {
      server->beginInteractiveMove(*frame, true);
    }
  }
}

void XwaylandSurface::on_request_resize(wl_listener *listener, void *data) {
  auto *self = owner_of<XwaylandSurface>(listener);
  auto *event = static_cast<wlr_xwayland_resize_event *>(data);
  Server *server = self->server;
  if (server->surfaces == nullptr || self->frameId == 0) return;
  if (ClientSurface *frame = server->surfaces->find(self->frameId)) {
    server->beginInteractiveResize(*frame, fromWlrEdges(event->edges), true);
  }
}

/// `_NET_WM_STATE_FULLSCREEN`. wlroots has already written the requested
/// value onto `xsurface->fullscreen` by the time this fires.
void XwaylandSurface::on_request_fullscreen(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  const bool want = self->xsurface->fullscreen;
  if (self->frameId != 0 && self->server->surfaces != nullptr) {
    if (ClientSurface *frame = self->server->surfaces->find(self->frameId)) {
      self->server->surfaces->setFullscreen(*frame, want);
      return;
    }
  }
  // Not framed yet — map will apply it. Still ack the property so the
  // client does not sit waiting for a WM that never answers.
  wlr_xwayland_surface_set_fullscreen(self->xsurface, want);
}

/// `_NET_WM_STATE_MAXIMIZED_{HORZ,VERT}`. Both flags are the requested
/// state by the time this fires. This compositor only has all-or-nothing
/// maximize, so both on means fill the work area and both off means
/// restore — a single axis is treated as maximized rather than ignored,
/// because a client that asked for one half still asked to be parked.
void XwaylandSurface::on_request_maximize(wl_listener *listener, void *) {
  auto *self = owner_of<XwaylandSurface>(listener);
  const bool want =
      self->xsurface->maximized_horz || self->xsurface->maximized_vert;
  if (self->frameId != 0 && self->server->surfaces != nullptr) {
    if (ClientSurface *frame = self->server->surfaces->find(self->frameId)) {
      self->server->surfaces->setMaximized(*frame, want);
      return;
    }
  }
  wlr_xwayland_surface_set_maximized(self->xsurface, want, want);
}

/// `_NET_WM_STATE_HIDDEN` / `WM_CHANGE_STATE` Iconic. The event carries
/// the requested state — a client can ask to come back as well as to go.
void XwaylandSurface::on_request_minimize(wl_listener *listener, void *data) {
  auto *self = owner_of<XwaylandSurface>(listener);
  auto *event = static_cast<wlr_xwayland_minimize_event *>(data);
  if (self->frameId != 0 && self->server->surfaces != nullptr) {
    if (ClientSurface *frame = self->server->surfaces->find(self->frameId)) {
      if (event->minimize) {
        self->server->minimizeSurface(*frame);
      } else {
        self->server->surfaces->setMinimized(*frame, false);
        self->server->focusSurface(*frame);
      }
      return;
    }
  }
  wlr_xwayland_surface_set_minimized(self->xsurface, event->minimize);
}

// ─── Output ────────────────────────────────────────────────────────────────

/// Everything a monitor can tell us about itself, in the log.
///
/// This is how anybody finds the connector name to put in a config file, and
/// what modes it will actually accept — guessing either is the difference
/// between a screen that lights up and one that stays dark with no clue why.
void describe_output(wlr_output *output) {
  wlr_log(WLR_INFO, "output %s: %s %s %s (%dmm x %dmm)", output->name,
          output->make ? output->make : "?",
          output->model ? output->model : "?",
          output->serial ? output->serial : "",
          output->phys_width, output->phys_height);
  wlr_output_mode *mode = nullptr;
  wl_list_for_each(mode, &output->modes, link) {
    wlr_log(WLR_INFO, "  mode %dx%d@%.3fHz%s", mode->width, mode->height,
            mode->refresh / 1000.0, mode->preferred ? " (preferred)" : "");
  }
  if (wl_list_empty(&output->modes)) {
    // Nested and headless backends have no mode list — they take any size.
    wlr_log(WLR_INFO, "  no fixed modes; any size accepted");
  }
}

/// The mode nearest what the config asked for, or null to use the preferred.
///
/// Nearest rather than exact on the refresh rate, because a rate is written in
/// the config as a human reads it off a box — "144" — and the mode is really
/// 143.998Hz. Exact matching would reject the mode the user obviously meant.
wlr_output_mode *pick_mode(wlr_output *output, const lava::OutputConfig *cfg) {
  if (cfg == nullptr || !cfg->hasMode()) return wlr_output_preferred_mode(output);
  wlr_output_mode *best = nullptr;
  int32_t bestDelta = 0;
  wlr_output_mode *mode = nullptr;
  wl_list_for_each(mode, &output->modes, link) {
    if (mode->width != cfg->width || mode->height != cfg->height) continue;
    // No rate asked for means the fastest one at that size.
    const int32_t delta =
        cfg->refresh == 0 ? -mode->refresh
                          : std::abs(mode->refresh - cfg->refresh);
    if (best == nullptr || delta < bestDelta) {
      best = mode;
      bestDelta = delta;
    }
  }
  return best;
}

// The scene output is created before `wlr_output_init_render`, so the scene
// sees no renderer and never syncs this output explicitly. Changing that
// order changes how canvas buffers are fenced — see `fenceCanvasReaders`.
Output::Output(Server *server, wlr_output *output)
    : server(server), wlr(output),
      scene_output(wlr_scene_output_create(server->scene, output)) {
  frame.attach(&wlr->events.frame, this, on_frame);
  request_state.attach(&wlr->events.request_state, this, on_request_state);
  destroy.attach(&wlr->events.destroy, this, on_destroy);
  commit.attach(&wlr->events.commit, this, on_commit);
  if (lava::GameProbe::on()) {
    present.attach(&wlr->events.present, this, on_present);
  }

  wlr_output_init_render(wlr, server->allocator, server->renderer);
  describe_output(wlr);
  server->outputs.push_back(this);

  applyConfig();
}

wlr_output_layout_output *Output::applyConfig() {
  const lava::OutputConfig *cfg = server->config.forOutput(wlr->name);

  wlr_output_state state;
  wlr_output_state_init(&state);
  const bool wanted = forcedOn || cfg == nullptr || cfg->enabled;
  wlr_output_state_set_enabled(&state, wanted);

  if (wlr_output_mode *mode = pick_mode(wlr, cfg)) {
    wlr_output_state_set_mode(&state, mode);
  } else if (cfg != nullptr && cfg->hasMode()) {
    // No mode matched. Ask for it anyway as a custom mode: on a nested or
    // headless backend there is no mode list at all and this is the only way
    // to set a size, and on real hardware a rejected commit is a clearer
    // failure than silently running at something else.
    wlr_log(WLR_INFO, "output %s: no mode %dx%d, asking for it directly",
            wlr->name, cfg->width, cfg->height);
    wlr_output_state_set_custom_mode(&state, cfg->width, cfg->height,
                                     cfg->refresh);
  }
  if (cfg != nullptr && cfg->scale > 0.0) {
    wlr_output_state_set_scale(&state, static_cast<float>(cfg->scale));
  }
  if (cfg != nullptr) {
    wlr_output_state_set_transform(
        &state, static_cast<wl_output_transform>(cfg->transform));
  }

  if (!wlr_output_commit_state(wlr, &state)) {
    // Falling back rather than giving up: a bad line in a config file should
    // cost the resolution, not the session — with no screen there is no way
    // left to fix the config.
    wlr_log(WLR_ERROR, "output %s: configuration rejected, using preferred",
            wlr->name);
    wlr_output_state_finish(&state);
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    if (auto *mode = wlr_output_preferred_mode(wlr)) {
      wlr_output_state_set_mode(&state, mode);
    }
    wlr_output_commit_state(wlr, &state);
  }
  wlr_output_state_finish(&state);

  // Whatever this did, it may have left no screen on — or brought back one
  // that lets a stand-in go dark again.
  server->scheduleOutputFloor();

  if (!wanted) {
    wlr_log(WLR_INFO, "output %s: disabled by config", wlr->name);
    wlr_output_layout_remove(server->output_layout, wlr);
    sceneAttached = false;
    server->applyArrangement();
    return nullptr;
  }

  wlr_log(WLR_INFO, "output %s: running %dx%d@%.3fHz scale %.2f%s", wlr->name,
          wlr->width, wlr->height, wlr->refresh / 1000.0, wlr->scale,
          forcedOn && cfg != nullptr && !cfg->enabled
              ? " (the config disables it; on because no other screen is)"
              : "");

  server->applyArrangement();
  return wlr_output_layout_get(server->output_layout, wlr);
}

void Output::placeAt(int x, int y) {
  wlr_output_layout_output *layout_output =
      wlr_output_layout_add(server->output_layout, wlr, x, y);
  if (layout_output == nullptr) return;
  // Removing an output from the layout destroys the scene-layout link.
  // Enabling it again (or adding it the first time after a disabled
  // start) has to put that link back, or this screen keeps painting
  // whatever is at (0,0) — a mirror nobody asked for.
  if (!sceneAttached) {
    wlr_scene_output_layout_add_output(server->scene_layout, layout_output,
                                       scene_output);
    sceneAttached = true;
  }
}

void Server::applyArrangement() {
  std::vector<Output *> enabled;
  for (Output *output : outputs) {
    if (output->wlr->enabled) enabled.push_back(output);
  }

  const bool mirror = lava::canonicalArrangement(config.arrangement) == "mirror";
  if (mirror) {
    for (Output *output : enabled) output->placeAt(0, 0);
  } else {
    // Honour saved positions when they actually describe an extended
    // desktop: every enabled screen has one, and no two sit on the same
    // point. Two screens both at 0,0 is how Settings used to write a
    // newly-enabled output — that is a mirror, not a layout.
    bool honour = !enabled.empty();
    for (Output *output : enabled) {
      const lava::OutputConfig *cfg =
          output->wlr->name != nullptr ? config.forOutput(output->wlr->name)
                                       : nullptr;
      if (cfg == nullptr || cfg->x == lava::OutputConfig::kAuto) {
        honour = false;
        break;
      }
      for (Output *other : enabled) {
        if (other == output) continue;
        const lava::OutputConfig *otherCfg =
            other->wlr->name != nullptr ? config.forOutput(other->wlr->name)
                                        : nullptr;
        if (otherCfg != nullptr && otherCfg->x == cfg->x &&
            otherCfg->y == cfg->y) {
          honour = false;
          break;
        }
      }
      if (!honour) break;
    }

    if (honour) {
      for (Output *output : enabled) {
        const lava::OutputConfig *cfg = config.forOutput(output->wlr->name);
        output->placeAt(cfg->x, cfg->y);
      }
    } else {
      // Primary on the left, the rest strung to its right. A laptop
      // that was stacked on the external becomes a second desktop
      // instead of a second copy of the first.
      Output *primary = nullptr;
      if (!config.primaryOutput.empty()) {
        for (Output *output : enabled) {
          if (output->wlr->name != nullptr &&
              config.primaryOutput == output->wlr->name) {
            primary = output;
            break;
          }
        }
      }
      if (primary == nullptr && !enabled.empty()) primary = enabled.front();

      int x = 0;
      auto place = [&](Output *output) {
        output->placeAt(x, 0);
        int width = 0, height = 0;
        wlr_output_effective_resolution(output->wlr, &width, &height);
        if (width <= 0) width = output->wlr->width;
        x += width;
      };
      if (primary != nullptr) place(primary);
      for (Output *output : enabled) {
        if (output != primary) place(output);
      }
    }
  }

  if (surfaces != nullptr) surfaces->refreshFromLayout();
}

Output::~Output() {
  if (captureChain != nullptr) {
    wlr_swapchain_destroy(captureChain);
    captureChain = nullptr;
  }
  if (compositeLocked) {
    wlr_output_lock_attach_render(wlr, false);
    compositeLocked = false;
  }
  server->outputs.remove(this);
  if (server->surfaces != nullptr) server->surfaces->forgetOutput(wlr);
  // After the removal, and only if this screen was the reason: a monitor
  // unplugged mid-game must not leave the cache standing down for a desktop
  // that is now on somebody else's screen.
  if (scanningOut) {
    scanningOut = false;
    server->syncImageSpeculation();
  }
  frame.detach();
  request_state.detach();
  destroy.detach();
  commit.detach();
  present.detach();
}

namespace {

bool surface_has_acquire_fence(wlr_surface *surface) {
  if (surface == nullptr) return false;
  const wlr_linux_drm_syncobj_surface_v1_state *state =
      wlr_linux_drm_syncobj_v1_get_surface_state(surface);
  return state != nullptr && state->acquire_timeline != nullptr;
}

/// True when `node` is on screen and its `width`×`height` covers `box`.
bool node_covers_box(wlr_scene_node *node, int width, int height,
                     const wlr_box &box) {
  if (node == nullptr || width < 1 || height < 1 || box.width < 1) {
    return false;
  }
  int lx = 0, ly = 0;
  if (!wlr_scene_node_coords(node, &lx, &ly)) return false;
  return lx <= box.x && ly <= box.y &&
         lx + width >= box.x + box.width &&
         ly + height >= box.y + box.height;
}

}  // namespace

void Output::syncScanoutLock() {
  wlr_box box{};
  wlr_output_layout_get_box(server->output_layout, wlr, &box);

  // Whoever owns this output's pixels. X11 is looked at first only because it
  // is the case that produced the bug; both kinds are then asked the same
  // question, since both answer it the same way.
  wlr_surface *covering = nullptr;
  for (XwaylandSurface *xwindow : server->xwindows) {
    if (xwindow->scene_tree == nullptr || xwindow->xsurface->surface == nullptr) {
      continue;
    }
    if (!xwindow->xsurface->surface->mapped) continue;
    if (!node_covers_box(&xwindow->scene_tree->node, xwindow->xsurface->width,
                         xwindow->xsurface->height, box)) {
      continue;
    }
    covering = xwindow->xsurface->surface;
    break;
  }
  if (covering == nullptr) {
    for (FramedWindow *window : server->toplevels) {
      wlr_surface *surface = window->focusSurface();
      wlr_scene_node *node = window->contentNode();
      if (surface == nullptr || !surface->mapped || node == nullptr) continue;
      if (!node_covers_box(node, surface->current.width, surface->current.height,
                           box)) {
        continue;
      }
      covering = surface;
      break;
    }
  }

  const bool fenced = covering != nullptr && surface_has_acquire_fence(covering);
  bool lock = compositeLocked;
  if (covering == nullptr) {
    // Nothing owns the output; what wlroots scanouts is its own business.
    lock = false;
    fencedFrames = 0;
  } else if (!fenced) {
    lock = true;
    fencedFrames = 0;
  } else if (++fencedFrames >= kFencedFramesToUnlock) {
    lock = false;
  }

  if (lock != compositeLocked) {
    wlr_output_lock_attach_render(wlr, lock);
    compositeLocked = lock;
    wlr_log(WLR_INFO, "output %s: %s", wlr->name,
            lock ? "compositing a covering client"
                 : "direct scanout allowed again");
  }

  // A covering client that is *not* being composited is one wlroots is
  // scanning out: it owns this screen, and no desktop is drawn onto it. That
  // is the moment the texture cache should stop holding pictures on spec —
  // nothing can revive one until a desktop is composited again, and the thing
  // that took the screen is usually the thing that wants the memory.
  const bool nowScanningOut = covering != nullptr && !lock;
  if (nowScanningOut != scanningOut) {
    scanningOut = nowScanningOut;
    server->syncImageSpeculation();
  }
  if (lock) {
    wlr_damage_ring_add_whole(&scene_output->damage_ring);
  }

  // `LAVA_SCANOUT_PROBE=1`: does the covering client attach an acquire fence
  // on every frame, and what happens to its frames after that.
  probeCovering = covering;
  lava::GameProbe::covering(covering, fenced, lock);
}

void Output::on_frame(wl_listener *listener, void *) {
  ZoneScopedN("Output frame");
  auto *output = owner_of<Output>(listener);
  // Renderer-owned motion — an eased scroll, a hover tint fading in — steps
  // here, before the composite, so that its clock is the display's and the
  // buffer it produces goes out in *this* commit rather than waiting for the
  // next one. See `SurfaceRegistry::animate` for why not a timer.
  bool animating = false;
  if (output->server->surfaces != nullptr) {
    SurfaceRegistry &surfaces = *output->server->surfaces;
    // Frost first, from the frames already drawn, then the client frames that
    // arrived since — newest only, see `SurfaceRegistry::present` — so the
    // composite below shows them. The other way round the frost capture
    // waits on the CPU for every render the flush just queued: with four
    // frosted terminals repainting, 13–18 ms of a 16.7 ms frame. The price is
    // frost one frame behind what is under it, which a blur hides.
    {
      ZoneScopedN("Refresh backdrop blurs");
      surfaces.refreshBackdropBlurs();
    }
    // Client frames before the renderer's own animation step, never after:
    // drawing takes the newest frame out of the arena, so a hover tint's
    // redraw that ran first swallowed the frame `flushPresents` was there to
    // draw — and with it the panel geometry, reveal and frost that only a
    // presented frame commits. A dock under the pointer, which is always
    // easing something, lost exactly the frame that resized it.
    {
      ZoneScopedN("Client frames");
      surfaces.flushPresents();
    }
    {
      ZoneScopedN("Renderer animations");
      animating = surfaces.stepAnimations();
    }
  }
  output->syncScanoutLock();
  // Composite is surface 0 in the probe: it is the desktop's own frame rather
  // than any one client's, and it is where a wait that was moved rather than
  // removed would end up — the scene waits for a client's acquire fence here,
  // on this thread, if the renderer cannot hand the wait to the GPU.
  const int64_t started = lava::FrameProbe::on() ? lava::FrameProbe::now() : 0;
  // `wlr_scene_output_commit`, opened up for the one thing it hides: the
  // state, whose wait timeline is when this composite stops reading.
  if (wlr_scene_output_needs_frame(output->scene_output)) {
    ZoneScopedN("Composite");
    wlr_output_state state;
    wlr_output_state_init(&state);
    if (wlr_scene_output_build_state(output->scene_output, &state, nullptr)) {
      fenceCanvasReaders(output->scene_output, state);
      wlr_output_commit_state(output->wlr, &state);
    }
    wlr_output_state_finish(&state);
  }
  output->probeCovering = nullptr;
  lava::GameProbe::report();
  lava::StartupWatchdog::dismiss();
  lava::FrameProbe::record(0, lava::FrameProbe::Stage::Render, started);
  lava::FrameProbe::frame(0);
  lava::FrameProbe::report();
  // Same cadence as the frame probe and the same deal: off unless asked for.
  if (output->server->surfaces != nullptr) {
    output->server->surfaces->reportVramIfDue();
  }
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  wlr_scene_output_send_frame_done(output->scene_output, &now);
  // Nothing else will ask: the scene is composited and, as far as wlroots is
  // concerned, settled. An animation that is still running has to keep the
  // output awake itself or it stops one frame in.
  if (animating) wlr_output_schedule_frame(output->wlr);
  // One frame set for every output: a second screen marks it too, which a
  // capture of a one-screen session never sees.
  FrameMark;
}

void Output::on_present(wl_listener *listener, void *data) {
  auto *event = static_cast<wlr_output_event_present *>(data);
  const int64_t whenUs = int64_t(event->when.tv_sec) * 1'000'000 +
                         event->when.tv_nsec / 1000;
  // Headless (and some nested backends) leave the period out; the mode's
  // rate is the next best thing to divide a gap by.
  const auto *output = owner_of<Output>(listener);
  int refreshNs = event->refresh;
  if (refreshNs <= 0 && output->wlr->refresh > 0) {
    refreshNs = int(1'000'000'000'000LL / output->wlr->refresh);
  }
  lava::GameProbe::present(event->commit_seq, event->presented, whenUs,
                           event->seq, refreshNs);
}

void Output::on_request_state(wl_listener *listener, void *data) {
  auto *output = owner_of<Output>(listener);
  auto *event = static_cast<wlr_output_event_request_state *>(data);
  wlr_output_commit_state(output->wlr, event->state);
  // The screen just changed size, and nothing else would say so. Nested in
  // another compositor this fires within a frame or two of startup — the mode
  // the backend opens with is a placeholder, and a panel laid out against it
  // is the wrong length for the whole session.
  if (output->server->surfaces != nullptr) {
    output->server->surfaces->refreshFromLayout();
  }
}

void Output::on_destroy(wl_listener *listener, void *) {
  auto *output = owner_of<Output>(listener);
  Server *server = output->server;
  // Drop it from the layout before we ask how big the layout is, or
  // the dying output still inflates the box and the panel never shrinks.
  if (server->output_layout != nullptr && output->wlr != nullptr) {
    wlr_output_layout_remove(server->output_layout, output->wlr);
  }
  delete output;
  if (server->surfaces != nullptr) server->surfaces->refreshFromLayout();
  // An unplug. If that was the only screen on, another has to take over.
  server->scheduleOutputFloor();
}

void Server::scheduleOutputFloor() {
  if (outputsTearingDown || outputFloorIdle != nullptr) return;
  outputFloorIdle = wl_event_loop_add_idle(
      wl_display_get_event_loop(display),
      [](void *data) { static_cast<Server *>(data)->enforceOutputFloor(); },
      this);
}

namespace {

/// A panel built into the machine: the screen that is still there when every
/// cable has been pulled, so the one to fall back to.
bool is_builtin_panel(const wlr_output *output) {
  if (output->name == nullptr) return false;
  const std::string_view name = output->name;
  return name.starts_with("eDP") || name.starts_with("LVDS") ||
         name.starts_with("DSI");
}

}  // namespace

void Server::enforceOutputFloor() {
  // An idle source is gone once it has fired; this one is spent.
  outputFloorIdle = nullptr;
  if (outputsTearingDown) return;

  bool ownEnabled = false;
  bool anyEnabled = false;
  for (Output *output : outputs) {
    if (!output->wlr->enabled) continue;
    anyEnabled = true;
    if (!output->forcedOn) ownEnabled = true;
  }

  if (ownEnabled) {
    // A screen the config wants is on, so a stand-in is not needed any more.
    // Copied first: `applyConfig` goes through `applyArrangement`, which does
    // not touch the list, but nothing here should depend on that.
    std::vector<Output *> standIns;
    for (Output *output : outputs) {
      if (output->forcedOn) standIns.push_back(output);
    }
    for (Output *output : standIns) {
      output->forcedOn = false;
      wlr_log(WLR_INFO, "output %s: another screen is on; back to the config",
              output->wlr->name);
      output->applyConfig();
    }
    return;
  }
  // A stand-in already holds the floor.
  if (anyEnabled) return;

  std::vector<Output *> candidates;
  for (Output *output : outputs) {
    if (is_builtin_panel(output->wlr)) candidates.push_back(output);
  }
  for (Output *output : outputs) {
    if (!is_builtin_panel(output->wlr)) candidates.push_back(output);
  }
  for (Output *output : candidates) {
    // Already tried and still dark: the commit failed, and asking again on
    // every idle would spin.
    if (output->forcedOn) continue;
    output->forcedOn = true;
    wlr_log(WLR_INFO, "output %s: no screen is on; turning this one on",
            output->wlr->name);
    output->applyConfig();
    if (output->wlr->enabled) return;
  }
  if (!outputs.empty()) {
    wlr_log(WLR_ERROR, "output: no screen could be turned on");
  }
}

void Output::on_commit(wl_listener *listener, void *data) {
  auto *output = owner_of<Output>(listener);
  auto *event = static_cast<wlr_output_event_commit *>(data);
  if (event->state == nullptr) return;
  if ((event->state->committed & WLR_OUTPUT_STATE_BUFFER) == 0) return;
  if (event->state->buffer == nullptr) return;

  if (wlr_surface *covering = output->probeCovering;
      covering != nullptr && lava::GameProbe::watching(covering)) {
    // Scanned out when the flip carries the client's own buffer; wlroots
    // hands the DRM backend the source rather than the client wrapper.
    const wlr_client_buffer *current = covering->buffer;
    const bool scanout =
        current != nullptr && (event->state->buffer == &current->base ||
                               event->state->buffer == current->source);
    bool gpuDone = true;
    const wlr_linux_drm_syncobj_surface_v1_state *sync =
        wlr_linux_drm_syncobj_v1_get_surface_state(covering);
    if (sync != nullptr && sync->acquire_timeline != nullptr) {
      bool signalled = false;
      if (wlr_drm_syncobj_timeline_check(sync->acquire_timeline,
                                         sync->acquire_point, 0, &signalled)) {
        gpuDone = signalled;
      }
    }
    lava::GameProbe::outputCommit(output->wlr->commit_seq, scanout, gpuDone);
  }

  Server *server = output->server;
  const bool printScreen = output->pendingScreenshot;
  const bool portal = server->screenshotPortal &&
                      server->screenshotPortal->hasPending();
  if (!printScreen && !portal) return;
  output->pendingScreenshot = false;

  // Two consumers, two destinations. Print Screen owns the seat selection.
  // The portal writes a file:// for the caller (Flameshot crops that and
  // copies the crop itself). Sharing the flag used to run both: the full
  // frame landed on the clipboard with `wl_display_next_serial`, and
  // Flameshot's later `set_selection` lost the serial race.
  if (printScreen) server->finishScreenshot(event->state->buffer);
  if (portal) {
    std::vector<uint8_t> png;
    uint32_t width = 0, height = 0;
    if (encodeBufferPng(event->state->buffer, server->renderer, png, width,
                        height) &&
        !png.empty()) {
      server->screenshotPortal->finish(png, width, height);
    } else {
      server->screenshotPortal->fail();
    }
  }
}

Output *Server::outputForScreenshot() {
  // The output the pointer is on, which is the screen the user is looking
  // at. A gap between monitors, or a headless run with no outputs yet,
  // falls through to the first enabled one.
  if (cursor != nullptr && output_layout != nullptr) {
    wlr_output *under =
        wlr_output_layout_output_at(output_layout, cursor->x, cursor->y);
    if (under != nullptr) {
      for (Output *output : outputs) {
        if (output->wlr == under && output->wlr->enabled) return output;
      }
    }
  }
  for (Output *output : outputs) {
    if (output->wlr->enabled) return output;
  }
  return nullptr;
}

void Server::requestScreenshot() {
  Output *target = outputForScreenshot();
  if (target == nullptr) {
    wlr_log(WLR_ERROR, "screenshot: no output to capture");
    return;
  }

  if (captureOutputNow(target)) return;

  // The offscreen path could not read the pixels — usually a renderer
  // that refuses its own textures. Wait for the next presented buffer
  // instead, which is the same picture and sometimes a different
  // allocation that *will* read back.
  target->pendingScreenshot = true;
  wlr_damage_ring_add_whole(&target->scene_output->damage_ring);
  wlr_output_schedule_frame(target->wlr);
}

Output *Server::outputAtPoint(int x, int y) {
  if (output_layout == nullptr) return nullptr;
  for (Output *output : outputs) {
    if (!output->wlr->enabled) continue;
    wlr_box box{};
    wlr_output_layout_get_box(output_layout, output->wlr, &box);
    if (wlr_box_contains_point(&box, x, y)) return output;
  }
  return nullptr;
}

void Server::requestWindowScreenshot(const ClientSurface &surface) {
  // The frame, not the content: the title bar is part of the window as far
  // as anyone looking at the screen is concerned. The shadow is not — it is
  // painted outside this rectangle and belongs to the desktop behind.
  const int fx = surface.x;
  const int fy = surface.y;
  const int fw = static_cast<int>(surface.width);
  const int fh = surface.frameHeight();
  if (fw <= 0 || fh <= 0) return;

  Output *target = outputAtPoint(fx + fw / 2, fy + fh / 2);
  if (target == nullptr) target = outputForScreenshot();
  if (target == nullptr) {
    wlr_log(WLR_ERROR, "screenshot: no output to capture");
    return;
  }

  wlr_box outputBox{};
  wlr_output_layout_get_box(output_layout, target->wlr, &outputBox);
  // Layout space is logical pixels; the buffer is physical ones. Rotation
  // is not handled — a window shot on a rotated screen would need the crop
  // turned with it, and nothing here has ever run on one.
  const float scale = target->wlr->scale > 0 ? target->wlr->scale : 1.f;
  wlr_box crop{};
  crop.x = static_cast<int>((fx - outputBox.x) * scale);
  crop.y = static_cast<int>((fy - outputBox.y) * scale);
  crop.width = static_cast<int>(fw * scale);
  crop.height = static_cast<int>(fh * scale);

  if (captureOutputNow(target, &crop)) return;
  // No deferred path for this one. `pendingScreenshot` copies whatever the
  // next committed frame holds, and it has nowhere to carry a crop — a
  // whole screen where a window was asked for is the wrong answer, and
  // silently the wrong answer.
  wlr_log(WLR_ERROR, "screenshot: could not read the frame to crop");
}

bool Server::renderOutputPng(Output *output, std::vector<uint8_t> &png,
                             uint32_t &width, uint32_t &height,
                             const wlr_box *crop, int maxSide) {
  const int w = output->wlr->width;
  const int h = output->wlr->height;
  if (w <= 0 || h <= 0 || allocator == nullptr) return false;

  // Same format the output already presents. A format the allocator
  // cannot create, or the renderer cannot draw to, fails
  // `wlr_swapchain_create` / `build_state` and we fall back.
  const wlr_drm_format *fmt = nullptr;
  if (output->wlr->swapchain != nullptr) {
    fmt = &output->wlr->swapchain->format;
  } else {
    const wlr_drm_format_set *formats = wlr_output_get_primary_formats(
        output->wlr, allocator->buffer_caps);
    if (formats != nullptr) {
      fmt = wlr_drm_format_set_get(formats, DRM_FORMAT_XRGB8888);
      if (fmt == nullptr) {
        fmt = wlr_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
      }
      if (fmt == nullptr && formats->len > 0) fmt = &formats->formats[0];
    }
  }
  if (fmt == nullptr) return false;

  wlr_swapchain *chain = wlr_swapchain_create(allocator, w, h, fmt);
  if (chain == nullptr) return false;

  wlr_output_state state;
  wlr_output_state_init(&state);
  wlr_scene_output_state_options opts{};
  opts.swapchain = chain;
  const bool built =
      buildStateWithoutCursor(output->scene_output, &state, &opts);
  if (built) fenceCanvasReaders(output->scene_output, state);

  bool ok = false;
  if (built && state.buffer != nullptr) {
    ok = encodeBufferPng(state.buffer, renderer, png, width, height, crop,
                         maxSide);
  }
  wlr_output_state_finish(&state);
  wlr_swapchain_destroy(chain);
  // `build_state` rotates the damage ring against our capture buffers.
  // The next real frame must not think those were the last presented
  // ones, or it would skip redrawing everything that did not change.
  wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
  return ok && !png.empty();
}

bool Server::captureOutputNow(Output *output, const wlr_box *crop) {
  std::vector<uint8_t> png;
  uint32_t width = 0, height = 0;
  if (!renderOutputPng(output, png, width, height, crop)) return false;
  lava::Clipboard clipboard(display, seat);
  clipboard.setImagePng(png);
  wlr_log(WLR_INFO, "screenshot: %ux%u PNG (%zu bytes) copied to the clipboard",
          width, height, png.size());
  return true;
}

bool Server::schedulePortalCapture() {
  Output *target = outputForScreenshot();
  if (target == nullptr) return false;
  // Damage + a frame only. `on_commit` notices the portal via
  // `hasPending()`; do not raise `pendingScreenshot` or the full frame
  // is also published as the seat selection.
  wlr_damage_ring_add_whole(&target->scene_output->damage_ring);
  wlr_output_schedule_frame(target->wlr);
  return true;
}

bool Server::finishScreenshot(wlr_buffer *buffer) {
  std::vector<uint8_t> png;
  uint32_t width = 0, height = 0;
  if (!encodeBufferPng(buffer, renderer, png, width, height) || png.empty()) {
    wlr_log(WLR_ERROR, "screenshot: could not read the output buffer");
    return false;
  }
  lava::Clipboard clipboard(display, seat);
  clipboard.setImagePng(png);
  wlr_log(WLR_INFO, "screenshot: %ux%u PNG (%zu bytes) copied to the clipboard",
          width, height, png.size());
  return true;
}

// ─── Popups ────────────────────────────────────────────────────────────────
//
// Menus, dropdowns, tooltips, the whole of a browser's right-click. An
// `xdg_popup` is a surface with a *parent* and a positioner describing where
// it wants to sit relative to it, and until this existed the compositor
// ignored the signal entirely: nothing was ever put in the scene, so no
// application under it had a context menu at all. Not a broken menu — no menu.
//
// Almost all of the work is wlroots': `wlr_scene_xdg_surface_create` builds
// the subtree and keeps it positioned against the parent, which is why the
// parent's scene tree is stashed on `xdg_surface::data` when a toplevel is
// created. Two things are ours:
//
//   * the first configure, without which the popup never maps. wlroots
//     signals `initial_commit` and expects a `schedule_configure` back;
//   * unconstraining. A positioner is written in the client's coordinates and
//     assumes infinite room, so a menu opened near the bottom of the screen
//     runs off it unless the compositor says how much room there really is —
//     which only the compositor knows, since it owns the work area and the
//     window's position within it.
struct Popup {
  wlr_xdg_popup *wlr = nullptr;
  Server *server = nullptr;
  Listener<Popup> commit;
  Listener<Popup> destroy;

  Popup(Server *server, wlr_xdg_popup *popup) : wlr(popup), server(server) {
    commit.attach(&popup->base->surface->events.commit, this, on_commit);
    destroy.attach(&popup->events.destroy, this, on_destroy);
  }
  ~Popup() {
    commit.detach();
    destroy.detach();
  }

  static void on_commit(wl_listener *listener, void *);
  static void on_destroy(wl_listener *listener, void *) {
    delete owner_of<Popup>(listener);
  }
};

// ─── Toplevel ──────────────────────────────────────────────────────────────

Toplevel::Toplevel(Server *server, wlr_xdg_toplevel *toplevel)
    : server(server), xdg_toplevel(toplevel),
      // Into the current workspace's tree rather than the scene root, which is
      // all it takes for an ordinary Wayland window to hide and come back with
      // its workspace like a LavaUI one.
      scene_tree(wlr_scene_xdg_surface_create(server->workspaces.currentTree(),
                                              toplevel->base)) {
  workspace = server->workspaces.current;
  // The scene node points back here so `surface_at` can get from a hit node to
  // the window that owns it. wlroots walks up to the nearest node with data.
  //
  // As a `FramedWindow`, not as a `Toplevel`: an X11 window stores the same
  // pointer, and the reader has no way to tell the two apart afterwards. The
  // cast is what makes both ends agree on one type.
  scene_tree->node.data = static_cast<FramedWindow *>(this);
  toplevel->base->data = scene_tree;

  // Map/unmap belong to the surface, not the xdg role — they moved there when
  // wlroots unified the lifecycle across shells.
  wlr_surface *surface = toplevel->base->surface;
  map.attach(&surface->events.map, this, on_map);
  unmap.attach(&surface->events.unmap, this, on_unmap);
  commit.attach(&surface->events.commit, this, on_commit);
  destroy.attach(&toplevel->events.destroy, this, on_destroy);
  set_title.attach(&toplevel->events.set_title, this, on_set_title);
  set_app_id.attach(&toplevel->events.set_app_id, this, on_set_app_id);
  set_parent.attach(&toplevel->events.set_parent, this, on_set_parent);
  request_maximize.attach(&toplevel->events.request_maximize, this,
                          on_request_maximize);
  request_fullscreen.attach(&toplevel->events.request_fullscreen, this,
                            on_request_fullscreen);
  request_minimize.attach(&toplevel->events.request_minimize, this,
                          on_request_minimize);
  // How a client that draws its own title bar gets moved. There is no protocol
  // for advertising *where* the draggable part of a window is, and there does
  // not need to be: the client knows where its own header is, sees the press
  // land on it, and asks to be moved. GTK does exactly this, which is why its
  // windows drag under every other compositor and sat still under this one.
  request_move.attach(&toplevel->events.request_move, this, on_request_move);
  request_resize.attach(&toplevel->events.request_resize, this,
                        on_request_resize);
}

Toplevel::~Toplevel() {
  map.detach();
  unmap.detach();
  commit.detach();
  destroy.detach();
  set_title.detach();
  set_app_id.detach();
  set_parent.detach();
  request_maximize.detach();
  request_fullscreen.detach();
  request_minimize.detach();
  request_move.detach();
  request_resize.detach();
}

void Toplevel::geometry(uint32_t &width, uint32_t &height) const {
  const wlr_box &box = xdg_toplevel->base->geometry;
  width = box.width > 0 ? static_cast<uint32_t>(box.width) : 0;
  height = box.height > 0 ? static_cast<uint32_t>(box.height) : 0;
}

void Toplevel::on_map(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  Server *server = toplevel->server;
  toplevel->server->toplevels.push_front(toplevel);

  const char *title = toplevel->xdg_toplevel->title;
  const char *app_id = toplevel->xdg_toplevel->app_id;

  // A frame: a title bar, a position, a workspace. Until this existed every
  // Wayland window sat at the scene origin, on top of every other one.
  if (server->surfaces != nullptr) {
    uint32_t width = 0, height = 0;
    toplevel->geometry(width, height);
    const bool transient = toplevel->xdg_toplevel->parent != nullptr;
    const uint32_t parentId =
        xdgParentFrameId(toplevel->xdg_toplevel->parent);
    const uint32_t id = server->surfaces->adoptWindow(
        toplevel, title ? title : "", width, height, app_id ? app_id : "",
        server->serverDecorated(toplevel->xdg_toplevel), transient, parentId);
    if (ClientSurface *frame = server->surfaces->find(id)) {
      server->surfaces->raise(*frame);
      server->surfaces->setFocused(id);
      if (toplevel->xdg_toplevel->requested.fullscreen) {
        server->surfaces->setFullscreen(*frame, true);
      }
    }
  }
  server->focus(toplevel);
  // A Wayland window takes the keyboard through the seat, so no client
  // surface may be holding it as well.
  server->setFocusedSurface(0);
  // After focus: minimizing first would hand the keyboard back to a
  // window that just hid.
  if (toplevel->xdg_toplevel->requested.minimized &&
      toplevel->frameId != 0 && server->surfaces != nullptr) {
    if (ClientSurface *frame = server->surfaces->find(toplevel->frameId)) {
      server->minimizeSurface(*frame);
    }
  }
  if (toplevel->pendingActivate && toplevel->frameId != 0 &&
      server->surfaces != nullptr) {
    toplevel->pendingActivate = false;
    if (ClientSurface *frame = server->surfaces->find(toplevel->frameId)) {
      server->activateSurface(*frame, toplevel->pendingActivateGesture);
    }
  }

  wlr_log(WLR_INFO, "toplevel mapped: app_id=%s title=%s",
          app_id ? app_id : "(none)", title ? title : "(none)");
}

void Toplevel::on_unmap(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  wlr_log(WLR_INFO, "toplevel unmapped");
  toplevel->server->toplevels.remove(toplevel);
  // The frame goes with it, or an unmapped window leaves a title bar floating
  // over the desktop with nothing underneath.
  if (toplevel->frameId != 0 && toplevel->server->surfaces != nullptr) {
    toplevel->server->surfaces->destroySurface(toplevel->frameId);
  }
  // Whatever is under the cursor now is a different surface, and nothing else
  // will tell the seat so — an unmap is not a pointer event.
  toplevel->server->update_pointer_focus(0);
}

void SurfaceWatch::on_commit(wl_listener *listener, void *) {
  auto *watch = owner_of<SurfaceWatch>(listener);
  watch->keepAcquireFence();
  const bool newBuffer =
      (watch->surface->current.committed & WLR_SURFACE_STATE_BUFFER) != 0;
  lava::GameProbe::applied(watch->surface, newBuffer);
  if (newBuffer) watch->timeGpu();
  // Only new pixels count. Clients commit for plenty of other reasons — a
  // frame callback, an opaque region, a subsurface moved a pixel — and none of
  // those change what a plate underneath would capture.
  if ((watch->surface->current.committed & WLR_SURFACE_STATE_BUFFER) == 0) {
    return;
  }
  if (watch->server->surfaces == nullptr) return;
  watch->server->surfaces->noteClientContent(
      wlr_surface_get_root_surface(watch->surface));
}

void Toplevel::on_commit(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  // The first commit is the client asking "how big should I be?". Answering 0x0
  // means "you decide", which is the honest answer until there is a layout
  // policy. Skipping the reply entirely leaves the client waiting forever.
  if (toplevel->xdg_toplevel->base->initial_commit) {
    // Advertise the states this compositor actually implements, or a
    // well-behaved client will not offer fullscreen in its own menu.
    // Only clients that bound xdg-shell v5 understand the event.
    if (wl_resource_get_version(toplevel->xdg_toplevel->resource) >=
        XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
      wlr_xdg_toplevel_set_wm_capabilities(
          toplevel->xdg_toplevel,
          WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
              WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN |
              WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE);
    }
    uint32_t width = 0, height = 0;
    const bool fullscreen = toplevel->xdg_toplevel->requested.fullscreen;
    bool maximized = false;
    if (fullscreen && toplevel->server->surfaces != nullptr) {
      toplevel->server->surfaces->outputSize(width, height);
    } else if (toplevel->server->surfaces != nullptr) {
      const char *app_id = toplevel->xdg_toplevel->app_id;
      const bool transient = toplevel->xdg_toplevel->parent != nullptr;
      toplevel->server->surfaces->hintToplevelConfigure(
          app_id ? app_id : "", width, height, maximized, transient);
      LAVA_PROBE("configure: app_id=%s title=%s transient=%d -> %ux%u "
                 "maximized=%d",
                 app_id ? app_id : "(none)",
                 toplevel->xdg_toplevel->title ? toplevel->xdg_toplevel->title
                                               : "(none)",
                 transient ? 1 : 0, width, height, maximized ? 1 : 0);
    }
    wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel,
                              static_cast<int32_t>(width),
                              static_cast<int32_t>(height));
    if (fullscreen) {
      wlr_xdg_toplevel_set_fullscreen(toplevel->xdg_toplevel, true);
    } else if (maximized) {
      wlr_xdg_toplevel_set_maximized(toplevel->xdg_toplevel, true);
    }
    return;
  }
  // Whatever size the client settled at is the size the frame is, whether or
  // not it is the size we asked for — a terminal snaps to whole character
  // cells and will not honour an arbitrary drag exactly.
  if (toplevel->frameId == 0 || toplevel->server->surfaces == nullptr) return;
  if (ClientSurface *frame =
          toplevel->server->surfaces->find(toplevel->frameId)) {
    uint32_t width = 0, height = 0;
    toplevel->geometry(width, height);
    if (width > 0 && height > 0) {
      toplevel->server->surfaces->toplevelResized(*frame, width, height);
    }
  }
}

void Toplevel::on_set_title(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  if (toplevel->frameId == 0 || toplevel->server->surfaces == nullptr) return;
  if (ClientSurface *frame =
          toplevel->server->surfaces->find(toplevel->frameId)) {
    const char *title = toplevel->xdg_toplevel->title;
    toplevel->server->surfaces->setTitle(*frame, title ? title : "Untitled");
  }
}

void Toplevel::on_set_app_id(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  if (toplevel->frameId == 0 || toplevel->server->surfaces == nullptr) return;
  if (ClientSurface *frame =
          toplevel->server->surfaces->find(toplevel->frameId)) {
    const char *app_id = toplevel->xdg_toplevel->app_id;
    // Late: some toolkits name themselves after the first commit. The
    // window is already placed; this only corrects the identity the
    // next close will remember under.
    frame->appId = app_id ? app_id : "";
    toplevel->server->surfaces->claimPlacement(*frame);
    toplevel->server->surfaces->announceWindows();
  }
}

void Toplevel::on_set_parent(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  wlr_xdg_toplevel *parent = toplevel->xdg_toplevel->parent;
  LAVA_PROBE("set_parent: frame=%u parent=%s initialized=%d app_id=%s "
             "title=%s",
             toplevel->frameId, parent != nullptr ? "yes" : "nil",
             toplevel->xdg_toplevel->base->initialized ? 1 : 0,
             toplevel->xdg_toplevel->app_id ? toplevel->xdg_toplevel->app_id
                                            : "(none)",
             toplevel->xdg_toplevel->title ? toplevel->xdg_toplevel->title
                                           : "(none)");
  // Before map we have no frame yet. The first configure and
  // `adoptWindow` both re-read `parent`, so marking here is only
  // needed once the window is already placed — otherwise a late
  // set_parent would let the dialog overwrite the parent's slot.
  if (toplevel->frameId == 0 || toplevel->server->surfaces == nullptr) {
    // Already configured at the saved size before the parent arrived:
    // take the hint back so the client can pick a dialog-sized buffer.
    // `initialized` is the whole question — it is what says a configure
    // has gone out. `initial_commit` is true only for the length of the
    // first commit, and this is not that.
    if (parent != nullptr && toplevel->xdg_toplevel->base->initialized) {
      wlr_xdg_toplevel_set_size(toplevel->xdg_toplevel, 0, 0);
      wlr_xdg_toplevel_set_maximized(toplevel->xdg_toplevel, false);
    }
    return;
  }
  // A parent can be taken away as well as given: `set_parent(nil)` makes
  // this an ordinary window of its application again.
  if (ClientSurface *frame =
          toplevel->server->surfaces->find(toplevel->frameId)) {
    toplevel->server->surfaces->setTransient(*frame, parent != nullptr,
                                             xdgParentFrameId(parent));
  }
}

void Toplevel::on_destroy(wl_listener *listener, void *) {
  delete owner_of<Toplevel>(listener);
}

void Toplevel::on_request_maximize(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  if (toplevel->frameId != 0 && toplevel->server->surfaces != nullptr) {
    if (ClientSurface *frame =
            toplevel->server->surfaces->find(toplevel->frameId)) {
      // The same maximize the title bar button does, so a window maximized
      // from its own menu and one maximized from its frame end up in the same
      // state — including remembering where to restore to.
      //
      // What the client asked for, never a toggle. `set_maximized` and
      // `unset_maximized` are two requests that name a state, and a client
      // is free to send the one it is already in: a browser leaving
      // fullscreen re-asserts "maximized" to put its window back, and a
      // toggle turned that into un-maximizing a window that was maximized
      // when fullscreen began.
      toplevel->server->surfaces->setMaximized(
          *frame, toplevel->xdg_toplevel->requested.maximized);
      wlr_xdg_toplevel_set_maximized(toplevel->xdg_toplevel, frame->maximized);
    }
  }
  // The protocol requires a configure in reply to the request whether or not
  // anything changed. Silence is a protocol error.
  if (toplevel->xdg_toplevel->base->initialized) {
    wlr_xdg_surface_schedule_configure(toplevel->xdg_toplevel->base);
  }
}

void Toplevel::on_request_fullscreen(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  const bool want = toplevel->xdg_toplevel->requested.fullscreen;
  // Before the first commit the surface cannot be configured. wlroots
  // keeps `requested.fullscreen` and initial_commit / map apply it.
  // `set_fullscreen` would schedule a configure and assert.
  if (!toplevel->xdg_toplevel->base->initialized) return;
  if (toplevel->frameId != 0 && toplevel->server->surfaces != nullptr) {
    if (ClientSurface *frame =
            toplevel->server->surfaces->find(toplevel->frameId)) {
      toplevel->server->surfaces->setFullscreen(*frame, want);
    }
  } else {
    wlr_xdg_toplevel_set_fullscreen(toplevel->xdg_toplevel, want);
  }
  // The protocol requires a configure in reply whether or not anything
  // changed. `set_fullscreen` schedules one; this covers the no-op path.
  wlr_xdg_surface_schedule_configure(toplevel->xdg_toplevel->base);
}

/// xdg_toplevel.set_minimized. No configure is owed — the protocol has
/// no minimized state for the client to ack — so this is just "hide it".
void Toplevel::on_request_minimize(wl_listener *listener, void *) {
  auto *toplevel = owner_of<Toplevel>(listener);
  if (toplevel->frameId == 0 || toplevel->server->surfaces == nullptr) return;
  if (ClientSurface *frame =
          toplevel->server->surfaces->find(toplevel->frameId)) {
    toplevel->server->minimizeSurface(*frame);
  }
}

/// "The user is dragging my title bar; please move me."
///
/// The serial is checked because this request is a client asking to take the
/// pointer, and one that has not just been given a press has no business
/// asking. Without the check a background window could glue itself to the
/// cursor at any moment.
void Toplevel::on_request_move(wl_listener *listener, void *data) {
  auto *toplevel = owner_of<Toplevel>(listener);
  auto *event = static_cast<wlr_xdg_toplevel_move_event *>(data);
  Server *server = toplevel->server;
  if (server->surfaces == nullptr || toplevel->frameId == 0) return;
  if (!wlr_seat_validate_pointer_grab_serial(
          server->seat, toplevel->xdg_toplevel->base->surface, event->serial)) {
    return;
  }
  if (ClientSurface *frame = server->surfaces->find(toplevel->frameId)) {
    // Maximized: wait for a real drag. A click on the tab strip is a
    // move request and must not restore the window by itself.
    if (frame->maximized || frame->fullscreen) {
      server->armInteractiveMove(*frame, true);
    } else {
      server->beginInteractiveMove(*frame, true);
    }
  }
}

/// The same, for the resize handles a client-drawn frame has around its edge.
void Toplevel::on_request_resize(wl_listener *listener, void *data) {
  auto *toplevel = owner_of<Toplevel>(listener);
  auto *event = static_cast<wlr_xdg_toplevel_resize_event *>(data);
  Server *server = toplevel->server;
  if (server->surfaces == nullptr || toplevel->frameId == 0) return;
  if (!wlr_seat_validate_pointer_grab_serial(
          server->seat, toplevel->xdg_toplevel->base->surface, event->serial)) {
    return;
  }
  if (ClientSurface *frame = server->surfaces->find(toplevel->frameId)) {
    server->beginInteractiveResize(*frame, fromWlrEdges(event->edges), true);
  }
}

// ─── Keyboard ──────────────────────────────────────────────────────────────

Keyboard::Keyboard(Server *server, wlr_input_device *device)
    : server(server), wlr(wlr_keyboard_from_input_device(device)) {
  // Every client is sent this keymap and interprets keycodes with it, so the
  // compositor's idea of the layout is the only one that exists.
  applyKeymap(server->config.keyboard);

  modifiers.attach(&wlr->events.modifiers, this, on_modifiers);
  key.attach(&wlr->events.key, this, on_key);
  destroy.attach(&device->events.destroy, this, on_destroy);

  server->keyboards.push_back(this);
  wlr_seat_set_keyboard(server->seat, wlr);
}

void Keyboard::applyKeymap(const lava::KeyboardConfig &config) {
  // Empty strings mean "xkb's default", which is what nullptr fields ask for.
  xkb_rule_names names{};
  auto or_null = [](const std::string &s) {
    return s.empty() ? nullptr : s.c_str();
  };
  names.rules = or_null(config.rules);
  names.model = or_null(config.model);
  names.layout = or_null(config.layout);
  names.variant = or_null(config.variant);
  names.options = or_null(config.options);

  xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  xkb_keymap *keymap =
      xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (keymap == nullptr) {
    // A layout name with a typo in it compiles to nothing, and a keyboard with
    // no keymap delivers no keys at all — including the one that would let
    // anybody fix the config.
    wlr_log(WLR_ERROR, "keyboard: layout '%s' did not compile, keeping default",
            config.layout.c_str());
    keymap = xkb_keymap_new_from_names(context, nullptr,
                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
  }
  if (keymap != nullptr) {
    const xkb_layout_index_t groups = xkb_keymap_num_layouts(keymap);
    if (groups < 2 && config.options.find("grp:") != std::string::npos) {
      wlr_log(WLR_ERROR,
              "keyboard: %s is set but the keymap has only %u layout(s) — "
              "use a comma-separated list such as us,ru",
              config.options.c_str(), groups);
    }
    wlr_keyboard_set_keymap(wlr, keymap);
    // A new keymap is a new xkb state with every lock off, and Num Lock off
    // makes the keypad a set of arrows — so a password typed there types
    // nothing at all, while its Enter still submits. On, unless the config
    // says otherwise. A nested session's host overrides this with its own.
    if (config.numlock) {
      const xkb_mod_index_t num =
          xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_NUM);
      if (num != XKB_MOD_INVALID) {
        wlr_keyboard_modifiers mods = wlr->modifiers;
        mods.locked |= 1u << num;
        wlr_keyboard_notify_modifiers(wlr, mods.depressed, mods.latched,
                                      mods.locked, mods.group);
      }
    }
    xkb_keymap_unref(keymap);
  }
  xkb_context_unref(context);
  wlr_keyboard_set_repeat_info(wlr, config.repeatRate, config.repeatDelay);
}

Keyboard::~Keyboard() {
  server->keyboards.remove(this);
  modifiers.detach();
  key.detach();
  destroy.detach();
}

void Keyboard::on_modifiers(wl_listener *listener, void *) {
  auto *keyboard = owner_of<Keyboard>(listener);
  // The lock screen reads modifiers from the key events themselves; a Wayland
  // client must not even learn Shift went down.
  if (keyboard->server->locked) return;
  // An input method holding the keyboard needs the modifiers too, or it
  // cannot tell Shift+2 from 2 and its own shortcuts stop working.
  if (auto *grab = keyboard->server->inputMethod.grab) {
    wlr_input_method_keyboard_grab_v2_set_keyboard(grab, keyboard->wlr);
    wlr_input_method_keyboard_grab_v2_send_modifiers(grab,
                                                     &keyboard->wlr->modifiers);
    return;
  }
  wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr);
  wlr_seat_keyboard_notify_modifiers(keyboard->server->seat,
                                     &keyboard->wlr->modifiers);
}

/// One Unicode scalar as UTF-8.
///
/// The engine takes committed text as a string because a character is not a
/// key: what the layout produced needs no interpreting, and a codepoint above
/// the BMP is not one `char` anywhere.
std::string utf8_of(uint32_t cp) {
  std::string out;
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xc0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3f));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xe0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
    out += static_cast<char>(0x80 | (cp & 0x3f));
  } else {
    out += static_cast<char>(0xf0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
    out += static_cast<char>(0x80 | (cp & 0x3f));
  }
  return out;
}

/// xkb keysym → the GLFW key code canvas' `Key` events are numbered in.
///
/// Only the keys that mean something structurally: everything a client can
/// act on without knowing the layout. Printable characters deliberately do
/// not appear — they arrive as `Text`, which is the event that knows what the
/// layout actually produced.
int glfw_key(xkb_keysym_t sym) {
  switch (sym) {
    case XKB_KEY_Escape: return 256;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 257;
    case XKB_KEY_Tab:
    case XKB_KEY_ISO_Left_Tab: return 258;
    case XKB_KEY_BackSpace: return 259;
    case XKB_KEY_Insert: return 260;
    case XKB_KEY_Delete: return 261;
    case XKB_KEY_Right: return 262;
    case XKB_KEY_Left: return 263;
    case XKB_KEY_Down: return 264;
    case XKB_KEY_Up: return 265;
    case XKB_KEY_Page_Up: return 266;
    case XKB_KEY_Page_Down: return 267;
    case XKB_KEY_Home: return 268;
    case XKB_KEY_End: return 269;
    default: break;
  }
  // Letters and digits keep their ASCII value in GLFW, upper-cased.
  if (sym >= XKB_KEY_a && sym <= XKB_KEY_z) {
    return static_cast<int>(sym - XKB_KEY_a) + 'A';
  }
  if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z) return static_cast<int>(sym);
  if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9) return static_cast<int>(sym);
  // Punctuation. GLFW names the physical key, and on a US layout its code is
  // the unshifted character's ASCII; XKB names the symbol, which with Shift
  // held is the shifted one — so `~` must come back as the grave key, or
  // Ctrl+Shift+` is key 0. Without any of this every punctuation key reached
  // a client as 0: no Ctrl+` for a terminal panel, no Ctrl+= / Ctrl+- zoom.
  switch (sym) {
    case XKB_KEY_space: return 32;
    case XKB_KEY_apostrophe: case XKB_KEY_quotedbl: return 39;
    case XKB_KEY_comma: case XKB_KEY_less: return 44;
    case XKB_KEY_minus: case XKB_KEY_underscore: return 45;
    case XKB_KEY_period: case XKB_KEY_greater: return 46;
    case XKB_KEY_slash: case XKB_KEY_question: return 47;
    case XKB_KEY_semicolon: case XKB_KEY_colon: return 59;
    case XKB_KEY_equal: case XKB_KEY_plus: return 61;
    case XKB_KEY_bracketleft: case XKB_KEY_braceleft: return 91;
    case XKB_KEY_backslash: case XKB_KEY_bar: return 92;
    case XKB_KEY_bracketright: case XKB_KEY_braceright: return 93;
    case XKB_KEY_grave: case XKB_KEY_asciitilde: return 96;
    default: break;
  }
  // F1–F12 are GLFW 290–301, and contiguous in both. F2 renames in a file
  // manager; without these every function key reached a client as key 0.
  if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) {
    return 290 + static_cast<int>(sym - XKB_KEY_F1);
  }
  // Modifiers: the app switcher commits on Control/Alt/Super release, and
  // without these the release arrives as key 0.
  switch (sym) {
    case XKB_KEY_Shift_L: return 340;
    case XKB_KEY_Control_L: return 341;
    case XKB_KEY_Alt_L:
    case XKB_KEY_Meta_L: return 342;
    case XKB_KEY_Super_L: return 343;
    case XKB_KEY_Shift_R: return 344;
    case XKB_KEY_Control_R: return 345;
    case XKB_KEY_Alt_R:
    case XKB_KEY_Meta_R: return 346;
    case XKB_KEY_Super_R: return 347;
    default: break;
  }
  return 0;
}

/// wlroots modifier mask → GLFW's, which is what canvas' events carry.
uint32_t glfw_mods(uint32_t modifiers) {
  uint32_t out = 0;
  if (modifiers & WLR_MODIFIER_SHIFT) out |= 1u;
  if (modifiers & WLR_MODIFIER_CTRL) out |= 2u;
  if (modifiers & WLR_MODIFIER_ALT) out |= 4u;
  if (modifiers & WLR_MODIFIER_LOGO) out |= 8u;
  return out;
}

/// The modifiers held on the seat's keyboard right now, GLFW-style, for a
/// pointer button. A click is only a Ctrl+click if the client is told so:
/// a Lava window gets its keys and its buttons as separate events, and the
/// button's own event is the one a view reads its modifiers from.
int32_t pointer_mods(wlr_seat *seat) {
  wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
  if (!keyboard) return 0;
  return static_cast<int32_t>(glfw_mods(wlr_keyboard_get_modifiers(keyboard)));
}

/// Starts a program without blocking the Wayland event loop.
///
/// The child inherits WAYLAND_DISPLAY and DISPLAY from the compositor. The
/// former lets native clients connect directly; the latter lets X11 clients
/// start Xwayland lazily. Programs launched from either inherit the same
/// environment and therefore open here rather than in a session outside it.
void launch_program(const char *program, char *const argv[],
                    char *const envp[] = environ) {
  pid_t pid = -1;
  // Home cwd so terminals and apps do not open in the canvas assets tree
  // the compositor itself chdirs into for shader loads (see spawnAtHome).
  const int error =
      lava::ShellSupervisor::spawnAtHome(&pid, program, argv, envp);
  if (error != 0) {
    wlr_log(WLR_ERROR, "launcher: could not start %s: %s", program,
            std::strerror(error));
    return;
  }

  wlr_log(WLR_INFO, "launcher: started %s (pid %d)", program,
          static_cast<int>(pid));
  // A launcher may stay open for an arbitrary time. Waiting on a detached
  // thread keeps zombies out without ever parking the compositor's loop.
  std::thread([pid] {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  }).detach();
}

/// Runs the user's autostart script, if they have written one.
///
/// `/bin/sh` rather than the file's own shebang, executable bit or not: this
/// is documented as a shell script and reading it as one means a user who
/// forgot `chmod +x` gets their applets rather than a silent nothing.
///
/// Fire and forget. `ShellSupervisor` watches the panel and the dock because
/// a desktop without them is broken; nothing here is that, and an applet that
/// exits was either told to or is not installed, neither of which is improved
/// by starting it again every ten seconds.
void run_autostart() {
  const std::string path = lava::Config::autostartPath();
  if (::access(path.c_str(), R_OK) != 0) {
    wlr_log(WLR_INFO, "autostart: nothing at '%s'", path.c_str());
    return;
  }
  std::string shell = "/bin/sh";
  std::string script = path;
  char *argv[] = {shell.data(), script.data(), nullptr};
  wlr_log(WLR_INFO, "autostart: running '%s'", path.c_str());
  launch_program(shell.c_str(), argv);
}

/// The desktop's own interactive capture.
///
/// Found the way the panel and the dock are rather than on `PATH`: it is a
/// LavaUI client that ships with this compositor, and a `PATH` lookup would
/// find whichever copy a distribution installed instead.
///
/// This was Flameshot, which still works — it asks xdg-desktop-portal, which
/// this compositor answers (see `ScreenshotPortal`), and nothing about that
/// path has been removed. What changed is which one the key opens.
void launch_shot() {
  const std::string path = lava::ShellSupervisor::programPath("LavaShot");
  std::string program = path;
  char *argv[] = {program.data(), nullptr};
  launch_program(program.c_str(), argv);
}

/// The application launcher, which is a LavaUI client rather than a program on
/// PATH — so it is found the way the panel and the dock are.
void launch_launcher() {
  const std::string path = lava::ShellSupervisor::programPath("LavaLauncher");
  std::string program = path;
  char *argv[] = {program.data(), nullptr};
  launch_program(program.c_str(), argv);
}

/// File search over lava-index. A LavaUI client like the launcher, found the
/// same way.
void launch_find() {
  const std::string path = lava::ShellSupervisor::programPath("LavaFind");
  std::string program = path;
  char *argv[] = {program.data(), nullptr};
  launch_program(program.c_str(), argv);
}

/// Settings: brought forward if it is already open — one settings window is
/// the only sensible number — and started otherwise.
void open_settings(Server *server) {
  if (server->surfaces != nullptr && server->surfaces->bringAppHere("LavaSettings")) return;
  const std::string path = lava::ShellSupervisor::programPath("LavaSettings");
  std::string program = path;
  char *argv[] = {program.data(), nullptr};
  launch_program(program.c_str(), argv);
}

/// The 3D app switcher. Spawned per invocation like the launcher: a LavaUI
/// client is on screen in ~200 ms, and holding one resident for the time
/// nobody is switching would be an arena and a surface for nothing.
///
/// `backwards` is the first chord being Shift+Tab — the overlay then lands
/// on the last window rather than the next one.
void launch_switcher(bool backwards) {
  if (g_switcherPid > 0) return;
  const std::string path = lava::ShellSupervisor::programPath("LavaSwitcher");
  std::string program = path;
  char back[] = "--back";
  char *argvForward[] = {program.data(), nullptr};
  char *argvBack[] = {program.data(), back, nullptr};
  char **argv = backwards ? argvBack : argvForward;

  pid_t pid = -1;
  const int error =
      lava::ShellSupervisor::spawnAtHome(&pid, program.c_str(), argv, environ);
  if (error != 0) {
    wlr_log(WLR_ERROR, "switcher: could not start %s: %s", program.c_str(),
            std::strerror(error));
    return;
  }
  g_switcherPid = pid;
  wlr_log(WLR_INFO, "switcher: started %s (pid %d)%s", program.c_str(),
          static_cast<int>(pid), backwards ? " --back" : "");
  std::thread([pid] {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    pid_t expected = pid;
    g_switcherPid.compare_exchange_strong(expected, -1);
  }).detach();
}

bool switcherHasKeyboard(Server *server) {
  if (server->surfaces == nullptr) return false;
  ClientSurface *surface = server->surfaces->find(server->focusedSurface());
  return surface != nullptr && surface->appId == kSwitcherAppId;
}

/// The desktop's settings application, found the way the panel is. Not
/// supervised: it is something the user opened, and one that exits was closed.
void launch_settings() {
  const std::string path = lava::ShellSupervisor::programPath("LavaSettings");
  std::string program = path;
  char *argv[] = {program.data(), nullptr};
  launch_program(program.c_str(), argv);
}

/// LavaTerm — the desktop's own terminal. Found the same way the panel is, so
/// a tree build and an installed package both work without a PATH entry.
void launch_terminal() {
  const std::string path = lava::ShellSupervisor::programPath("LavaTerm");
  std::string program = path;
  char *argv[] = {program.data(), nullptr};
  launch_program(program.c_str(), argv);
}

std::string normalize_mod_key(const std::string &value) {
  std::string lower = value;
  for (char &c : lower)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (lower == "super" || lower == "logo" || lower == "win" ||
      lower == "meta" || lower == "mod4") {
    return "super";
  }
  return "alt";
}

uint32_t shortcut_mod_mask(const lava::KeyboardConfig &keyboard, bool nested) {
  // Super on the host and Super in here would both fire on one chord, and the
  // host wins. Alt is free.
  if (nested) return WLR_MODIFIER_ALT;
  return keyboard.modKey == "super" ? WLR_MODIFIER_LOGO : WLR_MODIFIER_ALT;
}

/// What a binding does.
enum class BindingAction : uint8_t {
  Quit,
  AppLauncher,
  FileSearch,
  Settings,
  AppSwitcher,
  AppSwitcherBack,
  StackCycle,
  StackCycleBack,
  WindowCycle,
  WindowCycleBack,
  Terminal,
  Close,
  MinimizeAll,
  RestoreAll,
  ShowDesktop,
  CaptureRegion,
  Fullscreen,
  WorkspaceSwitch,
  WorkspaceMove,
  SwitchVt,
  Screenshot,
  Lock,
};

/// One shortcut: which keys reach it, and what to call it.
///
/// The primary modifier (Alt or Super, from config) is implicit when
/// `needMod` is set — and `shift`/`ctrl` are matched exactly. Exactly,
/// because these are distinct bindings and not a loose prefix: Mod+Shift+1
/// sends a window where Mod+1 follows it, and Mod+Shift+Return is
/// deliberately nothing rather than a sloppy second spelling of "open a
/// terminal".
///
/// `needMod` is false for chords that must work without the desktop mod.
/// Alt+Tab is the case: the switcher is the Windows chord even when the
/// desktop key is Super, and requiring Mod as well would make it Super+Alt+Tab.
struct BindingSpec {
  BindingAction action;
  /// The keysym range this covers, inclusive; `last == first` for one key.
  xkb_keysym_t first;
  xkb_keysym_t last;
  bool shift;
  bool ctrl;
  bool needMod;
  /// Shown, never parsed — the key as a person would write it.
  const char *key;
  /// Stable id for a settings app to key off, in case the wording changes.
  const char *id;
  const char *description;
  /// Literal Alt, not the desktop mod. Trailing so the table rows that
  /// do not care can omit it.
  bool alt = false;
};

/// The compositor's shortcuts, as one table.
///
/// One table rather than a chain of ifs, because this list is now something
/// the desktop *shows*: `ListKeyBindings` hands it to a settings app, and a
/// list maintained separately from the code that dispatches would be wrong
/// within one release. Both come from here, so a listed binding is one that
/// works and a working binding is one that is listed.
constexpr BindingSpec kBindings[] = {
    // Shift and a key nothing else in the table uses: Mod+Escape sat one
    // slipped finger from ending the session, next to the Escape every
    // dialog wants and under the same hand as the desktop mod.
    {BindingAction::Quit, XKB_KEY_BackSpace, XKB_KEY_BackSpace, true, false,
     true, "Backspace", "session.quit", "Ends the session"},
    {BindingAction::AppLauncher, XKB_KEY_p, XKB_KEY_p, false, false, true, "P",
     "launcher.open", "Opens the application launcher"},
    // Space because it is the chord file search has on every other desktop
    // that has one, and nothing here used it. Not F: that is fullscreen.
    {BindingAction::FileSearch, XKB_KEY_space, XKB_KEY_space, false, false,
     true, "Space", "files.find", "Searches files by name"},
    // Plain S; Mod+Shift+S is the region capture below.
    {BindingAction::Settings, XKB_KEY_s, XKB_KEY_s, false, false, true, "S",
     "settings.open", "Opens Settings, or brings it forward"},
    {BindingAction::AppSwitcher, XKB_KEY_Tab, XKB_KEY_Tab, false, true, false,
     "Tab", "window.switch", "Cycles open windows"},
    {BindingAction::AppSwitcherBack, XKB_KEY_Tab, XKB_KEY_Tab, true, true, false,
     "Tab", "window.switch-back", "Cycles open windows backwards"},
    {BindingAction::AppSwitcher, XKB_KEY_Tab, XKB_KEY_Tab, false, false, false,
     "Tab", "window.switch-alt", "Cycles open windows", true},
    {BindingAction::AppSwitcherBack, XKB_KEY_Tab, XKB_KEY_Tab, true, false, false,
     "Tab", "window.switch-alt-back", "Cycles open windows backwards", true},
    // The two cycles that show no overlay: Mod+Tab walks the focused
    // application's own windows, Mod+Left/Right walks the workspace. Both
    // switch on the press rather than opening the switcher and waiting for
    // the modifier to come up — the switcher is for looking at what you
    // have, and these are for the window you already know is next to you.
    //
    // Mod+Tab is free because the switcher answers to Ctrl+Tab and Alt+Tab,
    // neither of which is the desktop mod by default. A session configured
    // with Alt *as* the mod gets the switcher on that chord instead: the row
    // above matches first, and one overlay is a better answer to an ambiguous
    // Alt+Tab than a silent instant switch.
    {BindingAction::StackCycle, XKB_KEY_Tab, XKB_KEY_Tab, false, false, true,
     "Tab", "window.cycle-stack",
     "Moves to this application's next window"},
    {BindingAction::StackCycleBack, XKB_KEY_Tab, XKB_KEY_Tab, true, false, true,
     "Tab", "window.cycle-stack-back",
     "Moves to this application's previous window"},
    {BindingAction::WindowCycle, XKB_KEY_Right, XKB_KEY_Right, false, false,
     true, "Right", "window.cycle",
     "Moves to the next window on this workspace"},
    {BindingAction::WindowCycleBack, XKB_KEY_Left, XKB_KEY_Left, false, false,
     true, "Left", "window.cycle-back",
     "Moves to the previous window on this workspace"},
    {BindingAction::Terminal, XKB_KEY_Return, XKB_KEY_Return, false, false, true,
     "Return", "terminal.open", "Opens LavaTerm"},
    {BindingAction::Close, XKB_KEY_q, XKB_KEY_q, false, false, true, "Q",
     "window.close", "Closes the focused window"},
    {BindingAction::MinimizeAll, XKB_KEY_m, XKB_KEY_m, false, false, true, "M",
     "window.minimize-all", "Hides every window on this workspace"},
    {BindingAction::RestoreAll, XKB_KEY_m, XKB_KEY_m, true, false, true, "M",
     "window.restore", "Brings back every window this workspace has hidden"},
    {BindingAction::ShowDesktop, XKB_KEY_d, XKB_KEY_d, false, false, true, "D",
     "window.desktop", "Hides every window, or brings them back"},
    {BindingAction::CaptureRegion, XKB_KEY_s, XKB_KEY_s, true, false, true,
     "S", "screen.capture-region",
     "Opens LavaShot to capture and annotate a region"},
    {BindingAction::Fullscreen, XKB_KEY_f, XKB_KEY_f, false, false, true, "F",
     "window.fullscreen", "Toggles fullscreen on the focused window"},
    {BindingAction::WorkspaceSwitch, XKB_KEY_1, XKB_KEY_9, false, false, true,
     "1 … 9", "workspace.switch", "Shows that workspace"},
    {BindingAction::WorkspaceMove, XKB_KEY_1, XKB_KEY_9, true, false, true,
     "1 … 9", "workspace.move", "Sends the focused window to that workspace"},
    {BindingAction::Lock, XKB_KEY_l, XKB_KEY_l, false, false, true, "L",
     "session.lock", "Locks the session"},
    {BindingAction::SwitchVt, XKB_KEY_F1, XKB_KEY_F10, false, true, true,
     "F1 … F10", "session.vt", "Switches to that virtual terminal"},
    {BindingAction::Screenshot, XKB_KEY_Print, XKB_KEY_Print, false, false,
     false, "Print", "screen.capture",
     "Copies a screenshot of the screen to the clipboard"},
    {BindingAction::Screenshot, XKB_KEY_Print, XKB_KEY_Print, false, false,
     false, "Print", "screen.capture-window",
     "Copies the focused window to the clipboard", true},
};

/// The modifiers as a person reads them. The primary mod is whatever the
/// desktop is configured to use.
std::string binding_modifiers(const BindingSpec &spec, const char *modName) {
  std::string out;
  if (spec.needMod) out = modName != nullptr ? modName : "Alt";
  if (spec.alt) {
    if (!out.empty()) out += "+";
    out += "Alt";
  }
  if (spec.ctrl) {
    if (!out.empty()) out += "+";
    out += "Ctrl";
  }
  if (spec.shift) {
    if (!out.empty()) out += "+";
    out += "Shift";
  }
  return out.empty() ? "None" : out;
}

/// Every layout and variant this machine's xkb knows about.
///
/// From libxkbregistry rather than by reading `evdev.lst` ourselves, because
/// where those rules live is xkb's business: a machine that keeps them
/// somewhere else is a machine a hand-rolled parser silently finds nothing on,
/// and "no layouts" looks exactly like "no layouts installed".
///
/// Flattened on the way out — a variant is an entry with the same `code` and a
/// non-empty `variant` — so the wire stays a list and the picker groups it in
/// one pass. See `KeyboardLayout` in the IDL.
void collect_keyboard_layouts(
    std::vector<lava::CompositorHost::LayoutEntry> &out) {
  rxkb_context *registry = rxkb_context_new(RXKB_CONTEXT_NO_FLAGS);
  if (registry == nullptr) {
    wlr_log(WLR_ERROR, "keyboard: cannot open the xkb registry");
    return;
  }
  if (!rxkb_context_parse_default_ruleset(registry)) {
    wlr_log(WLR_ERROR, "keyboard: cannot read the xkb rules");
    rxkb_context_unref(registry);
    return;
  }

  for (rxkb_layout *layout = rxkb_layout_first(registry); layout != nullptr;
       layout = rxkb_layout_next(layout)) {
    lava::CompositorHost::LayoutEntry entry;
    const char *code = rxkb_layout_get_name(layout);
    if (code == nullptr) continue;
    entry.code = code;
    if (const char *variant = rxkb_layout_get_variant(layout)) {
      entry.variant = variant;
    }
    const char *description = rxkb_layout_get_description(layout);
    entry.description = description != nullptr ? description : entry.code;
    out.push_back(std::move(entry));
  }

  rxkb_context_unref(registry);
}

/// The window the title-bar buttons and Mod+F act on: decoration focus,
/// not the Lava keyboard target. A Wayland or X11 window has
/// `focusedSurface() == 0` and is still the one on screen.
ClientSurface *focusedWindow(Server *server) {
  if (server->surfaces == nullptr) return nullptr;
  ClientSurface *focused =
      server->surfaces->find(server->surfaces->focusedId());
  if (focused == nullptr || focused->panel) {
    if (FramedWindow *window =
            server->frontToplevel(server->workspaces.current)) {
      focused = server->surfaces->find(window->frameId);
    }
  }
  if (focused == nullptr || focused->panel) return nullptr;
  return focused;
}

void collect_key_bindings(std::vector<lava::CompositorHost::BindingEntry> &out,
                          const char *modName) {
  out.clear();
  out.reserve(std::size(kBindings));
  for (const BindingSpec &spec : kBindings) {
    lava::CompositorHost::BindingEntry entry;
    entry.modifiers = binding_modifiers(spec, modName);
    entry.key = spec.key;
    entry.action = spec.id;
    entry.description = spec.description;
    out.push_back(std::move(entry));
  }
}

/// Runs one binding. False means "not handled after all" — the key falls
/// through to the focused client, which is what a digit past the last
/// workspace should do.
bool perform_binding(Server *server, const BindingSpec &spec,
                     xkb_keysym_t sym) {
  switch (spec.action) {
  case BindingAction::Quit:
    // Worth having while this runs nested inside another compositor: without
    // it the only way out is killing the process from elsewhere, and a
    // compositor that has taken the keyboard is hard to leave.
    lava::arm_shutdown_watchdog();
    wl_display_terminate(server->display);
    return true;

  case BindingAction::AppLauncher:
    launch_launcher();
    return true;

  case BindingAction::FileSearch:
    launch_find();
    return true;

  case BindingAction::Settings:
    open_settings(server);
    return true;

  case BindingAction::AppSwitcher:
  case BindingAction::AppSwitcherBack:
    server->beginSwitcherSession(
        spec.ctrl ? static_cast<uint32_t>(WLR_MODIFIER_CTRL)
        : spec.alt ? static_cast<uint32_t>(WLR_MODIFIER_ALT)
                   : shortcut_mod_mask(server->config.keyboard,
                                      server->nested));
    if (server->surfaces != nullptr) {
      if (ClientSurface *existing =
              server->surfaces->findByAppId(kSwitcherAppId)) {
        server->focusSurface(*existing);
        return true;
      }
    }
    launch_switcher(spec.action == BindingAction::AppSwitcherBack);
    return true;

  case BindingAction::StackCycle:
  case BindingAction::StackCycleBack:
  case BindingAction::WindowCycle:
  case BindingAction::WindowCycleBack: {
    if (server->surfaces == nullptr) return false;
    const bool sameApp = spec.action == BindingAction::StackCycle ||
                         spec.action == BindingAction::StackCycleBack;
    const bool forward = spec.action == BindingAction::StackCycle ||
                         spec.action == BindingAction::WindowCycle;
    // `focusedWindow`, not `focusedSurface`, for the reason Mod+Q needs it:
    // a foreign window holds the seat keyboard and leaves the Lava target at
    // zero, and a cycle anchored on nothing would start from the beginning of
    // the ring every time the window it should have started from was Chrome.
    ClientSurface *focused = focusedWindow(server);
    const uint32_t from = focused != nullptr ? focused->id : 0;
    const uint32_t target = server->surfaces->cycleTarget(from, forward,
                                                          sameApp);
    // Consumed either way. There being one window in the ring is an answer to
    // the key, not a reason to type a Tab into whatever has focus.
    if (target != 0) server->surfaces->activateWindow(target);
    return true;
  }

  case BindingAction::Terminal:
    launch_terminal();
    return true;

  case BindingAction::Close:
    // Politely: Wayland windows get a close request (save dialogs still work);
    // Lava clients are torn down by their stream ending — see requestClose.
    // `focusedWindow`, not `focusedSurface`: a foreign window holds the
    // seat keyboard and leaves the Lava target at 0, which is why Mod+Q
    // used to do nothing to VS Code.
    if (ClientSurface *focused = focusedWindow(server)) {
      server->surfaces->requestClose(*focused);
    }
    return true;

  case BindingAction::MinimizeAll:
    // One-way, where Mod+D toggles: Windows draws the same line between
    // Win+M and Win+D, and the undo is the shifted key below.
    server->hideAllWindows();
    return true;

  case BindingAction::ShowDesktop:
    server->toggleShowDesktop();
    return true;

  case BindingAction::CaptureRegion:
    launch_shot();
    return true;

  case BindingAction::RestoreAll:
    server->restoreAllWindows();
    return true;

  case BindingAction::Fullscreen: {
    ClientSurface *focused = focusedWindow(server);
    if (focused == nullptr || focused->fixedFrame || !focused->resizable) {
      return false;
    }
    server->surfaces->setFullscreen(*focused, !focused->fullscreen);
    return true;
  }

  case BindingAction::WorkspaceSwitch:
  case BindingAction::WorkspaceMove: {
    const uint32_t index = static_cast<uint32_t>(sym - XKB_KEY_1);
    if (index >= Workspaces::kCount) return false;
    // Shift sends the window instead of following it, which is the
    // arrangement every tiling compositor has settled on.
    if (spec.action == BindingAction::WorkspaceMove) {
      server->moveFocusedToWorkspace(index);
    } else {
      server->switchWorkspace(index);
    }
    return true;
  }

  case BindingAction::SwitchVt: {
    const unsigned vt = static_cast<unsigned>(sym - XKB_KEY_F1) + 1;
    if (server->session == nullptr) {
      wlr_log(WLR_ERROR, "session: cannot switch to VT %u without a DRM session",
              vt);
    } else if (!wlr_session_change_vt(server->session, vt)) {
      wlr_log(WLR_ERROR, "session: failed to switch to VT %u", vt);
    } else {
      wlr_log(WLR_INFO, "session: switching to VT %u", vt);
    }
    return true;
  }

  case BindingAction::Screenshot:
    server->requestScreenshot();
    return true;

  case BindingAction::Lock:
    server->lockSession("Mod+L");
    return true;
  }
  return false;
}

/// The compositor's own shortcuts, taken before any client sees the key.
///
/// True when the key was one of ours, which is the caller's signal to stop: a
/// bound key is not also text, and forwarding it would put a digit in whatever
/// the user was typing in every time they changed workspace.
bool handle_binding(Server *server, xkb_keysym_t sym, bool shift, bool ctrl,
                    bool modDown, bool altDown) {
  // The numeric keypad's Enter is the same intention as the main one, and
  // folding it here keeps the table one row per binding rather than one row
  // per spelling.
  if (sym == XKB_KEY_KP_Enter) sym = XKB_KEY_Return;
  if (sym == XKB_KEY_ISO_Left_Tab) sym = XKB_KEY_Tab;

  // Locked, the one shortcut is the way to a text console — which is also
  // the way to `loginctl unlock-session` when the lock screen cannot start.
  // Everything else would act on a desktop nobody has unlocked: a switcher
  // drawn under the curtain, a terminal opened behind it, a screenshot of it.
  if (server->locked) {
    for (const BindingSpec &spec : kBindings) {
      if (spec.action != BindingAction::SwitchVt) continue;
      if (sym < spec.first || sym > spec.last) continue;
      if (spec.shift != shift || spec.ctrl != ctrl || spec.needMod != modDown) {
        continue;
      }
      return perform_binding(server, spec, sym);
    }
    return false;
  }

  // Print Screen is the key, not a chord — handled here rather than from
  // the table because it has to fire whatever the desktop modifier is
  // doing, so a leftover Alt cannot swallow the shot. Some boards emit
  // Sys_Req for it when Alt is held (the historical SysRq spelling), which
  // is why the sym is not what decides between the two shots below.
  //
  // The table still carries both spellings; those rows exist to be listed
  // by `ListKeyBindings`, and this is where they are answered.
  if (sym == XKB_KEY_Print || sym == XKB_KEY_Sys_Req) {
    // Alt is the one modifier that means something: the focused window
    // instead of the screen. Nothing focused falls through to the whole
    // screen rather than doing nothing at all, which from the keyboard is
    // indistinguishable from a key that did not register.
    if (altDown) {
      if (ClientSurface *focused = focusedWindow(server)) {
        server->requestWindowScreenshot(*focused);
        return true;
      }
    }
    server->requestScreenshot();
    return true;
  }

  for (const BindingSpec &spec : kBindings) {
    if (sym < spec.first || sym > spec.last) continue;
    if (spec.shift != shift || spec.ctrl != ctrl) continue;
    if (spec.alt) {
      // Literal Alt, even when the desktop mod is Super. Do not also
      // demand `needMod`: if the desktop mod *is* Alt, Alt+Tab would
      // have `modDown` and a `needMod == false` row would never fire.
      if (!altDown) continue;
    } else if (spec.needMod != modDown) {
      continue;
    }
    // Every chord that moves between windows belongs to the overlay while
    // the overlay is up — it is how the user cycles. Eating the switcher's
    // own Tab here would launch a second process and the first would never
    // see the key; answering one of the instant cycles would raise a window
    // behind a switcher the user is still choosing from.
    switch (spec.action) {
    case BindingAction::AppSwitcher:
    case BindingAction::AppSwitcherBack:
    case BindingAction::StackCycle:
    case BindingAction::StackCycleBack:
    case BindingAction::WindowCycle:
    case BindingAction::WindowCycleBack:
      if (switcherHasKeyboard(server)) return false;
      break;
    default:
      break;
    }
    return perform_binding(server, spec, sym);
  }
  return false;
}

/// Modifier keys themselves do not repeat — holding Shift should not flood
/// the client with Shift presses. Everything else (letters, Backspace, arrows)
/// does, which is what makes held-delete and held-move work.
bool is_modifier_key(int glfwKey) {
  switch (glfwKey) {
  case 340:  // Left Shift
  case 341:  // Left Control
  case 342:  // Left Alt
  case 343:  // Left Super
  case 344:  // Right Shift
  case 345:  // Right Control
  case 346:  // Right Alt
  case 347:  // Right Super
  case 348:  // Menu
    return true;
  default:
    return false;
  }
}

void Server::stopKeyRepeat() {
  if (keyRepeatTimer != nullptr) {
    wl_event_source_timer_update(keyRepeatTimer, 0);
  }
  keyRepeatSurface = 0;
  keyRepeatKey = 0;
  keyRepeatMods = 0;
  keyRepeatText.clear();
}

void Server::startKeyRepeat(uint32_t surfaceId, int glfwKey, int32_t mods,
                            std::string text) {
  if (is_modifier_key(glfwKey)) {
    stopKeyRepeat();
    return;
  }
  const int32_t rate = config.keyboard.repeatRate;
  const int32_t delay = config.keyboard.repeatDelay;
  // rate 0 means "do not repeat", which is a legitimate accessibility choice.
  if (rate <= 0 || delay <= 0) {
    stopKeyRepeat();
    return;
  }

  keyRepeatSurface = surfaceId;
  keyRepeatKey = glfwKey;
  keyRepeatMods = mods;
  keyRepeatText = std::move(text);

  if (keyRepeatTimer == nullptr) {
    wl_event_loop *loop = wl_display_get_event_loop(display);
    if (loop == nullptr) return;
    keyRepeatTimer = wl_event_loop_add_timer(loop, on_key_repeat, this);
  }
  if (keyRepeatTimer != nullptr) {
    wl_event_source_timer_update(keyRepeatTimer, delay);
  }
}

int Server::on_key_repeat(void *data) {
  auto *server = static_cast<Server *>(data);
  if (server->keyRepeatSurface == 0 || server->surfaces == nullptr) {
    return 0;
  }
  // Focus moved, or the surface died, or the user is no longer on this
  // workspace — all mean the held key no longer has a home.
  const uint32_t keyTarget =
      server->locked ? server->lockSurfaceId : server->focusedSurface();
  if (server->keyRepeatSurface != keyTarget) {
    server->stopKeyRepeat();
    return 0;
  }
  ClientSurface *target =
      server->surfaces->find(server->keyRepeatSurface);
  if (target == nullptr || target->canvas == nullptr) {
    server->stopKeyRepeat();
    return 0;
  }

  // Action 2 is GLFW_REPEAT / ACTION_REPEAT — the Swift side treats any
  // x > 0 as a press, and marks isRepeat when x > 1.
  target->canvas->keyEvent(server->keyRepeatKey, 2, server->keyRepeatMods);
  if (!server->keyRepeatText.empty()) {
    target->canvas->textInput(server->keyRepeatText);
  }
  server->surfaces->pump(*target);

  const int32_t rate = server->config.keyboard.repeatRate;
  if (rate <= 0 || server->keyRepeatTimer == nullptr) {
    server->stopKeyRepeat();
    return 0;
  }
  // ms between repeats. Clamp so a misconfigured "1000 keys/s" cannot pin
  // the event loop at 1 ms forever.
  const int interval = std::max(10, 1000 / rate);
  wl_event_source_timer_update(server->keyRepeatTimer, interval);
  return 0;
}

void Keyboard::on_key(wl_listener *listener, void *data) {
  auto *keyboard = owner_of<Keyboard>(listener);
  auto *event = static_cast<wlr_keyboard_key_event *>(data);
  Server *server = keyboard->server;
  const bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
  xkb_keysym_t releasedModifier = XKB_KEY_NoSymbol;
  if (!pressed) {
    auto press = keyboard->clientModifierPresses.extract(event->keycode);
    if (!press.empty()) releasedModifier = press.mapped();
  }
  const bool waking = server->screensOff;
  server->notifyIdleActivity();

  // The key that woke the screens wakes them and does nothing else, and its
  // release goes with it. Typed, it was the first character of a password
  // the user could not see the field of — the commonest way to get a correct
  // password refused.
  if (waking && event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
    server->wakeKey = event->keycode + 1;
    return;
  }
  if (server->wakeKey == event->keycode + 1 &&
      event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
    server->wakeKey = 0;
    return;
  }

  const uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->wlr);
  const uint32_t modMask =
      shortcut_mod_mask(server->config.keyboard, server->nested);
  if (pressed) {
    // +8 converts evdev to xkb keycodes; the offset is historical, from X.
    const xkb_keycode_t keycode = event->keycode + 8;
    // The *unshifted* keysym, deliberately: Mod+Shift+2 produces "at" on a US
    // layout and something else again on a German one, while the binding is
    // about the key the digit is printed on. Level 0 is that key, whatever the
    // modifiers currently say.
    const xkb_layout_index_t layout =
        xkb_state_key_get_layout(keyboard->wlr->xkb_state, keycode);
    const xkb_keysym_t *syms = nullptr;
    const int count = xkb_keymap_key_get_syms_by_level(
        keyboard->wlr->keymap, keycode, layout, 0, &syms);
    const bool modDown = (modifiers & modMask) != 0;
    for (int i = 0; i < count; ++i) {
      if (handle_binding(server, syms[i], modifiers & WLR_MODIFIER_SHIFT,
                         modifiers & WLR_MODIFIER_CTRL, modDown,
                         modifiers & WLR_MODIFIER_ALT)) {
        // A compositor binding ate the key — do not also start repeating it
        // into a client (Alt+Q held would close a stream of windows).
        server->stopKeyRepeat();
        return;
      }
    }
  } else if (server->switcherHold != 0) {
    // The hold key that opened the switcher. Released here, not in the
    // client: the overlay is often still capturing when the user lets go,
    // so it never sees the key-up and stays on screen.
    const xkb_keycode_t keycode = event->keycode + 8;
    const xkb_layout_index_t layout =
        xkb_state_key_get_layout(keyboard->wlr->xkb_state, keycode);
    const xkb_keysym_t *syms = nullptr;
    const int count = xkb_keymap_key_get_syms_by_level(
        keyboard->wlr->keymap, keycode, layout, 0, &syms);
    uint32_t released = 0;
    for (int i = 0; i < count; ++i) {
      switch (syms[i]) {
      case XKB_KEY_Control_L:
      case XKB_KEY_Control_R:
        released |= WLR_MODIFIER_CTRL;
        break;
      case XKB_KEY_Alt_L:
      case XKB_KEY_Alt_R:
      case XKB_KEY_Meta_L:
      case XKB_KEY_Meta_R:
        released |= WLR_MODIFIER_ALT;
        break;
      case XKB_KEY_Super_L:
      case XKB_KEY_Super_R:
        released |= WLR_MODIFIER_LOGO;
        break;
      default:
        break;
      }
    }
    if (released & server->switcherHold) server->onSwitcherHoldReleased();
  }

  // A focused client surface takes the keyboard instead of any Wayland
  // window. Two events go out per press, because canvas wants both and only
  // one of them can answer either question: `Key` is the physical key, which
  // is what a shortcut or an arrow is; `Text` is the character the layout
  // produced, which is the only thing that knows about shift, dead keys or a
  // non-US keymap.
  // Locked, every key that was not a binding is the lock screen's, or
  // nobody's while it is starting. Never a Wayland client's, never an input
  // method's: a password typed through fcitx would be a password fcitx saw.
  //
  // And only once it is on screen. Before its first frame its own key handler
  // may not exist yet, so the first characters of a password typed straight
  // after Mod+L would be dropped while the rest arrived — a wrong password
  // with the right number of dots.
  uint32_t keyTarget = server->focusedSurface();
  if (server->locked) {
    keyTarget = 0;
    if (ClientSurface *lock = server->surfaces != nullptr
                                  ? server->surfaces->find(server->lockSurfaceId)
                                  : nullptr;
        lock != nullptr && server->surfaces->visible(*lock)) {
      keyTarget = lock->id;
    }
    // Caps Lock, Num Lock and the layout toggle all change what the next key
    // types, and the lock screen shows each — after this key has moved them.
    server->syncLockIndicators();
  }
  if (server->locked && keyTarget == 0) {
    server->stopKeyRepeat();
    return;
  }
  if (keyTarget != 0) {
    const xkb_keysym_t *syms = nullptr;
    int count = 1;
    if (releasedModifier != XKB_KEY_NoSymbol) {
      // wlroots reports the release before updating XKB. Under
      // grp:ctrls_toggle, a held Ctrl makes its own release resolve to a
      // group switch. Match the release to the modifier the client saw down.
      syms = &releasedModifier;
    } else {
      count = xkb_state_key_get_syms(keyboard->wlr->xkb_state,
                                    event->keycode + 8, &syms);
    }
    const int32_t mods = static_cast<int32_t>(glfw_mods(modifiers));
    if (ClientSurface *target = server->surfaces->find(keyTarget)) {
      // Prefer the first keysym for repeat tracking — multi-sym keys are
      // rare and the first is what we deliver first.
      const int glfwKey = count > 0 ? glfw_key(syms[0]) : 0;
      for (int i = 0; i < count; ++i) {
        target->canvas->keyEvent(glfw_key(syms[i]), pressed ? 1 : 0, mods);
      }
      std::string text;
      if (pressed) {
        if (count == 1 && is_modifier_key(glfwKey)) {
          keyboard->clientModifierPresses.insert_or_assign(event->keycode, syms[0]);
        }
        const uint32_t utf32 = xkb_state_key_get_utf32(
            keyboard->wlr->xkb_state, event->keycode + 8);
        // Control characters are keys, not text: a client that inserted them
        // would put a literal backspace in its document.
        if (utf32 >= 0x20 && utf32 != 0x7f) {
          text = utf8_of(utf32);
          target->canvas->textInput(text);
        }
        if (glfwKey != 0) {
          server->startKeyRepeat(target->id, glfwKey, mods, std::move(text));
        }
      } else {
        // Only the key that is currently repeating cancels it — releasing
        // an earlier chord member must not kill a later held Backspace.
        if (glfwKey != 0 && glfwKey == server->keyRepeatKey) {
          server->stopKeyRepeat();
        }
      }
      server->surfaces->pump(*target);
    }
    return;
  }

  server->stopKeyRepeat();

  // An input method with a grab sees the key *instead of* the client, which
  // is the whole point: "nihao" has to reach fcitx5 as five keys and reach
  // the document as 你好, and it cannot do both. The method decides when the
  // grab ends — it takes one when a text field activates and drops it when
  // the field goes away — so there is nothing to arbitrate here.
  //
  // Below the compositor's own bindings, which are handled above and have
  // already returned: Alt+Tab must still switch windows while typing.
  if (auto *grab = server->inputMethod.grab) {
    wlr_input_method_keyboard_grab_v2_set_keyboard(grab, keyboard->wlr);
    wlr_input_method_keyboard_grab_v2_send_key(grab, event->time_msec,
                                               event->keycode, event->state);
    return;
  }

  wlr_seat_set_keyboard(server->seat, keyboard->wlr);
  wlr_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode,
                               event->state);
}

PointerDevice::PointerDevice(Server *server, wlr_input_device *device)
    : server(server), device(device) {
  lava::applyPointerConfig(device, server->config.mouse, server->config.touchpad);
  destroy.attach(&device->events.destroy, this, on_destroy);
  server->pointers.push_back(this);
  if (lava::isConfigurable(device)) {
    wlr_log(WLR_INFO, "input: %s '%s'", lava::isTouchpad(device) ? "touchpad" : "mouse",
            device->name ? device->name : "");
  }
}

PointerDevice::~PointerDevice() {
  server->pointers.remove(this);
  // `Listener` does not unhook itself, and this runs from inside the destroy
  // signal. Left linked, the freed node is still in the device's destroy list
  // when wlroots checks it is empty — an abort on every shutdown, and on
  // every mouse unplug.
  destroy.detach();
}

void PointerDevice::on_destroy(wl_listener *listener, void *) {
  delete owner_of<PointerDevice>(listener);
}

void Keyboard::on_destroy(wl_listener *listener, void *) {
  auto *keyboard = owner_of<Keyboard>(listener);
  Server *server = keyboard->server;
  delete keyboard;
  server->update_seat_capabilities();
}

// ─── Input method relay ────────────────────────────────────────────────────

void InputMethodRelay::init(Server *owner, wl_display *display) {
  server = owner;
  wl_list_init(&textInputList);
  wl_list_init(&popupList);
  textInputs = wlr_text_input_manager_v3_create(display);
  inputMethods = wlr_input_method_manager_v2_create(display);
  if (textInputs == nullptr || inputMethods == nullptr) {
    wlr_log(WLR_ERROR, "input method protocols unavailable");
    return;
  }
  new_text_input.attach(&textInputs->events.text_input, this,
                        InputMethodRelay::on_new_text_input);
  new_input_method.attach(&inputMethods->events.input_method, this,
                          InputMethodRelay::on_new_input_method);
  // The seat's own focus signal rather than a call at the end of
  // `Server::focus`: focus also moves through `blurAll`, through a layer
  // surface taking the keyboard, and through a client dying. All of them
  // reach here, and only this one does.
  keyboard_focus_change.attach(&server->seat->keyboard_state.events.focus_change,
                               this,
                               InputMethodRelay::on_keyboard_focus_change);
}

void InputMethodRelay::detachListeners() {
  for (Listener<InputMethodRelay> *listener :
       {&new_text_input, &new_input_method, &keyboard_focus_change,
        &method_commit, &method_grab_keyboard, &method_new_popup,
        &method_destroy, &grab_destroy}) {
    listener->detach();
  }
}

RelayTextInput *InputMethodRelay::focused() const {
  RelayTextInput *input = nullptr;
  wl_list_for_each(input, &textInputList, link) {
    // Both halves matter. A field the client has not enabled is not being
    // typed into, and a field on an unfocused surface is somebody else's.
    if (input->wlr->focused_surface != nullptr && input->wlr->current_enabled) {
      return input;
    }
  }
  return nullptr;
}

void InputMethodRelay::sendState(const RelayTextInput &input) {
  if (method == nullptr) return;
  const wlr_text_input_v3 *wlr = input.wlr;

  // Guarded on the feature bits rather than sent unconditionally: a field
  // that never set surrounding text has none, and `state.surrounding.text`
  // is then a null pointer the protocol would carry as an empty string —
  // which reads to the method as "there is nothing around the cursor" and is
  // not the same claim as "I cannot tell you".
  if ((wlr->active_features & WLR_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT) != 0) {
    wlr_input_method_v2_send_surrounding_text(
        method, wlr->current.surrounding.text, wlr->current.surrounding.cursor,
        wlr->current.surrounding.anchor);
  }
  wlr_input_method_v2_send_text_change_cause(method,
                                             wlr->current.text_change_cause);
  if ((wlr->active_features & WLR_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE) != 0) {
    wlr_input_method_v2_send_content_type(method, wlr->current.content_type.hint,
                                          wlr->current.content_type.purpose);
  }
  wlr_input_method_v2_send_done(method);
}

void InputMethodRelay::activate(const RelayTextInput &input) {
  if (method == nullptr) return;
  if (!methodActive) {
    wlr_input_method_v2_send_activate(method);
    methodActive = true;
  }
  sendState(input);
}

void InputMethodRelay::deactivate() {
  if (method == nullptr || !methodActive) return;
  wlr_input_method_v2_send_deactivate(method);
  wlr_input_method_v2_send_done(method);
  methodActive = false;
}

void InputMethodRelay::leave(RelayTextInput &input) {
  if (input.wlr->focused_surface == nullptr) return;
  // Order matters: the method is told to stand down while the field is still
  // the focused one, because `send_leave` is what clears that.
  if (input.wlr->current_enabled) deactivate();
  wlr_text_input_v3_send_leave(input.wlr);
}

void InputMethodRelay::on_new_text_input(wl_listener *listener, void *data) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  auto *wlr = static_cast<wlr_text_input_v3 *>(data);
  // One seat here, but the object carries its own, and a text input for a
  // seat we do not run is not ours to answer for.
  if (wlr->seat != relay->server->seat) return;

  auto *input = new RelayTextInput();
  input->relay = relay;
  input->wlr = wlr;
  input->enable.attach(&wlr->events.enable, input, RelayTextInput::on_enable);
  input->commit.attach(&wlr->events.commit, input, RelayTextInput::on_commit);
  input->disable.attach(&wlr->events.disable, input, RelayTextInput::on_disable);
  input->destroy.attach(&wlr->events.destroy, input, RelayTextInput::on_destroy);
  wl_list_insert(&relay->textInputList, &input->link);

  // A field can appear while its window already has the keyboard — a dialog
  // that creates its entry after mapping, or an input method starting mid
  // session. Without this it would wait for a focus change that may never
  // come, and the user would have to click away and back to type.
  wlr_surface *focus = relay->server->seat->keyboard_state.focused_surface;
  if (focus != nullptr &&
      wl_resource_get_client(focus->resource) ==
          wl_resource_get_client(wlr->resource)) {
    wlr_text_input_v3_send_enter(wlr, focus);
  }
}

void InputMethodRelay::on_keyboard_focus_change(wl_listener *listener,
                                                void *data) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  auto *event = static_cast<wlr_seat_keyboard_focus_change_event *>(data);

  RelayTextInput *input = nullptr;
  wl_list_for_each(input, &relay->textInputList, link) {
    if (input->wlr->focused_surface != nullptr) relay->leave(*input);
    if (event->new_surface == nullptr) continue;
    if (wl_resource_get_client(event->new_surface->resource) !=
        wl_resource_get_client(input->wlr->resource)) {
      continue;
    }
    // Enter, not activate. The client decides whether this surface's field is
    // actually being typed into and answers with `enable`; a window with four
    // entry boxes has four of these and at most one of them is live.
    wlr_text_input_v3_send_enter(input->wlr, event->new_surface);
  }
}

void InputMethodRelay::on_new_input_method(wl_listener *listener, void *data) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  auto *method = static_cast<wlr_input_method_v2 *>(data);
  if (method->seat != relay->server->seat) return;

  if (relay->method != nullptr) {
    // Two methods on one keyboard cannot both be right, and the protocol has
    // a word for it. The existing one keeps the seat.
    wlr_input_method_v2_send_unavailable(method);
    return;
  }
  relay->method = method;
  relay->method_commit.attach(&method->events.commit, relay,
                              InputMethodRelay::on_method_commit);
  relay->method_grab_keyboard.attach(&method->events.grab_keyboard, relay,
                                     InputMethodRelay::on_method_grab_keyboard);
  relay->method_new_popup.attach(&method->events.new_popup_surface, relay,
                                 InputMethodRelay::on_method_new_popup);
  relay->method_destroy.attach(&method->events.destroy, relay,
                               InputMethodRelay::on_method_destroy);

  // A method started while a field was already focused and enabled — the
  // usual case, since the method is launched by the session and the user is
  // already in a window. It has missed the `enable` that would have told it.
  if (RelayTextInput *input = relay->focused()) relay->activate(*input);
}

void InputMethodRelay::on_method_commit(wl_listener *listener, void *data) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  auto *method = static_cast<wlr_input_method_v2 *>(data);
  if (method != relay->method) return;
  RelayTextInput *input = relay->focused();
  if (input == nullptr) return;

  // Deletion first, then the commit, then the preedit — the order the
  // protocol specifies and the order they have to be applied in: a method
  // replacing a word deletes what is around the cursor before it inserts.
  if (method->current.delete_.before_length != 0 ||
      method->current.delete_.after_length != 0) {
    wlr_text_input_v3_send_delete_surrounding_text(
        input->wlr, method->current.delete_.before_length,
        method->current.delete_.after_length);
  }
  if (method->current.commit_text != nullptr) {
    wlr_text_input_v3_send_commit_string(input->wlr,
                                         method->current.commit_text);
  }
  // Sent even when null, which is how a preedit is *cleared*: whatever the
  // client is currently showing underlined has to go away when the method
  // lets go of it.
  wlr_text_input_v3_send_preedit_string(input->wlr, method->current.preedit.text,
                                        method->current.preedit.cursor_begin,
                                        method->current.preedit.cursor_end);
  wlr_text_input_v3_send_done(input->wlr);
}

void InputMethodRelay::on_method_grab_keyboard(wl_listener *listener,
                                               void *data) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  auto *grab = static_cast<wlr_input_method_keyboard_grab_v2 *>(data);

  // Whatever the seat is driving, so the method sees the same keymap and
  // repeat rate the client would have.
  if (wlr_keyboard *keyboard = wlr_seat_get_keyboard(relay->server->seat)) {
    wlr_input_method_keyboard_grab_v2_set_keyboard(grab, keyboard);
  }
  relay->grab = grab;
  relay->grab_destroy.attach(&grab->events.destroy, relay,
                             InputMethodRelay::on_grab_destroy);
}

void InputMethodRelay::on_grab_destroy(wl_listener *listener, void *) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  relay->grab_destroy.detach();
  relay->grab = nullptr;
}

void InputMethodRelay::on_method_destroy(wl_listener *listener, void *) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  for (Listener<InputMethodRelay> *listener :
       {&relay->method_commit, &relay->method_grab_keyboard,
        &relay->method_new_popup, &relay->method_destroy, &relay->grab_destroy}) {
    listener->detach();
  }
  relay->method = nullptr;
  // Dropped with the method that owned it. Leaving it set would send every
  // key into a freed grab — the keyboard would stop reaching anything.
  relay->grab = nullptr;
  // Nothing to deactivate: the object that would be told is the one going
  // away. The flag has to be cleared regardless, or the next method to
  // connect inherits a claim that a field is already active and never sends
  // its own `activate`.
  relay->methodActive = false;

  // The focused field keeps its `enter`: the surface still has the keyboard,
  // and the field is still a field. It simply stops being offered a preedit,
  // which is the same state it was in before any method existed. Any preedit
  // it is currently showing is withdrawn, or the last uncommitted syllable
  // would sit in the document forever.
  if (RelayTextInput *input = relay->focused()) {
    wlr_text_input_v3_send_preedit_string(input->wlr, nullptr, 0, 0);
    wlr_text_input_v3_send_done(input->wlr);
  }
}

bool InputMethodRelay::focusedSurfaceOrigin(int &lx, int &ly) const {
  wlr_surface *focus = server->seat->keyboard_state.focused_surface;
  if (focus == nullptr) return false;
  // Through the window list rather than the surface: a `wlr_surface` has no
  // position of its own, only the scene node showing it does, and the window
  // is what holds that node — the same reason `Server::focus` looks a
  // deactivating window up this way.
  for (FramedWindow *window : server->toplevels) {
    if (window->focusSurface() != focus) continue;
    return wlr_scene_node_coords(window->contentNode(), &lx, &ly);
  }
  return false;
}

void RelayPopup::place() {
  if (tree == nullptr) return;
  RelayTextInput *input = relay->focused();
  int lx = 0;
  int ly = 0;
  if (input == nullptr || !relay->focusedSurfaceOrigin(lx, ly)) {
    // Nothing to sit under. Hidden rather than left where it was: a stale
    // candidate list floating over an unrelated window is worse than none.
    wlr_scene_node_set_enabled(&tree->node, false);
    return;
  }
  wlr_scene_node_set_enabled(&tree->node, true);

  // Surface-local, as `set_cursor_rectangle` defines it, so the field's own
  // origin has to be added back.
  wlr_box caret = input->wlr->current.cursor_rectangle;
  int x = lx + caret.x;
  int y = ly + caret.y + caret.height;

  // Below the caret if it fits, above it if not — the same flip every
  // completion list does, and the reason it matters here is that a caret near
  // the bottom of the screen is exactly where a long candidate list appears.
  const int width = wlr->surface->current.width;
  const int height = wlr->surface->current.height;
  if (wlr_output *output = wlr_output_layout_output_at(
          relay->server->output_layout, x, y)) {
    wlr_box usable{};
    wlr_output_layout_get_box(relay->server->output_layout, output, &usable);
    if (usable.width > 0 && usable.height > 0) {
      if (y + height > usable.y + usable.height) {
        const int above = ly + caret.y - height;
        y = above >= usable.y ? above : usable.y + usable.height - height;
      }
      if (x + width > usable.x + usable.width) {
        x = usable.x + usable.width - width;
      }
      x = std::max(x, usable.x);
      y = std::max(y, usable.y);
    }
  }
  wlr_scene_node_set_position(&tree->node, x, y);

  // What the method asked for in return: where the text it is completing
  // actually is, so it can point an arrow at it or pick a side itself.
  wlr_box surfaceRelative = caret;
  wlr_input_popup_surface_v2_send_text_input_rectangle(wlr, &surfaceRelative);
}

void InputMethodRelay::placePopups() {
  RelayPopup *popup = nullptr;
  wl_list_for_each(popup, &popupList, link) { popup->place(); }
}

void InputMethodRelay::on_method_new_popup(wl_listener *listener, void *data) {
  auto *relay = owner_of<InputMethodRelay>(listener);
  auto *wlr = static_cast<wlr_input_popup_surface_v2 *>(data);
  if (relay->server->workspaces.inputPopups == nullptr) return;

  auto *popup = new RelayPopup();
  popup->relay = relay;
  popup->wlr = wlr;
  popup->tree = wlr_scene_subsurface_tree_create(
      relay->server->workspaces.inputPopups, wlr->surface);
  if (popup->tree == nullptr) {
    delete popup;
    return;
  }
  // Nothing to show until it has committed a buffer, and an empty tree at
  // 0,0 is a black rectangle in the corner of the screen.
  wlr_scene_node_set_enabled(&popup->tree->node, false);
  popup->commit.attach(&wlr->surface->events.commit, popup,
                       RelayPopup::on_commit);
  popup->destroy.attach(&wlr->events.destroy, popup, RelayPopup::on_destroy);
  wl_list_insert(&relay->popupList, &popup->link);
}

void RelayPopup::on_commit(wl_listener *listener, void *) {
  auto *popup = owner_of<RelayPopup>(listener);
  // Its size arrives with its content, and the placement is derived from the
  // size — a list that grew a row has to move up to keep its top edge.
  popup->place();
}

void RelayPopup::on_destroy(wl_listener *listener, void *) {
  auto *popup = owner_of<RelayPopup>(listener);
  popup->commit.detach();
  popup->destroy.detach();
  // The subsurface tree belongs to the surface being destroyed, and taking it
  // down here is what stops the scene from holding a node for it.
  if (popup->tree != nullptr) wlr_scene_node_destroy(&popup->tree->node);
  wl_list_remove(&popup->link);
  delete popup;
}

void RelayTextInput::on_enable(wl_listener *listener, void *) {
  auto *input = owner_of<RelayTextInput>(listener);
  InputMethodRelay *relay = input->relay;
  if (input->wlr->focused_surface == nullptr) return;
  relay->activate(*input);
}

void RelayTextInput::on_commit(wl_listener *listener, void *) {
  auto *input = owner_of<RelayTextInput>(listener);
  // A commit on a field the client has not enabled is legal and means
  // nothing to the method: the state it carries is for a field nobody is
  // typing into.
  if (!input->wlr->current_enabled) return;
  input->relay->sendState(*input);
  // The caret is the one thing that moves while typing, and the candidate
  // list is placed against it.
  input->relay->placePopups();
}

void RelayTextInput::on_disable(wl_listener *listener, void *) {
  auto *input = owner_of<RelayTextInput>(listener);
  input->relay->deactivate();
}

void RelayTextInput::on_destroy(wl_listener *listener, void *) {
  auto *input = owner_of<RelayTextInput>(listener);
  InputMethodRelay *relay = input->relay;
  for (Listener<RelayTextInput> *l :
       {&input->enable, &input->commit, &input->disable, &input->destroy}) {
    l->detach();
  }
  wl_list_remove(&input->link);
  delete input;

  // Asked after unlinking, so the answer is about the fields that are left.
  // A client closing its window destroys the surface and the text input in
  // an order nothing guarantees, so this is reached with the field's own
  // state already cleared as often as not — which is why the question is
  // "is any field still live" rather than "was this one".
  if (relay->focused() == nullptr) relay->deactivate();
  relay->placePopups();
}

// ─── Server ────────────────────────────────────────────────────────────────

void Server::on_new_output(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  new Output(server, static_cast<wlr_output *>(data));
}

void Server::on_new_surface(wl_listener *listener, void *data) {
  // Owns itself: the surface outlives nothing here, and the watch deletes
  // itself when the surface goes. Same shape as `ToplevelDecoration`.
  new SurfaceWatch(owner_of<Server>(listener),
                   static_cast<wlr_surface *>(data));
}

void Server::on_new_toplevel(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  new Toplevel(server, static_cast<wlr_xdg_toplevel *>(data));
}

void Server::on_new_popup(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *popup = static_cast<wlr_xdg_popup *>(data);

  // The parent may be another popup — a submenu — which is why this asks the
  // surface rather than assuming a toplevel. Either way the tree it wants is
  // the one stashed when that surface was created, so a submenu nests inside
  // its menu and the whole stack moves with the window.
  wlr_xdg_surface *parent =
      wlr_xdg_surface_try_from_wlr_surface(popup->parent);
  if (parent == nullptr || parent->data == nullptr) return;
  auto *parentTree = static_cast<wlr_scene_tree *>(parent->data);

  wlr_scene_tree *tree = wlr_scene_xdg_surface_create(parentTree, popup->base);
  if (tree == nullptr) return;
  popup->base->data = tree;

  // Self-owned, like the other shell objects here: it goes when the client
  // closes the menu.
  new Popup(server, popup);
  wlr_log(WLR_DEBUG, "popup: %dx%d",
          popup->scheduled.geometry.width, popup->scheduled.geometry.height);
}

void Popup::on_commit(wl_listener *listener, void *) {
  auto *self = owner_of<Popup>(listener);
  if (!self->wlr->base->initial_commit) return;

  // Where the menu may go, in the popup's own frame of reference: the work
  // area, moved into the coordinates its positioner is written in. Without
  // this a menu near an edge is placed past it and the client never finds
  // out — the protocol makes unconstraining the compositor's job precisely
  // because the client cannot see the screen.
  if (self->server != nullptr && self->server->surfaces != nullptr) {
    wlr_box box = self->server->popupBounds(*self->wlr);
    if (box.width > 0 && box.height > 0) {
      wlr_xdg_popup_unconstrain_from_box(self->wlr, &box);
    }
  }
  // Answers the client's first commit. A popup that is never configured never
  // maps, which looks exactly like a menu that does not open.
  wlr_xdg_surface_schedule_configure(self->wlr->base);
}

void Server::on_new_decoration(wl_listener *, void *data) {
  // Self-owned: it deletes itself when the client drops the decoration.
  new ToplevelDecoration(
      static_cast<wlr_xdg_toplevel_decoration_v1 *>(data));
}

void Server::on_new_xwayland_surface(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  // Self-owned, like Toplevel: it deletes itself when the X11 window goes.
  new XwaylandSurface(server, static_cast<wlr_xwayland_surface *>(data));
}

void Server::on_xwayland_ready(wl_listener *listener, void *) {
  auto *server = owner_of<Server>(listener);
  // The seat can only be handed over once the X server is actually up, which
  // in lazy mode is the moment the first client connects. DISPLAY is set at
  // creation instead — see below for why it cannot wait for this.
  wlr_xwayland_set_seat(server->xwayland, server->seat);
  wlr_log(WLR_INFO, "xwayland: started on DISPLAY=%s",
          server->xwayland->display_name);
}

void Server::on_new_input(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *device = static_cast<wlr_input_device *>(data);
  switch (device->type) {
  case WLR_INPUT_DEVICE_KEYBOARD:
    new Keyboard(server, device);
    break;
  case WLR_INPUT_DEVICE_POINTER:
    // The cursor merges every pointer into one position, so two mice move the
    // same arrow rather than fighting over it.
    wlr_cursor_attach_input_device(server->cursor, device);
    new PointerDevice(server, device);
    break;
  default:
    break;
  }
  server->update_seat_capabilities();
}

void Server::update_seat_capabilities() {
  // Advertising a keyboard with none attached makes clients wait for key
  // events that can never arrive, so this is recomputed rather than assumed.
  uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
  if (!keyboards.empty()) {
    caps |= WL_SEAT_CAPABILITY_KEYBOARD;
  }
  wlr_seat_set_capabilities(seat, caps);
}

wlr_surface *Server::surface_at(double lx, double ly, double *sx, double *sy,
                                FramedWindow **out_window) {
  *out_window = nullptr;
  wlr_scene_node *node = wlr_scene_node_at(&scene->tree.node, lx, ly, sx, sy);
  if (node == nullptr || node->type != WLR_SCENE_NODE_BUFFER) {
    return nullptr;
  }
  wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
  wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
  if (scene_surface == nullptr) {
    return nullptr;  // a buffer of ours, not a client's
  }

  // The hit node is a leaf — the surface, or one of its subsurfaces. The
  // window it belongs to is the nearest ancestor carrying our back-pointer.
  for (wlr_scene_tree *tree = node->parent; tree != nullptr;
       tree = tree->node.parent) {
    if (tree->node.data != nullptr) {
      *out_window = static_cast<FramedWindow *>(tree->node.data);
      break;
    }
  }
  return scene_surface->surface;
}

wlr_box Server::popupBounds(const wlr_xdg_popup &popup) const {
  wlr_box box{};
  if (surfaces == nullptr) return box;

  // The *root toplevel's* coordinate system, which is what
  // `wlr_xdg_popup_unconstrain_from_box` documents and not what the immediate
  // parent gives: a submenu hangs off another popup, and measuring from that
  // one would offset the screen by however far the first menu already is from
  // the window. The result is a submenu unconstrained against the wrong
  // rectangle — right for the first level, drifting further off-screen with
  // every level after it.
  const wlr_surface *surface = popup.parent;
  const wlr_xdg_surface *root = nullptr;
  while (surface != nullptr) {
    const wlr_xdg_surface *xdg =
        wlr_xdg_surface_try_from_wlr_surface(const_cast<wlr_surface *>(surface));
    if (xdg == nullptr) break;
    if (xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
      root = xdg;
      break;
    }
    if (xdg->role != WLR_XDG_SURFACE_ROLE_POPUP || xdg->popup == nullptr) break;
    surface = xdg->popup->parent;
  }
  if (root == nullptr || root->data == nullptr) return box;

  int lx = 0;
  int ly = 0;
  auto *tree = static_cast<wlr_scene_tree *>(root->data);
  if (!wlr_scene_node_coords(&tree->node, &lx, &ly)) return box;

  const SurfaceRegistry::WorkArea area = surfaces->workAreaAt(lx, ly);
  box.x = area.x - lx;
  box.y = area.y - ly;
  box.width = static_cast<int>(area.width);
  box.height = static_cast<int>(area.height);
  return box;
}

void Server::focus(FramedWindow *window) {
  if (window == nullptr) return;
  // Nothing takes the keyboard while locked — a window mapping, an
  // activation token, a dialog appearing. `unlockSession` gives it back.
  if (locked) return;

  // A modal dialog has this window's input, so giving the window the keyboard
  // would hand it to a client that is refusing it — every key and click
  // swallowed, which is what a user reads as a hang. The dialog takes it
  // instead.
  //
  // Here rather than in `focusSurface`, because this is the narrow place every
  // route to the keyboard passes through: a click on a foreign window's
  // *content* comes straight here and never sees `focusSurface` at all, which
  // is the one case that matters most — it is how someone returns to the
  // window their file chooser is blocking.
  //
  // The window still comes up. `raise` lifts it and brings its dialogs over
  // it on the way, so what changes is only the keyboard, which is the part the
  // window cannot use anyway.
  if (surfaces != nullptr && window->frameId != 0) {
    if (ClientSurface *frame = surfaces->find(window->frameId)) {
      ClientSurface *modal = surfaces->modalDescendantOf(*frame);
      // `window` is retargeted rather than recursed into: the deepest modal
      // has no modal of its own, so there is no second redirect to make, and a
      // retarget cannot loop however tangled the parent links are.
      if (modal != nullptr && modal->window != nullptr &&
          modal->window != window) {
        surfaces->raise(*frame);
        window = modal->window;
      }
    }
  }

  wlr_surface *surface = window->focusSurface();
  if (surface == nullptr) return;
  wlr_surface *previous = seat->keyboard_state.focused_surface;
  // Already has the keyboard — but not necessarily the top of the stack, and
  // this is also the raise path. Returning here used to mean a click inside a
  // window that was focused-but-buried did nothing at all: the keyboard was
  // already there, so nothing moved, and the window stayed under the one the
  // user was trying to get out from behind.
  const bool keyboardAlreadyHere = previous == surface;

  // Deactivating tells the old window to stop drawing itself as focused — its
  // caret, its titlebar. Nothing else would ever tell it. Found through the
  // window list rather than by asking the surface what kind it is, so an X11
  // window is deactivated the same way an xdg one is.
  if (!keyboardAlreadyHere) {
    for (FramedWindow *other : toplevels) {
      if (other != window && other->focusSurface() == previous) {
        other->activate(false);
        break;
      }
    }
  }

  // Through the registry, so the title bar comes up with the window: the two
  // are siblings in one tree and raising only the contents would put a
  // window's own frame behind it.
  if (surfaces != nullptr && window->frameId != 0) {
    if (ClientSurface *frame = surfaces->find(window->frameId)) {
      surfaces->raise(*frame);
      surfaces->setFocused(frame->id);
      recordFocus(*frame);
    }
  } else {
    wlr_scene_node_raise_to_top(window->contentNode());
  }
  toplevels.remove(window);
  toplevels.push_front(window);
  window->activate(true);

  if (keyboardAlreadyHere) return;
  if (auto *keyboard = wlr_seat_get_keyboard(seat)) {
    wlr_seat_keyboard_notify_enter(seat, surface, keyboard->keycodes,
                                   keyboard->num_keycodes, &keyboard->modifiers);
  }
}


// ─── Context menu ──────────────────────────────────────────────────────────

/// What an item on the context menu does.
///
/// These numbers travel as `MenuItem.id` and come back as `MenuReply.chosen`.
/// They mean nothing to the client, which draws strings and reports which one
/// was clicked — every one of them acts on something only the compositor owns,
/// which is why the menu is built here and not there.
enum class MenuAction : uint32_t {
  None = 0,
  AlwaysOnTop,
  Minimize,
  MaximizeRestore,
  Fullscreen,
  Close,
  NewTerminal,
  Applications,
  Settings,
};

/// `MenuItemKind`'s ordinals, spelled out rather than taken from the generated
/// header — the window management below has no other reason to include it.
constexpr uint32_t kMenuCommand = 0;
constexpr uint32_t kMenuCheckbox = 1;
constexpr uint32_t kMenuSeparator = 2;

lava::CompositorHost::MenuEntry menuCommand(MenuAction action, std::string title,
                                      bool enabled = true,
                                      std::string shortcut = {}) {
  lava::CompositorHost::MenuEntry entry;
  entry.id = static_cast<uint32_t>(action);
  entry.title = std::move(title);
  entry.kind = kMenuCommand;
  entry.enabled = enabled;
  entry.shortcut = std::move(shortcut);
  return entry;
}

lava::CompositorHost::MenuEntry menuCheckbox(MenuAction action, std::string title,
                                       bool checked, bool enabled = true,
                                       std::string shortcut = {}) {
  lava::CompositorHost::MenuEntry entry =
      menuCommand(action, std::move(title), enabled, std::move(shortcut));
  entry.kind = kMenuCheckbox;
  entry.checked = checked;
  return entry;
}

lava::CompositorHost::MenuEntry menuSeparator() {
  lava::CompositorHost::MenuEntry entry;
  entry.kind = kMenuSeparator;
  return entry;
}

bool Server::openContextMenu(int x, int y, uint32_t target) {
  if (control == nullptr || surfaces == nullptr) return false;

  // The label on a row is the chord that actually works, which is not a
  // constant: the desktop modifier is configurable, and a nested session
  // forces Alt so the host keeps Super. A menu that advertised Super+Q in a
  // session where Alt+Q is the binding would be worse than one with no
  // shortcuts on it at all.
  const std::string mod =
      nested ? "Alt" : (config.keyboard.modKey == "super" ? "Super" : "Alt");

  std::vector<lava::CompositorHost::MenuEntry> items;
  std::string heading;

  if (target != 0) {
    ClientSurface *surface = surfaces->find(target);
    // The window closed between the press and here. No menu rather than an
    // empty one: every item on it would act on nothing.
    if (surface == nullptr || surface->furniture()) return false;
    heading = surface->title;

    // First, because it is the one item on this menu that is not on the title
    // bar already — the reason a user opens this menu at all.
    items.push_back(menuCheckbox(MenuAction::AlwaysOnTop, "Always on top",
                                 surface->alwaysOnTop()));
    items.push_back(menuSeparator());
    // Disabled rather than dropped while fullscreen: the rows keep their
    // places, so the muscle memory for "third item down" survives the state
    // of the window.
    items.push_back(
        menuCommand(MenuAction::Minimize, "Minimize", !surface->fullscreen));
    // Disabled for a fixed or non-resizable window the same way.
    const bool canSize = !surface->fixedFrame && surface->resizable;
    items.push_back(menuCommand(MenuAction::MaximizeRestore,
                                surface->maximized ? "Restore" : "Maximize",
                                !surface->fullscreen && canSize));
    items.push_back(menuCheckbox(MenuAction::Fullscreen, "Fullscreen",
                                 surface->fullscreen, canSize,
                                 mod + "+F"));
    items.push_back(menuSeparator());
    items.push_back(menuCommand(MenuAction::Close, "Close", true, mod + "+Q"));
  } else {
    items.push_back(menuCommand(MenuAction::NewTerminal, "New Terminal", true,
                                mod + "+Return"));
    items.push_back(menuCommand(MenuAction::Applications, "Applications…",
                                true, mod + "+P"));
    items.push_back(menuSeparator());
    items.push_back(menuCommand(MenuAction::Settings, "Desktop Settings…"));
  }

  // A menu that was up is superseded rather than stacked: a second
  // right-click is a new question, usually about a different window.
  closeContextMenu();

  const uint32_t serial = ++menuSerial;
  const uint32_t maxHeight = surfaces->workAreaAt(x, y).height;
  if (!control->postMenu(serial, x, y, target, heading, items, maxHeight)) {
    // Nobody is drawing menus — `menu = off` in `[shell]`, or the client is
    // being restarted. A desktop with no context menu, not a failure.
    return false;
  }

  menu = MenuSession{};
  menu.serial = serial;
  menu.target = target;
  menu.anchorX = x;
  menu.anchorY = y;
  return true;
}

uint32_t Server::openClientMenu(
    uint32_t surfaceId, int32_t x, int32_t y, const std::string &title,
    const std::vector<lava::CompositorHost::MenuEntry> &items) {
  if (control == nullptr || surfaces == nullptr) return 0;
  ClientSurface *surface = surfaces->find(surfaceId);
  if (surface == nullptr) return 0;
  // A menu with nothing on it is a grab with nothing to click. The client has
  // a bug; the desktop should not wear it.
  if (items.empty()) return 0;
  // Not the menu surface itself. It is the surface this would place and grab
  // for, and a menu anchored to itself is a loop with a pointer grab in it.
  if (surface->menu) return 0;

  // Surface-local to layout. A panel knows which of its own icons was clicked
  // and nothing whatever about where it sits on the output — see `OpenMenu`
  // in the IDL — so the origin is added here, where it is known.
  const int anchorX = surface->x + x;
  const int anchorY = surface->y + y;

  // Superseded, exactly as a second right-click supersedes the first. The
  // client that asked for the old one is told below, inside `closeContextMenu`.
  closeContextMenu();

  const uint32_t serial = ++menuSerial;
  const uint32_t maxHeight = surfaces->workAreaAt(anchorX, anchorY).height;
  if (!control->postMenu(serial, anchorX, anchorY, 0, title, items,
                         maxHeight)) {
    // No menu client — `menu = off` in `[shell]`, or it is restarting. The
    // caller gets 0 and can draw nothing, which is what the desktop's own
    // right-click does in the same situation.
    return 0;
  }

  menu = MenuSession{};
  menu.serial = serial;
  menu.requester = surfaceId;
  menu.anchorX = anchorX;
  menu.anchorY = anchorY;
  wlr_log(WLR_DEBUG, "menu: serial %u for surface %u at %d,%d (%zu items)",
          serial, surfaceId, anchorX, anchorY, items.size());
  return serial;
}

void Server::closeContextMenu() {
  // Before the early return. A menu that was never shown can still have a
  // branch the client created while measuring, and `menu.serial` is already
  // 0 when this runs from the root surface being destroyed.
  if (surfaces != nullptr) surfaces->closeSubmenus();
  if (menu.serial == 0) return;
  const MenuSession closing = menu;
  menu = MenuSession{};
  // A client's menu that ends without an answer — superseded by another, or
  // the menu client went away — still owes that client a reply. Nothing else
  // would ever tell it: the surface it was drawn in is not the client's, so
  // the dismissal is invisible from there, and a dock waiting for an answer
  // that never comes is a dock whose next right-click does nothing.
  //
  // `applyMenuChoice` clears `requester` before it calls this, so a menu that
  // *was* answered does not also arrive here as a dismissal.
  if (closing.requester != 0 && control != nullptr) {
    control->postMenuChoice(closing.requester, closing.serial, 0);
  }
  if (surfaces != nullptr) surfaces->hideMenu();
  // Tell the client, or it goes on believing its menu is up: hiding the
  // surface is enough for the *screen* and says nothing to the process
  // drawing it. An empty request with serial 0 is the close — see
  // `MenuRequest` in the IDL — and it wants no reply, because the session it
  // would answer for is already gone.
  if (control != nullptr) control->postMenu(0, 0, 0, 0, "", {}, 0);
  // Never placed: the client was still measuring, nothing took the keyboard,
  // and there is nothing to give back.
  if (!closing.shown) return;

  // The keyboard goes back where it came from. A Lava surface by its own id;
  // a foreign window by re-focusing its frame, which is the path that also
  // re-activates the client and repaints its decoration.
  if (closing.previousFocus != 0 &&
      surfaces->find(closing.previousFocus) != nullptr) {
    setFocusedSurface(closing.previousFocus);
    surfaces->setFocused(closing.previousFocus);
  } else if (ClientSurface *frame = surfaces->find(closing.previousFrame)) {
    focusSurface(*frame);
  } else {
    // Nothing to give it back to — a right-click on bare desktop blurs
    // everything before the menu opens, so this is the ordinary case, not the
    // odd one. It still has to be *said*: `showMenu` pointed the focused
    // surface at the menu, and leaving it there means every later question
    // about who is focused answers with a surface that is not on screen.
    //
    // That is not a cosmetic lie. A workspace switch re-applies the answer
    // (`surfaces->setFocused(focusedSurface())`), which draws focus chrome for
    // the menu — and a shadow, in the workspace tree, stacked against a node
    // in the menus tree. wlroots asserts on that pair, so a menu opened on the
    // desktop and closed again took the compositor down on the next Mod+N.
    setFocusedSurface(0);
    surfaces->setFocused(0);
  }
  // What is under the pointer has not been tracked while the menu covered it.
  update_pointer_focus(0);
}

void Server::applyMenuChoice(uint32_t serial, uint32_t chosen) {
  // A reply for a menu that is no longer the open one: the user dismissed it
  // and opened another, or the window it described went away. Dropping it is
  // what the serial is for.
  if (serial == 0 || serial != menu.serial) return;
  const uint32_t target = menu.target;
  const uint32_t requester = menu.requester;
  // Cleared so the close below does not also report this menu as dismissed —
  // see `closeContextMenu`.
  menu.requester = 0;
  closeContextMenu();

  // A menu a client asked for. Every id on it was the client's own and means
  // nothing here, so the answer goes back unread — including `chosen` 0,
  // which is the news that the user dismissed it.
  if (requester != 0) {
    if (control == nullptr) return;
    if (!control->postMenuChoice(requester, serial, chosen)) {
      // The client asked for a menu and then stopped listening — it exited
      // while the menu was up, or its stream broke. Nothing to do about it
      // here, but a menu whose answer went nowhere is worth saying once.
      wlr_log(WLR_ERROR, "menu: answer %u for surface %u went nowhere", chosen,
              requester);
    }
    return;
  }

  if (chosen == 0) return;  // dismissed

  // Re-resolved after the close, not captured before it: everything below
  // acts on a window, and the reply arrived some milliseconds after the menu
  // was drawn. A window that closed in between must not be acted on by id.
  ClientSurface *surface = target != 0 ? surfaces->find(target) : nullptr;

  // The window actions, guarded once. `chosen` came out of another process,
  // and while this desktop's own menu client only ever echoes back an id it
  // was handed, "the client is well behaved" is not something to dereference
  // a pointer on: a window action naming the *desktop* menu would be a null
  // `surface` and a crash in the compositor.
  const bool wantsWindow =
      chosen >= static_cast<uint32_t>(MenuAction::AlwaysOnTop) &&
      chosen <= static_cast<uint32_t>(MenuAction::Close);
  if (wantsWindow && surface == nullptr) {
    wlr_log(WLR_ERROR, "menu: reply %u names a window action with no window",
            chosen);
    return;
  }

  switch (static_cast<MenuAction>(chosen)) {
    case MenuAction::AlwaysOnTop:
      surfaces->setAlwaysOnTop(*surface, !surface->alwaysOnTop());
      wlr_log(WLR_INFO, "menu: window %u always-on-top %s", target,
              surface->alwaysOnTop() ? "on" : "off");
      return;
    case MenuAction::Minimize:
      minimizeSurface(*surface);
      return;
    case MenuAction::MaximizeRestore:
      if (surface->fullscreen || surface->fixedFrame || !surface->resizable) {
        return;
      }
      surfaces->setMaximized(*surface, !surface->maximized);
      if (surface->isForeign()) {
        // Told, so the client draws itself as maximized — the same courtesy
        // the title bar's own button pays it.
        surface->window->setMaximized(surface->maximized);
      }
      return;
    case MenuAction::Fullscreen:
      if (surface->fixedFrame || !surface->resizable) return;
      surfaces->setFullscreen(*surface, !surface->fullscreen);
      return;
    case MenuAction::Close:
      // Asked, not killed: a Wayland client still gets to put up its "save
      // your work?" dialog. Same path as the title bar's close button.
      surfaces->requestClose(*surface);
      return;
    case MenuAction::NewTerminal:
      launch_terminal();
      return;
    case MenuAction::Applications:
      launch_launcher();
      return;
    case MenuAction::Settings:
      launch_settings();
      return;
    case MenuAction::None:
      return;
  }
}

bool SurfaceRegistry::showMenu(uint32_t surfaceId, uint32_t serial,
                               uint32_t width, uint32_t height) {
  ClientSurface *surface = find(surfaceId);
  if (surface == nullptr || !surface->menu) return false;
  if (server_ == nullptr) return true;

  Server::MenuSession &session = server_->menu;
  // Late: the user dismissed this menu, or opened another, while the client
  // was measuring it. Not an error — see `ShowMenu`.
  if (serial == 0 || serial != session.serial || session.shown) return true;

  placeMenu(*surface, session.anchorX, session.anchorY, width, height);
  session.shown = true;
  // Remembered before the menu takes the keyboard, so `closeContextMenu` has
  // somewhere to give it back to.
  session.previousFocus = server_->focusedSurface();
  session.previousFrame = focusedFrame();

  // The keys, without becoming the *active window*: the menu receives Escape
  // and the arrows, and the window the menu is about keeps its title-bar
  // highlight and stays the one the panel's global menu is showing.
  //
  // The seat's keyboard focus is left where it was. `on_key` delivers to the
  // focused Lava surface and returns before the seat, so nothing reaches a
  // Wayland window twice — and clearing it is a `wl_keyboard.leave`, which
  // an application reads as losing focus. Electron runs a global-menu command
  // in its focused window and drops it when there is none, so every item on
  // VS Code's menu did nothing; and VS Code re-mints its menu ids each time a
  // window regains focus, so closing the menu also invalidated the one the
  // panel was holding.
  server_->setFocusedSurface(surfaceId);

  wlr_log(WLR_DEBUG, "menu: serial %u at %d,%d — %ux%u for window %u", serial,
          surface->x, surface->y, width, height, session.target);
  return true;
}

bool SurfaceRegistry::showSubmenu(uint32_t surfaceId, uint32_t parentId,
                                  uint32_t serial, int32_t rowX, int32_t rowY,
                                  uint32_t rowW, uint32_t rowH, uint32_t width,
                                  uint32_t height) {
  ClientSurface *child = find(surfaceId);
  // Not a submenu plate: refusing is how a window id that wandered in here
  // does not get moved to the pointer and raised over the desktop.
  if (child == nullptr || !child->submenu) return false;
  if (server_ == nullptr) return true;
  // Late, or a menu that was never this one. Not an error — see `ShowSubmenu`.
  if (serial == 0 || serial != server_->menu.serial) return true;
  ClientSurface *parent = find(parentId);
  // The root menu, or a branch already shown. A row on a plate that has
  // gone is a branch the user has already left.
  const bool parentIsMenu =
      parent != nullptr &&
      (parent->id == menuSurfaceId_ ||
       std::find(submenus_.begin(), submenus_.end(), parent->id) !=
           submenus_.end());
  if (!parentIsMenu) return true;

  placeSubmenu(*child, *parent, rowX, rowY, rowW, rowH, width, height);
  if (std::find(submenus_.begin(), submenus_.end(), surfaceId) ==
      submenus_.end()) {
    submenus_.push_back(surfaceId);
  }
  return true;
}

uint32_t SurfaceRegistry::openClientMenu(
    uint32_t surfaceId, int32_t x, int32_t y, const std::string &title,
    const std::vector<lava::CompositorHost::MenuEntry> &items) {
  if (server_ == nullptr) return 0;
  return server_->openClientMenu(surfaceId, x, y, title, items);
}

void SurfaceRegistry::menuChosen(uint32_t serial, uint32_t chosen) {
  if (server_ != nullptr) server_->applyMenuChoice(serial, chosen);
}

void SurfaceRegistry::menuClientLeft(uint32_t surfaceId) {
  if (surfaceId != menuSurfaceId_) return;
  // Whatever is on screen belongs to nobody now: no reply is coming, and the
  // grab would be held for a surface nothing is drawing.
  if (server_ != nullptr) server_->closeContextMenu();
  wlr_log(WLR_INFO, "menu: client for surface %u went away", surfaceId);
}

void Server::blurAll() {
  // Clicking the desktop means "I am not in any window now", and until this
  // existed there was no way to say it: `focus(nullptr)` returns immediately,
  // so the last window kept the keyboard, kept drawing itself active, and kept
  // its menu on the panel — a global menu bar describing a window the user had
  // just clicked away from.
  //
  // Deactivating the outgoing window is the same courtesy `focus` pays the
  // window it replaces: nothing else would ever tell it to put its caret away.
  if (wlr_surface *previous = seat->keyboard_state.focused_surface) {
    for (FramedWindow *other : toplevels) {
      if (other->focusSurface() == previous) {
        other->activate(false);
        break;
      }
    }
  }
  wlr_seat_keyboard_notify_clear_focus(seat);

  // Both halves, as everywhere else focus moves: the workspace's keyboard
  // target for Lava surfaces, and the registry, which repaints the decorations
  // and is the one place that tells a panel the active window changed.
  setFocusedSurface(0);
  if (surfaces != nullptr) surfaces->setFocused(0);
}

void Server::reloadConfig() {
  const lava::Config fresh = lava::Config::load(configPath);
  const std::string previousDevices = config.drmDevices;
  const std::string previousRenderer = config.renderer;
  config = fresh;
  // New `[idle]` limits count from the activity already seen, not from now.
  armIdleTimer();

  if (fresh.drmDevices != previousDevices ||
      fresh.renderer != previousRenderer) {
    wlr_log(WLR_INFO,
            "config: GPU settings changed; they apply on the next start");
  }

  for (Output *output : outputs) {
    output->applyConfig();
  }
  // Read per frame by every surface, so it takes on the next scroll.
  lava::CanvasRenderer::setScrollEasing(config.render.scrollEasingMs);
  for (Keyboard *keyboard : keyboards) {
    // Every client is sent the new keymap by wlroots as a side effect, so a
    // layout change reaches applications that are already running.
    keyboard->applyKeymap(config.keyboard);
  }
  for (PointerDevice *pointer : pointers) {
    lava::applyPointerConfig(pointer->device, config.mouse, config.touchpad);
  }
  // Corners are the one appearance setting that can be re-applied while
  // running: it is a number the renderer reads per frame, so every window on
  // screen takes the new one without being told anything.
  if (surfaces != nullptr) {
    surfaces->setAppearance(
        static_cast<float>(config.appearance.cornerRadius),
        static_cast<float>(config.appearance.shadowBlur),
        config.appearance.shadowOpacity,
        static_cast<float>(config.appearance.shadowOffsetY));
    surfaces->setInactiveShadow(config.appearance.shadowInactive);
    if (surfaces->control()) surfaces->control()->postSystemTheme();
  }
  // A hand-edited wallpaper, on the same signal as everything else. A picture
  // that will not decode leaves the previous one up and says why — the reload
  // must not take the desktop's background away because one line of the file
  // now points at a file that has moved.
  {
    std::string error;
    if (!wallpaper.apply(config.background, error)) {
      wlr_log(WLR_ERROR, "background: %s: %s", config.background.picture.c_str(),
              error.c_str());
      // The config in memory has already been replaced, so put back what is
      // actually on screen. Otherwise `GetWallpaper` would report the picture
      // that was refused, and a settings app would show a wallpaper the
      // desktop does not have.
      config.background = wallpaper.config();
    }
  }
  wlr_log(WLR_INFO, "config: reloaded");
}

uint32_t Server::x11FrameId(const wlr_xwayland_surface *xsurface) const {
  if (xsurface == nullptr) return 0;
  for (const XwaylandSurface *other : xwindows) {
    if (other->xsurface == xsurface) return other->frameId;
  }
  return 0;
}

FramedWindow *Server::frontToplevel(uint32_t workspace) {
  for (FramedWindow *window : toplevels) {
    if (window->workspace != workspace) continue;
    if (window->frameId != 0 && surfaces != nullptr) {
      if (ClientSurface *frame = surfaces->find(window->frameId)) {
        if (frame->minimized) continue;
      }
    }
    return window;
  }
  return nullptr;
}

void Server::recordFocus(const ClientSurface &surface) {
  if (surface.panel || surface.appId == kSwitcherAppId) return;
  focusHistory.record(surface.workspace, surface.id);
}

void Server::restoreFocus(uint32_t workspace, uint32_t exceptId) {
  if (exceptId != 0 && focusedSurface() == exceptId) setFocusedSurface(0);

  // The same set `focusSurface` refuses outright, and it has to stay that
  // way: a surface it turns down still leaves here saying focus landed, the
  // search stops, and the clear at the bottom never runs. The context menu is
  // the one that bit — hidden furniture that `frontOnWorkspace` offered as the
  // front window — and the window the user had just put away stayed the
  // focused one, so the panel went on showing a minimized window's menu.
  auto tryFocus = [&](uint32_t id) -> bool {
    if (id == 0 || id == exceptId || surfaces == nullptr) return false;
    ClientSurface *surface = surfaces->find(id);
    if (surface == nullptr || surface->panel || surface->minimized) return false;
    if (surface->menu || surface->lock) return false;
    if (surface->workspace != workspace) return false;
    if (surface->appId == kSwitcherAppId) return false;
    focusSurface(*surface);
    return true;
  };

  if (surfaces != nullptr) {
    for (uint32_t id : focusHistory.of(workspace)) {
      if (tryFocus(id)) {
        update_pointer_focus(0);
        return;
      }
    }
    if (ClientSurface *fallback = surfaces->frontOnWorkspace(workspace)) {
      if (tryFocus(fallback->id)) {
        update_pointer_focus(0);
        return;
      }
    }
  }
  wlr_seat_keyboard_notify_clear_focus(seat);
  // Nothing took it, so nothing may still be holding it. Asked of the surface
  // rather than of `exceptId` alone, because the window that had focus is not
  // always the one named: minimizing a window takes its modal dialog with it,
  // and the dialog is what the keyboard was in. Whatever is left pointed at a
  // window that is gone or hidden is a compositor answering "who is active?"
  // with something nobody can see.
  if (surfaces != nullptr) {
    const uint32_t held = surfaces->focusedId();
    const ClientSurface *still = held != 0 ? surfaces->find(held) : nullptr;
    if (held == exceptId || still == nullptr || still->minimized) {
      surfaces->setFocused(0);
    }
  }
  update_pointer_focus(0);
}

void Server::switchWorkspace(uint32_t index) {
  if (index >= Workspaces::kCount || index == workspaces.current) return;

  wlr_scene_node_set_enabled(&workspaces.currentTree()->node, false);
  workspaces.current = index;
  wlr_scene_node_set_enabled(&workspaces.currentTree()->node, true);

  // A drag is a grab on a window that is no longer on screen. Dropping it here
  // rather than letting it run means the pointer does not keep dragging
  // something invisible around the workspace the user just arrived in.
  drag = Drag::None;

  // Same reasoning for an open menu, and it needs saying because the menu
  // tree is the one thing a workspace switch does *not* hide: it is not a
  // member of a workspace, so a menu about a window on workspace 1 would
  // still be on screen on workspace 2, describing something the user can no
  // longer see and holding the pointer grab while they try to click.
  closeContextMenu();

  // Whatever had the keyboard is hidden now. Clearing first covers both cases
  // at once: the seat is pointed at nothing until something on *this*
  // workspace takes it.
  wlr_seat_keyboard_notify_clear_focus(seat);
  if (surfaces != nullptr) surfaces->setFocused(focusedSurface());
  if (focusedSurface() == 0) {
    restoreFocus(index, 0);
  }

  // The cursor did not move, but what is under it did.
  update_pointer_focus(0);
  // A switch changes no window and changes everything a dock shows.
  if (surfaces != nullptr) {
    surfaces->announceWindows();
    surfaces->syncShellForFullscreen();
  }
}

void Server::moveFocusedToWorkspace(uint32_t index) {
  if (index >= Workspaces::kCount || index == workspaces.current) return;

  if (surfaces != nullptr) {
    if (ClientSurface *surface = surfaces->find(focusedSurface())) {
      const uint32_t from = workspaces.current;
      surfaces->moveToWorkspace(*surface, index);
      // It arrives focused on the workspace it was sent to, and leaves this
      // one with nothing focused — the same as if it had been closed here.
      setFocusedSurface(0);
      focusedByWorkspace[index] = surface->id;
      surfaces->setFocused(0);
      focusHistory.move(surface->id, from, index);
      drag = Drag::None;
      restoreFocus(from, surface->id);
      update_pointer_focus(0);
      return;
    }
  }

  // No client surface has the keyboard, so it is a Wayland window's turn — the
  // front one, which is the one the user is looking at.
  if (FramedWindow *window = frontToplevel(workspaces.current)) {
    const uint32_t from = workspaces.current;
    const uint32_t frameId = window->frameId;
    window->workspace = index;
    wlr_scene_node_reparent(window->contentNode(), workspaces.tree[index]);
    // Its frame goes with it, or the title bar stays on this workspace with
    // nothing underneath.
    if (surfaces != nullptr && frameId != 0) {
      if (ClientSurface *frame = surfaces->find(frameId)) {
        surfaces->moveToWorkspace(*frame, index);
      }
    }
    if (frameId != 0) focusHistory.move(frameId, from, index);
    // Left at the front of the stacking list, which makes it the front window
    // of the workspace it arrived on — nothing else is there to be in front.
    wlr_seat_keyboard_notify_clear_focus(seat);
    drag = Drag::None;
    restoreFocus(from, frameId);
    update_pointer_focus(0);
  }
}

/// The theme's name for a `CursorShape` a client asked for.
///
/// Same family of names as `resize_cursor` below, and for the same reason:
/// these are what `wlr_xcursor_manager` loads from an X11 cursor theme. Use
/// the traditional double arrows for dividers that resize in both directions.
/// `CursorShape.hidden` in the IDL: no image, so not a name in this table.
constexpr uint32_t kClientCursorHidden = 6;

const char *client_cursor(uint32_t shape) {
  switch (shape) {
    case 1: return "text";
    case 2: return "pointer";
    case 3: return "crosshair";
    case 4: return "sb_h_double_arrow";
    case 5: return "sb_v_double_arrow";
    default: return "default";
  }
}

/// The cursor image for a set of resize edges.
/// The cursor image for a set of resize edges.
///
/// The X11 names rather than the newer `cursor-shape-v1` ones, because that is
/// what `wlr_xcursor_manager` loads from a theme — and every theme has had
/// these eight since long before Wayland.
const char *resize_cursor(uint32_t hitEdges) {
  const bool left = (hitEdges & edges::kLeft) != 0;
  const bool right = (hitEdges & edges::kRight) != 0;
  const bool top = (hitEdges & edges::kTop) != 0;
  const bool bottom = (hitEdges & edges::kBottom) != 0;
  if (top && left) return "nw-resize";
  if (top && right) return "ne-resize";
  if (bottom && left) return "sw-resize";
  if (bottom && right) return "se-resize";
  if (top) return "n-resize";
  if (bottom) return "s-resize";
  if (left) return "w-resize";
  return "e-resize";
}

void Server::update_pointer_focus(uint32_t time_msec) {
  // Locked, the pointer is the lock screen's or nobody's. Before anything
  // below, every branch of which hands motion to some window.
  if (locked) {
    lockedPointerMotion();
    return;
  }

  // The pointer has no place to be over anything while it is locked.
  if (pointerLockHolder() != nullptr) return;

  // Whatever is being dragged hangs off the cursor, wherever the rest of
  // this decides the motion belongs.
  moveDragIcon();

  // A drag owns the pointer until the button comes back up, wherever it has
  // got to — otherwise letting the cursor outrun the window would hand the
  // motion to whatever it crossed.
  if (update_drag()) return;

  // So does a press a client received. Everything below this asks "what is
  // under the cursor now", which is the wrong question while a button is
  // held: the answer changes as soon as the drag leaves the window, and the
  // surface being dragged in stops hearing about the pointer it is
  // tracking. A scrollbar dragged past the edge of its own window is the
  // case people notice.
  //
  // A `wl_data_device` drag is the exception, and it has to be: the button
  // is held for the whole of one, and the *point* is to reach a surface
  // other than the one it started on. wlroots has its own pointer grab
  // installed for the duration, and the enter it sends a drop target is
  // what puts a highlight under the cursor — so during a drag the hit test
  // below is exactly the right question.
  if (pointerButtonsDown > 0 && seat->drag == nullptr) {
    if (pointerTarget != 0 && surfaces != nullptr) {
      if (ClientSurface *held = surfaces->find(pointerTarget)) {
        // The frame of reference the *release* already uses: `contentY`,
        // not `y`, because the frame origin is the top of the title bar.
        if (held->canvas) {
          held->canvas->pointerMove(
              static_cast<float>(cursor->x - held->x),
              static_cast<float>(cursor->y - held->contentY()));
          surfaces->pump(*held);
        }
        return;
      }
    }
    if (pointerGrabbed && seat->pointer_state.focused_surface != nullptr) {
      wlr_seat_pointer_notify_motion(seat, time_msec,
                                     cursor->x - pointerGrabOriginX,
                                     cursor->y - pointerGrabOriginY);
      return;
    }
  }

  // Just outside a window's edge: the resize band. Only the cursor changes —
  // the grab itself waits for a press — and it is the one piece of feedback
  // that makes an invisible affordance discoverable at all.
  //
  // Before the title bars and the client surfaces, because the band is over
  // *other* windows: a window's corner resting on another window's content
  // or title bar is where it is most often grabbed. Asked after them, those
  // answered first and the band only ever existed over bare desktop.
  // `borderAt` still refuses wherever a window in front owns the point. Not
  // during a drag-and-drop, which is carrying something to what is under it.
  if (surfaces != nullptr && seat->drag == nullptr) {
    uint32_t hitEdges = 0;
    if (surfaces->borderAt(cursor->x, cursor->y, hitEdges) != nullptr) {
      // Whatever is under the band hears the pointer went: a title bar's
      // lit button, and a Lava client's hover, would otherwise stay on.
      surfaces->hoverFrames(-1e9, -1e9);
      leaveClientSurface(0);
      wlr_cursor_set_xcursor(cursor, cursor_mgr, resize_cursor(hitEdges));
      wlr_seat_pointer_clear_focus(seat);
      return;
    }
  }

  // The frame before the content. A title bar belongs to the compositor, so
  // its hover is answered here and never reaches the client.
  if (surfaces != nullptr && surfaces->hoverFrames(cursor->x, cursor->y)) {
    wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");
    wlr_seat_pointer_clear_focus(seat);
    return;
  }

  // Client surfaces next: they sit above the Wayland windows in the scene and
  // are not `wlr_surface`s, so `surface_at` cannot see them at all.
  if (route_pointer(static_cast<uint32_t>(canvas::InputEventKind::mouseMove), 0,
                    0)) {
    // Whatever that surface last asked for, which is "default" until a client
    // says otherwise. `route_pointer` has just set `pointerOver` to it.
    uint32_t shape = 0;
    if (surfaces != nullptr) {
      if (const ClientSurface *over = surfaces->find(pointerOver)) {
        shape = over->cursorShape;
      }
    }
    setClientCursor(shape);
    wlr_seat_pointer_clear_focus(seat);
    return;
  }

  double sx = 0, sy = 0;
  FramedWindow *window = nullptr;
  wlr_surface *surface =
      surface_at(cursor->x, cursor->y, &sx, &sy, &window);

  if (surface == nullptr) {
    // Over blank desktop: take the cursor image back from whichever client set
    // it last, and tell that client the pointer has left.
    wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");
    wlr_seat_pointer_clear_focus(seat);
    return;
  }
  wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
  wlr_seat_pointer_notify_motion(seat, time_msec, sx, sy);
  // Where that surface's origin is in layout space. Kept so a grab starting
  // on the next press can go on measuring from it once the hit test can no
  // longer find the surface under the cursor.
  pointerGrabOriginX = cursor->x - sx;
  pointerGrabOriginY = cursor->y - sy;
}

void Server::applyCursorFor(const ClientSurface &surface) {
  if (cursor == nullptr || cursor_mgr == nullptr) return;
  // Only while the pointer is actually inside it. A client whose window is in
  // the background must not be able to reach the pointer at all — and one
  // that asks while a drag is live is asking about a pointer the compositor
  // has already given to something else.
  if (pointerOver != surface.id || drag != Drag::None) return;
  if (pointerLock != 0) return;  // hidden, whatever it asks for meanwhile
  setClientCursor(surface.cursorShape);
}

void Server::setClientCursor(uint32_t shape) {
  // Hidden is no image rather than an image of nothing. Leaving the surface
  // sets one again on whatever the pointer reaches, so nothing has to undo
  // this — a client cannot strand the desktop without a pointer.
  if (shape == kClientCursorHidden) {
    wlr_cursor_unset_image(cursor);
    return;
  }
  wlr_cursor_set_xcursor(cursor, cursor_mgr, client_cursor(shape));
}

void Server::armInteractiveMove(ClientSurface &surface, bool fromClient) {
  pendingMove = true;
  pendingFromClient = fromClient;
  pendingSurface = surface.id;
  pendingX = cursor->x;
  pendingY = cursor->y;
}

void Server::flushPendingMove() {
  if (!pendingMove || surfaces == nullptr) return;
  constexpr double kSlop = 8.0;
  const double dx = cursor->x - pendingX;
  const double dy = cursor->y - pendingY;
  if (dx * dx + dy * dy < kSlop * kSlop) return;
  pendingMove = false;
  if (ClientSurface *surface = surfaces->find(pendingSurface)) {
    // Lava clients get a synthetic release when the move starts. Foreign
    // clients still need the real release forwarded through the seat.
    beginInteractiveMove(*surface, pendingFromClient && surface->isForeign());
  }
}

bool Server::update_drag() {
  if (pendingMove) {
    flushPendingMove();
    if (drag == Drag::None) return true;
  }
  if (drag == Drag::None || surfaces == nullptr) return false;
  ClientSurface *surface = surfaces->find(dragSurface);
  if (surface == nullptr) {
    drag = Drag::None;
    return false;
  }
  const double dx = cursor->x - dragStartX;
  const double dy = cursor->y - dragStartY;
  if (drag == Drag::Move) {
    surfaces->moveSurface(*surface, dragOriginX + static_cast<int>(dx),
                          dragOriginY + static_cast<int>(dy));
    return true;
  }

  // A resize is a move as well whenever it pulls a left or top edge: that
  // side follows the pointer and the opposite one has to stay where it is,
  // which only holds if the origin moves by exactly what the size lost.
  int x = dragOriginX;
  int y = dragOriginY;
  double w = dragOriginW;
  double h = dragOriginH;
  if (dragEdges & edges::kRight) w = dragOriginW + dx;
  if (dragEdges & edges::kBottom) h = dragOriginH + dy;
  if (dragEdges & edges::kLeft) {
    w = dragOriginW - dx;
    x = dragOriginX + static_cast<int>(dx);
  }
  if (dragEdges & edges::kTop) {
    h = dragOriginH - dy;
    y = dragOriginY + static_cast<int>(dy);
  }
  // Past the minimum, the far edge is what the user is holding still, so the
  // near one stops rather than pushing it. Without this a window dragged
  // through its own minimum starts walking sideways.
  //
  // The window's own floor where it has stated one, so a layout that stops
  // working below a certain width cannot be dragged into that state; the
  // compositor's global floor otherwise. Per axis, because a window may care
  // about one and not the other.
  const double floorW = surfaces->minFor(*surface, true);
  const double floorH = surfaces->minFor(*surface, false);
  if (w < floorW) {
    if (dragEdges & edges::kLeft) {
      x = dragOriginX + static_cast<int>(dragOriginW - floorW);
    }
    w = floorW;
  }
  if (h < floorH) {
    if (dragEdges & edges::kTop) {
      y = dragOriginY + static_cast<int>(dragOriginH - floorH);
    }
    h = floorH;
  }
  if (x != surface->x || y != surface->y) surfaces->moveSurface(*surface, x, y);
  // Rebuilding a swapchain-sized set of attachments and re-exporting a
  // dmabuf on every motion event is not free, and a drag produces one per
  // pixel. `resizeSurface` is a no-op when the size has not changed, which
  // the integer truncation above makes true most of the time.
  surfaces->resizeSurface(*surface, static_cast<uint32_t>(w),
                          static_cast<uint32_t>(h));
  return true;
}

bool Server::beginInteractiveMove(ClientSurface &surface, bool fromClient) {
  if (surfaces == nullptr || surface.panel || surface.fixedFrame) return false;
  // Nothing to carry the move: a client that asks for one with no button down
  // would get a window glued to the cursor until the next click.
  if (pointerButtonsDown == 0) return false;

  // Dragging a maximized or fullscreen window restores it and hands it back
  // under the pointer, which is what every desktop does and what the
  // gesture means — the user is pulling the window off the edge, not
  // asking to move a full-screen rectangle around. The grab keeps its
  // place along the width so a title bar grabbed near its right end stays
  // grabbed there.
  if (surface.fullscreen) surfaces->setFullscreen(surface, false);
  if (surface.maximized) {
    const double fraction =
        surface.width > 0 ? (cursor->x - surface.x) / surface.width : 0.5;
    const int grabY = static_cast<int>(cursor->y) - surface.y;
    surfaces->setMaximized(surface, false);
    const int height = surface.frameHeight();
    surfaces->moveSurface(
        surface, static_cast<int>(cursor->x - fraction * surface.width),
        static_cast<int>(cursor->y) - std::min(grabY, std::max(0, height - 1)));
  }

  // The release the client is never going to see, because from the next line
  // the pointer is the compositor's. Sent first, so a client that tracks its
  // own button state resolves the press it just handled instead of holding a
  // capture that nothing will ever end.
  if (!surface.isForeign() && surface.canvas) {
    surface.canvas->pointerButton(lastPressedButton, false,
                                  static_cast<float>(cursor->x - surface.x),
                                  static_cast<float>(cursor->y -
                                                     surface.contentY()),
                                  0);
    surfaces->pump(surface);
  }

  drag = Drag::Move;
  dragFromClient = fromClient;
  dragSurface = surface.id;
  dragEdges = 0;
  dragStartX = cursor->x;
  dragStartY = cursor->y;
  dragOriginX = surface.x;
  dragOriginY = surface.y;
  dragOriginW = surface.width;
  dragOriginH = surface.height;
  return true;
}

bool Server::beginInteractiveResize(ClientSurface &surface, uint32_t edges,
                                    bool fromClient) {
  if (surfaces == nullptr || surface.panel || surface.fixedFrame ||
      !surface.resizable) {
    return false;
  }
  if (pointerButtonsDown == 0) return false;
  // A resize with no side named is not a resize. Nothing sensible to grow
  // from, and the drag would move the window instead.
  if (edges == 0) return false;
  // A maximized window has no edges to pull. Honouring the request is how
  // a click on VS Code's chrome — it still sends `xdg_toplevel.resize` —
  // dropped the window off the work area. Fullscreen likewise.
  if (surface.maximized || surface.fullscreen) return false;

  drag = Drag::Resize;
  dragFromClient = fromClient;
  dragEdges = edges;
  dragSurface = surface.id;
  dragStartX = cursor->x;
  dragStartY = cursor->y;
  dragOriginX = surface.x;
  dragOriginY = surface.y;
  dragOriginW = surface.width;
  dragOriginH = surface.height;
  return true;
}

void IdleInhibitor::on_destroy(wl_listener *listener, void *) {
  auto *self = owner_of<IdleInhibitor>(listener);
  Server *server = self->server;
  self->destroy.detach();
  self->wlr = nullptr;
  if (server == nullptr) return;
  server->idleInhibitors.remove_if(
      [self](const std::unique_ptr<IdleInhibitor> &p) { return p.get() == self; });
  server->syncIdleInhibit();
}

namespace {

int64_t monotonicMs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t{ts.tv_sec} * 1000 + ts.tv_nsec / 1'000'000;
}

/// Sixteen random bytes as hex. What the lock screen's environment carries
/// and `CreateLockSurface` has to repeat.
std::string freshLockToken() {
  unsigned char bytes[16] = {};
  size_t filled = 0;
  while (filled < sizeof(bytes)) {
    const ssize_t got =
        ::getrandom(bytes + filled, sizeof(bytes) - filled, 0);
    if (got < 0) {
      if (errno == EINTR) continue;
      return {};
    }
    filled += static_cast<size_t>(got);
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(sizeof(bytes) * 2);
  for (unsigned char b : bytes) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 15]);
  }
  return out;
}

/// How long a freshly started lock screen may take to put up a surface
/// before it is started again. Generous for a cold page cache, short enough
/// that a lock screen that cannot start is noticed while the user is still
/// looking at the black screen.
constexpr int64_t kLockStartGraceMs = 8'000;

/// The least time between two starts, doubling per start up to the cap. A
/// lock screen that dies on start must not become a fork loop.
constexpr int64_t kLockRestartMinMs = 1'000;
constexpr int64_t kLockRestartMaxMs = 30'000;

/// `LockStatus` in the IDL, in its order. Spelled here because this file does
/// not see the generated header; `postLockState` carries the number across.
/// The PAM worker's answer, as it crosses the pipe back to the loop.
struct LockAnswer {
  uint64_t generation;
  uint8_t ok;
  char message[480];
};

enum LockStatusCode : uint32_t {
  kLockLocked = 0,
  kLockChecking = 1,
  kLockRejected = 2,
  kLockUnlocked = 3,
};

}  // namespace

void Server::notifyIdleActivity() {
  if (idleNotify != nullptr && seat != nullptr) {
    wlr_idle_notifier_v1_notify_activity(idleNotify, seat);
  }
  lastActivityMs = monotonicMs();
  // Any input wakes the screens. Which input does not matter — a key or a
  // nudge of the mouse — and it is still delivered: over a lock screen it is
  // the first character of the password, which is what people type to wake
  // one.
  if (screensOff) setScreensPowered(true);
}

void Server::syncIdleInhibit() {
  bool inhibited = false;
  for (const auto &inh : idleInhibitors) {
    if (inh->wlr == nullptr || inh->wlr->surface == nullptr) continue;
    if (!inh->wlr->surface->mapped) continue;
    ClientSurface *cs = surfaceFromWl(inh->wlr->surface);
    if (cs == nullptr) {
      // A mapped subsurface we do not frame: the protocol's "visible".
      inhibited = true;
      break;
    }
    if (surfaces != nullptr && surfaces->visible(*cs)) {
      inhibited = true;
      break;
    }
  }
  if (inhibited != idleInhibited) {
    idleInhibited = inhibited;
    // The timers count from the last activity, and the time a video played
    // was not idle time: resume from now, not from before it started.
    if (!inhibited) lastActivityMs = monotonicMs();
    armIdleTimer();
  }
  if (idleNotify != nullptr) {
    wlr_idle_notifier_v1_set_inhibited(idleNotify, inhibited);
  }
}

// ─── Idle, screen power and the session lock ─────────────────────────────────

void Server::initLock(wl_event_loop *loop) {
  lastActivityMs = monotonicMs();
  lockUser = lava::lockUserName();

  // Black, and far larger than any arrangement of screens, so an output
  // plugged in while locked is covered without anybody resizing anything.
  static constexpr float kBlack[4] = {0.f, 0.f, 0.f, 1.f};
  constexpr int kReach = 1 << 15;
  lockCurtain =
      wlr_scene_rect_create(workspaces.lock, 2 * kReach, 2 * kReach, kBlack);
  if (lockCurtain != nullptr) {
    wlr_scene_node_set_position(&lockCurtain->node, -kReach, -kReach);
  }

  idleTimer = wl_event_loop_add_timer(loop, on_idle_timer, this);
  lockTimer = wl_event_loop_add_timer(loop, on_lock_timer, this);
  sleepRelease = wl_event_loop_add_timer(loop, on_sleep_release, this);
  if (::pipe2(lockAnswerFd, O_CLOEXEC | O_NONBLOCK) == 0) {
    lockAnswerSource = wl_event_loop_add_fd(loop, lockAnswerFd[0],
                                            WL_EVENT_READABLE, on_lock_answer,
                                            this);
  }

  // Not for a nested compositor: the session logind would name is the one
  // running outside this one. See `Logind`.
  if (!nested) {
    lava::Logind::Handlers handlers;
    handlers.lock = [this] { lockSession("logind"); };
    handlers.unlock = [this] { unlockSession("logind"); };
    handlers.prepareForSleep = [this](bool going) {
      if (!going) {
        // Awake again: hold the next suspend back too, so it gets the same
        // chance to lock first.
        if (config.idle.lockOnSuspend) logind.takeSleepDelay();
        // And light the screens: a resume is the user coming back.
        notifyIdleActivity();
        return;
      }
      if (!config.idle.lockOnSuspend) return;
      lockSession("suspend");
      // The curtain is a scene node and goes out with the next frame on every
      // output. A short wait covers that; logind's own limit covers a
      // compositor that never gets round to it.
      if (sleepRelease != nullptr) {
        wl_event_source_timer_update(sleepRelease, 250);
      } else {
        logind.releaseSleepDelay();
      }
    };
    if (logind.start(loop, std::move(handlers)) && config.idle.lockOnSuspend) {
      logind.takeSleepDelay();
    }
  }

  armIdleTimer();
}

void Server::armIdleTimer() {
  if (idleTimer == nullptr) return;
  const lava::IdleConfig &idle = config.idle;
  const int64_t now = monotonicMs();
  int64_t next = 0;  // ms from now; 0 = nothing to wait for
  auto consider = [&](uint32_t limitSeconds, int64_t since) {
    if (limitSeconds == 0) return;
    const int64_t due = since + int64_t{limitSeconds} * 1000 - now;
    const int64_t wait = due > 0 ? due : 1;
    if (next == 0 || wait < next) next = wait;
  };
  if (locked) {
    if (!screensOff) {
      const uint32_t limit =
          idle.screenOffLocked != 0 ? idle.screenOffLocked : idle.screenOffAfter;
      consider(limit, std::max(lastActivityMs, lockedAtMs));
    }
  } else if (!idleInhibited) {
    consider(idle.lockAfter, lastActivityMs);
    if (!screensOff) consider(idle.screenOffAfter, lastActivityMs);
  }
  // Clamped to an int of ms, and checked at least once a minute anyway: a
  // tick that finds nothing due re-arms for what is left, which is what
  // makes activity cost a timestamp rather than a timer update.
  if (next == 0 || next > 60'000) next = 60'000;
  wl_event_source_timer_update(idleTimer, static_cast<int>(next));
}

void Server::idleTick() {
  const lava::IdleConfig &idle = config.idle;
  const int64_t now = monotonicMs();
  if (locked) {
    const uint32_t limit =
        idle.screenOffLocked != 0 ? idle.screenOffLocked : idle.screenOffAfter;
    const int64_t since = std::max(lastActivityMs, lockedAtMs);
    if (limit != 0 && !screensOff && now - since >= int64_t{limit} * 1000) {
      setScreensPowered(false);
    }
  } else if (!idleInhibited) {
    const int64_t idleFor = now - lastActivityMs;
    if (idle.lockAfter != 0 && idleFor >= int64_t{idle.lockAfter} * 1000) {
      lockSession("idle");
    }
    // Checked after a possible lock rather than instead of it: with
    // `screen-off` shorter than `lock` the screens go out first and the lock
    // follows on time behind them.
    if (!locked && idle.screenOffAfter != 0 && !screensOff &&
        idleFor >= int64_t{idle.screenOffAfter} * 1000) {
      setScreensPowered(false);
    }
  }
  armIdleTimer();
}

int Server::on_idle_timer(void *data) {
  static_cast<Server *>(data)->idleTick();
  return 0;
}

void Server::setScreensPowered(bool on) {
  if (on == !screensOff) return;
  screensOff = !on;
  for (Output *output : outputs) {
    if (output->wlr == nullptr) continue;
    // Only what this turned off comes back on, so a screen the config
    // disabled stays disabled however the idle state goes.
    if (on && !output->poweredDown) continue;
    if (!on && !output->wlr->enabled) continue;
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, on);
    if (!wlr_output_commit_state(output->wlr, &state)) {
      wlr_log(WLR_ERROR, "idle: could not turn %s %s", output->wlr->name,
              on ? "on" : "off");
    } else {
      output->poweredDown = !on;
      if (on) wlr_output_schedule_frame(output->wlr);
    }
    wlr_output_state_finish(&state);
  }
  wlr_log(WLR_INFO, "idle: screens %s", on ? "on" : "off");
  // Nothing is being drawn while they are off, so a cache betting that
  // something will be is betting on nothing.
  syncImageSpeculation();
  if (locked) postLockState(lockChecking ? kLockChecking : kLockLocked);
  armIdleTimer();
}

void Server::lockSession(const char *why) {
  if (locked) return;
  locked = true;
  ++lockGeneration;
  lockFailures = 0;
  lockMessage.clear();
  lockChecking = false;
  lockStarts = 0;
  lockedAtMs = monotonicMs();

  // Everything in flight belongs to a desktop that is about to be covered.
  // A menu would stay up under the curtain with a grab on it; a held key
  // would go on repeating into a window; the switcher waits for a modifier
  // release that now goes elsewhere.
  closeContextMenu();
  stopKeyRepeat();
  switcherHold = 0;
  drag = Drag::None;
  pendingMove = false;
  pointerTarget = 0;
  pointerGrabbed = false;
  leaveClientSurface(0);

  // Remembered so unlocking hands the keyboard back where it was, then taken
  // from every Wayland client: the curtain stops them being seen, and this
  // stops them hearing a key that is already down.
  lockPreviousFrame = 0;
  if (wlr_surface *had = seat->keyboard_state.focused_surface) {
    for (FramedWindow *window : toplevels) {
      if (window->focusSurface() == had) {
        lockPreviousFrame = window->frameId;
        break;
      }
    }
  }
  // A drag-and-drop running now would end on a release nobody delivers;
  // cancelling it is what a drag does when its target goes away.
  if (seat->drag != nullptr) wlr_seat_pointer_end_grab(seat);
  activatePointerConstraint(nullptr);
  wlr_seat_keyboard_notify_clear_focus(seat);
  wlr_seat_pointer_notify_clear_focus(seat);
  wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");

  wlr_scene_node_raise_to_top(&workspaces.lock->node);
  wlr_scene_node_set_enabled(&workspaces.lock->node, true);
  logind.setLockedHint(true);
  wlr_log(WLR_INFO, "lock: locked (%s)", why);

  startLockScreen();
  if (lockTimer != nullptr) wl_event_source_timer_update(lockTimer, 1000);
  armIdleTimer();
}

void Server::unlockSession(const char *why) {
  if (!locked) return;
  locked = false;
  ++lockGeneration;
  lockChecking = false;
  lockToken.clear();
  stopKeyRepeat();
  if (lockTimer != nullptr) wl_event_source_timer_update(lockTimer, 0);

  // The surface going is what ends the lock screen: its input stream is its
  // lease. The signal is for one that has stopped listening to it.
  if (lockSurfaceId != 0 && surfaces != nullptr) {
    surfaces->destroySurface(lockSurfaceId);
  }
  lockSurfaceId = 0;
  if (const pid_t pid = g_lockPid.load(); pid > 0) ::kill(pid, SIGTERM);

  wlr_scene_node_set_enabled(&workspaces.lock->node, false);
  logind.setLockedHint(false);
  wlr_log(WLR_INFO, "lock: unlocked (%s)", why);

  // The keyboard goes back where it was. A Lava window never lost it —
  // `focusedByWorkspace` was not touched, only bypassed — so only a Wayland
  // one has to be given it again.
  if (focusedSurface() == 0 && lockPreviousFrame != 0 && surfaces != nullptr) {
    if (ClientSurface *frame = surfaces->find(lockPreviousFrame)) {
      if (frame->isForeign() && frame->workspace == workspaces.current) {
        focus(frame->window);
      }
    }
  }
  lockPreviousFrame = 0;
  setScreensPowered(true);
  lastActivityMs = monotonicMs();
  update_pointer_focus(0);
  armIdleTimer();
}

void Server::startLockScreen() {
  const std::string &program = config.shell.lock;
  if (program.empty() || program == "off") {
    wlr_log(WLR_INFO,
            "lock: no lock screen configured; the session stays locked "
            "until `loginctl unlock-session`");
    return;
  }
  // Whatever is left of the last one: still running and not drawing, or
  // drawing a surface the token below will no longer open.
  if (const pid_t pid = g_lockPid.exchange(-1); pid > 0) ::kill(pid, SIGKILL);
  if (lockSurfaceId != 0 && surfaces != nullptr) {
    surfaces->destroySurface(lockSurfaceId);
    lockSurfaceId = 0;
  }

  lockToken = freshLockToken();
  if (lockToken.empty()) {
    wlr_log(WLR_ERROR, "lock: no randomness for a token; not starting %s",
            program.c_str());
    return;
  }

  const std::string path = lava::ShellSupervisor::programPath(program);
  std::vector<std::string> env;
  for (char **e = environ; e != nullptr && *e != nullptr; ++e) {
    if (std::strncmp(*e, "LAVA_LOCK_TOKEN=", 16) == 0) continue;
    env.emplace_back(*e);
  }
  env.push_back("LAVA_LOCK_TOKEN=" + lockToken);
  std::vector<char *> envp;
  envp.reserve(env.size() + 1);
  for (std::string &entry : env) envp.push_back(entry.data());
  envp.push_back(nullptr);
  std::string argv0 = path;
  char *argv[] = {argv0.data(), nullptr};

  pid_t pid = -1;
  lockStartedAt = monotonicMs();
  ++lockStarts;
  const int error =
      lava::ShellSupervisor::spawnAtHome(&pid, argv0.c_str(), argv, envp.data());
  // The token is in the child now; this copy of the environment is not.
  for (std::string &entry : env) lava::wipe(entry);
  if (error != 0) {
    wlr_log(WLR_ERROR, "lock: could not start %s: %s", path.c_str(),
            std::strerror(error));
    return;
  }
  g_lockPid = pid;
  wlr_log(WLR_INFO, "lock: started %s (pid %d)", path.c_str(),
          static_cast<int>(pid));
  std::thread([pid] {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    pid_t expected = pid;
    g_lockPid.compare_exchange_strong(expected, -1);
  }).detach();
}

int Server::on_lock_timer(void *data) {
  auto *server = static_cast<Server *>(data);
  if (!server->locked) return 0;
  wl_event_source_timer_update(server->lockTimer, 1000);
  if (server->lockSurfaceId != 0) return 0;
  const std::string &program = server->config.shell.lock;
  if (program.empty() || program == "off") return 0;

  // No surface: never drew, or drew and died (its surface goes with its
  // input stream). Started again once it has had its grace, and no sooner
  // than the backoff says.
  const int64_t since = monotonicMs() - server->lockStartedAt;
  const uint32_t doublings = std::min<uint32_t>(server->lockStarts, 5);
  const int64_t backoff = std::min<int64_t>(
      kLockRestartMinMs << (doublings > 0 ? doublings - 1 : 0),
      kLockRestartMaxMs);
  const bool running = g_lockPid.load() > 0;
  if (running && since < kLockStartGraceMs) return 0;
  if (since < backoff) return 0;
  wlr_log(WLR_ERROR, "lock: lock screen %s; starting it again",
          running ? "has not drawn" : "is gone");
  server->startLockScreen();
  return 0;
}

void Server::lockClientJoined() {
  postLockState(lockChecking ? kLockChecking : kLockLocked);
}

void Server::postLockState(uint32_t status) {
  if (control == nullptr) return;
  lava::LockInfo info;
  info.status = status;
  info.failures = lockFailures;
  info.user = lockUser;
  info.message = lockMessage;
  info.screensOff = screensOff;
  // No keyboard, nothing to warn about: a missing Num Lock is not an off one.
  info.numLock = true;
  if (wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
      keyboard != nullptr && keyboard->xkb_state != nullptr) {
    xkb_state *state = keyboard->xkb_state;
    info.capsLock = xkb_state_mod_name_is_active(
                        state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
    info.numLock = xkb_state_mod_name_is_active(
                       state, XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED) > 0;
    // Named only when there is a choice: with one layout the name is noise.
    if (xkb_keymap_num_layouts(keyboard->keymap) > 1) {
      const xkb_layout_index_t active =
          xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);
      if (const char *name = xkb_keymap_layout_get_name(keyboard->keymap,
                                                        active)) {
        info.layout = name;
      }
    }
  }
  lockToldCaps = info.capsLock;
  lockToldNum = info.numLock;
  lockToldLayout = info.layout;
  control->postLockState(info);
}

void Server::syncLockIndicators() {
  if (!locked) return;
  wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
  if (keyboard == nullptr || keyboard->xkb_state == nullptr) return;
  xkb_state *state = keyboard->xkb_state;
  const bool caps = xkb_state_mod_name_is_active(
                        state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
  const bool num = xkb_state_mod_name_is_active(
                       state, XKB_MOD_NAME_NUM, XKB_STATE_MODS_LOCKED) > 0;
  std::string layout;
  if (xkb_keymap_num_layouts(keyboard->keymap) > 1) {
    const xkb_layout_index_t active =
        xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE);
    if (const char *name = xkb_keymap_layout_get_name(keyboard->keymap, active)) {
      layout = name;
    }
  }
  if (caps == lockToldCaps && num == lockToldNum && layout == lockToldLayout) {
    return;
  }
  postLockState(lockChecking ? kLockChecking : kLockLocked);
}

void Server::lockAttempt(uint32_t surfaceId, std::string password) {
  if (!locked || surfaceId != lockSurfaceId || lockChecking ||
      lockAnswerFd[1] < 0) {
    lava::wipe(password);
    return;
  }
  lockChecking = true;
  lockMessage.clear();
  postLockState(kLockChecking);
  // Off the loop: a wrong password costs PAM's fail delay, seconds of it,
  // and the desktop has to go on drawing — the lock screen's spinner most of
  // all. The answer comes back through the pipe tagged with the lock it was
  // for.
  const uint64_t generation = lockGeneration;
  const int answerFd = lockAnswerFd[1];
  std::thread([user = lockUser, password = std::move(password), generation,
               answerFd]() mutable {
    LockAnswer answer{};
    answer.generation = generation;
    std::string said;
    answer.ok = lava::checkPassword(user, password, said) ? 1 : 0;
    std::snprintf(answer.message, sizeof answer.message, "%s", said.c_str());
    // One write, well under PIPE_BUF, so it arrives whole or not at all.
    [[maybe_unused]] ssize_t written = ::write(answerFd, &answer, sizeof answer);
  }).detach();
}

int Server::on_lock_answer(int fd, uint32_t, void *data) {
  auto *server = static_cast<Server *>(data);
  LockAnswer answer{};
  while (::read(fd, &answer, sizeof answer) == sizeof answer) {
    answer.message[sizeof answer.message - 1] = '\0';
    server->finishLockCheck(answer.generation, answer.ok != 0, answer.message);
  }
  return 0;
}

void Server::finishLockCheck(uint64_t generation, bool ok,
                             std::string message) {
  // An answer for a lock that has already ended — logind unlocked it while
  // PAM was thinking — must not end the one after it.
  if (!locked || generation != lockGeneration) return;
  lockChecking = false;
  lockMessage = std::move(message);
  if (ok) {
    postLockState(kLockUnlocked);
    unlockSession("password");
    return;
  }
  ++lockFailures;
  wlr_log(WLR_INFO, "lock: wrong password (%u this lock)", lockFailures);
  postLockState(kLockRejected);
}

int Server::on_sleep_release(void *data) {
  static_cast<Server *>(data)->logind.releaseSleepDelay();
  return 0;
}

ClientSurface *Server::lockSurfaceAtCursor(double &sx, double &sy) {
  if (surfaces == nullptr || lockSurfaceId == 0) return nullptr;
  ClientSurface *surface = surfaces->find(lockSurfaceId);
  if (surface == nullptr || !surfaces->visible(*surface)) return nullptr;
  sx = cursor->x - surface->x;
  sy = cursor->y - surface->contentY();
  if (sx < 0 || sy < 0 || sx >= surface->width || sy >= surface->height) {
    return nullptr;
  }
  return surface;
}

void Server::lockedPointerMotion() {
  double sx = 0, sy = 0;
  ClientSurface *surface = lockSurfaceAtCursor(sx, sy);
  leaveClientSurface(surface != nullptr ? surface->id : 0);
  wlr_seat_pointer_notify_clear_focus(seat);
  if (surface == nullptr) {
    wlr_cursor_set_xcursor(cursor, cursor_mgr, "default");
    return;
  }
  surface->canvas->pointerMove(static_cast<float>(sx), static_cast<float>(sy));
  surfaces->pump(*surface);
  setClientCursor(surface->cursorShape);
}

void Server::lockedPointerButton(bool pressed, int32_t button) {
  if (surfaces == nullptr) return;
  if (pressed) {
    double sx = 0, sy = 0;
    ClientSurface *surface = lockSurfaceAtCursor(sx, sy);
    pointerTarget = surface != nullptr ? surface->id : 0;
    if (surface == nullptr) return;
    surface->canvas->pointerButton(button, true, static_cast<float>(sx),
                                   static_cast<float>(sy), pointer_mods(seat));
    surfaces->pump(*surface);
    return;
  }
  // The release goes where the press went, as everywhere else — and only if
  // that was the lock screen.
  if (pointerTarget == 0 || pointerTarget != lockSurfaceId) return;
  ClientSurface *target = surfaces->find(pointerTarget);
  pointerTarget = 0;
  if (target == nullptr) return;
  target->canvas->pointerButton(
      button, false, static_cast<float>(cursor->x - target->x),
      static_cast<float>(cursor->y - target->contentY()), pointer_mods(seat));
  surfaces->pump(*target);
}

void Server::lockedPointerAxis(float dx, float dy) {
  double sx = 0, sy = 0;
  ClientSurface *surface = lockSurfaceAtCursor(sx, sy);
  if (surface == nullptr) return;
  surface->canvas->pointerScroll(dx, dy, pointer_mods(seat));
  surfaces->pump(*surface);
}

void Server::syncImageSpeculation() {
  if (surfaces == nullptr) return;

  // `LAVA_IMAGE_SPECULATION=0` pins the cache to standing down and `=1` pins
  // it on, whatever the screens are doing. Neither is a setting to run a
  // desktop with: it exists because the state this function computes is
  // otherwise reachable only by putting a real fullscreen game on a real DRM
  // output, and a behaviour that cannot be entered on purpose cannot be
  // measured.
  static const char *pinned = std::getenv("LAVA_IMAGE_SPECULATION");
  if (pinned != nullptr) {
    surfaces->setImageSpeculation(std::string_view(pinned) != "0");
    return;
  }

  bool anyScanout = false;
  bool anyDesktop = false;
  for (const Output *output : outputs) {
    if (output->wlr == nullptr || !output->wlr->enabled) continue;
    if (output->scanningOut) {
      anyScanout = true;
    } else {
      anyDesktop = true;
    }
  }
  // A compositor with no enabled output at all — headless before a mode is
  // set, every screen off — keeps the cache: there is nothing on the GPU to
  // stand aside for, and the desktop is a frame away from being drawn again.
  surfaces->setImageSpeculation(!anyScanout || anyDesktop);
}

ClientSurface *Server::surfaceFromWl(wlr_surface *surface) {
  if (surfaces == nullptr) return nullptr;
  return surfaces->findByWlSurface(surface);
}

void Server::activateSurface(ClientSurface &surface, bool gesture) {
  if (surface.furniture() || locked) return;
  if (surfaces != nullptr) surfaces->setMinimized(surface, false);
  if (!gesture) {
    // Raised where it stands. A call window on this workspace comes to the
    // front and is on screen, which is the whole of what the client asked
    // for; what it does not get is the user dragged to another workspace or
    // the keyboard taken out from under whatever they were typing into.
    // Chromium mints seat-less tokens for a window it never received input
    // for, so this is the ordinary path and not the odd one.
    if (surfaces != nullptr) surfaces->raise(surface);
    return;
  }
  if (surface.workspace != workspaces.current) {
    switchWorkspace(surface.workspace);
  }
  focusSurface(surface);
  update_pointer_focus(0);
}

void Server::on_request_activate(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_xdg_activation_v1_request_activate_event *>(data);
  if (event == nullptr || event->surface == nullptr) return;
  // wlroots hands us the event for any token the client committed, and it
  // does not care how that token was obtained. A seat on the token means it
  // was minted against a real input event — a click on a notification, a
  // launcher, a panel — and is a user gesture. Without one, any client
  // could pull the user to another workspace and take the keyboard at a
  // moment of its own choosing.
  const bool gesture = event->token != nullptr && event->token->seat != nullptr &&
                       event->token->seat == server->seat;
  if (ClientSurface *cs = server->surfaceFromWl(event->surface)) {
    server->activateSurface(*cs, gesture);
    return;
  }
  // Not mapped yet. Remember so `on_map` raises it instead of whoever
  // happened to have the keyboard while it was being created.
  wlr_surface *root = wlr_surface_get_root_surface(event->surface);
  wlr_xdg_surface *xdg = wlr_xdg_surface_try_from_wlr_surface(root);
  if (xdg == nullptr || xdg->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return;
  auto *tree = static_cast<wlr_scene_tree *>(xdg->data);
  if (tree == nullptr || tree->node.data == nullptr) return;
  auto *toplevel =
      static_cast<Toplevel *>(static_cast<FramedWindow *>(tree->node.data));
  toplevel->pendingActivate = true;
  toplevel->pendingActivateGesture = gesture;
}

void Server::on_new_idle_inhibitor(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *wlr = static_cast<wlr_idle_inhibitor_v1 *>(data);
  if (wlr == nullptr) return;
  auto inh = std::make_unique<IdleInhibitor>();
  inh->server = server;
  inh->wlr = wlr;
  inh->destroy.attach(&wlr->events.destroy, inh.get(), IdleInhibitor::on_destroy);
  server->idleInhibitors.push_back(std::move(inh));
  server->syncIdleInhibit();
}

bool Server::serverDecorated(wlr_xdg_toplevel *toplevel) const {
  if (decorations == nullptr || toplevel == nullptr) return true;
  wlr_xdg_toplevel_decoration_v1 *decoration = nullptr;
  wl_list_for_each(decoration, &decorations->decorations, link) {
    if (decoration->toplevel != toplevel) continue;
    // What we actually told it, not merely that it asked. A client that
    // requested client side has been answered client side and is drawing its
    // own header; framing it anyway is how a window gets two title bars.
    const auto *ours = static_cast<const ToplevelDecoration *>(decoration->data);
    return ours == nullptr || ours->serverSide;
  }
  // Never bound the protocol at all. Toolkits that do this — GTK — draw their
  // own and have no way to be told otherwise, so a frame here would be the
  // second one.
  return false;
}

void Server::focusSurface(ClientSurface &surface) {
  if (surfaces == nullptr) return;
  // See `focus`.
  if (locked) return;
  // A panel is not a window and clicking one does not change which window the
  // user is in. This is what a desktop means by a panel — layer-shell spells
  // it `keyboard_interactivity: none` — and here it is load-bearing rather
  // than a nicety: the panel *is* the global menu, so a click on a menu title
  // that made the panel active would replace the menu being opened with the
  // panel's own, which has no items. The menu vanished as it was clicked.
  //
  // The press still reaches the panel; only focus stays where it was. Which
  // also means the keyboard stays in the window the user was typing in, which
  // is what they expect from clicking a menu.
  //
  // The cost is a panel that wants the keyboard — a launcher with a search
  // field — cannot have it. That wants an interactivity flag on
  // `CreatePanel`, not an exception here.
  if (surface.panel) return;

  // A menu already has the keyboard — `showMenu` handed it over when the menu
  // was placed — and must not become the "active window": the window the menu
  // is *about* keeps its title-bar highlight and its place on the panel's
  // global menu, which is what a menu about that window should look like.
  if (surface.menu) return;

  // The switcher takes the keyboard without becoming the "active window".
  // The previous app keeps its title-bar highlight and stays focused in
  // the dock; only input is redirected. A panel already works this way
  // because it never takes the keyboard at all — the switcher is the one
  // overlay that needs both.
  if (surface.appId == kSwitcherAppId) {
    surfaces->raise(surface);
    setFocusedSurface(surface.id);
    wlr_seat_keyboard_notify_clear_focus(seat);
    dismissSwitcherOnMapIfNeeded(surface);
    return;
  }

  recordFocus(surface);
  surfaces->setFocused(surface.id);
  surfaces->raise(surface);
  if (surface.isForeign()) {
    // A foreign window takes the keyboard through the seat, and no client
    // surface may hold it at the same time — both focused would deliver every
    // key twice. `focus` is also where a modal dialog takes the keyboard
    // instead of the window it is blocking.
    setFocusedSurface(0);
    focus(surface.window);
    return;
  }
  setFocusedSurface(surface.id);
  wlr_seat_keyboard_notify_clear_focus(seat);
}

void Server::beginSwitcherSession(uint32_t holdMask) {
  switcherHold = holdMask;
  switcherDismissOnMap = false;
}

void Server::dismissSwitcherOnMapIfNeeded(ClientSurface &surface) {
  if (!switcherDismissOnMap) return;
  switcherDismissOnMap = false;
  switcherHold = 0;
  // Never shown: the hold key was already up. Closing is the whole session.
  if (surfaces != nullptr) surfaces->requestClose(surface);
}

void Server::onSwitcherHoldReleased() {
  const uint32_t hold = switcherHold;
  switcherHold = 0;
  if (hold == 0) return;
  if (surfaces != nullptr) {
    if (surfaces->findByAppId(kSwitcherAppId) != nullptr) {
      injectSwitcherCommit();
      return;
    }
  }
  // Still capturing / not mapped. Kill it so a shelf never flashes after
  // the user already let go.
  const pid_t pid = g_switcherPid.exchange(-1);
  if (pid > 0) {
    kill(pid, SIGTERM);
    return;
  }
  switcherDismissOnMap = true;
}

void Server::injectSwitcherCommit() {
  if (surfaces == nullptr) return;
  ClientSurface *surface = surfaces->findByAppId(kSwitcherAppId);
  if (surface == nullptr || !surface->canvas) return;
  // Left Control release, no mods — the client treats any hold-mod up as
  // commit. 341 is GLFW_KEY_LEFT_CONTROL, matching `KeyCode.leftControl`.
  surface->canvas->keyEvent(341, 0, 0);
  surfaces->pump(*surface);
}

wlr_output *Server::cursorOutput() const {
  if (output_layout == nullptr || cursor == nullptr) return nullptr;
  return wlr_output_layout_output_at(output_layout, cursor->x, cursor->y);
}

void Server::toggleShowDesktop() {
  if (surfaces == nullptr) return;
  wlr_output *target = cursorOutput();
  if (surfaces->desktopShown(target)) {
    const uint32_t front = surfaces->restoreDesktop(target);
    if (ClientSurface *surface = surfaces->find(front)) {
      focusSurface(*surface);
    } else if (target == nullptr) {
      focus(frontToplevel(workspaces.current));
    }
    update_pointer_focus(0);
    return;
  }
  hideAllWindows(target);
}

void Server::hideAllWindows(wlr_output *output) {
  if (surfaces == nullptr) return;
  surfaces->hideDesktop(output);
  // Clear keyboard focus when hiding everything or when the focused window was
  // just hidden. A window left visible on another monitor keeps its focus.
  ClientSurface *focused = surfaces->find(surfaces->focusedId());
  if (output == nullptr || focused == nullptr || focused->minimized) {
    setFocusedSurface(0);
    surfaces->setFocused(0);
    wlr_seat_keyboard_notify_clear_focus(seat);
  }
  update_pointer_focus(0);
}

void Server::restoreAllWindows() {
  if (surfaces == nullptr) return;
  ClientSurface *front = surfaces->restoreAllMinimized();
  if (front == nullptr) return;
  focusSurface(*front);
  update_pointer_focus(0);
}

void Server::minimizeSurface(ClientSurface &surface) {
  if (surfaces == nullptr || surface.furniture()) return;
  const uint32_t workspace = surface.workspace;
  const uint32_t id = surface.id;
  // The dialog blocking this window goes away with it, and so does the window
  // a blocking dialog is standing in front of. Minimizing only one end does
  // not even stick: focus falls to the other end, and the raise that comes
  // with focusing it pulls what was just put away straight back out.
  const std::vector<uint32_t> group = surfaces->modalGroupOf(surface);
  const auto inGroup = [&group](uint32_t which) {
    return std::find(group.begin(), group.end(), which) != group.end();
  };
  // Asked of the whole group, not just the window named: minimizing a window
  // whose dialog holds the keyboard still leaves nobody holding it.
  const bool hadFocus =
      inGroup(focusedSurface()) || inGroup(surfaces->focusedId());
  {
    // One announcement for the group, so a panel does not draw the parent
    // going away and then the dialog going away.
    SurfaceRegistry::BulkChange batch(*surfaces);
    for (uint32_t member : group) {
      ClientSurface *s = surfaces->find(member);
      if (s == nullptr || s->minimized) continue;
      surfaces->setMinimized(*s, true);
      if (s->isForeign()) s->window->activate(false);
    }
  }
  // A drag on a window that just vanished would go on moving it invisibly.
  if (drag != Drag::None && inGroup(dragSurface)) drag = Drag::None;
  if (pendingMove && inGroup(pendingSurface)) pendingMove = false;
  // Somebody has to have the keyboard, and the window that had it
  // before this one is the one the user is now looking at. Every member of the
  // group is minimized by now, so `restoreFocus` skips them all and lands on
  // whatever was behind.
  if (hadFocus) {
    restoreFocus(workspace, id);
  }
  update_pointer_focus(0);
}

// The two control-plane verbs that need the pointer and the seat, which live
// on `Server` — so they are defined here, below it, rather than inline with
// the rest of the registry.

bool SurfaceRegistry::beginMove(uint32_t id) {
  ClientSurface *surface = find(id);
  if (surface == nullptr) return false;
  // True means "the surface is yours", not "the drag started": a client that
  // asked with no button down has made a harmless mistake, and turning it
  // into `SurfaceNotFound` would say something false about the window.
  if (server_ == nullptr || server_->pointerButtonsDown == 0 || surface->panel ||
      surface->fixedFrame) {
    return true;
  }
  if (surface->maximized || surface->fullscreen) {
    // A press can still be a single click or the start of a double-click.
    // Wait for motion before restoring the window to start a drag.
    server_->armInteractiveMove(*surface, true);
  } else {
    server_->beginInteractiveMove(*surface);
  }
  return true;
}

bool SurfaceRegistry::startDrag(uint32_t id,
                                const std::vector<std::string> &paths,
                                const DragChip &chip) {
  ClientSurface *surface = find(id);
  if (surface == nullptr) return false;
  // True means "the surface is yours", as for `beginMove`: no button down,
  // nothing selected, or a drag already running are harmless mistakes, and
  // none of them says anything about the window.
  if (server_ != nullptr && !paths.empty()) {
    server_->startFileDrag(*surface, paths, chip);
  }
  return true;
}

bool SurfaceRegistry::activateWindow(uint32_t id) {
  ClientSurface *surface = find(id);
  if (surface == nullptr || surface->panel) return false;
  // Restore first: raising and focusing a hidden window would leave the shell
  // showing it as active and the screen showing nothing.
  setMinimized(*surface, false);
  if (server_ != nullptr) {
    server_->focusSurface(*surface);
    server_->update_pointer_focus(0);
  } else {
    raise(*surface);
    setFocused(id);
  }
  // Deliberately not switching workspace to follow it — see `ActivateWindow`.
  return true;
}

void SurfaceRegistry::setCursor(uint32_t id, uint32_t shape) {
  ClientSurface *surface = find(id);
  if (surface == nullptr) return;
  if (surface->cursorShape == shape) return;
  surface->cursorShape = shape;
  // Applied now rather than at the next pointer motion: the client sends this
  // *because* the pointer crossed into something, and by then the pointer has
  // usually stopped moving. Waiting for motion would mean the cursor only
  // changed on the way back out.
  if (server_ != nullptr) server_->applyCursorFor(*surface);
}

bool SurfaceRegistry::lockPointer(uint32_t id, bool locked) {
  ClientSurface *surface = find(id);
  if (surface == nullptr) return false;
  if (server_ != nullptr) server_->setPointerLock(*surface, locked);
  return true;
}

bool SurfaceRegistry::minimize(uint32_t id) {
  ClientSurface *surface = find(id);
  if (surface == nullptr) return false;
  if (server_ != nullptr) {
    server_->minimizeSurface(*surface);
  } else {
    setMinimized(*surface, true);
  }
  return true;
}

ClientSurface *Server::pointerLockHolder() {
  if (pointerLock == 0 || surfaces == nullptr) return nullptr;
  ClientSurface *surface = surfaces->find(pointerLock);
  // Both kinds of focus: the first is which Lava surface keys go to, and it
  // keeps naming one while a foreign window is the active one.
  if (surface != nullptr && !locked && !menuIsOpen() &&
      focusedSurface() == surface->id && surfaces->focusedId() == surface->id) {
    return surface;
  }
  breakPointerLock();
  return nullptr;
}

void Server::breakPointerLock() {
  const uint32_t id = std::exchange(pointerLock, 0u);
  if (id == 0 || control == nullptr) return;
  control->postInput(
      id, static_cast<uint32_t>(canvas::InputEventKind::pointerUnlocked), 0.f,
      0.f, 0, 0);
  update_pointer_focus(0);
}

void Server::setPointerLock(ClientSurface &surface, bool on) {
  if (!on) {
    if (pointerLock != surface.id) return;
    pointerLock = 0;
    // The image and the hover for wherever it was left.
    update_pointer_focus(0);
    return;
  }
  if (pointerLock == surface.id) return;
  if (pointerLock != 0) breakPointerLock();
  // Nothing in it is under the pointer from here on, so nothing stays lit.
  if (surface.canvas) {
    surface.canvas->pointerMove(-1.f, -1.f);
    surfaces->pump(surface);
  }
  pointerLock = surface.id;
  lockAbsKnown = false;
  // Refuses a surface without the keyboard, by the same road that ends one.
  if (pointerLockHolder() != nullptr) wlr_cursor_unset_image(cursor);
}

void Server::postLockedMotion(ClientSurface &surface, double dx, double dy) {
  if (control == nullptr || (dx == 0 && dy == 0)) return;
  control->postInput(
      surface.id, static_cast<uint32_t>(canvas::InputEventKind::pointerDelta),
      static_cast<float>(dx), static_cast<float>(dy), 0, 0);
}

void Server::leaveClientSurface(uint32_t nowOver) {
  if (surfaces == nullptr || control == nullptr) return;
  if (pointerOver != 0 && pointerOver != nowOver) {
    if (ClientSurface *left = surfaces->find(pointerOver)) {
      if (left->canvas) {
        // The renderer's own hover has to be cleared as well, or the tint it
        // owns outlives the pointer that caused it.
        left->canvas->pointerMove(-1.f, -1.f);
        surfaces->pump(*left);
      }
      control->postInput(
          pointerOver,
          static_cast<uint32_t>(canvas::InputEventKind::pointerLeave), 0.f, 0.f,
          0, 0);
    }
  }
  pointerOver = nowOver;

  // A drag crossing from one of our surfaces to anything else: the one it
  // left hears so. Apart from the pointer's own leave because a drag is a
  // question the surface may answer — a folder lights up, a tab opens — and
  // an answer left standing after the drag has gone is a lie.
  if (seat != nullptr && seat->drag != nullptr && dragOverSurface != 0 &&
      dragOverSurface != nowOver) {
    endDragOver();
  }
}

bool Server::route_pointer(uint32_t kind, int32_t button, int32_t mods) {
  if (surfaces == nullptr || control == nullptr) return false;
  double sx = 0, sy = 0;
  ClientSurface *surface = surfaces->at(cursor->x, cursor->y, sx, sy);

  // The surface the pointer *was* over hears that it left. Without it a client
  // sees only the last position inside itself and has to assume the pointer is
  // still there: hovers stay lit after the cursor has gone, and a dock that
  // reveals itself on approach never learns to hide.
  leaveClientSurface(surface != nullptr ? surface->id : 0);

  if (surface == nullptr) return false;
  // Through the renderer, not around it — the hover under this pointer is its
  // to answer. See the input section of `CanvasSurface`.
  if (kind == static_cast<uint32_t>(canvas::InputEventKind::mouseMove)) {
    surface->canvas->pointerMove(static_cast<float>(sx),
                                 static_cast<float>(sy));
    // And where the drag is, when one is over it. Only for a drag that
    // offers files: dragging selected text across a window must not open its
    // tabs.
    const auto offersFiles = [](wlr_data_source *source) {
      if (source == nullptr) return false;
      auto **types = static_cast<char **>(source->mime_types.data);
      const size_t count = source->mime_types.size / sizeof(char *);
      for (size_t i = 0; i < count; ++i) {
        if (types[i] != nullptr && std::strcmp(types[i], "text/uri-list") == 0) {
          return true;
        }
      }
      return false;
    };
    if (seat != nullptr && seat->drag != nullptr &&
        offersFiles(seat->drag->source)) {
      dragOverSurface = surface->id;
      surface->canvas->dragOver(static_cast<float>(sx), static_cast<float>(sy));
    }
  }
  (void)button;
  (void)mods;
  surfaces->pump(*surface);
  return true;
}


void Server::on_cursor_motion(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_pointer_motion_event *>(data);
  server->notifyIdleActivity();

  // Relative motion is independent of the visible cursor. In particular it
  // must keep flowing while a locked pointer is stationary: this is the path
  // Xwayland uses for XI2 raw motion and therefore for first-person cameras.
  if (server->relativePointers != nullptr) {
    wlr_relative_pointer_manager_v1_send_relative_motion(
        server->relativePointers, server->seat,
        static_cast<uint64_t>(event->time_msec) * 1000u, event->delta_x,
        event->delta_y, event->unaccel_dx, event->unaccel_dy);
  }

  if (ClientSurface *held = server->pointerLockHolder()) {
    server->postLockedMotion(*held, event->delta_x, event->delta_y);
    return;
  }

  wlr_pointer_constraint_v1 *constraint = server->activePointerConstraint;
  if (constraint == nullptr ||
      constraint->type != WLR_POINTER_CONSTRAINT_V1_LOCKED) {
    double dx = event->delta_x;
    double dy = event->delta_y;
    if (constraint != nullptr &&
        constraint->type == WLR_POINTER_CONSTRAINT_V1_CONFINED) {
      const double sx = server->seat->pointer_state.sx;
      const double sy = server->seat->pointer_state.sy;
      double confinedX = sx;
      double confinedY = sy;
      if (wlr_region_confine(&constraint->region, sx, sy, sx + dx, sy + dy,
                             &confinedX, &confinedY)) {
        dx = confinedX - sx;
        dy = confinedY - sy;
      } else {
        dx = 0;
        dy = 0;
      }
    }
    wlr_cursor_move(server->cursor, &event->pointer->base, dx, dy);
  }
  server->update_pointer_focus(event->time_msec);
}

void Server::on_cursor_motion_absolute(wl_listener *listener, void *data) {
  auto *server =
      owner_of<Server>(listener);
  auto *event = static_cast<wlr_pointer_motion_absolute_event *>(data);
  server->notifyIdleActivity();
  if (ClientSurface *held = server->pointerLockHolder()) {
    double x = 0, y = 0;
    wlr_cursor_absolute_to_layout_coords(server->cursor, &event->pointer->base,
                                         event->x, event->y, &x, &y);
    if (server->lockAbsKnown) {
      server->postLockedMotion(*held, x - server->lockAbsX,
                               y - server->lockAbsY);
    }
    server->lockAbsX = x;
    server->lockAbsY = y;
    server->lockAbsKnown = true;
    return;
  }
  if (server->activePointerConstraint == nullptr ||
      server->activePointerConstraint->type !=
          WLR_POINTER_CONSTRAINT_V1_LOCKED) {
    wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x,
                             event->y);
  }
  server->update_pointer_focus(event->time_msec);
}

void Server::activatePointerConstraint(
    wlr_pointer_constraint_v1 *constraint) {
  if (constraint == activePointerConstraint) return;

  if (activePointerConstraint != nullptr) {
    wlr_pointer_constraint_v1 *old = activePointerConstraint;
    activePointerConstraint = nullptr;
    active_constraint_destroy.detach();
    wlr_pointer_constraint_v1_send_deactivated(old);
  }

  if (constraint == nullptr) return;
  activePointerConstraint = constraint;
  active_constraint_destroy.attach(&constraint->events.destroy, this,
                                   on_active_constraint_destroy);
  wlr_pointer_constraint_v1_send_activated(constraint);
}

void Server::on_new_pointer_constraint(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *constraint = static_cast<wlr_pointer_constraint_v1 *>(data);
  if (server->seat->pointer_state.focused_surface == constraint->surface) {
    server->activatePointerConstraint(constraint);
  }
}

void Server::on_pointer_focus_change(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_seat_pointer_focus_change_event *>(data);
  wlr_pointer_constraint_v1 *constraint = nullptr;
  if (event->new_surface != nullptr && server->pointerConstraints != nullptr) {
    constraint = wlr_pointer_constraints_v1_constraint_for_surface(
        server->pointerConstraints, event->new_surface, server->seat);
  }
  server->activatePointerConstraint(constraint);
}

void Server::on_active_constraint_destroy(wl_listener *listener, void *) {
  auto *server = owner_of<Server>(listener);
  server->active_constraint_destroy.detach();
  server->activePointerConstraint = nullptr;
}

void Server::on_cursor_button(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_pointer_button_event *>(data);
  const bool waking = server->screensOff;
  server->notifyIdleActivity();
  // A click at a dark screen is the same as a key at one: a way to wake it,
  // not a click on whatever turns out to be under the pointer.
  if (waking && event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
    server->wakeButton = event->button;
    return;
  }
  if (server->wakeButton != 0 && server->wakeButton == event->button &&
      event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
    server->wakeButton = 0;
    return;
  }

  const bool pressed = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
  // Left = 0, matching GLFW, which is what the client's event decoding was
  // written against.
  const int32_t lavaButton = static_cast<int32_t>(event->button - 0x110u);
  // Counted rather than tracked per button: the only question anything asks is
  // "is the user holding something", which `BeginMove` needs before it glues a
  // window to the cursor.
  if (pressed) {
    ++server->pointerButtonsDown;
    server->lastPressedButton = lavaButton;
  } else if (server->pointerButtonsDown > 0) {
    --server->pointerButtonsDown;
  }
  // The last button came up, so the implicit grab is over — here rather
  // than at the bottom, because a release leaves this function by whichever
  // of half a dozen paths matches what it was over.
  if (server->pointerButtonsDown == 0) server->pointerGrabbed = false;

  // Counted above even while locked, so a button held across the unlock is
  // still known to be down; delivered only to the lock screen.
  if (server->locked) {
    server->lockedPointerButton(pressed, lavaButton);
    return;
  }

  // Every press is the locked surface's, wherever the pointer was left: not
  // through its renderer, which would answer with what is under it. The
  // release of a press from before the lock still goes the way that one did.
  if (pressed || server->pointerTarget == 0) {
    if (ClientSurface *held = server->pointerLockHolder()) {
      server->control->postInput(
          held->id,
          static_cast<uint32_t>(pressed ? canvas::InputEventKind::mouseDown
                                        : canvas::InputEventKind::mouseUp),
          static_cast<float>(server->cursor->x - held->x),
          static_cast<float>(server->cursor->y - held->contentY()), lavaButton,
          pointer_mods(server->seat));
      return;
    }
  }

  // A click that never became a drag: remember it for double-click on
  // our title bar, and let a client-originated press still see its release.
  if (!pressed && server->pendingMove) {
    if (!server->pendingFromClient) {
      server->lastBarClickTime = event->time_msec;
      server->lastBarClickSurface = server->pendingSurface;
      server->pendingMove = false;
      return;
    }
    server->pendingMove = false;
  }

  // A `wl_data_device` drag ending: the drop, if it landed on one of ours.
  //
  // Before every routing decision below, because a release during a drag is
  // not a click and must not be treated as the end of one. It is also the only
  // path that forwards the release to the seat unconditionally: wlroots'
  // pointer grab is holding the pointer for the duration, and a release it
  // never sees leaves that grab in place for ever.
  if (!pressed && server->seat != nullptr && server->seat->drag != nullptr) {
    if (server->surfaces != nullptr) {
      double dx = 0, dy = 0;
      if (ClientSurface *onto = server->surfaces->at(server->cursor->x,
                                                     server->cursor->y, dx, dy)) {
        server->beginDropRead(*onto, static_cast<float>(dx),
                              static_cast<float>(dy));
      }
    }
    wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                   event->button, event->state);
    server->update_pointer_focus(event->time_msec);
    return;
  }

  // A release always ends a drag, whatever it is over by then.
  if (!pressed && server->drag != Server::Drag::None) {
    const bool answerClient = server->dragFromClient;
    server->drag = Server::Drag::None;
    server->dragFromClient = false;
    // A drag the client asked for began with a press the client was given —
    // that is how it knew to ask — and it is still holding it. Taking the
    // pointer for the drag and then swallowing the release leaves the client
    // in a press that never ends: GTK goes on believing a button is down and
    // ignores everything after, which looks like a window that stops
    // responding the moment you finish moving it.
    //
    // Only then. A title-bar or Alt+drag never let the press out of the
    // compositor, and a release for a press it never saw would fire whatever
    // control the pointer happens to be over.
    if (answerClient) {
      wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                     event->button, event->state);
    }
    if (ClientSurface *moved = server->surfaces->find(server->dragSurface)) {
      server->surfaces->rememberPlacement(*moved);
    }
    // What is under the pointer has not been tracked during the drag, and the
    // window it was over has probably moved out from under it.
    server->update_pointer_focus(event->time_msec);
    return;
  }

  // A panel popup (volume, About) owns the pointer the same way a menu
  // does, and for the same reason: the press that should close it lands
  // on some other window, which the panel cannot hit-test. Before the
  // context-menu grab, so a popup and a menu are not two answers to one
  // press — the popup goes first, and a press that misses it never
  // reaches whatever opened the menu.
  if (pressed && server->surfaces != nullptr &&
      server->surfaces->dismissPopups(server->cursor->x, server->cursor->y)) {
    return;
  }

  // A menu is up, so it owns the pointer. A press inside it is the menu
  // client's to handle; a press anywhere else dismisses the menu and is
  // swallowed rather than landing in whatever was underneath — which is what
  // every other menu on a desktop does. Here rather than in the client
  // because a client cannot hit-test a foreign window, and "anywhere else" is
  // mostly foreign windows.
  if (pressed && server->menuIsOpen() && server->surfaces != nullptr) {
    // The root plate or any fly-out. A press on a branch is the menu's; a
    // press that misses every plate dismisses the whole stack.
    if (!server->surfaces->menuHit(server->cursor->x, server->cursor->y)) {
      server->closeContextMenu();
      return;
    }
  }

  // A window's outer edge, which is a resize grip whether or not the window
  // has a frame — and the only one a client-framed window has. The band sits
  // at its window's depth: over the windows behind it, never over one in
  // front. See `borderAt`. Before the title bar for the reason the motion
  // path gives: the bar under a band belongs to the window behind.
  if (pressed && server->surfaces != nullptr) {
    uint32_t hitEdges = 0;
    if (ClientSurface *edge = server->surfaces->borderAt(
            server->cursor->x, server->cursor->y, hitEdges)) {
      server->focusSurface(*edge);
      server->drag = Server::Drag::Resize;
      server->dragEdges = hitEdges;
      server->dragSurface = edge->id;
      server->dragStartX = server->cursor->x;
      server->dragStartY = server->cursor->y;
      server->dragOriginX = edge->x;
      server->dragOriginY = edge->y;
      server->dragOriginW = edge->width;
      server->dragOriginH = edge->height;
      return;
    }
  }

  // The title bar, before anything but a band. Its buttons are the
  // compositor's and a press there never reaches a client — which is also what lets a window
  // whose client has stopped answering still be closed.
  if (pressed && server->surfaces != nullptr) {
    double bx = 0, by = 0;
    if (ClientSurface *frame =
            server->surfaces->frameAt(server->cursor->x, server->cursor->y, bx,
                                      by)) {
      server->focusSurface(*frame);
      // Right-click on the non-client area is the window's own menu, whatever
      // part of the strip it lands on. Before `hitTest`, deliberately: without
      // this, right-clicking the maximize button maximizes, which is a gesture
      // no desktop has and nobody meant to make.
      if (event->button == BTN_RIGHT) {
        server->openContextMenu(static_cast<int>(server->cursor->x),
                                static_cast<int>(server->cursor->y), frame->id);
        return;
      }
      switch (lava::Decoration::hitTest(static_cast<float>(bx),
                                        static_cast<float>(by),
                                        frame->width)) {
        case lava::DecorationHit::Close:
          // Asked rather than killed, where there is somebody to ask: a
          // Wayland client gets to put up its "save your work?" dialog.
          // A Lava client is destroyed here; `destroySurface` already
          // handed the keyboard to whoever had it last. Zeroing focus
          // after that used to undo the restore.
          server->surfaces->requestClose(*frame);
          return;
        case lava::DecorationHit::Maximize:
          if (frame->fixedFrame || !frame->resizable) return;
          server->surfaces->setMaximized(*frame, !frame->maximized);
          if (frame->isForeign()) {
            // Told, so the client draws itself as maximized — squared corners,
            // a different button in its own menu.
            frame->window->setMaximized(frame->maximized);
          }
          return;
        case lava::DecorationHit::Minimize:
          server->minimizeSurface(*frame);
          return;
        case lava::DecorationHit::Bar: {
          // Double-click maximizes (or restores). A single click must not
          // start a move, or a maximized window would drop off the work
          // area before the second click arrived — and a click that was
          // never a drag would restore it anyway.
          constexpr uint32_t kDoubleClickMs = 400;
          const bool dbl =
              frame->id == server->lastBarClickSurface &&
              event->time_msec - server->lastBarClickTime <= kDoubleClickMs;
          if (dbl) {
            server->lastBarClickSurface = 0;
            if (frame->fixedFrame || !frame->resizable) return;
            if (frame->fullscreen) {
              server->surfaces->setFullscreen(*frame, false);
            }
            server->surfaces->setMaximized(*frame, !frame->maximized);
            return;
          }
          server->armInteractiveMove(*frame, false);
          return;
        }
      }
    }
  }

  // Alt+drag: left moves, right resizes. Checked before anything is forwarded,
  // because these belong to the compositor and not to the window under them.
  if (pressed && server->surfaces != nullptr) {
    const uint32_t modifiers =
        server->seat->keyboard_state.keyboard != nullptr
            ? wlr_keyboard_get_modifiers(server->seat->keyboard_state.keyboard)
            : 0;
    ClientSurface *over =
        server->surfaces->windowAt(server->cursor->x, server->cursor->y);
    if ((modifiers & shortcut_mod_mask(server->config.keyboard,
                                       server->nested)) &&
        over != nullptr) {
      server->surfaces->raise(*over);
      // Same entry as a title-bar drag: a maximized window has to come off
      // the edge *and* get its decoration back. Setting `drag` here by hand
      // used to skip that and leave a floating window with no title bar.
      if (event->button == BTN_RIGHT) {
        server->beginInteractiveResize(*over, edges::kRight | edges::kBottom);
      } else {
        server->beginInteractiveMove(*over);
      }
      return;
    }
  }

  // A press over a client surface focuses it and is forwarded; a release goes
  // to whichever surface took the press even if the pointer has since left it,
  // so a drag that ends outside still ends.
  if (server->surfaces != nullptr && server->control != nullptr) {
    const int32_t button = lavaButton;
    double sx = 0, sy = 0;
    if (pressed) {
      if (ClientSurface *over =
              server->surfaces->at(server->cursor->x, server->cursor->y, sx, sy)) {
        // Same two halves the title bar sets: the workspace's keyboard target
        // and the decoration's "this window is active" paint. Forgetting the
        // second made a content click raise the window but leave the chrome on
        // whatever last took a bar click — looking like focus only works from
        // the non-client strip.
        server->focusSurface(*over);
        // Remembered separately from focus, because they are different
        // questions and a panel is where they part company: a press on the
        // panel must not move the keyboard, but its *release* still belongs to
        // the panel. Routing the release by focus sent it to the window
        // behind, so every control on a panel got a press it never saw the end
        // of — and a menu item, which fires on release, never fired at all.
        server->pointerTarget = over->id;
        over->canvas->pointerButton(button, true, static_cast<float>(sx),
                                    static_cast<float>(sy),
                                    pointer_mods(server->seat));
        server->surfaces->pump(*over);
        return;
      }
      // Pressed on something that is not a client surface: whatever held the
      // pointer before does not hold it now.
      server->pointerTarget = 0;
    } else if (ClientSurface *target = server->surfaces->find(
                   server->pointerTarget != 0 ? server->pointerTarget
                                              : server->focusedSurface())) {
      const bool grabEnded =
          server->pointerTarget != 0 && server->pointerButtonsDown == 0;
      server->pointerTarget = 0;
      // Recomputed against that surface rather than reusing whatever a hit
      // test left behind: the pointer may be outside it, and `at` only fills
      // the offsets for surfaces it actually tested.
      // `contentY()`, not `y`. The frame origin is the top of the title bar
      // and the content starts one bar below it, so subtracting `y` puts every
      // release 32 pixels below where it happened.
      //
      // That offset is why buttons and toggles could not be clicked while
      // typing into an editor worked. A control fires on *release*, and only
      // if the pointer is still inside it; the displaced release re-resolved
      // hover to whatever is 32px lower — usually nothing — which cleared the
      // hover and cancelled the click, in that order, in the same drain. An
      // editor does not care: it is tall, it acts on the press, and a release
      // slightly low still lands inside it.
      target->canvas->pointerButton(
          button, false, static_cast<float>(server->cursor->x - target->x),
          static_cast<float>(server->cursor->y - target->contentY()),
          pointer_mods(server->seat));
      server->surfaces->pump(*target);
      // The last release ends the implicit grab. Update the cursor and
      // pointer focus now, even if the pointer stops outside the grab owner.
      if (grabEnded) server->update_pointer_focus(event->time_msec);
      return;
    }
  }

  if (pressed) {
    double sx = 0, sy = 0;
    FramedWindow *window = nullptr;
    wlr_surface *hit = server->surface_at(server->cursor->x, server->cursor->y,
                                          &sx, &sy, &window);
    if (hit == nullptr) {
      // Nothing of anyone's under the pointer — the scene's background rect is
      // not a surface, so this is the desktop. Tested on the *surface* and not
      // on `toplevel`: a popup or an override-redirect window has no toplevel
      // to resolve to, and blurring on one of those would drop the keyboard
      // every time a menu was clicked.
      server->blurAll();
      // And the desktop's own menu, if it was the right button. After the
      // blur, not instead of it: a right-click on the desktop is still a
      // click on the desktop, and the panel falls back to its own menu the
      // same as it always did.
      if (event->button == BTN_RIGHT) {
        server->openContextMenu(static_cast<int>(server->cursor->x),
                                static_cast<int>(server->cursor->y), 0);
        return;
      }
    } else {
      // Click to focus. A hit that resolves to no window is a popup or an
      // override-redirect menu, which owns its own stacking and focus.
      server->focus(window);
      server->setFocusedSurface(0);
    }
  }

  wlr_seat_pointer_notify_button(server->seat, event->time_msec, event->button,
                                 event->state);
  // Only a press a client was actually given takes the pointer. The paths
  // above that keep a press for the compositor — the title bar, the resize
  // band, Alt+drag — return before this and never set it.
  if (pressed) {
    server->pointerGrabbed =
        server->seat->pointer_state.focused_surface != nullptr;
  }
}

void Server::on_cursor_axis(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_pointer_axis_event *>(data);
  server->notifyIdleActivity();
  if (server->locked) {
    const float notches = static_cast<float>(
        event->delta_discrete != 0 ? -event->delta_discrete / 120.0
                                   : -event->delta / 15.0);
    const bool horizontal =
        event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
    server->lockedPointerAxis(horizontal ? notches : 0.f,
                              horizontal ? 0.f : notches);
    return;
  }

  // Notches, not pixels, and negated: canvas' `Scroll` follows GLFW, where a
  // positive y is a scroll *up*, while wlroots reports a positive delta as
  // downward motion of the content.
  if (server->surfaces != nullptr && server->control != nullptr) {
    double sx = 0, sy = 0;
    ClientSurface *held = server->pointerLockHolder();
    if (ClientSurface *over =
            held != nullptr ? held
                            : server->surfaces->at(server->cursor->x,
                                                   server->cursor->y, sx, sy)) {
      // One detent is one notch, whatever units the device counts it in.
      // `delta` is 15 per detent by convention for a wheel and pixels of
      // travel for a touchpad, so on its own it cannot say which it is
      // looking at; `delta_discrete` is 120 per detent and only a device
      // with detents sends it. Preferring it means a high-resolution wheel
      // covers the same distance per detent as an old one instead of moving
      // in eighths of it, while a touchpad keeps its continuous feel.
      constexpr double kUnitsPerDetent    = 15.0;
      constexpr double kDiscretePerDetent = 120.0;
      const float notches = static_cast<float>(
          event->delta_discrete != 0
              ? -event->delta_discrete / kDiscretePerDetent
              : -event->delta / kUnitsPerDetent);
      const bool horizontal =
          event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL;
      if (held != nullptr) {
        server->control->postInput(
            held->id, static_cast<uint32_t>(canvas::InputEventKind::scroll),
            horizontal ? notches : 0.f, horizontal ? 0.f : notches,
            pointer_mods(server->seat), 0);
        return;
      }
      // The renderer may take this notch itself — a scrollable node under the
      // pointer moves without the client hearing about it, which is what lets
      // a list scroll while the process that drew it is stopped.
      // With the keyboard's modifiers as they are now, like a button's:
      // the canvas's own memory of Ctrl is only as good as the last release
      // that reached that window.
      over->canvas->pointerScroll(horizontal ? notches : 0.f,
                                  horizontal ? 0.f : notches,
                                  pointer_mods(server->seat));
      server->surfaces->pump(*over);
      return;
    }
  }

  wlr_seat_pointer_notify_axis(server->seat, event->time_msec,
                               event->orientation, event->delta,
                               event->delta_discrete, event->source,
                               event->relative_direction);
}

void Server::on_cursor_frame(wl_listener *listener, void *) {
  auto *server = owner_of<Server>(listener);
  if (server->locked) return;
  // Groups the events above into one atomic update for the client.
  wlr_seat_pointer_notify_frame(server->seat);
}

// ─── Selections ────────────────────────────────────────────────────────────
//
// The clipboard is not a thing the compositor stores. A client that copies
// says "I have a selection, in these formats"; a client that pastes asks the
// seat who has it and reads the data over a pipe straight from the source. All
// the compositor does is decide whose offer is current — which is exactly
// these two handlers, and without them copy and paste silently does nothing at
// all. `wlr_data_device_manager_create` alone is not enough: it publishes the
// protocol, and then every `set_selection` request is dropped on the floor.

/// A client asks to start a drag — the other half of `wl_data_device`, and
/// the half this compositor never answered.
///
/// The same trap the selection handlers above exist for:
/// `wlr_data_device_manager_create` publishes the protocol and nothing more,
/// so without this every `start_drag` was dropped and dragging a file in a
/// Wayland client did nothing at all. Not "the drop was refused" — the drag
/// never began, so there was no cursor change and no icon either.
void Server::on_request_start_drag(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_seat_request_start_drag_event *>(data);

  // The serial has to name a press this client actually received on this
  // surface. Unchecked, any client could start a drag at any time — and
  // take the pointer away from whatever the user was really doing with it.
  if (wlr_seat_validate_pointer_grab_serial(server->seat, event->origin,
                                            event->serial)) {
    wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
    return;
  }
  wlr_log(WLR_DEBUG, "drag: stale serial %u, refused", event->serial);
  // Refused, and the client is told so by the source going away. Leaking it
  // would leave a data source nobody can ever finish or cancel.
  if (event->drag->source != nullptr) {
    wlr_data_source_destroy(event->drag->source);
  }
}

void Server::endDragOver() {
  if (dragOverSurface == 0) return;
  const uint32_t id = dragOverSurface;
  dragOverSurface = 0;
  if (surfaces == nullptr) return;
  if (ClientSurface *over = surfaces->find(id); over != nullptr && over->canvas) {
    over->canvas->dragLeave();
    surfaces->pump(*over);
  }
}

void Server::on_any_drag_destroy(wl_listener *listener, void *) {
  auto *server = owner_of<Server>(listener);
  // Unhooked inside the signal: wlroots asserts nothing is still listening
  // the moment it has finished emitting it.
  server->any_drag_destroy.detach();
  server->endDragOver();
}

/// The drag is running: give the icon somewhere to be drawn.
///
/// A drag with no icon is legal and common — a client may drag with only the
/// cursor changing — so the icon is optional here rather than assumed.
void Server::on_start_drag(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *drag = static_cast<wlr_drag *>(data);
  // Every drag, before the icon check turns most of them away: the surface a
  // drag was over has to hear that it ended, whoever started it and whether
  // or not it drew an icon.
  server->any_drag_destroy.attach(&drag->events.destroy, server,
                                  Server::on_any_drag_destroy);
  if (drag->icon == nullptr || server->workspaces.dragIcons == nullptr) return;

  wlr_scene_tree *tree =
      wlr_scene_drag_icon_create(server->workspaces.dragIcons, drag->icon);
  if (tree == nullptr) return;
  // On the icon, not on a member of `Server`: the scene tree dies with the
  // icon, and a pointer kept here would outlive it by exactly as long as it
  // takes to drop something.
  drag->icon->data = tree;
  server->moveDragIcon();
}

namespace {

/// Whether the source is offering `mime` at all.
bool source_offers(wlr_data_source *source, const char *mime) {
  if (source == nullptr) return false;
  // Walked by hand rather than with `wl_array_for_each`, whose assignment from
  // `void *` is a C idiom that does not compile as C++.
  auto **types = static_cast<char **>(source->mime_types.data);
  const size_t count = source->mime_types.size / sizeof(char *);
  for (size_t i = 0; i < count; ++i) {
    if (types[i] != nullptr && std::strcmp(types[i], mime) == 0) return true;
  }
  return false;
}

/// One drop being read off its source.
///
/// Asynchronous because the source is another process: it is handed a pipe and
/// writes into it whenever it gets round to it, and a compositor that waited
/// for that would be a compositor that freezes when somebody drops a file.
struct DropRead {
  Server *server = nullptr;
  uint32_t surfaceId = 0;
  float x = 0.f, y = 0.f;
  /// What carried the drag, read off the source at the release: by the time
  /// the list has been read, the drag and its source may both be gone.
  int button = 0;
  int fd = -1;
  wl_event_source *readable = nullptr;
  wl_event_source *deadline = nullptr;
  std::string text;
};

/// A URI list is a few hundred bytes. This is not a limit anybody reaches; it
/// is what stops a source that writes for ever from being able to.
constexpr size_t kMaxDropBytes = 64 * 1024;
/// Long enough for a client that is busy, short enough that a source which
/// never writes does not leak a pipe until the session ends.
constexpr int kDropReadTimeoutMs = 2000;

void finish_drop_read(DropRead *read, bool deliver) {
  if (deliver && read->server != nullptr && read->server->surfaces != nullptr) {
    std::vector<std::string> paths = lava::paths_from_uri_list(read->text);
    if (!paths.empty()) {
      if (ClientSurface *onto = read->server->surfaces->find(read->surfaceId)) {
        wlr_log(WLR_INFO, "drop: %zu file(s) on surface %u", paths.size(),
                read->surfaceId);
        read->server->surfaces->queueDrop(read->surfaceId, std::move(paths));
        // The event last, so the paths are already waiting when the client
        // asks for them — it asks the moment it sees this.
        if (onto->canvas) {
          onto->canvas->fileDrop(read->x, read->y, read->button);
          read->server->surfaces->pump(*onto);
        }
      }
    }
  }
  if (read->readable != nullptr) wl_event_source_remove(read->readable);
  if (read->deadline != nullptr) wl_event_source_remove(read->deadline);
  if (read->fd >= 0) close(read->fd);
  delete read;
}

int drop_read_ready(int fd, uint32_t mask, void *data) {
  auto *read = static_cast<DropRead *>(data);
  char chunk[4096];
  for (;;) {
    const ssize_t got = ::read(fd, chunk, sizeof(chunk));
    if (got > 0) {
      if (read->text.size() + static_cast<size_t>(got) > kMaxDropBytes) {
        wlr_log(WLR_ERROR, "drop: source wrote more than %zu bytes, refused",
                kMaxDropBytes);
        finish_drop_read(read, /*deliver=*/false);
        return 0;
      }
      read->text.append(chunk, static_cast<size_t>(got));
      continue;
    }
    if (got == 0) {  // the source closed its end: that is the whole list
      finish_drop_read(read, /*deliver=*/true);
      return 0;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      // Nothing more yet. A hangup with nothing left to read is still the end.
      if ((mask & WL_EVENT_HANGUP) != 0) finish_drop_read(read, /*deliver=*/true);
      return 0;
    }
    finish_drop_read(read, /*deliver=*/false);
    return 0;
  }
}

int drop_read_timeout(void *data) {
  auto *read = static_cast<DropRead *>(data);
  wlr_log(WLR_ERROR, "drop: source never finished writing, gave up");
  // What arrived is still worth having: a source that wrote the list and then
  // forgot to close is a real client, not an attack.
  finish_drop_read(read, /*deliver=*/!read->text.empty());
  return 0;
}

}  // namespace

void Server::beginDropRead(ClientSurface &onto, float x, float y) {
  if (seat == nullptr || seat->drag == nullptr) return;
  wlr_data_source *source = seat->drag->source;
  static const char *kUriList = "text/uri-list";
  // A drag of selected text is not a file drop, and answering one as if it
  // were would hand every app a list of paths that are not paths.
  if (!source_offers(source, kUriList)) return;

  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
    wlr_log(WLR_ERROR, "drop: no pipe (%s)", std::strerror(errno));
    return;
  }

  auto *read = new DropRead;
  read->server = this;
  read->surfaceId = onto.id;
  read->x = x;
  read->y = y;
  read->button = std::max(0, lava::file_drag_button(source));
  read->fd = fds[0];

  wl_event_loop *loop = wl_display_get_event_loop(display);
  read->readable = wl_event_loop_add_fd(loop, fds[0], WL_EVENT_READABLE,
                                        drop_read_ready, read);
  read->deadline = wl_event_loop_add_timer(loop, drop_read_timeout, read);
  if (read->readable == nullptr || read->deadline == nullptr) {
    close(fds[1]);
    finish_drop_read(read, /*deliver=*/false);
    return;
  }
  wl_event_source_timer_update(read->deadline, kDropReadTimeoutMs);

  // The write end goes to the source's client, which owns it from here: it
  // writes the list and closes, and the close is what says the list is whole.
  wlr_data_source_send(source, kUriList, fds[1]);
  close(fds[1]);
  // The source is told the drop happened, so a "move" completes rather than
  // looking to the sending app like a drag the user abandoned.
  wlr_data_source_dnd_drop(source);
}

void Server::deliverTestDrop() {
  const char *list = std::getenv("LAVA_TEST_DROP");
  if (list == nullptr || surfaces == nullptr) return;

  std::vector<std::string> paths;
  std::string_view rest{list};
  while (!rest.empty()) {
    const size_t sep = rest.find(':');
    std::string_view one = rest.substr(0, sep);
    if (!one.empty()) paths.emplace_back(one);
    if (sep == std::string_view::npos) break;
    rest.remove_prefix(sep + 1);
  }
  if (paths.empty()) return;

  // Whatever is under the pointer, or else whatever has the keyboard. A
  // headless session has a cursor at some arbitrary place and no way to move
  // it, so the second is usually the one that answers.
  double sx = 0, sy = 0;
  ClientSurface *onto = surfaces->at(cursor->x, cursor->y, sx, sy);
  if (onto == nullptr) {
    onto = surfaces->find(focusedSurface());
    // The middle of it, not the corner. A drop is delivered to the view under
    // the point, and the top-left of a client-framed window is its own title
    // bar — which handles no drops, so aiming there tests nothing and looks
    // exactly like a drop that never arrived.
    if (onto != nullptr) {
      sx = onto->width / 2.0;
      sy = onto->height / 2.0;
    }
  }
  if (onto == nullptr || !onto->canvas) {
    wlr_log(WLR_ERROR, "test drop: no Lava surface to drop on");
    return;
  }
  wlr_log(WLR_INFO, "test drop: %zu file(s) on surface %u", paths.size(),
          onto->id);
  surfaces->queueDrop(onto->id, std::move(paths));
  // `LAVA_TEST_DROP_BUTTON=1` makes it a right-button drop, as a right-drag
  // out of a Lava window would be — the half of that a headless session can
  // reach, since starting a real drag needs a real button held.
  const char *button = std::getenv("LAVA_TEST_DROP_BUTTON");
  onto->canvas->fileDrop(static_cast<float>(sx), static_cast<float>(sy),
                         button != nullptr ? std::atoi(button) : 0);
  surfaces->pump(*onto);
}

bool Server::startFileDrag(ClientSurface &surface,
                           const std::vector<std::string> &paths,
                           const lava::CompositorHost::DragChip &chip) {
  if (seat == nullptr || surfaces == nullptr) return false;
  // Nothing to carry it, or the pointer is already spoken for: a window being
  // moved holds it, and so does a drag that is already running.
  if (pointerButtonsDown == 0 || seat->drag != nullptr || drag != Drag::None) {
    wlr_log(WLR_DEBUG, "drag: surface %u asked with %s, ignored", surface.id,
            pointerButtonsDown == 0   ? "no button down"
            : seat->drag != nullptr ? "a drag already running"
                                    : "a window move running");
    return false;
  }
  // `lastPressedButton` is numbered from zero, which is the Linux code less
  // `BTN_LEFT` — see `on_cursor_button`.
  const uint32_t button =
      0x110u + static_cast<uint32_t>(std::max(0, lastPressedButton));
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch());
  wlr_drag *started = lava::start_file_drag(
      seat, display, &lavaDragSeatClient, button,
      static_cast<uint32_t>(now.count()), paths);
  if (started == nullptr) return false;
  wlr_log(WLR_INFO, "drag: %zu file(s) out of surface %u", paths.size(),
          surface.id);

  // The release the client is never going to see, as for a move: the button
  // is the drag's until it comes up, and that release goes to whatever it
  // lands on rather than to the window the drag left.
  if (!surface.isForeign() && surface.canvas) {
    surface.canvas->pointerButton(
        lastPressedButton, false, static_cast<float>(cursor->x - surface.x),
        static_cast<float>(cursor->y - surface.contentY()), 0);
    surfaces->pump(surface);
  }
  pointerTarget = 0;

  clearLavaDragChip();
  if (workspaces.dragIcons != nullptr) {
    lavaDragChip = surfaces->renderDragChip(chip);
  }
  if (lavaDragChip) {
    lavaDragChipNode =
        wlr_scene_buffer_create(workspaces.dragIcons, lavaDragChip->buffer());
    if (lavaDragChipNode != nullptr) {
      show_surface(lavaDragChipNode, *lavaDragChip);
      // Never somewhere a hit test lands. The drop is for what is under the
      // chip, and a chip hung at a negative offset sits under the hotspot.
      lavaDragChipNode->point_accepts_input =
          [](wlr_scene_buffer *, double *, double *) { return false; };
      lavaDragChipX = chip.offsetX;
      lavaDragChipY = chip.offsetY;
    } else {
      lavaDragChip.reset();
    }
  }
  lava_drag_destroy.attach(&started->events.destroy, this,
                           Server::on_lava_drag_destroy);
  moveDragIcon();
  return true;
}

void Server::clearLavaDragChip() {
  // The node before the surface: a scene node still holding the buffer of a
  // surface that has gone shows memory already back in the export pool.
  if (lavaDragChipNode != nullptr) {
    wlr_scene_node_destroy(&lavaDragChipNode->node);
    lavaDragChipNode = nullptr;
  }
  lavaDragChip.reset();
}

void Server::on_lava_drag_destroy(wl_listener *listener, void *) {
  auto *server = owner_of<Server>(listener);
  // Unhooked inside the signal: wlroots asserts nothing is still listening
  // the moment it has finished emitting it.
  server->lava_drag_destroy.detach();
  server->clearLavaDragChip();
}

void Server::moveDragIcon() {
  if (seat == nullptr || seat->drag == nullptr) return;
  if (lavaDragChipNode != nullptr) {
    wlr_scene_node_set_position(
        &lavaDragChipNode->node,
        static_cast<int>(std::lround(cursor->x + lavaDragChipX)),
        static_cast<int>(std::lround(cursor->y + lavaDragChipY)));
  }
  wlr_drag_icon *icon = seat->drag->icon;
  if (icon == nullptr || icon->data == nullptr) return;
  auto *tree = static_cast<wlr_scene_tree *>(icon->data);
  wlr_scene_node_set_position(&tree->node, static_cast<int>(cursor->x),
                              static_cast<int>(cursor->y));
}

void Server::on_request_set_selection(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_seat_request_set_selection_event *>(data);
  // Reaching this handler means the serial already passed
  // `wlr_seat_request_set_selection`: it was sent to this client, and it
  // is not older than the current offer. Rejected requests never arrive
  // — that is why a Qt fallback copy after Print Screen looks like a
  // successful copy (the client never hears the denial). Clients that
  // speak data-control skip this path entirely.
  wlr_seat_set_selection(server->seat, event->source, event->serial);
}

void Server::on_set_selection(wl_listener *listener, void *) {
  auto *server = owner_of<Server>(listener);
  // After the source is current — data-control and wl_data_device both
  // land here. Snapshot PNG/text so the crop survives Flameshot exiting.
  lava::Clipboard clipboard(server->display, server->seat);
  clipboard.persistClientSelection();
}

void Server::on_request_set_primary_selection(wl_listener *listener,
                                              void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event =
      static_cast<wlr_seat_request_set_primary_selection_event *>(data);
  // The X11 middle-click clipboard, which every terminal still expects.
  wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

void Server::on_request_cursor(wl_listener *listener, void *data) {
  auto *server = owner_of<Server>(listener);
  auto *event = static_cast<wlr_seat_pointer_request_set_cursor_event *>(data);
  // Honoured only from the client the pointer is actually over. Otherwise any
  // client could change the cursor at any time, including while the pointer is
  // somewhere else entirely.
  if (event->seat_client == server->seat->pointer_state.focused_client) {
    wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x,
                           event->hotspot_y);
  }
}

/// Log verbosity from `WLR_LOG`, one of silent/error/info/debug.
///
/// False means the value was not understood; `out` still holds a usable
/// default, so the caller can bring logging up and then complain through it.
///
/// Debug is opt-in rather than the default. wlroots at `WLR_DEBUG` narrates
/// every scene commit and format probe, which buries this compositor's own
/// INFO lines, and it re-reports failures that can never clear: a hardware
/// cursor whose format pick no driver on the machine can satisfy is retried,
/// and logged four lines deep, on every cursor shape change.
bool log_level_from_env(const char *value, wlr_log_importance &out) {
  out = WLR_INFO;
  if (value == nullptr || value[0] == '\0') return true;
  std::string name(value);
  for (char &c : name) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (name == "debug") { out = WLR_DEBUG; return true; }
  if (name == "info") return true;
  if (name == "error") { out = WLR_ERROR; return true; }
  if (name == "silent" || name == "quiet") { out = WLR_SILENT; return true; }
  return false;
}

} // namespace

namespace {

// The signals the event loop reads, blocked before anything else, because
// `wl_event_loop_add_signal` reads them off a signalfd and a signalfd only
// sees signals that are blocked. libwayland does block it — but only on the thread that registers, and by
// then the control plane has started NPRPC's threads, which would inherit
// nothing and take the SIGHUP with its default disposition. The compositor
// exits, on the signal that was supposed to reload its config.
//
// A mask set before any thread exists is inherited by every thread created
// afterwards, which is the only version of this that stays true.
//
// And before `main`, because Tracy does not wait for it: a profiling build
// (`-Dtracy`) starts Tracy's threads from a static initialiser, and those kept
// an empty mask. A SIGTERM delivered to one of them took the default action
// — the compositor died without its orderly shutdown and without writing its
// window memory, which is what the placement test's `lateid` case saw. A
// priority constructor runs ahead of every ordinary static initialiser, so
// every thread, Tracy's included, is created with the mask already set.
void blockLoopSignals() {
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGHUP);
  // SIGUSR2 for the same reason — it dumps the GPU report through the loop.
  sigaddset(&mask, SIGUSR2);
  // SIGUSR1 likewise: the synthetic file drop. Unblocked and handled through
  // the loop, or the default action would kill the compositor instead.
  sigaddset(&mask, SIGUSR1);
  // SIGCHLD for the same reason, and it matters more: the compositor is the
  // parent of the panel and the dock, and `ShellSupervisor` learns one died
  // by reading this off the loop's signalfd. Unblocked, the default
  // disposition discards it and a crashed dock never comes back.
  sigaddset(&mask, SIGCHLD);
  // And the two ways a compositor is asked to stop. Taken on the loop
  // instead of by default disposition so that ending one is an orderly
  // shutdown: the control plane unlinks its reference, the shell components
  // are told to go while their sockets still work, and clients see a
  // display that closed rather than one that vanished. Developing a
  // compositor means killing it a hundred times a day — usually a nested
  // one, sharing a runtime directory with the session it runs inside — and
  // every one of those left a stale reference behind before this.
  sigaddset(&mask, SIGTERM);
  sigaddset(&mask, SIGINT);
  pthread_sigmask(SIG_BLOCK, &mask, nullptr);
}

__attribute__((constructor(101))) void blockLoopSignalsBeforeStaticInit() {
  blockLoopSignals();
}

} // namespace

int main() {
  // Read before the log is up, reported after — a typo here is worth saying
  // out loud rather than silently logging less than the user asked for.
  const char *requestedLog = std::getenv("WLR_LOG");
  wlr_log_importance logLevel = WLR_INFO;
  const bool logUnderstood = log_level_from_env(requestedLog, logLevel);
  wlr_log_init(logLevel, nullptr);
  if (!logUnderstood) {
    wlr_log(WLR_ERROR, "WLR_LOG=%s not understood; using info "
                       "(silent/error/info/debug)", requestedLog);
  }

  // Before backend start, portal start, anything that can wedge the
  // loop. Default 15 s; `LAVA_NO_WATCHDOG=1` or `_MS=0` turns it off.
  int watchdogMs = 15000;
  if (const char *off = std::getenv("LAVA_NO_WATCHDOG");
      off != nullptr && off[0] != '\0' && off[0] != '0') {
    watchdogMs = 0;
  }
  if (const char *ms = std::getenv("LAVA_STARTUP_WATCHDOG_MS")) {
    watchdogMs = std::atoi(ms);
  }
  lava::StartupWatchdog startupWatchdog(watchdogMs);
  if (watchdogMs > 0) {
    wlr_log(WLR_INFO, "startup watchdog: %d ms", watchdogMs);
  }

  // Whether this compositor is running inside somebody else's session, read
  // before it publishes a socket of its own and becomes the answer itself.
  //
  // What turns on it is the user's autostart script, at the bottom of this
  // function: applets are singletons on the session bus, so a nested session
  // starting a second nm-applet gets a fight over the tray or an immediate
  // exit, and a developer restarting a compositor twenty times an hour wants
  // neither.
  // Decided from the backend wlroots actually creates, below — an
  // environment variable is not evidence. `DISPLAY` is set in any login shell
  // that has ever seen an X server, and this compositor starts an Xwayland of
  // its own, so a real DRM session started from a TTY inherits one and used to
  // declare itself a guest: shortcuts silently fell back to Alt and the
  // settings app was told the modifier was Alt when `lava.conf` said Super.
  bool nested = false;

  // Already blocked, by a constructor that ran before this did — see
  // `blockLoopSignals`. Again here so the guarantee is visible where the
  // loop that depends on it starts.
  blockLoopSignals();

  Server server;
  server.display = wl_display_create();
  if (!server.display) {
    std::cerr << "Could not create Wayland display\n";
    return EXIT_FAILURE;
  }

  // Before the backend, because the GPU choice is an environment variable
  // wlroots reads while creating it — after this point nothing rereads them.
  server.configPath = lava::Config::defaultPath();
  server.config = lava::Config::load(server.configPath);
  server.config.applyEnvironment();
  auto *loop = wl_display_get_event_loop(server.display);
  server.backend = wlr_backend_autocreate(loop, &server.session);
  // A logind/libseat session is what driving real hardware requires, so its
  // absence is what "guest" means: the wayland, X11 and headless backends all
  // run inside somebody else's session and all want the same treatment —
  // the `.test` portal name, no autostart, and Alt for shortcuts so a chord
  // does not fire here and on the host at once.
  nested = server.session == nullptr;
  server.nested = nested;
  wlr_log(WLR_INFO, "session: %s",
          nested ? "nested (no seat; shortcuts use Alt)" : "own seat");
  server.renderer = server.backend ? wlr_renderer_autocreate(server.backend) : nullptr;
  server.allocator = (server.backend && server.renderer)
                         ? wlr_allocator_autocreate(server.backend, server.renderer)
                         : nullptr;
  if (!server.backend || !server.renderer || !server.allocator) {
    std::cerr << "Could not create wlroots backend, renderer, or allocator\n";
    wl_display_destroy(server.display);
    return EXIT_FAILURE;
  }

  wlr_renderer_init_wl_display(server.renderer, server.display);
  // Without this, Xwayland has no way to say when a buffer is finished —
  // implicit dma_resv is what NVIDIA has never honoured, and a windowed-
  // fullscreen game then scanouts mid-write. Tinywl and every other 0.19
  // compositor advertise this; the scene waits on the fences itself.
  {
    const int drmFd = wlr_renderer_get_drm_fd(server.renderer);
    if (drmFd >= 0 && server.renderer->features.timeline &&
        server.backend->features.timeline) {
      if (wlr_linux_drm_syncobj_manager_v1_create(server.display, 1, drmFd) ==
          nullptr) {
        wlr_log(WLR_ERROR, "linux-drm-syncobj: failed to advertise");
      } else {
        wlr_log(WLR_INFO, "linux-drm-syncobj: advertised");
      }
    } else {
      wlr_log(WLR_INFO,
              "linux-drm-syncobj: not advertised (timeline renderer=%d "
              "backend=%d drm_fd=%d)",
              static_cast<int>(server.renderer->features.timeline),
              static_cast<int>(server.backend->features.timeline), drmFd);
    }
  }
  auto *compositor = wlr_compositor_create(server.display, 6, server.renderer);
  // Every surface, so that a frosted window can be told when the picture
  // underneath it moves. See `SurfaceWatch`.
  server.new_surface.attach(&compositor->events.new_surface, &server,
                            Server::on_new_surface);
  wlr_subcompositor_create(server.display);
  // Scaling and cropping done by the compositor rather than by the client.
  //
  // Not optional in practice: a video player decodes at the film's resolution
  // and asks for it to be drawn at the window's, and mpv (both `gpu-next` and
  // `wlshm`) refuses to open a window at all without this — "Compositor
  // doesn't support the required wp_viewporter protocol". Nothing here has to
  // implement the scaling; `wlr_scene` already reads the surface's source box
  // and destination size and hands them to the renderer.
  wlr_viewporter_create(server.display);
  // The clipboard, and the X11-style middle-click one beside it. Both are
  // only half of what a working selection needs — see `on_request_set_selection`.
  wlr_data_device_manager_create(server.display);
  wlr_primary_selection_v1_device_manager_create(server.display);
  // Privileged clipboard (no input serial). Flameshot's KGuiAddons
  // `WaylandClipboard` prefers `ext-data-control`, then the older
  // `wlr-data-control`. Without either it falls back to Qt's
  // `wl_data_device.set_selection`, whose serial loses to Print Screen's
  // `wl_display_next_serial` — crop copied, paste still the full frame.
  // Same protocols `wl-copy` / `wl-paste` speak. The portal never uses
  // these; they exist so the *crop* can become the seat selection.
  wlr_data_control_manager_v1_create(server.display);
  wlr_ext_data_control_manager_v1_create(server.display, 1);

  server.scene = wlr_scene_create();
  server.output_layout = wlr_output_layout_create(server.display);
  // Names and layout boxes for clients that capture an output (grim,
  // the screenshot portal's peers). Without this, screencopy has pixels
  // but no idea which output they belong to.
  wlr_xdg_output_manager_v1_create(server.display, server.output_layout);
  server.scene_layout =
      wlr_scene_attach_output_layout(server.scene, server.output_layout);

  // The desktop's own backdrop, first, so everything below is above it. A
  // picture that will not decode is reported and skipped rather than fatal:
  // an unplugged external drive should cost the user their wallpaper, not
  // their session.
  server.wallpaper.init(&server.scene->tree, server.output_layout);
  {
    std::string error;
    if (!server.wallpaper.apply(server.config.background, error)) {
      wlr_log(WLR_ERROR, "background: %s: %s",
              server.config.background.picture.c_str(), error.c_str());
      // Fall back to the colour, which is the half of the setting that cannot
      // fail, rather than to the built-in default — the user chose that colour
      // too, and it is very likely the one the picture was picked to match.
      lava::BackgroundConfig solid = server.config.background;
      solid.mode = "solid";
      solid.picture.clear();
      server.wallpaper.apply(solid, error);
    }
  }

  // After the background and before anything else: the trees created here are
  // siblings above it, and the panel tree created last inside `init` is above
  // them. Every window in the compositor lives in one of these.
  server.workspaces.init(&server.scene->tree);

  server.new_output.attach(&server.backend->events.new_output, &server,
                           Server::on_new_output);

  // xdg-shell: how ordinary applications get a window.
  // Version 5 is `wm_capabilities` — maximize / fullscreen / minimize —
  // which we now implement. Below that a client is allowed to assume we
  // cannot fullscreen, and a call to `set_wm_capabilities` asserts.
  // How grim and similar tools read the framebuffer. Print Screen and
  // the in-process portal do not use this — they render the scene
  // themselves — but the protocol is cheap to advertise.
  wlr_screencopy_manager_v1_create(server.display);
  // Output capture for xdp-wlr / grim via ext-image-copy-capture, which
  // wlroots implements. wlr-screencopy stays for older clients. There is
  // no window capture: that source is wlroots 0.20's.
  if (wlr_ext_image_copy_capture_manager_v1_create(server.display, 1) ==
      nullptr) {
    wlr_log(WLR_ERROR, "ext-image-copy-capture: unavailable");
  }
  if (wlr_ext_output_image_capture_source_manager_v1_create(server.display,
                                                            1) == nullptr) {
    wlr_log(WLR_ERROR, "ext-output-image-capture-source: unavailable");
  }

  server.xdg_shell = wlr_xdg_shell_create(server.display, 5);
  server.new_toplevel.attach(&server.xdg_shell->events.new_toplevel, &server,
                             Server::on_new_toplevel);
  server.new_popup.attach(&server.xdg_shell->events.new_popup, &server,
                          Server::on_new_popup);

  // How a notification, a dock, or window.open asks to be raised. Without
  // this Chromium's meeting window is created and stays behind whatever
  // had the keyboard.
  server.activation = wlr_xdg_activation_v1_create(server.display);
  if (server.activation != nullptr) {
    server.request_activate.attach(&server.activation->events.request_activate,
                                   &server, Server::on_request_activate);
  } else {
    wlr_log(WLR_ERROR, "xdg-activation: unavailable");
  }
  // `xdg_dialog_v1`: the only thing in xdg-shell that says a dialog is modal.
  // A parent link alone does not — a tool palette has one too — and the
  // difference decides whether focus is redirected to the dialog or left on
  // the window the user clicked. X11 has carried the same bit as
  // `_NET_WM_STATE_MODAL` all along, so this is what brings Wayland clients
  // level rather than a new capability.
  if (wlr_xdg_wm_dialog_v1_create(server.display, 1) == nullptr) {
    wlr_log(WLR_ERROR, "xdg-dialog: unavailable");
  }
  // Cross-client window parenting. `xdg_toplevel.set_parent` reaches only
  // toplevels of the same client, so a dialog another process opens on an
  // application's behalf has no way to say whose dialog it is — and that is
  // every xdg-desktop-portal file chooser, which is what Chrome and Firefox
  // open. Without this the chooser arrives parentless and the compositor
  // stacks it as an unrelated window of an unrelated app.
  //
  // The exchange is: the application exports its toplevel and gets a handle,
  // hands the handle over out of band (the portal's `parent_window` argument,
  // spelled `wayland:<handle>`), and the dialog's client imports it and
  // parents to it. wlroots completes the import through
  // `wlr_xdg_toplevel_set_parent`, so the parent lands in the same
  // `xdg_toplevel.parent` a same-client `set_parent` would have written and
  // `Toplevel::on_set_parent` fires unchanged. Nothing downstream needs to
  // know the parent came from another client.
  //
  // Both versions against one registry: v1 and v2 are the same protocol under
  // two names, and the shared registry is what lets a client exporting over
  // one be imported by a client using the other.
  if (wlr_xdg_foreign_registry *registry =
          wlr_xdg_foreign_registry_create(server.display);
      registry == nullptr) {
    wlr_log(WLR_ERROR, "xdg-foreign: registry unavailable");
  } else if (wlr_xdg_foreign_v1_create(server.display, registry) == nullptr ||
             wlr_xdg_foreign_v2_create(server.display, registry) == nullptr) {
    wlr_log(WLR_ERROR, "xdg-foreign: unavailable");
  }
  // Pause idle (and, if we ever grew a lock or DPMS, those too) while a
  // visible client — a call, a video — says it must stay on screen.
  server.idleInhibit = wlr_idle_inhibit_v1_create(server.display);
  if (server.idleInhibit != nullptr) {
    server.new_idle_inhibitor.attach(&server.idleInhibit->events.new_inhibitor,
                                     &server, Server::on_new_idle_inhibitor);
  } else {
    wlr_log(WLR_ERROR, "idle-inhibit: unavailable");
  }
  server.idleNotify = wlr_idle_notifier_v1_create(server.display);
  if (server.idleNotify == nullptr) {
    wlr_log(WLR_ERROR, "ext-idle-notify: unavailable");
  }
  // KDE AppMenu: foreign Wayland clients export dbusmenu coordinates here.
  // Before any client can bind, and before surfaces exist so the change
  // callback can resolve a surface to a frame.
  server.appmenu.init(server.display);

  // Server-side decorations, so a window drawn by this compositor is not also
  // drawn by its toolkit. Clients that do not speak this protocol still draw
  // their own — there is no way to stop them, which is the one real cost of
  // decorating from outside.
  server.decorations = wlr_xdg_decoration_manager_v1_create(server.display);
  server.new_decoration.attach(
      &server.decorations->events.new_toplevel_decoration, &server,
      Server::on_new_decoration);

  // The cursor is a position in layout space; the manager supplies the images
  // it is drawn with, scaled per output.
  server.cursor = wlr_cursor_create();
  wlr_cursor_attach_output_layout(server.cursor, server.output_layout);
  server.cursor_mgr = wlr_xcursor_manager_create(nullptr, 24);

  server.cursor_motion.attach(&server.cursor->events.motion, &server,
                              Server::on_cursor_motion);
  server.cursor_motion_absolute.attach(&server.cursor->events.motion_absolute,
                                       &server,
                                       Server::on_cursor_motion_absolute);
  server.cursor_button.attach(&server.cursor->events.button, &server,
                              Server::on_cursor_button);
  server.cursor_axis.attach(&server.cursor->events.axis, &server,
                            Server::on_cursor_axis);
  server.cursor_frame.attach(&server.cursor->events.frame, &server,
                             Server::on_cursor_frame);

  server.seat = wlr_seat_create(server.display, "seat0");
  // Before any drag can start: a Lava window dragging files out is this
  // compositor starting the drag on its behalf, under a stand-in client.
  if (server.seat != nullptr) {
    lava::init_drag_seat_client(server.seat, &server.lavaDragSeatClient);
  }
  server.relativePointers =
      wlr_relative_pointer_manager_v1_create(server.display);
  server.pointerConstraints =
      wlr_pointer_constraints_v1_create(server.display);
  if (server.relativePointers == nullptr ||
      server.pointerConstraints == nullptr) {
    wlr_log(WLR_ERROR, "relative pointer protocols unavailable");
  }
  if (server.pointerConstraints != nullptr) {
    server.new_pointer_constraint.attach(
        &server.pointerConstraints->events.new_constraint, &server,
        Server::on_new_pointer_constraint);
  }
  server.pointer_focus_change.attach(
      &server.seat->pointer_state.events.focus_change, &server,
      Server::on_pointer_focus_change);
  // Typing for foreign clients. Publishes both protocols whether or not an
  // input method ever connects: a client checks for `zwp_text_input_manager_v3`
  // at startup and will not look again, so it has to be there before fcitx5
  // is — or before it is installed at all.
  server.inputMethod.init(&server, server.display);
  server.new_input.attach(&server.backend->events.new_input, &server,
                          Server::on_new_input);
  server.request_cursor.attach(&server.seat->events.request_set_cursor, &server,
                               Server::on_request_cursor);
  server.request_set_selection.attach(&server.seat->events.request_set_selection,
                                      &server,
                                      Server::on_request_set_selection);
  server.set_selection.attach(&server.seat->events.set_selection, &server,
                              Server::on_set_selection);
  server.request_set_primary_selection.attach(
      &server.seat->events.request_set_primary_selection, &server,
      Server::on_request_set_primary_selection);
  // Drag and drop. Both halves: one decides whether a drag may start, the
  // other gives what is being dragged somewhere to be drawn.
  server.request_start_drag.attach(&server.seat->events.request_start_drag,
                                   &server, Server::on_request_start_drag);
  server.start_drag.attach(&server.seat->events.start_drag, &server,
                           Server::on_start_drag);

  // A LavaUI client's window, drawn here and composited with no copy.
  //
  // This is the whole shape of the thing: the client owns no GPU and no
  // window. It runs a view tree, lays it out, and writes draw commands
  // straight into shared memory. Canvas — in *this* process, on the GPU
  // wlroots is using — replays them into an image whose memory is exported as
  // a dmabuf, and the scene graph shows it alongside ordinary Wayland
  // windows. Nothing is copied at either boundary: the bytes the client
  // writes are the bytes canvas reads, and the pixels canvas draws are the
  // pixels wlroots samples.
  // One canvas device for the whole compositor, brought up before any client
  // connects. Surfaces are windows on it.
  auto canvas_renderer = lava::CanvasRenderer::create(
      server.renderer, static_cast<uint32_t>(server.config.render.msaa));
  lava::CanvasRenderer::setScrollEasing(server.config.render.scrollEasingMs);
  SurfaceRegistry surfaces;
  surfaces.bind(canvas_renderer.get(), &server.workspaces);
  surfaces.bind(&server);
  server.surfaces = &surfaces;
  // The starting state, which the screens will revise. Only an override makes
  // it anything other than "hold what the budget allows", but the cache is
  // told either way rather than left to a default it agrees with by accident.
  server.syncImageSpeculation();
  // Late AppMenu addresses (Qt often set_address after map) re-notify the
  // panel only when the surface that changed is the focused one.
  server.appmenu.setOnChanged(
      [&surfaces](wlr_surface *surface) { surfaces.onAppMenuChanged(surface); });
  if (!canvas_renderer) {
    wlr_log(WLR_ERROR, "no canvas device — LavaUI surfaces cannot be drawn");
  }

  // The face titles are drawn in. Same directory LavaUI's clients use, since
  // the compositor's own text should not look like a different desktop.
  {
    const char *root = std::getenv("LAVA_UI_FONTS");
    const std::string dir = root ? root : LAVA_UI_FONTS;
    surfaces.initDecoration(dir + "/OpenSans-Regular.ttf", 14.f);
  }
  surfaces.setAppearance(
      static_cast<float>(server.config.appearance.cornerRadius),
      static_cast<float>(server.config.appearance.shadowBlur),
      server.config.appearance.shadowOpacity,
      static_cast<float>(server.config.appearance.shadowOffsetY));
  surfaces.setInactiveShadow(server.config.appearance.shadowInactive);
  surfaces.start(wl_display_get_event_loop(server.display));

  // Before the control plane, not after it: the socket's name is what tells
  // one session from another, and the control plane publishes its reference
  // under that name. Binding it here costs nothing, because the event loop
  // does not run until `wl_display_run` far below — no client can connect in
  // between, whatever it finds in the environment.
  const char *socket = wl_display_add_socket_auto(server.display);
  if (!socket) {
    std::cerr << "Could not create a Wayland socket\n";
    wl_display_destroy(server.display);
    return EXIT_FAILURE;
  }
  // Clients find the compositor through the environment, so a terminal
  // launched from here inherits the right socket — and, since the reference
  // is named after it, the right control plane — without being told either.
  setenv("WAYLAND_DISPLAY", socket, 1);

  auto control = lava::ControlPlane::start(
      wl_display_get_event_loop(server.display), surfaces);
  if (control) {
    surfaces.bind(control.get());
    server.control = control.get();
  } else {
    // Not fatal: a compositor without a control plane still runs ordinary
    // Wayland clients. What it cannot do is host a LavaUI one, since there is
    // no way left for a client to ask for a surface.
    wlr_log(WLR_ERROR, "no control plane — LavaUI clients cannot connect");
  }

  // Idle timers, screen power, the lock and logind. After the control plane,
  // which is how the lock screen hears its answers.
  server.initLock(wl_display_get_event_loop(server.display));

  // `kill -HUP` re-reads the config. The event loop delivers it, so it lands
  // on the loop thread like everything else rather than in a signal handler
  // where almost nothing here would be safe to call.
  wl_event_loop_add_signal(
      wl_display_get_event_loop(server.display), SIGHUP,
      [](int, void *data) {
        static_cast<Server *>(data)->reloadConfig();
        return 0;
      },
      &server);

  // `kill -USR2` dumps the GPU report. Worth a signal of its own rather than
  // only a periodic one: the periodic dump rides the output frame, and a desktop
  // with nothing animating on it produces no frames — so the moment you most
  // want to know what is holding 1.4 GB is the moment the timer stops firing.
  // `kill -USR1` delivers `LAVA_TEST_DROP` as if it had been dragged in.
  //
  // A test lever, and the only one available: a Wayland drag is a conversation
  // between two clients that begins with a real pointer press on a real input
  // device, and headless wlroots has neither. What this stands in for is
  // exactly one step — the bytes arriving off the source — and everything
  // after it, the queue, the event, the RPC, the bridge, the router and the
  // app's handler, is the shipping path.
  wl_event_loop_add_signal(
      wl_display_get_event_loop(server.display), SIGUSR1,
      [](int, void *data) {
        static_cast<Server *>(data)->deliverTestDrop();
        return 0;
      },
      &server);

  wl_event_loop_add_signal(
      wl_display_get_event_loop(server.display), SIGUSR2,
      [](int, void *data) {
        auto *server = static_cast<Server *>(data);
        if (server->surfaces == nullptr) return 0;
        canvas::printGpuReport(server->surfaces->gpuReport(), std::cerr,
                               /*verbose=*/true);
        return 0;
      },
      &server);

  // `kill` and Ctrl+C leave through the same door the compositor's own quit
  // binding uses: stop the loop, then unwind. See the mask in `main`.
  for (const int signal : {SIGTERM, SIGINT}) {
    wl_event_loop_add_signal(
        wl_display_get_event_loop(server.display), signal,
        [](int number, void *data) {
          wlr_log(WLR_INFO, "shutting down on signal %d", number);
          lava::arm_shutdown_watchdog();
          wl_display_terminate(static_cast<wl_display *>(data));
          return 0;
        },
        server.display);
  }

  // X11 applications, through Xwayland. Lazy: the X server is not started
  // until something actually tries to connect, so a session that never runs an
  // X11 client never pays for one.
  //
  // Not fatal if it fails — a compositor without Xwayland runs every Wayland
  // client exactly as before, and says so rather than looking healthy while
  // `DISPLAY` points at nothing.
  server.xwayland =
      wlr_xwayland_create(server.display, compositor, /*lazy=*/true);
  if (server.xwayland != nullptr) {
    server.new_xwayland_surface.attach(&server.xwayland->events.new_surface,
                                       &server,
                                       Server::on_new_xwayland_surface);
    server.xwayland_ready.attach(&server.xwayland->events.ready, &server,
                                 Server::on_xwayland_ready);
    // Now, not on `ready`. The socket is bound when the server object is
    // created; what lazy mode defers is starting the X server behind it, and
    // that does not happen until a client connects — which no client will do
    // while DISPLAY is unset. Waiting for `ready` to publish it is a deadlock
    // that looks exactly like Xwayland being broken.
    setenv("DISPLAY", server.xwayland->display_name, 1);
    wlr_log(WLR_INFO, "xwayland: DISPLAY=%s (starting on first client)",
            server.xwayland->display_name);
  } else {
    wlr_log(WLR_ERROR, "xwayland: unavailable — X11 clients cannot connect");
  }

  if (!wlr_backend_start(server.backend)) {
    std::cerr << "Could not start compositor backend\n";
    wl_display_destroy(server.display);
    return EXIT_FAILURE;
  }

  // The desktop's own parts, last: they are clients, and everything a client
  // needs — the socket above, the control plane, an output to be laid out
  // against — exists by now. Started here rather than by a session manager
  // because they are not a choice (see `shell.hpp`).
  lava::ShellSupervisor shell;
  surfaces.bind(&shell);
  if (server.config.shell.enabled && std::getenv("LAVA_NO_SHELL") == nullptr) {
    std::vector<lava::ShellComponent> components;
    const auto want = [](const std::string &program) {
      return !program.empty() && program != "off" && program != "none";
    };
    if (want(server.config.shell.panel)) {
      components.push_back({"panel", server.config.shell.panel, {}});
    }
    if (want(server.config.shell.dock)) {
      components.push_back({"dock", server.config.shell.dock, {}});
    }
    // Supervised like the other two, and for the same reason: a desktop whose
    // right-click stopped working is broken rather than differently
    // configured. It is idle almost all the time — it draws when a menu is
    // open and never otherwise — so the heartbeat that catches a wedged panel
    // says nothing about this one, and only the process ending restarts it.
    if (want(server.config.shell.menu)) {
      components.push_back(
          {"menu", server.config.shell.menu, {}, /*watched=*/false});
    }
    shell.start(wl_display_get_event_loop(server.display), std::move(components));
  } else {
    wlr_log(WLR_INFO, "shell: not starting anything (disabled)");
  }

  // The user's own programs, after the desktop's: the socket is in the
  // environment, the control plane is listening, and the panel is on its way.
  //
  // On its way is enough. An applet that starts before the tray exists is not
  // a lost applet — a StatusNotifierItem re-registers when the watcher
  // appears, which is what happens a moment later when the panel finishes
  // coming up. Waiting for the panel would mean inventing a signal for
  // "ready" that nothing else needs.
  // After the socket exists. A nested compositor claims a .test name
  // so it cannot steal the session's Screenshot impl or restart the
  // user's xdg-desktop-portal — that restart, done synchronously, is
  // what locked the last session: the portal came back, asked us for
  // a shot, and we were still inside `system()`.
  {
    lava::ScreenshotPortal::Options opts;
    if (nested) {
      opts.busName = "org.freedesktop.impl.portal.desktop.lava.test";
      opts.claimDesktop = false;
    }
    server.screenshotPortal = std::make_unique<lava::ScreenshotPortal>();
    if (!server.screenshotPortal->start(
            wl_display_get_event_loop(server.display),
            [&server]() { return server.schedulePortalCapture(); }, opts)) {
      server.screenshotPortal.reset();
    }
  }

  if (nested) {
    wlr_log(WLR_INFO, "autostart: skipped, this session is nested");
  } else if (server.config.shell.enabled &&
             std::getenv("LAVA_NO_SHELL") == nullptr &&
             std::getenv("LAVA_NO_AUTOSTART") == nullptr) {
    run_autostart();
  }

  std::cout << "Compositor running on WAYLAND_DISPLAY=" << socket << '\n';
  wl_display_run(server.display);
  // While the windows are still there: a SIGTERM must not forget where
  // they sat just because nobody closed them first.
  surfaces.flushPlacements();
  // Before the clients are destroyed: they are our children, and a component
  // told to go while its socket still works exits cleanly rather than dying of
  // a broken connection.
  shell.stop();
  // A session ending while locked ends its lock screen too: it is ours, and
  // nobody else will tell it.
  if (const pid_t pid = g_lockPid.load(); pid > 0) ::kill(pid, SIGTERM);
  // The bus watch lives on this display's loop.
  server.screenshotPortal.reset();
  wl_display_destroy_clients(server.display);
  // Then the control plane, before the display it publishes a way into: a
  // client that reads the reference after this point gets nothing, which is
  // the truth, rather than an endpoint that answers until it does not.
  if (control) {
    surfaces.bind(static_cast<lava::ControlPlane *>(nullptr));
    server.control = nullptr;
    control.reset();
  }
  server.detachListeners();
  // A drag chip is a canvas surface, and the renderer it was drawn on does not
  // outlive this function.
  server.clearLavaDragChip();
  // The backend by hand, before the display rather than with it.
  //
  // `wl_display_destroy` tears down its globals first and its event loop
  // second, and the backend hangs off the loop — so every output and input
  // device is destroyed *after* the seat they belong to. The compositor's own
  // handlers run in that window: a keyboard going away recomputes the seat's
  // capabilities, and by then `wlr_seat_set_capabilities` is reading freed
  // memory. Destroying the backend here runs those handlers while the seat,
  // the scene and the output layout are all still there, which is the order
  // they were written for.
  //
  // Only reachable at all since SIGTERM stopped killing the process outright,
  // which is why it survived this long: the quit binding hit it, and quitting
  // by keyboard is not what anyone does to a compositor that is their session.
  server.outputsTearingDown = true;
  if (server.outputFloorIdle != nullptr) {
    wl_event_source_remove(server.outputFloorIdle);
    server.outputFloorIdle = nullptr;
  }
  wlr_backend_destroy(server.backend);
  wl_display_destroy(server.display);
  return EXIT_SUCCESS;
}
