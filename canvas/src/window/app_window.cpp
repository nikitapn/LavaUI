#include "window/app_window.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>

#include "render/render_device.hpp"
#include "render/render_window.hpp"
#include "util/key_codes.hpp"

#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>
#include "window/glfw_compat.hpp"
#if defined(CANVAS_HAVE_X11)
#define GLFW_EXPOSE_NATIVE_X11
#include <GLFW/glfw3native.h>
#endif
#if defined(__APPLE__)
#define GLFW_EXPOSE_NATIVE_COCOA
#include <GLFW/glfw3native.h>
#endif

AppWindow::AppWindow(RenderDevice &device, uint32_t id, int width, int height,
                     const std::string &title)
  : id_{id}
{
  // Window creation lives here rather than in RenderWindow: these hints are
  // app policy, and a compositor handing us a surface from somewhere else
  // should not have to go through GLFW at all.
  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
  glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
#if defined(__APPLE__)
  // Showing a window is what activates the app here: without it, one started
  // from a shell has no key window and its keys go to the terminal.
  glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_TRUE);
#else
  // Prefer not stealing focus from an already-open window.
  glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
#endif
  // Created hidden and shown by setWindowVisible, so nothing is presented
  // before the first frame has been drawn into it.
  glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);

  glfw_ = glfwCreateWindow(width < 1 ? 1 : width, height < 1 ? 1 : height,
                           title.empty() ? "Canvas" : title.c_str(), nullptr,
                           nullptr);
  if (!glfw_) throw std::runtime_error("glfwCreateWindow failed");

  try {
    render_ = std::make_unique<RenderWindow>(device, glfw_, id);
  } catch (...) {
    glfwDestroyWindow(glfw_);
    glfw_ = nullptr;
    throw;
  }

  installGlfwCallbacks();
  if (render_->deviceScale() != 1.f) queueScale(render_->deviceScale());
}

AppWindow::AppWindow(RenderDevice &device, uint32_t id, int width, int height)
  : id_{id}
{
  render_ = std::make_unique<RenderWindow>(
    device, static_cast<uint32_t>(width < 1 ? 1 : width),
    static_cast<uint32_t>(height < 1 ? 1 : height), id);
}

AppWindow::AppWindow(uint32_t id, int width, int height)
  : id_{id}
  , clientW_{static_cast<float>(width < 1 ? 1 : width)}
  , clientH_{static_cast<float>(height < 1 ? 1 : height)}
{
  // Nothing to build. No GLFW window, no RenderWindow, no device — the arena
  // and the input queue are default-constructed members and that is the whole
  // window. A client is visible in the only sense it can be: its producer
  // should be drawing, and whether anything reaches a screen is not its call.
  visible_ = true;
}

AppWindow::~AppWindow()
{
  // Renderer first: it holds a surface made from this GLFW window.
  render_.reset();
  for (GLFWcursor *&cursor : cursors_) {
    if (cursor == nullptr) continue;
    glfwDestroyCursor(cursor);
    cursor = nullptr;
  }
  if (glfw_) {
    glfwDestroyWindow(glfw_);
    glfw_ = nullptr;
  }
}

void AppWindow::initRenderers()
{
  if (render_) render_->initRenderers();
}

canvas::DrawList AppWindow::currentDrawList() const
{
  return canvas::DrawList{
    .commands           = drawCmds_.data(),
    .commandCount       = drawCmdCount_,
    .glyphs             = drawGlyphs_.data(),
    .glyphCount         = drawGlyphCount_,
    .meshVertices       = drawMeshVerts_.data(),
    .meshVertexCount    = drawMeshVertCount_,
    .spatialVertices    = drawSpatialVerts_.data(),
    .spatialVertexCount = drawSpatialVertCount_,
    .gradients          = drawGradients_.data(),
    .gradientCount      = drawGradientCount_,
  };
}

void AppWindow::prepare()
{
  if (!render_) return;
  const float oldScale = render_->deviceScale();
  if (render_->resize()) {
    // Another screen. First, for the reason `resizeExportedWindow` gives.
    if (render_->deviceScale() != oldScale) queueScale(render_->deviceScale());
    // Tell the producer so it re-lays-out and resubmits. Without this the
    // old fixed-size command list is presented into the new framebuffer.
    canvas::InputEvent ev;
    ev.kind = static_cast<uint32_t>(canvas::InputEventKind::resize);
    ev.x = static_cast<float>(render_->logicalExtent().width);
    ev.y = static_cast<float>(render_->logicalExtent().height);
    ev.button = 0;
    std::lock_guard lock(inputMu_);
    inputEvents_.push_back(ev);
  }
}

