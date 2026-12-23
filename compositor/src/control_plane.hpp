#pragma once

#include "pointer_settings.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "bridge/canvas_engine.hpp"
#include "render/draw_command.hpp"
#include "render/exif.hpp"
#include "render/gpu_report.hpp"

struct wl_event_loop;

/// The compositor's half of the LavaUI control plane.
///
/// Everything that is not pixels. Draw lists cross through the arena — a
/// mapping the client writes once and canvas reads in place — and what is left
/// over is small, request/response shaped, and happens at human rates: naming
/// a font, asking for a surface, saying a frame is ready, and carrying input
/// back the other way.
///
/// That last one is why this exists at all. The compositor owns the window, so
/// it owns the only pointer and keyboard in the system; a process that draws
/// into shared memory has no other way to learn that the mouse moved. Before
/// this, a client could be *shown* and not *used*.
///
/// See `idl/lava.npidl`, which is the authority for both sides — the C++
/// servant here and the Swift proxy in `LavaClient` are generated from it.
namespace lava {

/// What the control plane needs from the compositor.
///
/// Implemented in `main.cpp`, where the scene graph and the surfaces live.
/// **Every method is called on the Wayland event loop thread** — the POA is
/// given a dispatch executor that hops there first, so none of these has to
/// think about it. That is a property of the POA rather than a rule each
/// method remembers, which matters because forgetting it would mean touching
/// wlroots and Vulkan from an RPC thread: a failure that is rare, late, and
/// nowhere near the mistake.
struct CompositorHost {
  virtual ~CompositorHost() = default;

  /// Id to stamp into `GlyphInstance.fontId`, or -1 if the face will not load.
  ///
  /// Keyed on the file's contents rather than its path, so the size is 26.6
  /// fixed point and the face index and hinting come along — see
  /// `canvas::FontKey`.
  virtual int registerFont(const std::string &path, uint32_t pixelSize26_6,
                           uint32_t faceIndex, uint32_t rasterFlags) = 0;

  /// Id to stamp into an `Image` command's `param`, or -1 if the file will
  /// not decode. `key` is the caller's name for the entry — the same string
  /// `releaseImage` is given — and `outWidth`/`outHeight` come back as the
  /// *decoded* size, which `maxPixelSize` changes.
  virtual int registerImage(const std::string &key, const std::string &path,
                            uint32_t maxPixelSize, canvas::ImageTurn turn,
                            uint32_t &outWidth, uint32_t &outHeight) = 0;

  /// The same, from encoded bytes (PNG, JPEG, …) rather than a path.
  virtual int registerImageData(const std::string &key, const uint8_t *bytes,
                                size_t byteCount, uint32_t maxPixelSize,
                                uint32_t &outWidth, uint32_t &outHeight) = 0;

  /// The two halves of `registerImage`, for a caller that decodes elsewhere
  /// (`Images`, off the loop). Both are loop-only: they touch the device.
  ///
  /// The texture id of `key` if the device still holds it — drawn by someone
  /// or dormant — or 0, in which case the caller has a decode to do.
  virtual int reviveImage(const std::string &key, uint32_t &outWidth,
                          uint32_t &outHeight) = 0;
  /// Uploads pixels decoded off the loop as `key`. Texture id, or -1.
  virtual int uploadImage(const std::string &key,
                          const canvas::DecodedImage &decoded,
                          uint32_t &outWidth, uint32_t &outHeight) = 0;

  /// Drops the compositor's reference to `key`.
  virtual void releaseImage(const std::string &key) = 0;

  /// The same, for a key nothing can ask for again (a raw-pixel upload):
  /// freed, not left dormant. See `TextureManager::discardTexture`.
  virtual void discardImage(const std::string &key) = 0;

  /// `Images.GetVideoTarget`: the renderer's render node and the ABGR8888
  /// modifiers it imports.
  virtual void videoTarget(std::string &renderNode,
                           std::vector<uint64_t> &modifiers) = 0;
  /// Imports a client's single-plane dma-buf, adopting `fd` whatever the
  /// outcome. A handle, or 0.
  virtual uint32_t attachVideoBuffer(int fd, uint32_t width, uint32_t height,
                                     uint32_t fourcc, uint64_t modifier,
                                     uint32_t offset, uint32_t stride) = 0;
  /// Copies the buffer into its texture. Texture id, or -1.
  virtual int showVideoBuffer(uint32_t handle, uint32_t &outWidth,
                              uint32_t &outHeight) = 0;
  virtual void detachVideoBuffer(uint32_t handle) = 0;

