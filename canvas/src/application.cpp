
#include <chrono>
#include <cmath>
#include <format>
#include <algorithm>
#include <optional>
#include <filesystem>

#include "util/tracy.hpp"
#include "application.hpp"

#include "util/key_codes.hpp"
#include "render/dmabuf_image.hpp"
#include "render/imported_dmabuf.hpp"
#include "render/gpu_report.hpp"
#include "render/render_device.hpp"
#include "render/render_window.hpp"
#include "window/app_window.hpp"
#include "render/font.hpp"
#include "render/text_renderer.hpp"
#include "render/quad_renderer.hpp"
#include "render/texture_manager.hpp"
#include "render/blur_pass.hpp"

#include "render/draw_command.hpp"

#include <atomic>
#include <deque>
#include <mutex>

#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>
#if defined(CANVAS_HAVE_X11)
#define GLFW_EXPOSE_NATIVE_X11
#include <GLFW/glfw3native.h>
#endif

class Timer {
  float currentTime = 0.0f;
public:
  void update(float delta) { currentTime += delta; }
  void reset() { currentTime = 0.0f; }
  float getTime() const { return currentTime; }
};

struct Application::Impl
{
  const float width;
  const float height;

  /// The GPU, shared by every window. Brought up once, before any window
  /// exists, and outlives all of them.
  ///
  /// Default-constructed but only *initialized* by `init`/`initWithWindow`.
  /// A client never brings it up, which is what `deviceUp` records — tearing
  /// down a device that was never created is not a no-op, it is a crash.
  RenderDevice device;
  bool deviceUp = false;

  /// The buffer another driver reads, per surface. Empty in every other mode.
  ///
  /// Declared here, above `windows`, for its destruction order: members die in
  /// reverse, so a window that draws into its image — and whose framebuffer
  /// names its view — is gone before the image is. Below `device`, for the
  /// same reason in the other direction.
  std::unordered_map<uint32_t, std::unique_ptr<canvas::DmabufImage>> exportImages;
  /// Exported buffers no window is using, kept for the next one that asks for
  /// that size.
  ///
  /// A dmabuf is not only an allocation. Handing one to a consumer makes it
  /// *import* the memory, and an import can outlive everything on this side:
  /// measured here, a wlroots renderer holds its import for as long as the
  /// compositor runs, whatever we do with the image, the descriptors or the
  /// buffer wrapped around it. A session that opened and closed a hundred
  /// windows had therefore paid for a hundred buffers and could use none of
  /// them again.
  ///
  /// So a closed window's buffer comes back here rather than going away: the
  /// next window that wants that size is handed the same memory, and the
  /// consumer recognises the import it already has. Alongside the stepped
  /// sizes in `exportCapacity`, this is what keeps a desktop's buffer count
  /// proportional to the windows on screen rather than to the windows it has
  /// ever shown.
  ///
  /// Declared with `exportImages` and for the same reason: both hold device
  /// memory and both have to be gone before the device is.
  std::vector<std::unique_ptr<canvas::DmabufImage>> exportPool;
  /// What the consumer said it can import, per format and in preference
  /// order. Settled once, at `initExported`, because it describes the consumer
  /// and not any one surface.
  std::vector<canvas::ExportFormatSupport> exportFormats;

  /// Client-mode font numbering, standing in for the atlas the device would
  /// own. Same contract as `TextRenderer::registerFont`: an index, stable per
  /// `canvas::FontKey`, -1 if the file will not load.
  ///
  /// Provisional by construction. These ids are stamped into every
  /// `GlyphInstance` and mean nothing to a renderer in another process — a
  /// client's real font ids have to come back from whoever owns the atlas.
  /// Loading the face anyway is not waste: it fails here, at registration,
  /// rather than as missing text in a frame nobody can debug.
  std::vector<canvas::FontKey> clientFontKeys;
  std::vector<canvas::Font>    clientFonts;

  /// Open windows, in creation order. `windows[0]` is the one every
  /// window-less overload of the public API means, which keeps single-window
  /// callers from having to care that this is a list.
  std::vector<std::unique_ptr<AppWindow>> windows;
  /// Ids are never reused, so a stale handle from a closed window fails to
  /// resolve instead of quietly addressing whatever opened next.
  uint32_t nextWindowId = 1;

  // Wall-clock time of the last repaint() call, used only to compute a
  // deltaTime for the FPS counter (nullopt on the first call).
  std::optional<std::chrono::steady_clock::time_point> lastRepaintTime;
  int   frameCount = 0;
  float fpsTimer = 0.0f;
  float currentFPS = 0.0f;

 public:
  Impl(int w, int h)
    : width{static_cast<float>(w)}
    , height{static_cast<float>(h)}
    {

    }

  AppWindow *win(uint32_t windowId)
  {
    if (windows.empty()) return nullptr;
    if (windowId == 0) return windows.front().get();
    for (auto &w : windows) {
      if (w->id() == windowId) return w.get();
    }
    return nullptr;
  }

  const AppWindow *win(uint32_t windowId) const
  {
    return const_cast<Impl *>(this)->win(windowId);
  }

  /// Resolve `<assetsRoot>/assets/<file>` without depending on process cwd.
  static std::filesystem::path assetPath(
    const std::string &assetsRoot, const std::string &relativeUnderAssets)
  {
    return std::filesystem::path(assetsRoot) / "assets" / relativeUnderAssets;
  }

  /// Everything shared between windows. Runs once, after the device is up and
  /// before any window renders.
  canvas::VoidResult finishInitCommon(const std::string &assetsRoot)
  {
    TextureManager::getInstance().initialize(device);
    std::cout << "TextureManager initialized.\n";

    device.textRenderer().init();
    // No default face here — Swift owns font policy (FontStore) and calls
    // loadFont(path, size) after open so measure and draw use the same choice.
    std::cout << "Text renderer initialized (font pending from Swift).\n";

    std::cout << "Init complete.\n";
    return canvas::ok();
  }