bool AppWindow::repaint()
{
  // A client has nothing to present: its frame is finished the moment it is
  // committed to the arena, and drawing it is someone else's job. Reported as
  // success so a producer's frame loop needs no branch of its own.
  if (!render_) return true;
  try {
    stepSceneAnimations();

    if (arena_) {
      // A producer that has published nothing since the last repaint leaves
      // `arenaFrame_` alone, so a resize or an expose still redraws the frame
      // we are holding rather than an empty one.
      if (arena_->acquireFrame(arenaFrame_)) {
        arenaHasFrame_ = true;
        ++arenaFramesTaken_;
      }
      if (!arenaHasFrame_) return true;
      if (canvas::traceFrames()) {
        std::cerr << "arena frame: cmds=" << arenaFrame_.commandCount
                  << " glyphs=" << arenaFrame_.glyphCount << '\n';
      }
      render_->render(arenaFrame_);
      noteSceneResume();
      return true;
    }

    render_->render(currentDrawList());
    noteSceneResume();
    return true;
  } catch (std::exception &ex) {
    std::cerr << ex.what() << '\n';
    return false;
  }
}

/// Steps node animations and tells the producer where they got to.
///
/// Called once per repaint, before the frame is drawn, so the offsets the
/// composer reads are the ones this step produced.
/// Re-answers hover, repaints if it changed, and tells the producer.
///
/// One function because the three always go together: the tint the renderer
/// draws and the node id the producer is told must never be different
/// answers to the same question.
void AppWindow::noteSceneHover(float x, float y)
{
  if (!render_ || !render_->updateSceneHover(x, y)) return;
  internalRepaint_ = true;

  canvas::InputEvent ev;
  ev.kind   = static_cast<uint32_t>(canvas::InputEventKind::nodeHover);
  ev.button = static_cast<int32_t>(render_->hoveredSceneNode());
  std::lock_guard lock(inputMu_);
  // Against the back only. A run of hover changes as the pointer crosses a
  // list collapses to the newest, but one separated by a MouseDown survives
  // — that adjacency is what tells the producer which node a click was for.
  if (!inputEvents_.empty() && inputEvents_.back().kind == ev.kind) {
    inputEvents_.back() = ev;
  } else {
    inputEvents_.push_back(ev);
  }
}

bool AppWindow::scrollSceneUnclaimed(float dx, float dy)
{
  // The producer walked its own chain, found nothing that wanted this notch,
  // and handed it back. Everything it *might* have used is now known not to
  // want it, so the deference that made `scroll` decline no longer applies.
  if (!render_ || !render_->scrollSceneNode(pointerX_, pointerY_, dx, dy,
                                            /*ignoreWheelClaims=*/true))
    return false;
  internalRepaint_ = true;
  glfwPostEmptyEvent();
  return true;
}

/// Asks for one more frame when a publish gave a parked scroll room to move.
///
/// After the render, not before: the span that decides this arrives with the
/// list, and `stepSceneAnimations` has already run for this frame against the
/// previous one. Skipping the frame would leave the scroll stopped short of a
/// target the producer has since drawn the content for — which looks exactly
/// like a scroll that ignored half the flick.
void AppWindow::noteSceneResume()
{
  if (!render_ || !render_->takeSceneResume()) return;
  internalRepaint_ = true;
  glfwPostEmptyEvent();
}