  /// What was dropped on `surfaceId` since the last time it asked, and clears
  /// it. Empty for a surface nothing was dropped on, which is every surface
  /// almost all of the time — the client only asks when an event told it to.
  virtual std::vector<std::string> takeDroppedPaths(uint32_t surfaceId) = 0;

  /// A drag chip as the client emitted it: a draw list with its origin at
  /// the chip's top-left, `width` × `height` pixels, hung `offsetX`,
  /// `offsetY` from the pointer. Mirrors `DragImage` in the IDL, already
  /// checked by the servant. No commands means no chip.
  struct DragChip {
    uint32_t width = 0;
    uint32_t height = 0;
    float offsetX = 0.f;
    float offsetY = 0.f;
    std::vector<canvas::DrawCommand> commands;
    std::vector<canvas::GlyphInstance> glyphs;
    std::vector<canvas::MeshVertex> meshVertices;
    std::vector<canvas::GradientDesc> gradients;
  };

  /// Starts a file drag from `surfaceId`. False only if the surface is gone.
  /// A missing button, empty paths, or a drag already running are no-ops
  /// that still return true — see `StartDrag`.
  virtual bool startDrag(uint32_t surfaceId,
                         const std::vector<std::string> &paths,
                         const DragChip &chip) = 0;

  /// One window as a shell sees it. Mirrors `WindowInfo` in the IDL without
  /// dragging the generated header into this one.
  struct WindowEntry {
    uint32_t surfaceId = 0;
    std::string title;
    std::string appId;
    uint32_t workspace = 0;
    bool minimized = false;
    bool focused = false;
    uint32_t width = 0;
    uint32_t height = 0;
  };

  /// Every window, and which workspace is showing. For a subscriber that has
  /// just arrived; after that the compositor pushes.
  virtual void windowList(uint32_t &outCurrentWorkspace,
                          std::vector<WindowEntry> &outWindows) const = 0;

  /// Restores, raises and focuses a window. False if the id is unknown.
  virtual bool activateWindow(uint32_t surfaceId) = 0;
  // ─── Context menu ────────────────────────────────────────────────────────
  //
  // The right-click menu. The compositor builds it and acts on it; a client
  // draws it and reports what was clicked. See `SubscribeMenu` in the IDL for
  // why the ownership runs that way.

  /// One row, mirroring `MenuItem` in the IDL so this header stays clear of
  /// the generated one — the same reason `WindowEntry` is a mirror.
  struct MenuEntry {
    /// A `MenuAction`. Opaque to the client, which only echoes it back.
    uint32_t id = 0;
    std::string title;
    /// 0 command, 1 checkbox, 2 separator, 3 submenu, 4 heading — `MenuItemKind`'s ordinals.
    uint32_t kind = 0;
    bool checked = false;
    bool enabled = true;
    std::string shortcut;
    /// 0 for a root row. Otherwise the submenu row this one sits under.
    /// See `MenuItem.parent` in the IDL.
    uint32_t parent = 0;
    /// SVG path data for the row's glyph, or empty. See `MenuItem.icon`.
    std::string icon;
  };

  /// Opens the surface a context menu is drawn into. 0 if the arena does not
  /// exist, or if the compositor has no output to place one on yet.
  virtual uint32_t createMenuSurface(const std::string &arenaId,
                                     uint32_t width, uint32_t height,
                                     const std::string &appId) = 0;

  /// Whether this id is a menu surface — what `SubscribeMenu` checks before
  /// agreeing to place a client's window at the pointer and grab for it.
  virtual bool isMenuSurface(uint32_t surfaceId) const = 0;

  /// "The menu for `serial` measured `width` × `height`": place it, take the
  /// grab, show it. False when the surface is unknown; a stale serial is not
  /// an error and is simply dropped.
  virtual bool showMenu(uint32_t surfaceId, uint32_t serial, uint32_t width,
                        uint32_t height) = 0;

  /// A hidden fly-out plate. 0 when there is no menus tree to put it in.
  /// See `CreateSubmenuSurface`.
  virtual uint32_t createSubmenuSurface(const std::string &arenaId,
                                        uint32_t width, uint32_t height) = 0;