  /// Compiles a window's pipelines and binds it to the shared glyph atlas.
  void bringUpWindow(AppWindow &w)
  {
    w.initRenderers();
    w.renderWindow().setGlyphAtlas(device.textRenderer().atlasView(),
                                   device.textRenderer().atlasSampler());
  }

  canvas::VoidResult init(const std::string &assetsRoot)
  {
    try {
      // Still chdir for any remaining relative loads (shaders, textures).
      // Prefer absolute asset paths from assetsRoot for new code.
      if (!assetsRoot.empty()) {
        std::filesystem::current_path(assetsRoot);
      }
      device.init("2d shenanigans!", /*presentCapable=*/false);
      deviceUp = true;
      std::cout << "Vulkan initialized (offscreen).\n";
      if (auto r = finishInitCommon(assetsRoot); !r) return r;
      auto w = std::make_unique<AppWindow>(
        device, nextWindowId++, static_cast<int>(width), static_cast<int>(height));
      bringUpWindow(*w);
      windows.push_back(std::move(w));
      return canvas::ok();
    } catch (const std::exception &ex) {
      return canvas::fail(std::string("Application::init: ") + ex.what());
    } catch (...) {
      return canvas::fail("Application::init: unknown error");
    }
  }

  /// Offscreen, and able to render into buffers another driver reads.
  ///
  /// Brings up the device and nothing else. Deliberately no window: a
  /// compositor has one device and as many surfaces as it has clients, and
  /// creating the first surface at device time would make the device's
  /// lifetime hostage to a window that may not exist yet — and would leave no
  /// way to say what the *second* one costs.
  ///
  /// The two agreements a shared buffer needs are settled here, because both
  /// are properties of the consumer rather than of any one surface: the GPU is
  /// pinned to the one behind `drmFd` (told to the device *before* it comes
  /// up, since it decides which card is chosen), and the modifiers it may
  /// export with are the ones the consumer said it can read.
  canvas::VoidResult initExported(
    const std::string &assetsRoot, int drmFd,
    const std::vector<canvas::ExportFormatSupport> &consumerFormats,
    uint32_t sampleCap)
  {
    try {
      if (!assetsRoot.empty()) {
        std::filesystem::current_path(assetsRoot);
      }
      exportFormats = consumerFormats;
      device.exportToDrmDevice(drmFd);
      // Before `init`: the render passes and every pipeline are built against
      // the sample count it settles.
      device.setSampleCap(sampleCap);
      // One depth attachment for every surface rather than one each. Legal
      // because surfaces are drawn one `renderFrame` at a time — see
      // `RenderDevice::setSharedDepth`.
      device.setSharedDepth(true);
      device.init("2d shenanigans!", /*presentCapable=*/false);
      deviceUp = true;
      // The sample count is worth a startup line: it is settled once, it
      // multiplies a 3D scene's attachments, and it comes from a config key
      // the reader may not know is set.
      std::cout << "Vulkan initialized (exported, no surfaces yet), "
                << static_cast<uint32_t>(device.spatialSamples())
                << "x MSAA for 3D scenes, single-sampled otherwise.\n";
      return finishInitCommon(assetsRoot);
    } catch (const std::exception &ex) {
      return canvas::fail(std::string("Application::initExported: ") + ex.what());
    } catch (...) {
      return canvas::fail("Application::initExported: unknown error");
    }
  }

  /// How large a buffer a window `size` pixels across is exported into.
  ///
  /// Exported buffers are allocated in steps rather than at the window's exact
  /// size, because a resize cannot reuse one: a dmabuf's stride is settled when
  /// it is allocated, so every new size would otherwise be a new buffer — and a
  /// drag is a new size every frame. Stepping makes a drag allocate once per
  /// step it crosses instead of once per frame, at the cost of a window
  /// occupying the corner of a buffer that is usually slightly larger than it
  /// is. See `RenderWindow::setExportTarget`, which is what allows the two to
  /// differ, and the consumer's crop, which is what hides the difference.
  static uint32_t exportCapacity(uint32_t size)
  {
    constexpr uint32_t kStep = 128;
    return ((size + kStep - 1) / kStep) * kStep;
  }

  /// How much unused exported memory is worth keeping. Past this the oldest
  /// buffers are let go: a pool nobody empties is a leak that was planned.
  static constexpr size_t kExportPoolBytes = 64u * 1024 * 1024;

  static size_t exportBytes(const canvas::DmabufImage &image)
  {
    return static_cast<size_t>(image.width()) * image.height() * 4;
  }

  /// A buffer exactly `w` by `h` — recycled if one is spare, new otherwise.
  /// Null only if the device could not export one.
  ///
  /// Exact rather than "one that fits": sizes are already stepped, so the
  /// window asking is usually the same size as one that closed, and taking
  /// only an exact match keeps a small window from being handed a buffer far
  /// larger than it will ever fill.
  std::unique_ptr<canvas::DmabufImage> takeExportImage(uint32_t w, uint32_t h)
  {
    for (auto it = exportPool.begin(); it != exportPool.end(); ++it) {
      if ((*it)->width() != w || (*it)->height() != h) continue;
      auto image = std::move(*it);
      exportPool.erase(it);
      return image;
    }
    return canvas::DmabufImage::create(device, w, h, exportFormats);
  }

  /// Takes a buffer back once no window is drawing into it.
  ///
  /// The caller has to have made sure nothing still names it. For the
  /// compositor that means the `wlr_buffer` wrapped around it is gone, which
  /// is why `CanvasSurface` drops that before it closes its window.
  ///
  /// What it still holds is the last frame the previous window drew. Nothing
  /// shows it — the next window covers its whole extent before anything reads
  /// the buffer, and the part past that extent is cropped away by the
  /// consumer — and it never leaves this process either way, since the
  /// descriptors go to the compositor's own renderer and to nobody else.
  void recycleExportImage(std::unique_ptr<canvas::DmabufImage> image)
  {
    if (!image) return;
    size_t bytes = exportBytes(*image);
    for (const auto &pooled : exportPool) bytes += exportBytes(*pooled);
    exportPool.push_back(std::move(image));

    // Oldest first, so a size that stopped being asked for drains away instead
    // of holding its place against the sizes that are.
    while (bytes > kExportPoolBytes && !exportPool.empty()) {
      bytes -= exportBytes(*exportPool.front());
      exportPool.erase(exportPool.begin());
    }
  }