namespace {

/// The window's size in the units its content is laid out in, live.
///
/// The framebuffer's pixels, except on macOS, where GLFW sizes a window and
/// reports the pointer in points and a Retina framebuffer has two pixels to
/// each — see `RenderWindow::createSwapchain`.
void layoutSize(GLFWwindow *window, int &width, int &height)
{
#if defined(__APPLE__)
  glfwGetWindowSize(window, &width, &height);
#else
  glfwGetFramebufferSize(window, &width, &height);
#endif
}

/// Seconds on a monotonic clock, for stepping eased values.
///
/// Deliberately not `glfwGetTime`. GLFW's timer only runs after `glfwInit`,
/// and an engine drawing a compositor surface never initialises GLFW — it has
/// no windows, so there is nothing to initialise it for. There it returns 0,
/// which freezes every eased value at the moment it started: a hover tint that
/// never fades in, and an animation that reports itself as still running
/// forever because it never advances. Both were visible exactly once the
/// compositor started driving hover, and neither is a GLFW question.
double monotonicSeconds()
{
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

bool AppWindow::takeInternalRepaint()
{
  const bool was = internalRepaint_ || (render_ && render_->blinkDue());
  internalRepaint_ = false;
  return was;
}

double AppWindow::blinkDeadline() const
{
  return render_ ? render_->blinkDeadline() : -1.0;
}

void AppWindow::stepSceneAnimations()
{
  if (!render_) return;
  // Content scrolling under a stationary pointer changes what is beneath it
  // just as surely as moving the pointer does, so hover is re-answered every
  // frame and not only on motion.
  noteSceneHover(pointerX_, pointerY_);
  sceneMovedScratch_.clear();
  sceneFinishedScratch_.clear();
  const bool animating = render_->advanceSceneAnimations(
    monotonicSeconds(), sceneMovedScratch_, sceneFinishedScratch_);

  if (!sceneMovedScratch_.empty()) {
    std::lock_guard lock(inputMu_);
    for (const auto &moved : sceneMovedScratch_) {
      canvas::InputEvent ev;
      ev.kind   = static_cast<uint32_t>(canvas::InputEventKind::nodeScroll);
      ev.button = static_cast<int32_t>(moved.id);
      ev.x      = moved.x;
      ev.y      = moved.y;
      // Coalesced per node: an animating scroll emits one of these per frame,
      // and only the newest position says anything the older ones did not.
      // Scanned rather than compared against the back of the queue, because
      // two nodes can be animating at once and would otherwise take turns
      // failing to coalesce.
      auto existing = std::find_if(
        inputEvents_.begin(), inputEvents_.end(),
        [&](const canvas::InputEvent &queued) {
          return queued.kind == ev.kind && queued.button == ev.button;
        });
      if (existing != inputEvents_.end()) {
        *existing = ev;
      } else {
        inputEvents_.push_back(ev);
      }
    }
  }

  if (!sceneFinishedScratch_.empty()) {
    std::lock_guard lock(inputMu_);
    for (const uint32_t id : sceneFinishedScratch_) {
      canvas::InputEvent ev;
      ev.kind   = static_cast<uint32_t>(
        canvas::InputEventKind::nodeAnimationDone);
      ev.button = static_cast<int32_t>(id);
      // Not coalesced, unlike `NodeScroll`. A position is a state and only
      // the newest one matters; an arrival is an event, and dropping it
      // loses the thing it was for.
      inputEvents_.push_back(ev);
    }
  }

  if (animating) {
    // An animation is a repaint nobody asked for, so nothing else will ask
    // for the next one. The flag makes the frame loop draw it; the empty
    // event stops the loop parking in `pumpEvents` before it does.
    internalRepaint_ = true;
    glfwPostEmptyEvent();
  }
}

void AppWindow::queueResize(float width, float height)
{
  canvas::InputEvent ev;
  ev.kind = static_cast<uint32_t>(canvas::InputEventKind::resize);
  ev.x    = width;
  ev.y    = height;
  std::lock_guard lock(inputMu_);
  // Coalesced against any pending resize: a drag produces one per motion
  // event and only the newest size says anything the older ones did not.
  for (auto &queued : inputEvents_) {
    if (queued.kind == ev.kind) {
      queued = ev;
      return;
    }
  }
  inputEvents_.push_back(ev);
}

void AppWindow::queueScale(float scale)
{
  canvas::InputEvent ev;
  ev.kind = static_cast<uint32_t>(canvas::InputEventKind::scale);
  ev.x    = scale;
  std::lock_guard lock(inputMu_);
  for (auto &queued : inputEvents_) {
    if (queued.kind == ev.kind) {
      queued = ev;
      return;
    }
  }
  inputEvents_.push_back(ev);
}

bool AppWindow::pollDrawArena()
{
  if (!arena_) return false;
  if (!arena_->acquireFrame(arenaFrame_)) return false;
  arenaHasFrame_ = true;
  ++arenaFramesTaken_;
  return true;
}

bool AppWindow::attachDrawArena(const std::string &id)
{
  auto arena = std::make_unique<canvas::ipc::DrawArena>();
  if (!arena->open(id)) return false;
  arena_         = std::move(arena);
  arenaHasFrame_ = false;
  arenaFrame_    = {};
  // Node ids are a producer's private numbering, so the scroll offsets held
  // against the old producer's ids mean nothing to the new one — and would
  // otherwise apply themselves to whatever happened to reuse an id.
  if (render_) render_->resetSceneState();
  std::cout << "Window " << id_ << " attached to draw arena '" << id
            << "' (generation " << arena_->generation() << ", "
            << arena_->mappedBytes() / 1024 << " KiB)\n";
  return true;
}

void AppWindow::detachDrawArena()
{
  if (!arena_) return;
  // The renderer may be one frame from presenting what this points into, so
  // drop the view before the mapping it refers to goes away.
  arenaFrame_    = {};
  arenaHasFrame_ = false;
  arena_.reset();
}

bool AppWindow::windowShouldClose() const
{
  return render_ ? render_->windowShouldClose() : clientClose_;
}

void AppWindow::requestClose()
{
  if (render_) render_->requestClose();
  else clientClose_ = true;
}

void AppWindow::setClientSize(float width, float height)
{
  if (render_) return;
  const float w = width < 1.f ? 1.f : width;
  const float h = height < 1.f ? 1.f : height;
  if (w == clientW_ && h == clientH_) return;
  clientW_ = w;
  clientH_ = h;

  canvas::InputEvent ev;
  ev.kind   = static_cast<uint32_t>(canvas::InputEventKind::resize);
  ev.x      = w;
  ev.y      = h;
  ev.button = 0;
  std::lock_guard lock(inputMu_);
  inputEvents_.push_back(ev);
}

void AppWindow::setMinimumSize(float width, float height)
{
  if (!glfw_) return;
  const int minWidth = width > 0.f
                         ? static_cast<int>(std::ceil(width))
                         : GLFW_DONT_CARE;
  const int minHeight = height > 0.f
                          ? static_cast<int>(std::ceil(height))
                          : GLFW_DONT_CARE;
  glfwSetWindowSizeLimits(
    glfw_, minWidth, minHeight, GLFW_DONT_CARE, GLFW_DONT_CARE);
}

void AppWindow::setResizable(bool resizable)
{
  if (!glfw_) return;
  glfwSetWindowAttrib(glfw_, GLFW_RESIZABLE,
                      resizable ? GLFW_TRUE : GLFW_FALSE);
}

void AppWindow::setSize(float width, float height)
{
  if (!glfw_) return;
  const int w = std::max(1, static_cast<int>(std::round(width)));
  const int h = std::max(1, static_cast<int>(std::round(height)));
  glfwSetWindowSize(glfw_, w, h);
}

void AppWindow::setWindowFrame(int x, int y, int width, int height)
{
  if (render_) render_->setWindowFrame(x, y, width, height);
}

void AppWindow::setCornerRadius(float radius, bool top, bool bottom)
{
  if (render_) render_->setCornerRadius(radius, top, bottom);
}

void AppWindow::setWindowVisible(bool visible)
{
  if (render_) render_->setWindowVisible(visible);
  visible_ = visible;
}

GLFWcursor *AppWindow::cursorFor(uint32_t shape)
{
  if (shape >= cursors_.size()) return nullptr;
  if (cursors_[shape] != nullptr) return cursors_[shape];

  // The legacy spellings on purpose. `GLFW_POINTING_HAND_CURSOR` and friends
  // arrived in 3.4; these aliases mean the same thing there and are the only
  // names an older GLFW has, so the shapes we offer stay the shapes that
  // exist everywhere. Anything needing 3.4-only cursors (NWSE resize, "not
  // allowed") has to be version-guarded when it is added.
  int standard = GLFW_ARROW_CURSOR;
  switch (shape) {
    case 1: standard = GLFW_IBEAM_CURSOR; break;
    case 2: standard = GLFW_HAND_CURSOR; break;
    case 3: standard = GLFW_CROSSHAIR_CURSOR; break;
    case 4: standard = GLFW_HRESIZE_CURSOR; break;
    case 5: standard = GLFW_VRESIZE_CURSOR; break;
    default: standard = GLFW_ARROW_CURSOR; break;
  }
  cursors_[shape] = glfwCreateStandardCursor(standard);
  return cursors_[shape];
}

void AppWindow::setCursorShape(uint32_t shape)
{
  // A client window: no GLFW window, no pointer here to set. The producer
  // asks the compositor instead — see `SetCursor` in the IDL.
  if (glfw_ == nullptr) return;
  // Hidden is an input mode in GLFW, not a cursor image, and the two are
  // independent: the image set while hidden is the one shown when it comes
  // back. So every other shape first makes sure the pointer is visible.
  if (shape == kCursorHidden) {
    if (cursorShape_ == kCursorHidden) return;
    cursorShape_ = kCursorHidden;
    glfwSetInputMode(glfw_, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
    return;
  }
  if (cursorShape_ == kCursorHidden) {
    glfwSetInputMode(glfw_, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
    cursorShape_ = UINT32_MAX;
  }
  if (shape >= cursors_.size()) shape = 0;
  if (shape == cursorShape_ && cursors_[shape] != nullptr) return;
  cursorShape_ = shape;
  // Null is GLFW's own way of saying "the standard arrow", which is also the
  // right answer when a theme has no cursor for the shape asked for.
  glfwSetCursor(glfw_, shape == 0 ? nullptr : cursorFor(shape));
}

void AppWindow::lockPointer(bool locked)
{
  if (glfw_ == nullptr || locked == pointerLocked_) return;
  pointerLocked_ = locked;
  if (locked) {
    noteSceneHover(-1.f, -1.f);
    glfwSetInputMode(glfw_, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
    glfwGetCursorPos(glfw_, &lockX_, &lockY_);
  } else {
    glfwSetInputMode(glfw_, GLFW_CURSOR,
                     cursorShape_ == kCursorHidden ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL);
  }
}

bool AppWindow::isIconified() const
{
  if (!glfw_) return false;
  return glfwGetWindowAttrib(glfw_, GLFW_ICONIFIED) != 0;
}

uint32_t AppWindow::x11WindowId() const
{
#if defined(CANVAS_HAVE_X11)
  if (!glfw_) return 0;
  if (canvasGlfwPlatform() != GLFW_PLATFORM_X11) return 0;
  return static_cast<uint32_t>(glfwGetX11Window(glfw_));
#else
  return 0;
#endif
}

void *AppWindow::cocoaWindow() const
{
#if defined(__APPLE__)
  return glfw_ ? reinterpret_cast<void *>(glfwGetCocoaWindow(glfw_)) : nullptr;
#else
  return nullptr;
#endif
}

void AppWindow::captureFrame(uint8_t *dst, size_t dstSize)
{
  if (render_) render_->captureFrame(dst, dstSize);
}

bool AppWindow::capturePng(std::vector<uint8_t> &outPng, int x, int y, int w,
                           int h, int maxSide, int *outW, int *outH)
{
  // A client has no pixels to hand back — it never drew any. Failing is the
  // honest answer; an empty PNG would look like a black screen.
  if (!render_) return false;
  return render_->capturePng(outPng, x, y, w, h, maxSide, outW, outH);
}

void AppWindow::installGlfwCallbacks()
  {
    GLFWwindow *win = glfw_;
    if (!win) return;
    glfwSetWindowUserPointer(win, this);

    glfwSetCursorPosCallback(win, [](GLFWwindow *w, double x, double y) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self) return;
      if (self->pointerLocked_) {
        // GLFW lets the position of a disabled cursor run on past the window.
        canvas::InputEvent ev;
        ev.kind = static_cast<uint32_t>(canvas::InputEventKind::pointerDelta);
        ev.x = static_cast<float>(x - self->lockX_);
        ev.y = static_cast<float>(y - self->lockY_);
        self->lockX_ = x;
        self->lockY_ = y;
        std::lock_guard lock(self->inputMu_);
        self->inputEvents_.push_back(ev);
        return;
      }
      self->pointerMove(static_cast<float>(x), static_cast<float>(y));
    });

    glfwSetMouseButtonCallback(win, [](GLFWwindow *w, int button, int action, int mods) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self) return;
      double x = 0, y = 0;
      glfwGetCursorPos(w, &x, &y);
      self->pointerButton(
        button, action == GLFW_PRESS, static_cast<float>(x), static_cast<float>(y), mods);
    });

    glfwSetKeyCallback(win, [](GLFWwindow *w, int key, int /*scancode*/, int action, int mods) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self) return;
      // GLFW action/mods already match our key_codes.hpp conventions.
      self->keyEvent(key, action, mods);
    });

    glfwSetScrollCallback(win, [](GLFWwindow *w, double dx, double dy) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self) return;
      // A notch means one wheel detent, and GLFW does not deliver one
      // consistently. Its Wayland backend scales the protocol's axis value by
      // 1/10, and the protocol carries 15 units per detent, so a detent
      // arrives as 1.5; X11 sends 1.0. Left alone, the same wheel scrolls half
      // again as far in a windowed app as in a client of the compositor, and
      // anything that rounds a notch to an integer — LavaTerm's lines per
      // notch — silently doubles instead.
      //
      // Normalized here rather than at each reader, so `kPixelsPerNotch` and
      // every other per-notch number mean the same thing whichever way the app
      // is run.
      constexpr double kWaylandUnitsPerDetent = 1.5;
      const double scale = canvasGlfwPlatform() == GLFW_PLATFORM_WAYLAND
                               ? 1.0 / kWaylandUnitsPerDetent
                               : 1.0;
      // Asked of GLFW as the wheel turns rather than remembered from key
      // callbacks, for the reason `scroll` gives.
      int mods = 0;
      if (glfwGetKey(w, GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS ||
          glfwGetKey(w, GLFW_KEY_RIGHT_SHIFT) == GLFW_PRESS)
        mods |= 0x0001;
      if (glfwGetKey(w, GLFW_KEY_LEFT_CONTROL) == GLFW_PRESS ||
          glfwGetKey(w, GLFW_KEY_RIGHT_CONTROL) == GLFW_PRESS)
        mods |= 0x0002;
      self->scroll(static_cast<float>(dx * scale),
                   static_cast<float>(dy * scale), mods);
    });

    glfwSetCharCallback(win, [](GLFWwindow *w, unsigned int codepoint) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self) return;
      self->charInput(codepoint);
    });

    // Live drag-resize: notify Swift on every framebuffer change. Without this,
    // Resize was only enqueued inside repaint()→ensureFramebufferSize(), so the
    // idle loop (wait for events, no work → no repaint) never saw size changes
    // until something else dirtied the frame.
    glfwSetFramebufferSizeCallback(win, [](GLFWwindow *w, int width, int height) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self || width < 1 || height < 1) return;
      layoutSize(w, width, height);
      canvas::InputEvent ev;
      ev.kind = static_cast<uint32_t>(canvas::InputEventKind::resize);
      ev.x = static_cast<float>(width);
      ev.y = static_cast<float>(height);
      ev.button = 0;
      {
        std::lock_guard lock(self->inputMu_);
        // Coalesce: keep only the latest size if several arrive before poll.
        if (!self->inputEvents_.empty() &&
            self->inputEvents_.back().kind ==
              static_cast<uint32_t>(canvas::InputEventKind::resize)) {
          self->inputEvents_.back() = ev;
        } else {
          self->inputEvents_.push_back(ev);
        }
      }
    });

    // Damage / expose: compositor asks for a redraw (also fires after some
    // un-minimize paths). Pure redraw — swapchain size is unchanged.
    glfwSetWindowRefreshCallback(win, [](GLFWwindow *w) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self) return;
      self->queueRefreshEvent();
    });

    // Minimize → restore: always force a present. Refresh alone is not
    // reliable on every WM; iconify(false) is the definitive un-minimize signal.
    glfwSetWindowIconifyCallback(win, [](GLFWwindow *w, int iconified) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self || iconified) return;  // ignore going to tray
      self->queueRefreshEvent();
    });

    glfwSetDropCallback(win, [](GLFWwindow *w, int count, const char **paths) {
      auto *self = static_cast<AppWindow *>(glfwGetWindowUserPointer(w));
      if (!self || count <= 0) return;
      double x = 0, y = 0;
      glfwGetCursorPos(w, &x, &y);
      canvas::InputEvent ev;
      ev.kind = static_cast<uint32_t>(canvas::InputEventKind::fileDrop);
      ev.x = static_cast<float>(x);
      ev.y = static_cast<float>(y);
      // The button that carried the drag, as the compositor reports it for a
      // drag one Lava window started. GLFW knows none, and an OS drag here is
      // somebody else's: a left one, a plain drop.
      ev.button = 0;
      {
        std::lock_guard lock(self->inputMu_);
        // Overwritten by the next drop, same as every other "pull the
        // payload while handling this event" queue in this file — nothing
        // needs more than one pending drop at a time.
        self->droppedPaths_.assign(paths, paths + count);
        self->inputEvents_.push_back(ev);
      }
    });
  }