  /// Place a measured fly-out beside a row. False when the surface is
  /// unknown or not a submenu plate. A stale serial is dropped, not an error.
  /// See `ShowSubmenu`.
  virtual bool showSubmenu(uint32_t surfaceId, uint32_t parentId,
                           uint32_t serial, int32_t rowX, int32_t rowY,
                           uint32_t rowW, uint32_t rowH, uint32_t width,
                           uint32_t height) = 0;

  /// "Show this menu for `surfaceId`, anchored at `x`,`y` in that surface's
  /// own coordinates." Returns the serial the answer will name, or 0 when
  /// there is no menu client to draw it or the surface is unknown.
  ///
  /// The compositor decides nothing about what is on this one — see `OpenMenu`
  /// in the IDL. Every id in `items` is the caller's and comes back to the
  /// caller untouched.
  virtual uint32_t openClientMenu(
      uint32_t surfaceId, int32_t x, int32_t y, const std::string &title,
      const std::vector<MenuEntry> &items) = 0;

  /// The client's answer. `chosen` is a `MenuEntry::id`, or 0 for dismissed.
  virtual void menuChosen(uint32_t serial, uint32_t chosen) = 0;

  /// The menu client went away — its stream ended or its process died. Any
  /// menu still on screen belongs to nobody now and comes down.
  virtual void menuClientLeft(uint32_t surfaceId) = 0;


  /// Limits where a surface takes pointer input. `w` or `h` of 0 restores the
  /// One rectangle a surface accepts pointer input in, mirroring `InputRect`
  /// in the IDL — the same reason `WindowEntry` is a mirror: this header stays
  /// clear of the generated one.
  struct InputRect {
    int32_t x = 0;
    int32_t y = 0;
    uint32_t w = 0;
    uint32_t h = 0;
  };

  /// Limits where a surface takes pointer input, to the union of `rects`. An
  /// empty list restores the whole surface. False if the id is unknown.
  virtual bool setInputRegion(uint32_t surfaceId,
                              std::vector<InputRect> rects) = 0;

  /// One plate of desktop frosted behind a surface: `BackdropPlate` in the
  /// IDL with its effects read out, for the same reason `InputRect` above is
  /// a mirror.
  struct FrostRect {
    float x = 0.f;
    float y = 0.f;
    float w = 0.f;
    float h = 0.f;
    float cornerRadius = 0.f;
    /// How far its rim bends, in pixels; 0 is flat.
    float refraction = 0.f;
    /// The grain of frosted glass on it, 0…1.
    float frost = 0.f;
    /// Its blur radius. A plate without one is not drawn.
    float radius = 0.f;
    /// The light its rim catches, 0…1.
    float rim = 0.f;
    /// How much larger the desktop under it is drawn, about its centre; 1 is
    /// none.
    float magnification = 1.f;
    /// How much colour the frost keeps, CSS `saturate()`; 1 is unchanged.
    float saturation = 1.f;
  };

  /// The desktop behind this surface (`SetBackdrop`), one plate per rect. A
  /// rect with `w` or `h` of 0 is the whole surface, which is what a window
  /// that is itself the glass asks for; otherwise it is in the surface's own
  /// coordinates, and `cornerRadius` rounds its plate so a popup's frost
  /// matches the popup. Empty turns the backdrop off.
  virtual bool setBackdrop(uint32_t surfaceId, std::vector<FrostRect> plates) = 0;

  /// Remembers the pointer image a surface wants, and applies it now if the
  /// pointer is over that surface. `shape` is a `CursorShape` ordinal — an
  /// integer rather than the generated enum, the same way `createPanel` takes
  /// `edge`, so this header stays independent of the stubs.
  ///
  /// No return: the call behind it is `[unreliable]` and has no reply to put
  /// a failure in, so an unknown surface is dropped rather than reported.
  virtual void setCursor(uint32_t surfaceId, uint32_t shape) = 0;
  /// False when there is no such surface. See `lava::Compositor::LockPointer`.
  virtual bool lockPointer(uint32_t surfaceId, bool locked) = 0;