  /// Opens one more surface on the device `initExported` brought up.
  ///
  /// Everything expensive and shared — the device, the pipelines, the glyph
  /// atlas, the texture cache — already exists and is not paid for again. A
  /// second surface costs its own attachments, its own sync objects and its
  /// own exported image, which is exactly what a second window should cost.
  uint32_t openExportedWindow(uint32_t w, uint32_t h, float scale)
  {
    if (!deviceUp) {
      std::cerr << "openExportedWindow: no device — call initExported first\n";
      return 0;
    }
    if (!(scale > 0.f)) scale = 1.f;
    try {
      auto image = takeExportImage(exportCapacity(devicePixels(w, scale)),
                                   exportCapacity(devicePixels(h, scale)));
      if (!image) return 0;

      const uint32_t id = nextWindowId++;
      auto window = std::make_unique<AppWindow>(
        device, id, static_cast<int>(w), static_cast<int>(h));
      bringUpWindow(*window);
      if (scale != 1.f) {
        // Before the export target is set, which checks the image against the
        // framebuffer: the image above was sized for the scaled one.
        window->renderWindow().resizeTo(w, h, scale);
        window->queueScale(scale);
      }
      // Composited by whoever imports the buffer, so the frame clears to
      // nothing rather than to black — see `RenderWindow::setTransparent`.
      window->renderWindow().setTransparent(true);
      window->renderWindow().setExportTarget(image.get());
      exportImages.emplace(id, std::move(image));
      windows.push_back(std::move(window));
      return id;
    } catch (const std::exception &ex) {
      std::cerr << "openExportedWindow: " << ex.what() << '\n';
      return 0;
    }
  }

  /// Resizes an exported surface, reusing its buffer where it can.
  ///
  /// A dmabuf's size and stride are settled when it is allocated, so a window
  /// that has outgrown its buffer needs a new one. A window that has not does
  /// not: it renders at its new size into the same image and occupies less of
  /// it, which is why the buffer usually survives a resize and why a drag no
  /// longer allocates sixty buffers a second. `exportedImage` is how a caller
  /// tells the two cases apart — the pointer only changes in the first.
  ///
  /// Grow-only, deliberately. Giving memory back when a window shrinks would
  /// mean allocating on the way down as well as on the way up, which is the
  /// cost this exists to avoid, and the most a window can hold on to is one
  /// step in each direction.
  ///
  /// The client is told separately, by whoever owns the window, with a
  /// `Resize`. It has to re-lay-out before its next frame means anything.
  bool resizeExportedWindow(uint32_t windowId, uint32_t w, uint32_t h,
                            float scale)
  {
    AppWindow *window = win(windowId);
    if (window == nullptr || !window->hasRenderer()) return false;
    auto it = exportImages.find(windowId);
    if (it == exportImages.end()) return false;
    if (!(scale > 0.f)) scale = 1.f;
    const bool scaleChanged = scale != window->renderWindow().deviceScale();
    // The buffer holds the framebuffer, which is the layout size times the
    // scale; `w`/`h` stay the layout size for everything the client hears.
    const uint32_t bufferW = devicePixels(w, scale);
    const uint32_t bufferH = devicePixels(h, scale);

    // Allocated before anything is torn down, so a failure here leaves the
    // window exactly as it was rather than half resized with nowhere to draw.
    std::unique_ptr<canvas::DmabufImage> replacement;
    if (it->second == nullptr || it->second->width() < bufferW ||
        it->second->height() < bufferH) {
      replacement =
        takeExportImage(exportCapacity(bufferW), exportCapacity(bufferH));
      if (!replacement) {
        std::cerr << "resizeExportedWindow: could not export " << bufferW
                  << "x" << bufferH << '\n';
        return false;
      }
    }

    if (!window->renderWindow().resizeTo(w, h, scale)) return false;

    if (replacement) {
      // The old image is let go only after the window points at the new one,
      // so nothing is still able to name it. It goes back to the pool rather
      // than away: a window growing past a step will usually cross back.
      window->renderWindow().setExportTarget(replacement.get());
      recycleExportImage(std::move(it->second));
      it->second = std::move(replacement);
    } else {
      // Already the window's target — `resizeTo` keeps a buffer the new extent
      // still fits in — so this only matters on the path where it did not, and
      // costs nothing here.
      window->renderWindow().setExportTarget(it->second.get());
    }

    // The producer has no surface to measure and learns its size only by being
    // told. Queued here rather than by the caller so no exported resize can
    // happen without the client hearing about it.
    // The scale goes first, so a client that re-lays-out on the resize
    // already knows what it is laying out for.
    if (scaleChanged) window->queueScale(scale);
    window->queueResize(static_cast<float>(w), static_cast<float>(h));
    return true;
  }

  /// `layout` layout pixels at `scale`, as `RenderWindow::resizeTo` rounds
  /// them — the two have to agree, or a buffer is sized for a framebuffer
  /// a pixel smaller than the one drawn into it.
  static uint32_t devicePixels(uint32_t layout, float scale)
  {
    return std::max<uint32_t>(
      1, static_cast<uint32_t>(
           std::lround(static_cast<double>(layout) * scale)));
  }

  /// See `RenderWindow::takeFrameFence`. -1 for a window that has no renderer
  /// or no fence to give.
  int takeFrameFence(uint32_t windowId)
  {
    AppWindow *window = win(windowId);
    if (window == nullptr || !window->hasRenderer()) return -1;
    return window->renderWindow().takeFrameFence();
  }