void AppWindow::queueRefreshEvent()
  {
    canvas::InputEvent ev;
    ev.kind = static_cast<uint32_t>(canvas::InputEventKind::refresh);
    ev.x = 0.f;
    ev.y = 0.f;
    ev.button = 0;
    std::lock_guard lock(inputMu_);
    // One is enough until the app paints again.
    if (!inputEvents_.empty() &&
        inputEvents_.back().kind ==
          static_cast<uint32_t>(canvas::InputEventKind::refresh)) {
      return;
    }
    inputEvents_.push_back(ev);
  }

void AppWindow::postInputEvent(uint32_t kind, float x, float y, int32_t button,
                               int32_t mods)
{
  using canvas::InputEventKind;
  const auto k = static_cast<InputEventKind>(kind);

  // A resize is state, not only an event: the size it carries is the answer
  // to `framebufferSize` from here on, and a client has no other source for
  // it. `setClientSize` queues the event itself.
  if (k == InputEventKind::resize) {
    setClientSize(x, y);
    return;
  }

  // Keep the pointer position current, for the same reason the local path
  // does: a wheel event carries no position of its own.
  if (k == InputEventKind::mouseMove) {
    pointerX_ = x;
    pointerY_ = y;
  }

  canvas::InputEvent ev;
  ev.kind   = kind;
  ev.x      = x;
  ev.y      = y;
  ev.button = button;
  ev.mods   = mods;

  std::lock_guard lock(inputMu_);
  // Motion coalesces against the back of the queue; a node offset coalesces
  // against its own node anywhere in it, because two nodes can be animating
  // at once and would otherwise take turns failing to coalesce. Both mirror
  // what the local paths already do.
  if (k == InputEventKind::mouseMove) {
    if (!inputEvents_.empty() && inputEvents_.back().kind == kind) {
      inputEvents_.back() = ev;
      return;
    }
  } else if (k == InputEventKind::nodeScroll) {
    auto existing = std::find_if(
      inputEvents_.begin(), inputEvents_.end(),
      [&](const canvas::InputEvent &queued) {
        return queued.kind == kind && queued.button == button;
      });
    if (existing != inputEvents_.end()) {
      *existing = ev;
      return;
    }
  }
  inputEvents_.push_back(ev);
}