  /// Opens a surface driven by `arenaId`. 0 if the arena does not exist.
  ///
  /// `decorated` is `WindowFrame::server` — the compositor draws the title
  /// bar. A bool rather than the generated enum so this header stays
  /// independent of the stubs, the same way `createPanel` takes `edge` as an
  /// integer.
  ///
  /// `dialog` opens it as a transient window of `parentId` (0 for none): no
  /// remembered frame is read or written for it, and it is centred over its
  /// parent. See `CreateDialogSurface` in the IDL.
  ///
  /// `alwaysOnTop` and `fixedFrame` are `WindowTraits`' — see the IDL. Set
  /// before the window is placed, because a fixed window takes no
  /// remembered frame.
  virtual uint32_t createSurface(const std::string &arenaId, uint32_t width,
                                 uint32_t height, const std::string &title,
                                 bool decorated, const std::string &appId,
                                 bool dialog = false, uint32_t parentId = 0,
                                 bool alwaysOnTop = false,
                                 bool fixedFrame = false) = 0;
  /// `WindowTraits.singleInstance`: the window `appId` already has, brought
  /// to the current workspace and activated, or 0 when it has none (or
  /// `appId` is empty). Asked in the same loop turn as the `createSurface`
  /// that follows a 0, which is what makes the check race-free.
  virtual uint32_t bringInstanceHere(const std::string &appId) = 0;
  /// Opens a panel docked to `edge`, `thickness` deep. 0 if the arena does
  /// not exist. `reserve` asks that windows be laid out around it.
  virtual uint32_t createPanel(const std::string &arenaId, uint32_t edge,
                               uint32_t thickness, bool reserve,
                               const std::string &title,
                               const std::string &appId) = 0;

  /// A borderless popup of `parentId`, placed under `anchor` and dismissed
  /// by a press that misses it. 0 if the arena or the parent does not exist.
  /// See `CreatePopupSurface`.
  virtual uint32_t createPopupSurface(
      const std::string &arenaId, uint32_t width, uint32_t height,
      const std::string &title, uint32_t parentId, int32_t anchorX,
      int32_t anchorY, uint32_t anchorW, uint32_t anchorH) = 0;

  /// See `ResizePopup`. Ignored for a surface that is not a popup.
  virtual void resizePopup(uint32_t surfaceId, uint32_t width,
                           uint32_t height) = 0;

  virtual bool destroySurface(uint32_t surfaceId) = 0;
  virtual bool surfaceExists(uint32_t surfaceId) const = 0;

  /// Whether a window on the current workspace overlaps this panel's own
  /// rectangle — the question behind `SubscribePanelArea`.
  ///
  /// False for anything that is not a panel, including a surface that has
  /// gone: "nothing is in the way" is the safe answer for a dock, because it
  /// leaves the dock visible rather than hiding it over an empty desktop.
  virtual bool panelCovered(uint32_t surfaceId) const = 0;

  // ─── Window state ────────────────────────────────────────────────────────
  //
  // What a title bar's buttons do, for the client that draws its own. Each
  // returns false only when the surface is unknown, so the servant can turn
  // that into `SurfaceNotFound` without asking twice.

  /// Hands the pointer to an interactive move of `surfaceId`. No-op when no
  /// button is down — see `BeginMove`.
  virtual bool beginMove(uint32_t surfaceId) = 0;

  /// Fills the work area or restores; `outMaximized` is the state it ended in.
  virtual bool toggleMaximize(uint32_t surfaceId, bool &outMaximized) = 0;

  /// Maximizes or restores; false when there is no such surface.
  virtual bool setMaximized(uint32_t surfaceId, bool on) = 0;

  /// Hides the window without ending it.
  virtual bool minimize(uint32_t surfaceId) = 0;

  /// The panel's Window menu — see `SetAlwaysOnTop`, `CenterWindow` and
  /// `CloseWindow` in the IDL. False when there is no such surface.
  virtual bool setAlwaysOnTop(uint32_t surfaceId, bool on) = 0;
  virtual bool centerWindow(uint32_t surfaceId) = 0;
  virtual bool closeWindow(uint32_t surfaceId) = 0;

  /// Re-thickens a panel, reserving `reserved` of it. False when the surface
  /// is unknown or is not a panel. See `SetPanelThickness`.
  /// The client's own floor for its window, in pixels. Zero means no opinion
  /// about that axis. False if the surface is gone.
  virtual bool setMinSize(uint32_t surfaceId, uint32_t minWidth,
                          uint32_t minHeight) = 0;

  /// Whether the user may resize, maximize, or fullscreen this surface.
  /// False if the surface is gone.
  virtual bool setResizable(uint32_t surfaceId, bool resizable) = 0;

  /// Programmatically resizes a client surface. False if the surface is gone.
  virtual bool resizeSurfaceById(uint32_t surfaceId, uint32_t width,
                                 uint32_t height) = 0;

  virtual bool setPanelThickness(uint32_t surfaceId, uint32_t thickness,
                                 uint32_t reserved) = 0;