  void waitForFrames(uint32_t windowId)
  {
    AppWindow *window = win(windowId);
    if (window == nullptr || !window->hasRenderer()) return;
    window->renderWindow().waitForAllFrames();
  }

  canvas::VoidResult initClient()
  {
    try {
      // No chdir either: the only reason the other two do it is to resolve
      // shaders and textures relatively, and a client loads neither.
      auto w = std::make_unique<AppWindow>(
        nextWindowId++, static_cast<int>(width), static_cast<int>(height));
      windows.push_back(std::move(w));
      std::cout << "Client mode: no device, no window, no renderer.\n";
      return canvas::ok();
    } catch (const std::exception &ex) {
      return canvas::fail(std::string("Application::initClient: ") + ex.what());
    } catch (...) {
      return canvas::fail("Application::initClient: unknown error");
    }
  }

  canvas::VoidResult initWithWindow(
    const std::string &assetsRoot, const std::string &title)
  {
    try {
      // Named rather than moved to: a relative path the app was given, and a
      // shell it starts, mean the folder it was started in.
      if (!assetsRoot.empty()) device.setShaderBaseDir(assetsRoot);
      device.init("2d shenanigans!", /*presentCapable=*/true);
      deviceUp = true;
      std::cout << "Vulkan initialized (windowed).\n";
      if (auto r = finishInitCommon(assetsRoot); !r) {
        return r;
      }
      if (openWindow(static_cast<int>(width), static_cast<int>(height), title) == 0) {
        return canvas::fail("Application::initWithWindow: openWindow failed");
      }
      windows.front()->setWindowVisible(true);
      return canvas::ok();
    } catch (const std::exception &ex) {
      return canvas::fail(std::string("Application::initWithWindow: ") + ex.what());
    } catch (...) {
      return canvas::fail("Application::initWithWindow: unknown error");
    }
  }

  /// Opens an additional window. Returns its id, or 0.
  ///
  /// A windowed app gets another swapchain on the same device, and it starts
  /// hidden: showing it before the producer has drawn a frame into it means
  /// presenting an undefined swapchain image. The caller shows it after the
  /// first repaint.
  ///
  /// A client has no device. What it can open is the other half of an
  /// `AppWindow` — an arena and an input queue — which is all a process that
  /// draws into someone else's surface needs. The compositor surface itself
  /// is not this call's to create; the caller asks for one and publishes into
  /// the arena. Refusing here used to be the whole answer, and it was also
  /// the crash this guard replaced: building a GLFW window and then reaching
  /// into a device that was never initialised.
  uint32_t openWindow(int w, int h, const std::string &title)
  {
    if (!deviceUp) {
      // No window yet means init never happened, not "we are a client".
      // A client window is the one `initClient` already pushed, and it has
      // no renderer — that is how the two are told apart.
      if (windows.empty() || windows.front()->hasRenderer()) {
        std::cerr << "Application::openWindow: no device — cannot open \""
                  << title << "\"\n";
        return 0;
      }
      auto window = std::make_unique<AppWindow>(nextWindowId, w, h);
      const uint32_t id = window->id();
      windows.push_back(std::move(window));
      ++nextWindowId;
      std::cout << "Window " << id << " open (client): " << w << "x" << h
                << " \"" << title << "\"\n";
      return id;
    }
    try {
      auto window = std::make_unique<AppWindow>(device, nextWindowId, w, h, title);
      bringUpWindow(*window);
      const uint32_t id = window->id();
      windows.push_back(std::move(window));
      ++nextWindowId;
      std::cout << "Window " << id << " open: " << w << "x" << h
                << " \"" << title << "\"\n";
      return id;
    } catch (const std::exception &ex) {
      std::cerr << "Application::openWindow: " << ex.what() << '\n';
      return 0;
    }
  }

  /// Closes one window. The device and every other window survive it — which
  /// is the property that makes this a multi-window app rather than an app
  /// that happens to have opened twice.
  void closeWindow(uint32_t windowId)
  {
    for (auto it = windows.begin(); it != windows.end(); ++it) {
      if ((*it)->id() != windowId) continue;
      // Its GPU work has to be done before its attachments go, and a sibling
      // may be mid-frame against the same queue. A client window has no GPU
      // work and no device — waiting on one is the crash `openWindow` refuses.
      if (deviceUp) device.waitForAllFramesInFlight();
      windows.erase(it);
      // After the window, so nothing is still drawing into it. Kept for the
      // next window of this size rather than destroyed — see `exportPool`. A
      // no-op for any window that was not exporting.
      if (auto image = exportImages.find(windowId);
          image != exportImages.end()) {
        recycleExportImage(std::move(image->second));
        exportImages.erase(image);
      }
      return;
    }
  }

  int registerFont(const std::string &path, uint32_t pixelSize26_6,
                   uint32_t faceIndex, uint32_t rasterFlags)
  {
    if (deviceUp) {
      return device.textRenderer().registerFont(path, pixelSize26_6, faceIndex,
                                                rasterFlags);
    }

    // The same key the device path uses, for the same reason: two names for
    // one file must not become two ids, and a file whose bytes changed must
    // not keep the old one.
    std::vector<uint8_t> bytes;
    canvas::FontDigest digest;
    if (!canvas::fontFileDigest(path, digest, bytes)) return -1;
    const canvas::FontKey key{
      .contentHash = digest,
      .faceIndex = faceIndex,
      .pixelSize26_6 = pixelSize26_6,
      .variationsHash = canvas::FontDigest{},
      .rasterFlags = rasterFlags,
    };
    for (size_t i = 0; i < clientFontKeys.size(); ++i) {
      if (clientFontKeys[i] == key) return static_cast<int>(i);
    }

    if (bytes.empty() && !canvas::readFontFile(path, bytes)) return -1;

    canvas::Font font;
    if (!font.loadFaceFromMemory(bytes.data(), bytes.size(), pixelSize26_6,
                                 faceIndex, rasterFlags)) {
      return -1;
    }
    clientFonts.push_back(std::move(font));
    clientFontKeys.push_back(key);
    return static_cast<int>(clientFonts.size() - 1);
  }