void AppWindow::pointerMove(float x, float y)
  {
    // Hover highlighting needs free motion too, not just drags — but motion
    // arrives per pixel and the queue is unbounded. Coalescing keeps at most
    // one pending move: consumers only ever want the latest position, and a
    // superseded one carries no information.
    // Kept because a wheel event carries no position of its own, and "which
    // node is under the pointer" is the only question that decides what a
    // scroll means.
    pointerX_ = x;
    pointerY_ = y;
    // Hover is the renderer's to answer: it has the pointer and the node
    // geometry, and the producer would only be recomputing what is already
    // known here — at the cost of a round trip and a whole re-emit per
    // motion event.
    noteSceneHover(x, y);

    canvas::InputEvent ev;
    ev.kind = static_cast<uint32_t>(canvas::InputEventKind::mouseMove);
    ev.x = x;
    ev.y = y;
    ev.button = pointerDown_ ? 1 : 0;  // so Swift can tell drag from hover
    {
      std::lock_guard lock(inputMu_);
      if (!inputEvents_.empty() &&
          inputEvents_.back().kind ==
            static_cast<uint32_t>(canvas::InputEventKind::mouseMove)) {
        inputEvents_.back() = ev;
      } else {
        inputEvents_.push_back(ev);
      }
    }
  }

  // mods comes from the live GLFW callback below, or from an agent click
  // that asked for one (Application::pointerButton) — the only way a
  // scripted Ctrl+click or Shift+click can reach a view.