  /// What the desktop looks like: corner radius, and the shadow a focused
  /// window casts. See `Appearance` in the IDL.
  virtual void appearance(float &outCornerRadius, float &outShadowBlur,
                          float &outShadowOpacity,
                          float &outShadowOffsetY) const = 0;

  /// The system colour theme name (`dark` / `light` / `nebula`).
  virtual void systemTheme(std::string &outName) const = 0;
  virtual void updateSystemTheme(const std::string &name,
                                 std::string &outError) = 0;

  // ─── Settings ────────────────────────────────────────────────────────────
  //
  // The desktop's preferences, for the app that exists to change them. Each
  // setter does two things and both matter: it applies the change to the
  // running compositor, and it writes it to `lava.conf` so the next session
  // has it too.
  //
  // `outError` is how the second half reports: empty means saved, non-empty
  // means the change is live but did not reach the file. The distinction is
  // worth carrying because the user can see the first half happen, and would
  // otherwise find out about the second half at the next login.
  //
  // Mirrors of the IDL's messages rather than the generated types, for the
  // reason `WindowEntry` is: this header stays independent of the stubs.

  struct KeyboardState {
    std::string layout;
    std::string variant;
    std::string options;
    std::string model;
    std::string rules;
    int32_t repeatRate = 0;
    int32_t repeatDelay = 0;
    /// "alt" or "super" — see `KeyboardConfig::modKey`.
    std::string modKey = "alt";
  };

  /// One layout, or one variant of one — `variant` empty means the layout
  /// itself. See `KeyboardLayout` in the IDL.
  struct LayoutEntry {
    std::string code;
    std::string variant;
    std::string description;
  };

  /// One compiled-in shortcut, as the key handler's own table describes it.
  struct BindingEntry {
    std::string modifiers;
    std::string key;
    std::string action;
    std::string description;
  };

  struct ModeEntry {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refresh = 0;  ///< mHz
    bool current = false;
    bool preferred = false;
  };

  struct OutputEntry {
    std::string name;
    std::string description;
    bool enabled = true;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refresh = 0;
    float scale = 1.f;
    uint32_t transform = 0;
    /// The screen that is actually hosting the panel right now, not
    /// merely the remembered name — that one may be unplugged.
    bool primary = false;
  };

  /// What to set a screen to. 0 for a size, rate or scale means "the default
  /// for that field" — see `OutputRequest` in the IDL.
  struct OutputChange {
    std::string name;
    bool enabled = true;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refresh = 0;
    float scale = 0.f;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t transform = 0;
  };

  /// Where the settings below are saved. Named in `SettingsWriteFailed`, so
  /// a user told their change did not stick is told which file to look at.
  virtual std::string configPath() const = 0;

  /// Sets the desktop's look. Values are clamped to what can be drawn.
  virtual void updateAppearance(float cornerRadius, float shadowBlur,
                                float shadowOpacity, float shadowOffsetY,
                                std::string &outError) = 0;

  /// What the desktop is painted with now: `solid`/`picture`, `0x00RRGGBB`,
  /// the picture's path, and the fit mode.
  virtual void background(std::string &outMode, uint32_t &outColor,
                          std::string &outPicture,
                          std::string &outFit) const = 0;

  /// Sets the desktop background, applying before saving like the rest.
  ///
  /// The one setter here that can refuse outright. `outPictureError` is filled
  /// when the picture could not be read, and in that case *nothing* changed —
  /// not the screen and not the file — so the caller must report it as a
  /// refusal rather than as a failure to save. `outError` keeps its usual
  /// meaning: applied, not written.
  virtual void updateBackground(const std::string &mode, uint32_t color,
                                const std::string &picture,
                                const std::string &fit,
                                std::string &outPictureError,
                                std::string &outError) = 0;

  virtual void keyboardSettings(KeyboardState &out) const = 0;
  virtual void setKeyboardSettings(const KeyboardState &settings,
                                   std::string &outError) = 0;

  /// Every layout this machine's xkb offers. Empty if the rules cannot be
  /// read, which is a broken install rather than a machine with no layouts.
  virtual void keyboardLayouts(std::vector<LayoutEntry> &out) const = 0;

  /// Every shortcut the compositor takes for itself, from the table the key
  /// handler dispatches through.
  virtual void keyBindings(std::vector<BindingEntry> &out) const = 0;

  virtual void outputList(std::vector<OutputEntry> &out) const = 0;