  canvas::VoidResult loadFont(const std::string &path, float pixelSize)
  {
    if (!deviceUp) {
      return registerFont(path, canvas::pixelSizeTo26_6(pixelSize), 0,
                          canvas::RasterFlags::of(canvas::FontHinting::Normal))
                 >= 0
               ? canvas::ok()
               : canvas::fail("Application::loadFont: " + path);
    }
    return device.textRenderer().loadFont(path, static_cast<int>(pixelSize));
  }

  int loadTexture(const std::string &path)
  {
    // No device, no texture. Callers already handle a failed load (a missing
    // file does the same thing), so this reads as "that image is not
    // available here" rather than as a new failure mode.
    if (!deviceUp) return -1;
    auto h = TextureManager::getInstance().loadTexture(path);
    return h.isValid() ? static_cast<int>(h.id) : -1;
  }

  void unloadTexture(const std::string &path)
  {
    if (!deviceUp) return;
    TextureManager::getInstance().unloadTexture(path);
  }

  int uploadTexture(const std::string &key, const uint8_t *rgba,
                    uint32_t width, uint32_t height)
  {
    auto h = TextureManager::getInstance().uploadTexture(key, rgba, width, height);
    return h.isValid() ? static_cast<int>(h.id) : -1;
  }

  int refreshDmabufTexture(const std::string &key,
                           const canvas::DmabufImport &src, int32_t x,
                           int32_t y, uint32_t w, uint32_t h,
                           uint32_t windowId)
  {
    if (!deviceUp) return -1;
    TextureManager::BlitQueue queue;
    if (windowId != 0) {
      if (AppWindow *w = win(windowId)) {
        queue.queue = w->renderWindow().queue();
        queue.mutex = w->renderWindow().queueMutex();
      }
    }
    auto handle = TextureManager::getInstance().refreshDmabufTexture(
      key, src, x, y, w, h,
      queue.queue != VK_NULL_HANDLE ? &queue : nullptr);
    return handle.isValid() ? static_cast<int>(handle.id) : -1;
  }

  int importDmabufTexture(const std::string &key,
                          const canvas::DmabufImport &src, int32_t x,
                          int32_t y, uint32_t w, uint32_t h, uint32_t maxSide)
  {
    if (!deviceUp) return -1;
    auto handle = TextureManager::getInstance().importDmabufTexture(
      key, src, x, y, w, h, maxSide);
    return handle.isValid() ? static_cast<int>(handle.id) : -1;
  }

  bool hasTexture(const std::string &key) const
  {
    return TextureManager::getInstance().hasTexture(key);
  }

  int reviveTexture(const std::string &key, uint32_t &outWidth,
                    uint32_t &outHeight)
  {
    if (!deviceUp) return -1;
    auto &tm = TextureManager::getInstance();
    const auto h = tm.reviveTexture(key);
    if (!h.isValid()) return -1;
    // The reference is already held, so nothing can evict it out from under
    // this second lookup. A sizeless entry is one registered as a bare
    // external view; hand the reference back rather than report a 0×0 image.
    const auto [w, ht] = tm.getTextureDimensions(h.id);
    if (w == 0 || ht == 0) {
      tm.unloadTexture(h.id);
      return -1;
    }
    outWidth = w;
    outHeight = ht;
    return static_cast<int>(h.id);
  }

  bool textureSize(uint32_t textureId, float &outW, float &outH) const
  {
    auto [w, h] = TextureManager::getInstance().getTextureDimensions(textureId);
    if (w == 0 || h == 0) return false;
    outW = static_cast<float>(w);
    outH = static_cast<float>(h);
    return true;
  }

  void shutdown()
  {
    if (!deviceUp) {
      // Client: nothing was ever created on the GPU, so there is nothing to
      // tear down. Calling through would destroy handles that were never
      // made.
      windows.clear();
      return;
    }
    TextureManager::getInstance().cleanUp();
    // Windows before the device: they hold attachments and sync objects made
    // from resources cleanUp is about to destroy, and the device asserts on
    // any still registered.
    windows.clear();
    // Exported buffers likewise — they are device memory, and letting them
    // outlive the device leaves their destructors freeing handles on a device
    // that is gone. Nothing is drawing into them by now: the windows are.
    exportImages.clear();
    exportPool.clear();
    device.cleanUp();
    deviceUp = false;
  }
};

// Public Application interface
//
// Every per-window call resolves its id first and no-ops (or returns a zero
// value) when the window is gone. A stale handle from a closed window is a
// normal thing for a caller to hold for one more frame; it must not be a crash,
// and because ids are never reused it cannot silently address a different
// window either.

canvas::VoidResult Application::init(const std::string &assetsRoot) {
  return impl_->init(assetsRoot);
}

canvas::VoidResult Application::initExported(
  const std::string &assetsRoot, int drmFd,
  const std::vector<canvas::ExportFormatSupport> &consumerFormats,
  uint32_t sampleCap)
{
  return impl_->initExported(assetsRoot, drmFd, consumerFormats, sampleCap);
}

uint32_t Application::openExportedWindow(uint32_t width, uint32_t height,
                                         float scale)
{
  return impl_->openExportedWindow(width, height, scale);
}

bool Application::resizeExportedWindow(uint32_t windowId, uint32_t width,
                                       uint32_t height, float scale)
{
  return impl_->resizeExportedWindow(windowId, width, height, scale);
}

void Application::setExportFenceHonoured(bool honoured)
{
  impl_->device.setExportFenceHonoured(honoured);
}

int Application::takeFrameFence(uint32_t windowId)
{
  return impl_->takeFrameFence(windowId);
}

void Application::waitForFrames(uint32_t windowId)
{
  impl_->waitForFrames(windowId);
}

const canvas::DmabufImage *Application::exportedImage(uint32_t windowId) const
{
  auto it = impl_->exportImages.find(windowId);
  return it == impl_->exportImages.end() ? nullptr : it->second.get();
}