void AppWindow::pointerButton(int button, bool pressed, float x, float y, int mods)
{
    // Pressed feedback is the primary button's alone: a scene node lights up
    // under a left press and should not under a middle one, and "is the
    // pointer down" means the drag button everywhere it is asked.
    if (button == MOUSE_BUTTON_1) {
      pointerDown_ = pressed;
      pointerX_ = x;
      pointerY_ = y;
      // Before the MouseDown is queued below, so the producer reads the two
      // in the order that pairs them: "this node", then "was clicked".
      noteSceneHover(x, y);
      if (render_ && render_->updateScenePress(pressed)) {
        internalRepaint_ = true;
      }
    }

    // The event itself goes up for *every* button. Unlike a scroll this is not
    // consumed — a press means something and only the producer knows what; the
    // renderer paints it, it does not interpret it. Queueing only button 1 was
    // that rule half-applied, and it made middle-click paste and a right-click
    // menu impossible to write against this path: the compositor forwards
    // every button to a client, and a windowed app saw none of them.
    canvas::InputEvent ev;
    ev.kind = static_cast<uint32_t>(pressed ? canvas::InputEventKind::mouseDown
                                            : canvas::InputEventKind::mouseUp);
    ev.x = x;
    ev.y = y;
    ev.button = button;
    ev.mods = mods;
    {
      std::lock_guard lock(inputMu_);
      inputEvents_.push_back(ev);
    }
  }