  /// Every mode `name` can run at. False if no such screen is connected.
  virtual bool outputModes(const std::string &name,
                           std::vector<ModeEntry> &out) const = 0;

  /// Reconfigures a screen. False if no such screen is connected.
  virtual bool setOutput(const OutputChange &change, std::string &outError) = 0;

  /// Makes `name` the primary screen. False if no such connector is
  /// connected. An empty name clears the preference.
  virtual bool setPrimaryOutput(const std::string &name,
                                std::string &outError) = 0;

  // ─── Diagnostics ─────────────────────────────────────────────────────────

  /// GPU memory, with each canvas window named where the compositor can name
  /// it. `canvas::GpuReport` rather than a mirror struct: it is already plain
  /// data, and a third copy of these fields would be three places to forget.
  virtual canvas::GpuReport gpuReport() = 0;

  /// Writes the atlas pages under `directory`; returns what it wrote. Sets
  /// `outError` only when nothing could be written *and* something was wrong —
  /// an atlas-less compositor writes nothing and reports no error.
  virtual std::vector<std::string> dumpAtlasImages(const std::string &directory,
                                                  std::string &outError) = 0;

  /// `"extend"` or `"mirror"`. See `SetArrangement`.
  virtual std::string arrangement() const = 0;
  virtual void setArrangement(const std::string &mode,
                              std::string &outError) = 0;

  /// The focused window and its title, for a subscriber that has just
  /// arrived. `outSurfaceId` is 0 when nothing has focus.
  ///
  /// `outMenuService` / `outMenuObjectPath` are the KDE Wayland AppMenu
  /// address for that window's dbusmenu export, or empty when the focused
  /// surface never sent one (Lava clients use the registrar + surface id
  /// instead). `outPid` is the focused client's Unix pid, or 0, and
  /// `outRegistrarId` the key its menu is registered under — the same number
  /// as `outSurfaceId` except for X11 clients, which use their XID.
  virtual void activeWindow(uint32_t &outSurfaceId, std::string &outTitle,
                            std::string &outMenuService,
                            std::string &outMenuObjectPath, uint32_t &outPid,
                            uint32_t &outRegistrarId, bool &outAlwaysOnTop,
                            std::string &outAppId) const = 0;

  /// "A frame is committed on this surface" — draw it. `serial` is the newest
  /// input the client had consumed when it laid the frame out, which is what
  /// says whether it knew its size yet; see `holdReveal` and `Present`.
  virtual void present(uint32_t surfaceId, uint32_t serial) = 0;

  /// The size a surface's client should draw at, for the opening `Resize`.
  virtual void surfaceSize(uint32_t surfaceId, float &outW, float &outH) const = 0;

  /// The output scale a surface is drawn at, for the opening `Scale` — sent
  /// only when it is not 1. See `InputEventKind::scale`.
  virtual float surfaceScale(uint32_t /*surfaceId*/) const { return 1.f; }

  /// "The client has been told what size it is, on event `serial`." The
  /// window's first reveal then waits for a `present` carrying at least that
  /// serial, so the frame the user first sees was laid out for the size the
  /// window actually is rather than the size the client asked for.
  virtual void holdReveal(uint32_t surfaceId, uint32_t serial) = 0;

  /// A wheel notch the client's own tree declined. See `ScrollUnclaimed`.
  virtual void scrollUnclaimed(uint32_t surfaceId, float dx, float dy) = 0;

  /// "This surface is still drawing." Only the components the compositor
  /// started are watched; for everything else this is a no-op. See
  /// `Heartbeat` in the IDL.
  virtual void heartbeat(uint32_t surfaceId) = 0;

  /// PNG of what is on screen for this surface. False if there was nothing to
  /// read back.
  virtual bool captureSurface(uint32_t surfaceId, int32_t x, int32_t y,
                              int32_t w, int32_t h, int32_t maxSide,
                              std::vector<uint8_t> &outPng, uint32_t &outW,
                              uint32_t &outH) = 0;

  /// Writes a PNG of the whole screen the pointer is on to a temporary file
  /// and answers with its path. `includeSelf` false leaves `surfaceId` — and
  /// its shadow and frost — out of it; the crop is in framebuffer pixels and
  /// an empty one means the whole screen. Empty string on failure.
  virtual std::string captureScreen(uint32_t surfaceId, bool includeSelf,
                                    int32_t x, int32_t y, int32_t w, int32_t h,
                                    int32_t maxSide) = 0;