canvas::VoidResult Application::initClient() { return impl_->initClient(); }

void Application::setClientSize(float width, float height, uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) w->setClientSize(width, height);
}

void Application::setMinimumSize(float width, float height, uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) w->setMinimumSize(width, height);
}

void Application::setResizable(bool resizable, uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) w->setResizable(resizable);
}

void Application::setWindowSize(float width, float height, uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) w->setSize(width, height);
}

void Application::postInputEvent(uint32_t kind, float x, float y, int32_t button,
                                 int32_t mods, uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) {
    w->postInputEvent(kind, x, y, button, mods);
  }
}

canvas::VoidResult Application::initWithWindow(
  const std::string &assetsRoot, const std::string &title)
{
  return impl_->initWithWindow(assetsRoot, title);
}

uint32_t Application::openWindow(int width, int height, const std::string &title)
{
  return impl_->openWindow(width, height, title);
}

void Application::closeWindow(uint32_t windowId) { impl_->closeWindow(windowId); }

size_t Application::windowCount() const { return impl_->windows.size(); }

bool Application::pollDrawArena(uint32_t windowId)
{
  AppWindow *w = impl_->win(windowId);
  return w != nullptr && w->pollDrawArena();
}

uint64_t Application::arenaFramesTaken(uint32_t windowId) const
{
  const AppWindow *w = impl_->win(windowId);
  return w != nullptr ? w->arenaFramesTaken() : 0;
}

uint64_t Application::frameCounter(uint32_t windowId) const
{
  AppWindow *w = impl_->win(windowId);
  if (w == nullptr || !w->hasRenderer()) return 0;
  return w->renderWindow().frameCounter();
}

bool Application::opaqueBounds(uint32_t windowId, float &x, float &y, float &w,
                               float &h) const
{
  AppWindow *win = impl_->win(windowId);
  if (win == nullptr || !win->hasRenderer()) return false;
  return win->renderWindow().opaqueBounds(x, y, w, h);
}

bool Application::takeFrameDamage(uint32_t windowId,
                                  std::vector<canvas::DamageRect> &out)
{
  out.clear();
  AppWindow *win = impl_->win(windowId);
  if (win == nullptr || !win->hasRenderer()) return false;
  return win->renderWindow().takeDamage(out);
}

uint32_t Application::windowIdAt(size_t index) const
{
  if (index >= impl_->windows.size()) return 0;
  return impl_->windows[index]->id();
}

bool Application::windowShouldClose(uint32_t windowId) const {
  // False for a window that no longer exists: it has not been *asked* to
  // close, it is simply gone, and conflating the two makes a caller holding a
  // stale id try to close it on every iteration forever. Existence is what
  // `windowCount` answers.
  const AppWindow *w = impl_->win(windowId);
  return w && w->windowShouldClose();
}

bool Application::takeInternalRepaint(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w && w->takeInternalRepaint();
}

double Application::blinkDeadline(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w ? w->blinkDeadline() : -1.0;
}

bool Application::scrollSceneUnclaimed(float dx, float dy, uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w && w->scrollSceneUnclaimed(dx, dy);
}

void Application::requestClose(uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->requestClose();
}

void Application::setWindowFrame(int x, int y, int width, int height,
                                 uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->setWindowFrame(x, y, width, height);
}

void Application::setWindowVisible(bool visible, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->setWindowVisible(visible);
}

void Application::setWindowCornerRadius(float radius, bool top, bool bottom,
                                        uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) {
    w->setCornerRadius(radius, top, bottom);
  }
}

void Application::lockPointer(bool locked, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->lockPointer(locked);
}

void Application::setCursorShape(uint32_t shape, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->setCursorShape(shape);
}

bool Application::isIconified(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w && w->isIconified();
}

uint32_t Application::x11WindowId(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->x11WindowId() : 0;
}

void *Application::cocoaWindow(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->cocoaWindow() : nullptr;
}

/// The device-wide half of a frame. See the header.
void Application::prepareFrames()
{
  // Resize first: growing the atlas waits on frames in flight, and a window
  // whose swapchain is about to be rebuilt has just had its idled anyway.
  for (auto &w : impl_->windows) w->prepare();
  if (impl_->deviceUp) impl_->device.syncGlyphAtlas();
}

void Application::retireFrames()
{
  if (!impl_->deviceUp) return;
  // Atlas cells ride the same retire clock as deferred image destruction, but
  // drain *after* `collectGarbage` returns rather than inside it: eviction
  // reaches `destroyImageDeferred` while holding the texture cache's lock, so
  // taking that lock underneath the device's own would close an ABBA cycle.
  const uint64_t retired = impl_->device.collectGarbage();
  TextureManager::getInstance().collectGarbage(retired);
}

bool Application::renderImage(const canvas::DrawList &list, uint32_t w,
                              uint32_t h, float scale,
                              std::vector<uint8_t> &out, uint32_t &outW,
                              uint32_t &outH) {
  if (!impl_->deviceUp || w < 1 || h < 1) return false;
  if (!(scale > 0.f)) scale = 1.f;
  bool ok = false;
  try {
    // Glyphs of the list that no window has shown yet.
    prepareFrames();
    AppWindow window(impl_->device, impl_->nextWindowId++, static_cast<int>(w),
                     static_cast<int>(h));
    impl_->bringUpWindow(window);
    if (scale != 1.f) window.renderWindow().resizeTo(w, h, scale);
    window.renderWindow().setTransparent(true);
    window.renderWindow().render(list);
    outW = Impl::devicePixels(w, scale);
    outH = Impl::devicePixels(h, scale);
    out.resize(static_cast<size_t>(outW) * outH * 4);
    window.captureFrame(out.data(), out.size());
    impl_->device.waitForAllFramesInFlight();
    ok = true;
  } catch (const std::exception &ex) {
    std::cerr << "Application::renderImage: " << ex.what() << '\n';
  }
  retireFrames();
  return ok;
}