void AppWindow::keyEvent(int key, int action, int mods)
  {
    // Only the modifiers are tracked: they are the one piece of key state a
    // later event (a wheel notch) has to consult. Everything else about a key
    // travels with its own event.
    if (action == ACTION_PRESS || action == ACTION_RELEASE) {
      const bool down = (action == ACTION_PRESS);
      if (key == GLFW_KEY_LEFT_SHIFT || key == GLFW_KEY_RIGHT_SHIFT) {
        shiftDown_ = down;
      }
      if (key == GLFW_KEY_LEFT_CONTROL || key == GLFW_KEY_RIGHT_CONTROL) {
        ctrlDown_ = down;
      }
    }

    // Forward to Swift (zoom, shortcuts). Use full GLFW key range.
    if (action == ACTION_PRESS || action == ACTION_REPEAT || action == ACTION_RELEASE) {
      canvas::InputEvent ev;
      ev.kind = static_cast<uint32_t>(canvas::InputEventKind::key);
      ev.button = key;
      ev.x = static_cast<float>(action);
      ev.y = static_cast<float>(mods);
      {
        std::lock_guard lock(inputMu_);
        inputEvents_.push_back(ev);
      }
    }

  }

void AppWindow::setViewTransform(float zoom, float panX, float panY)
  {
    viewZoom_ = zoom > 0.f ? zoom : 1.f;
    viewPanX_ = panX;
    viewPanY_ = panY;
    if (render_) render_->setViewTransform(viewZoom_, viewPanX_, viewPanY_);
  }

void AppWindow::textInput(const std::string &utf8)
  {
    // Agent / synthetic path: expand UTF-8 into one Text event per codepoint
    // (same queue as GLFW char callback → charInput).
    size_t i = 0;
    while (i < utf8.size()) {
      unsigned char c = static_cast<unsigned char>(utf8[i]);
      uint32_t cp = 0;
      size_t n = 0;
      if (c < 0x80) {
        cp = c;
        n = 1;
      } else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
        cp = (c & 0x1F) << 6 | (static_cast<unsigned char>(utf8[i + 1]) & 0x3F);
        n = 2;
      } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
        cp = (c & 0x0F) << 12 |
             (static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 6 |
             (static_cast<unsigned char>(utf8[i + 2]) & 0x3F);
        n = 3;
      } else if ((c & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
        cp = (c & 0x07) << 18 |
             (static_cast<unsigned char>(utf8[i + 1]) & 0x3F) << 12 |
             (static_cast<unsigned char>(utf8[i + 2]) & 0x3F) << 6 |
             (static_cast<unsigned char>(utf8[i + 3]) & 0x3F);
        n = 4;
      } else {
        ++i;
        continue;
      }
      charInput(cp);
      i += n;
    }
  }

void AppWindow::scroll(float dx, float dy, int knownMods)
  {
    // Offered to the scene graph first. If a node took it, the wheel moved a
    // subtree the renderer owns and the producer is not involved at all —
    // not told, not woken, not waited for. That is the whole point of a
    // retained tree: this window can scroll while the process that drew it
    // is stopped.
    if (render_ && render_->scrollSceneNode(pointerX_, pointerY_, dx, dy)) {
      internalRepaint_ = true;
      return;
    }

    canvas::InputEvent ev;
    ev.kind = static_cast<uint32_t>(canvas::InputEventKind::scroll);
    ev.x = dx;
    ev.y = dy;
    // Modifiers travel with the event so Ctrl+wheel can be distinguished
    // without Swift tracking key state itself — and come from whoever can see
    // the keyboard *now* when they can. The tracked pair is a memory of key
    // events, and a Ctrl released while the press's window was not the one
    // being told (focus moved, a release that went elsewhere) stays down in
    // it for good: a reader then zoomed on every notch after its first
    // Ctrl+wheel and never scrolled again.
    int mods = knownMods;
    if (mods < 0) {
      mods = 0;
      if (shiftDown_) mods |= 0x0001;
      if (ctrlDown_) mods |= 0x0002;
    }
    ev.button = mods;
    {
      std::lock_guard lock(inputMu_);
      // Coalesce: only the accumulated delta matters, and a wheel can emit
      // faster than the frame loop consumes. Never across a modifier change,
      // or a plain notch folds into a queued Ctrl one and zooms.
      if (!inputEvents_.empty() &&
          inputEvents_.back().kind ==
            static_cast<uint32_t>(canvas::InputEventKind::scroll) &&
          inputEvents_.back().button == ev.button) {
        inputEvents_.back().x += ev.x;
        inputEvents_.back().y += ev.y;
      } else {
        inputEvents_.push_back(ev);
      }
    }
  }

  /// Queues one committed character for Swift. This is the only reliable
  /// source of "what did the user type": key codes are physical and say
  /// nothing about layout, dead keys, or shift state.