  /// Fills the output with this surface, or restores what it had before.
  virtual void setSurfaceFullscreen(uint32_t surfaceId, bool on) = 0;

  /// Drops the cached `ImageSurface` poster for a window, at every size it
  /// was imported at. Unknown ids have no poster and are a no-op. See
  /// `ForgetWindowPoster`.
  virtual void forgetWindowPoster(uint32_t surfaceId) = 0;

  /// The seat's selection, as text. Empty when there is none or it is not
  /// text-shaped.
  ///
  /// The same selection every Wayland client reads, which is the point: a
  /// LavaUI client has no `wl_data_device` of its own, so without these two
  /// its copy and paste would be a private drawer that Firefox cannot see.
  virtual std::string clipboardText() const = 0;

  /// Offers the PNG in `path` as the seat selection, as `image/png`.
  virtual void setClipboardImageFile(const std::string &path) = 0;
  virtual std::vector<uint8_t> clipboardPng() const = 0;

  /// Offers `text` as the seat's selection, replacing what was there.
  virtual void setClipboardText(const std::string &text) = 0;

  /// The primary selection — what middle-click pastes. Filled by selecting
  /// rather than by copying, which is why a client sets it from wherever a
  /// drag ends.
  virtual std::string primarySelectionText() const = 0;
  virtual void setPrimarySelectionText(const std::string &text) = 0;

  /// Ends the session. Same path as the compositor's quit binding.
  virtual void endSession() = 0;

  // ─── Session lock ────────────────────────────────────────────────────────

  /// The lock screen's surface. 0 with `outReason` filled when refused: not
  /// locked, or `token` is not the one the lock screen was started with.
  virtual uint32_t createLockSurface(const std::string &arenaId,
                                     uint32_t width, uint32_t height,
                                     const std::string &token,
                                     std::string &outReason) = 0;

  /// Whether this id is the lock surface — what `SubscribeLock` checks.
  virtual bool isLockSurface(uint32_t surfaceId) const = 0;

  /// The lock screen subscribed: tell it where things stand. Called on the
  /// loop, inside the dispatch, so the answer is the first thing it reads.
  virtual void lockClientJoined(uint32_t surfaceId) = 0;

  /// One password attempt, on the loop. `password` is the host's from here,
  /// including the job of wiping it.
  virtual void lockAttempt(uint32_t surfaceId, std::string password) = 0;

  /// `[idle]`, in seconds; 0 is never. See `IdleSettings` in the IDL.
  virtual void idleSettings(uint32_t &outLockAfter, uint32_t &outScreenOffAfter,
                            uint32_t &outScreenOffLocked,
                            bool &outLockOnSuspend) const = 0;
  /// Applies, re-arms the timers, then saves. `outError` is a failed save.
  virtual void updateIdle(uint32_t lockAfter, uint32_t screenOffAfter,
                          uint32_t screenOffLocked, bool lockOnSuspend,
                          std::string &outError) = 0;
  /// Locks the session, as Mod+L does.
  virtual void lockSession() = 0;

  /// `[mouse]`, `[touchpad]` and `[render] scroll-easing`. See
  /// `PointerSettings` in the IDL.
  struct PointerState {
    lava::PointerConfig mouse;
    lava::PointerConfig touchpad;
    int32_t scrollEasingMs = 75;
    bool hasMouse = false;
    bool hasTouchpad = false;
    bool scrollEasingOverridden = false;
  };
  virtual void pointerSettings(PointerState &out) const = 0;
  /// Applies to every pointer, then saves. `outError` is a failed save.
  virtual void setPointerSettings(const PointerState &settings,
                                  std::string &outError) = 0;

  /// The workspace keys and Mod+D, for the panel's desktop menus.
  virtual void switchWorkspace(uint32_t index) = 0;
  virtual void toggleShowDesktop() = 0;

  /// The workspace on screen, and `[workspaces]` from the config: one name
  /// per workspace, empty for one with none. See `WorkspaceNames`.
  virtual void workspaceNames(uint32_t &outCurrent,
                              std::vector<std::string> &outNames) const = 0;
  /// Applies `names` (cleaned — `cleanWorkspaceName`), then saves the ones
  /// that changed to `[workspaces]`. `outError` is a failed save.
  virtual void setWorkspaceNames(const std::vector<std::string> &names,
                                 std::string &outError) = 0;
};

/// What the lock screen is told. `LockState` in the IDL; `status` is a
/// `LockStatus`.
struct LockInfo {
  uint32_t status = 0;
  uint32_t failures = 0;
  std::string user;
  std::string message;
  bool capsLock = false;
  bool numLock = false;
  std::string layout;
  bool screensOff = false;
};

class ControlPlane {
 public:
  /// Starts the RPC runtime and publishes the compositor's reference where
  /// clients look for it. Null, having said why, if it could not.
  ///
  /// `host` must outlive the returned object.
  static std::unique_ptr<ControlPlane> start(wl_event_loop *loop,
                                             CompositorHost &host);