bool Application::repaint(uint32_t windowId) {
  ZoneScopedN("Application::repaint");
  {
    ZoneScopedN("prepareFrames");
    prepareFrames();
  }
  AppWindow *w = impl_->win(windowId);
  const bool ok = w && w->repaint();
  {
    ZoneScopedN("retireFrames");
    retireFrames();
  }
  return ok;
}

bool Application::attachDrawArena(const std::string &id, uint32_t windowId)
{
  AppWindow *w = impl_->win(windowId);
  return w && w->attachDrawArena(id);
}

void Application::detachDrawArena(uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) w->detachDrawArena();
}

void Application::submitDrawList(const canvas::DrawCommand *cmds, size_t cmdCount,
                                 const canvas::GlyphInstance *glyphs,
                                 size_t glyphCount,
                                 const canvas::MeshVertex *meshVerts,
                                 size_t meshVertCount,
                                 const canvas::SpatialVertex *spatialVerts,
                                 size_t spatialVertCount,
                                 uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) {
    w->submitDrawList(cmds, cmdCount, glyphs, glyphCount, meshVerts,
                      meshVertCount, spatialVerts, spatialVertCount);
  }
}

void Application::ensureDrawListCapacity(size_t cmdCapacity,
                                         size_t glyphCapacity,
                                         size_t meshVertCapacity,
                                         size_t spatialVertCapacity,
                                         size_t gradientCapacity,
                                         uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) {
    w->ensureDrawListCapacity(cmdCapacity, glyphCapacity, meshVertCapacity,
                              spatialVertCapacity, gradientCapacity);
  }
}

canvas::DrawCommand *Application::drawCommandData(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w ? w->drawCommandData() : nullptr;
}
canvas::GlyphInstance *Application::drawGlyphData(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w ? w->drawGlyphData() : nullptr;
}
canvas::MeshVertex *Application::drawMeshVertexData(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w ? w->drawMeshVertexData() : nullptr;
}
canvas::SpatialVertex *Application::drawSpatialVertexData(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w ? w->drawSpatialVertexData() : nullptr;
}
canvas::GradientDesc *Application::drawGradientData(uint32_t windowId) {
  AppWindow *w = impl_->win(windowId);
  return w ? w->drawGradientData() : nullptr;
}
size_t Application::drawCommandCapacity(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->drawCommandCapacity() : 0;
}
size_t Application::drawGlyphCapacity(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->drawGlyphCapacity() : 0;
}
size_t Application::drawMeshVertexCapacity(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->drawMeshVertexCapacity() : 0;
}
size_t Application::drawSpatialVertexCapacity(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->drawSpatialVertexCapacity() : 0;
}

size_t Application::drawGradientCapacity(uint32_t windowId) const {
  const AppWindow *w = impl_->win(windowId);
  return w ? w->drawGradientCapacity() : 0;
}

void Application::commitDrawList(size_t cmdCount, size_t glyphCount,
                                 size_t meshVertCount, size_t spatialVertCount,
                                 size_t gradientCount, uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) {
    w->commitDrawList(cmdCount, glyphCount, meshVertCount, spatialVertCount,
                      gradientCount);
  }
}

bool Application::pollInputEvent(canvas::InputEvent &out, uint32_t windowId)
{
  AppWindow *w = impl_->win(windowId);
  return w && w->pollInputEvent(out);
}

int Application::pendingDroppedFileCount(uint32_t windowId)
{
  AppWindow *w = impl_->win(windowId);
  return w ? w->pendingDroppedFileCount() : 0;
}

std::string Application::pendingDroppedFile(int index, uint32_t windowId)
{
  AppWindow *w = impl_->win(windowId);
  return w ? w->pendingDroppedFile(index) : std::string{};
}

void Application::framebufferSize(float &outW, float &outH, uint32_t windowId) const
{
  outW = 0.f;
  outH = 0.f;
  if (const AppWindow *w = impl_->win(windowId)) w->framebufferSize(outW, outH);
}

void Application::setViewTransform(float zoom, float panX, float panY,
                                   uint32_t windowId)
{
  if (AppWindow *w = impl_->win(windowId)) w->setViewTransform(zoom, panX, panY);
}

canvas::VoidResult Application::loadFont(const std::string &path, float pixelSize)
{
  return impl_->loadFont(path, pixelSize);
}

std::string Application::clipboardText() const {
  const AppWindow *w = impl_->win(0);
  return w ? w->clipboardText() : std::string{};
}

void Application::setClipboardText(const std::string &text)
{
  if (AppWindow *w = impl_->win(0)) w->setClipboardText(text);
}

int Application::registerFont(const std::string &path, uint32_t pixelSize26_6,
                              uint32_t faceIndex, uint32_t rasterFlags)
{
  return impl_->registerFont(path, pixelSize26_6, faceIndex, rasterFlags);
}

int Application::loadTexture(const std::string &path)
{
  return impl_->loadTexture(path);
}

void Application::discardTexture(const std::string &key)
{
  TextureManager::getInstance().discardTexture(key);
}

void Application::setImageSpeculation(bool allowed)
{
  TextureManager::getInstance().setSpeculationAllowed(allowed);
}

void Application::unloadTexture(const std::string &path)
{
  impl_->unloadTexture(path);
}

int Application::refreshDmabufTexture(const std::string &key,
                                      const canvas::DmabufImport &src,
                                      int32_t x, int32_t y, uint32_t w,
                                      uint32_t h, uint32_t windowId)
{
  return impl_->refreshDmabufTexture(key, src, x, y, w, h, windowId);
}

std::unique_ptr<canvas::ImportedDmabuf> Application::importDmabuf(
  const canvas::DmabufImport &src)
{
  if (!impl_->deviceUp) return nullptr;
  return canvas::ImportedDmabuf::create(impl_->device, src);
}