void AppWindow::charInput(unsigned int codepoint)
  {
    canvas::InputEvent ev;
    ev.kind = static_cast<uint32_t>(canvas::InputEventKind::text);
    ev.button = static_cast<int32_t>(codepoint);
    {
      std::lock_guard lock(inputMu_);
      inputEvents_.push_back(ev);
    }
  }

std::string AppWindow::clipboardText() const
  {
    if (!render_ || !render_->isWindowed() || !glfw_) return {};
    const char *s = glfwGetClipboardString(glfw_);
    return s ? std::string(s) : std::string{};
  }

void AppWindow::setClipboardText(const std::string &text)
  {
    if (!render_ || !render_->isWindowed() || !glfw_) return;
    glfwSetClipboardString(glfw_, text.c_str());
  }

void AppWindow::readPixels(uint8_t *dst, size_t dstSize)
  {
    if (render_) render_->readPixels(dst, dstSize);
  }

void AppWindow::submitDrawList(const canvas::DrawCommand *cmds, size_t cmdCount,
                      const canvas::GlyphInstance *glyphs, size_t glyphCount,
                      const canvas::MeshVertex *meshVerts, size_t meshVertCount,
                      const canvas::SpatialVertex *spatialVerts, size_t spatialVertCount)
  {
    drawCmds_.assign(cmds, cmds + cmdCount);
    drawGlyphs_.assign(glyphs, glyphs + glyphCount);
    drawMeshVerts_.assign(meshVerts, meshVerts + meshVertCount);
    drawSpatialVerts_.assign(spatialVerts, spatialVerts + spatialVertCount);
    drawCmdCount_ = cmdCount;
    drawGlyphCount_ = glyphCount;
    drawMeshVertCount_ = meshVertCount;
    drawSpatialVertCount_ = spatialVertCount;
  }

void AppWindow::ensureDrawListCapacity(size_t cmdCapacity, size_t glyphCapacity,
                              size_t meshVertCapacity, size_t spatialVertCapacity,
                              size_t gradientCapacity)
  {
    if (drawCmds_.size() < cmdCapacity) drawCmds_.resize(cmdCapacity);
    if (drawGlyphs_.size() < glyphCapacity) drawGlyphs_.resize(glyphCapacity);
    if (drawMeshVerts_.size() < meshVertCapacity) {
      drawMeshVerts_.resize(meshVertCapacity);
    }
    if (drawSpatialVerts_.size() < spatialVertCapacity) {
      drawSpatialVerts_.resize(spatialVertCapacity);
    }
    if (drawGradients_.size() < gradientCapacity) {
      drawGradients_.resize(gradientCapacity);
    }
  }

void AppWindow::commitDrawList(size_t cmdCount, size_t glyphCount, size_t meshVertCount,
                      size_t spatialVertCount, size_t gradientCount)
  {
    drawCmdCount_ = std::min(cmdCount, drawCmds_.size());
    drawGlyphCount_ = std::min(glyphCount, drawGlyphs_.size());
    drawMeshVertCount_ = std::min(meshVertCount, drawMeshVerts_.size());
    drawSpatialVertCount_ = std::min(spatialVertCount, drawSpatialVerts_.size());
    drawGradientCount_ = std::min(gradientCount, drawGradients_.size());
  }

bool AppWindow::pollInputEvent(canvas::InputEvent &out)
  {
    std::lock_guard lock(inputMu_);
    if (inputEvents_.empty()) return false;
    out = inputEvents_.front();
    inputEvents_.pop_front();
    return true;
  }

int AppWindow::pendingDroppedFileCount()
  {
    std::lock_guard lock(inputMu_);
    return static_cast<int>(droppedPaths_.size());
  }

std::string AppWindow::pendingDroppedFile(int index)
  {
    std::lock_guard lock(inputMu_);
    if (index < 0 || static_cast<size_t>(index) >= droppedPaths_.size()) return {};
    return droppedPaths_[index];
  }

void AppWindow::framebufferSize(float &outW, float &outH) const
  {
    // A client is told its size (`setClientSize`) rather than measuring one.
    if (!render_) {
      outW = clientW_;
      outH = clientH_;
      return;
    }
    // Prefer the *live* GLFW size so the Swift safety net sees drag-resize
    // before ensureFramebufferSize() updates the swapchain extent.
    if (render_->isWindowed() && glfw_) {
      int fbW = 0, fbH = 0;
      layoutSize(glfw_, fbW, fbH);
      if (fbW >= 1 && fbH >= 1) {
        outW = static_cast<float>(fbW);
        outH = static_cast<float>(fbH);
        return;
      }
    }
    const auto e = render_->logicalExtent();
    outW = static_cast<float>(e.width);
    outH = static_cast<float>(e.height);
}