  virtual ~ControlPlane() = default;

  /// Sends one input event to whoever has subscribed to `surfaceId`.
  ///
  /// Called from the loop thread, where events are produced. Fields mean what
  /// `canvas::InputEventKind` says they mean — the compositor forwards and
  /// interprets nothing, which is what makes this a field copy rather than a
  /// protocol.
  ///
  /// Returns the serial the event went out with, which is what a later
  /// `Present` is compared against to ask "was this frame laid out after
  /// that?" — 0 when nobody is subscribed and nothing went out.
  virtual uint32_t postInput(uint32_t surfaceId, uint32_t kind, float x,
                             float y, int32_t button, int32_t mods) = 0;

  /// Ends every subscription to a surface that has gone away.
  virtual void surfaceGone(uint32_t surfaceId) = 0;

  /// Asks the menu client to open a menu. False when nobody is subscribed,
  /// which is a desktop with no context menu rather than a failure.
  ///
  /// Called from the loop thread, where the right-click was seen. Like every
  /// other push here it queues and returns — see `StreamPump`.
  virtual bool postMenu(uint32_t serial, int32_t x, int32_t y, uint32_t target,
                        const std::string &title,
                        const std::vector<CompositorHost::MenuEntry> &items,
                        uint32_t maxHeight) = 0;

  /// The answer to one `OpenMenu`, back to the surface that asked for it.
  ///
  /// False when that surface is not listening any more — its process exited
  /// while its own menu was up, which is a menu nobody needs the answer to.
  /// Called from the loop thread, like every other push here.
  virtual bool postMenuChoice(uint32_t surfaceId, uint32_t serial,
                              uint32_t chosen) = 0;

  /// Whether anyone is listening for `surfaceId`'s menu answers. What
  /// `OpenMenu` checks before opening a menu whose result would go nowhere.
  virtual bool menuChoiceSubscribed(uint32_t surfaceId) = 0;

  /// "The set of windows changed" — to every shell watching. Called from the
  /// loop thread on anything a dock would draw differently.
  virtual void postWindowList() = 0;

  /// "Something moved" — recompute whether each subscribed panel is covered,
  /// and tell the ones whose answer changed.
  ///
  /// Called from far more places than `postWindowList`, because this depends
  /// on geometry and that one does not: a window dragged across the bottom of
  /// the screen changes nothing about the window *list*. Cheap to call
  /// wrongly — it is a rectangle test per panel, and it sends nothing when
  /// the answer is what it was.
  virtual void postPanelAreas() = 0;

  /// "The focused window is now this one" — to every panel watching.
  ///
  /// Called from the loop thread on every focus change, including the change
  /// to nothing, and again when the focused window's AppMenu address arrives
  /// late (Qt often sets it after map). Cheap when nobody is subscribed.
  virtual void postActiveWindow(uint32_t surfaceId, const std::string &title,
                                const std::string &menuService = {},
                                const std::string &menuObjectPath = {},
                                uint32_t pid = 0,
                                uint32_t registrarId = 0,
                                bool alwaysOnTop = false,
                                const std::string &appId = {}) = 0;

  /// "The system theme changed" — to every Lava client watching.
  virtual void postSystemTheme() = 0;

  /// The lock's state, to the lock screen. False when it is not listening.
  virtual bool postLockState(const LockInfo &info) = 0;

  /// Which session this compositor is: the name of its Wayland socket, which
  /// is what tells a nested compositor from the one it is running inside.
  /// `"default"` before the socket is bound, which no caller should see.
  static std::string sessionId();

  /// Where the reference is published. Clients read this file to find us.
  ///
  /// `$XDG_RUNTIME_DIR/lava-compositor-<session>.ior`, or `$LAVA_COMPOSITOR_IOR`
  /// verbatim when that is set — the escape hatch for a client that has to
  /// reach a compositor it did not inherit an environment from.
  static std::string referencePath();
};

}  // namespace lava