int Application::refreshFromImported(const std::string &key,
                                     const canvas::ImportedDmabuf &imported)
{
  if (!impl_->deviceUp) return -1;
  auto handle = TextureManager::getInstance().refreshFromImported(
    key, &imported, 0, 0, imported.width(), imported.height());
  return handle.isValid() ? static_cast<int>(handle.id) : -1;
}

std::string Application::renderNode()
{
  if (!impl_->deviceUp) return {};
  return canvas::ImportedDmabuf::renderNode(impl_->device);
}

std::vector<uint64_t> Application::importableModifiers(uint32_t fourcc)
{
  if (!impl_->deviceUp) return {};
  return canvas::ImportedDmabuf::importableModifiers(impl_->device, fourcc);
}

void Application::noteTextureSampled(int textureId)
{
  if (textureId <= 0) return;
  TextureManager::getInstance().noteSampled(static_cast<uint32_t>(textureId));
}

int Application::uploadTexture(const std::string &key, const uint8_t *rgba,
                               uint32_t width, uint32_t height)
{
  return impl_->uploadTexture(key, rgba, width, height);
}

int Application::importDmabufTexture(const std::string &key,
                                     const canvas::DmabufImport &src,
                                     int32_t x, int32_t y, uint32_t w,
                                     uint32_t h, uint32_t maxSide)
{
  return impl_->importDmabufTexture(key, src, x, y, w, h, maxSide);
}

bool Application::hasTexture(const std::string &key) const
{
  return impl_->hasTexture(key);
}

int Application::reviveTexture(const std::string &key, uint32_t &outWidth,
                               uint32_t &outHeight)
{
  return impl_->reviveTexture(key, outWidth, outHeight);
}

bool Application::textureSize(uint32_t textureId, float &outW, float &outH) const
{
  return impl_->textureSize(textureId, outW, outH);
}

void Application::pointerMove(float x, float y, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->pointerMove(x, y);
}

void Application::pointerButton(int button, bool pressed, float x, float y,
                                uint32_t windowId, int mods) {
  if (AppWindow *w = impl_->win(windowId)) w->pointerButton(button, pressed, x, y, mods);
}

void Application::keyEvent(int key, int action, int mods, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->keyEvent(key, action, mods);
}

void Application::textInput(const std::string &utf8, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->textInput(utf8);
}

void Application::scroll(float dx, float dy, uint32_t windowId, int mods) {
  if (AppWindow *w = impl_->win(windowId)) w->scroll(dx, dy, mods);
}

void Application::readPixels(uint8_t *dst, size_t dstSize, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->readPixels(dst, dstSize);
}

void Application::captureFrame(uint8_t *dst, size_t dstSize, uint32_t windowId) {
  if (AppWindow *w = impl_->win(windowId)) w->captureFrame(dst, dstSize);
}

bool Application::capturePng(std::vector<uint8_t> &outPng, int x, int y, int w,
                             int h, int maxSide, int *outW, int *outH,
                             uint32_t windowId) {
  AppWindow *win = impl_->win(windowId);
  return win && win->capturePng(outPng, x, y, w, h, maxSide, outW, outH);
}

std::string Application::capturePngBase64(int x, int y, int w, int h,
                                          int maxSide, int *outW, int *outH,
                                          uint32_t windowId) {
  std::vector<uint8_t> png;
  if (!capturePng(png, x, y, w, h, maxSide, outW, outH, windowId) || png.empty())
    return {};
  // Local base64 (same table as device.cpp helper).
  static constexpr char kTable[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((png.size() + 2) / 3) * 4);
  size_t i = 0;
  const uint8_t *data = png.data();
  const size_t len = png.size();
  while (i + 2 < len) {
    const uint32_t n = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) |
                       uint32_t(data[i + 2]);
    out.push_back(kTable[(n >> 18) & 63]);
    out.push_back(kTable[(n >> 12) & 63]);
    out.push_back(kTable[(n >> 6) & 63]);
    out.push_back(kTable[n & 63]);
    i += 3;
  }
  if (i < len) {
    uint32_t n = uint32_t(data[i]) << 16;
    out.push_back(kTable[(n >> 18) & 63]);
    if (i + 1 < len) {
      n |= uint32_t(data[i + 1]) << 8;
      out.push_back(kTable[(n >> 12) & 63]);
      out.push_back(kTable[(n >> 6) & 63]);
      out.push_back('=');
    } else {
      out.push_back(kTable[(n >> 12) & 63]);
      out.push_back('=');
      out.push_back('=');
    }
  }
  return out;
}

canvas::GpuReport Application::gpuReport() {
  // A client window has no device at all, and asking one about VRAM should
  // answer "none" rather than crash.
  if (!impl_->deviceUp) return {};
  return canvas::buildGpuReport(impl_->device);
}

size_t Application::dumpAtlases(const std::string &dir,
                                canvas::GpuReport &report) {
  if (!impl_->deviceUp) return 0;
  return canvas::dumpAtlasPages(impl_->device, dir, report.atlases);
}

void Application::reportVramIfDue() {
  // Read once: this is called from a frame loop, and `getenv` on every frame to
  // discover a variable that cannot change is exactly the kind of cost a debug
  // facility must not add.
  static const char *setting  = std::getenv("LAVA_VRAM_STATS");
  static const bool  enabled  = setting != nullptr && *setting != '\0'
                               && std::string_view(setting) != "0";
  if (!enabled) return;
  static const bool verbose = std::string_view(setting) == "verbose";
  static const std::chrono::seconds interval{[] {
    const int seconds = std::atoi(setting);  // 0 for "1", "verbose" and ""
    return seconds > 0 ? seconds : 10;
  }()};

  using clock = std::chrono::steady_clock;
  static clock::time_point last{};
  const clock::time_point  now = clock::now();
  if (last != clock::time_point{} && now - last < interval) return;
  last = now;

  printGpuReport(gpuReport(), std::cerr, verbose);
}

void Application::shutdown() {
  impl_->shutdown();
}

Application::Application(int w, int h) {
  impl_ = std::make_unique<Application::Impl>(w, h);
}

Application::~Application() = default;
