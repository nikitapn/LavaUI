// Embedded Canvas 2D GPU renderer running on LFRenderer's borrowed VkDevice.
//
// Lets LavaForgeEngine render FreeType/HarfBuzz text, rounded rects, SDF borders,
// and full LavaUI DrawLists directly into GPU-sampled offscreen textures (for 3D
// HMI touchscreens and in-engine HUDs) without creating a second Vulkan device or
// copying pixels through the CPU.

#include "renderer_internal.hpp"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <unordered_map>

#include "render/draw_command.hpp"
#include "render/font.hpp"
#include "render/render_device.hpp"
#include "render/render_window.hpp"
#include "render/text_renderer.hpp"

namespace lf {

struct CanvasSurface {
  std::unique_ptr<RenderWindow> window;
  int32_t textureSlot = -1;
  uint32_t width = 0;
  uint32_t height = 0;
};

struct CanvasFontEntry {
  canvas::Font shaper;
  uint32_t fontId = 0;
  float ascent = 12.f;
  float height = 16.f;
};

struct CanvasHost {
  RenderDevice device;
  bool initialized = false;
  int32_t nextSurfaceId = 1;
  std::unordered_map<int32_t, CanvasSurface> surfaces;
  std::string defaultFontPath;
  std::unordered_map<int, CanvasFontEntry> fontsBySize;

  CanvasFontEntry *fontForSize(float pixelSize) {
    int sz = std::max(8, std::min(96, int(pixelSize + 0.5f)));
    auto it = fontsBySize.find(sz);
    if (it != fontsBySize.end()) return &it->second;
    if (defaultFontPath.empty()) return nullptr;

    CanvasFontEntry entry;
    auto res = entry.shaper.load(defaultFontPath, float(sz));
    if (!res.has_value()) return nullptr;
    int fid = device.textRenderer().registerFont(defaultFontPath, float(sz));
    if (fid < 0) return nullptr;
    entry.fontId = uint32_t(fid);
    auto m = entry.shaper.measure("Mg");
    entry.ascent = m.ascent > 0.f ? m.ascent : float(sz) * 0.8f;
    entry.height = m.height > 0.f ? m.height : float(sz);
    auto [inserted, _] = fontsBySize.emplace(sz, std::move(entry));
    return &inserted->second;
  }

  ~CanvasHost() {
    shutdown(nullptr);
  }

  void shutdown(TextureStore *textures) {
    if (!initialized) return;
    if (textures) {
      for (auto &[id, surf] : surfaces) {
        if (surf.textureSlot >= 0) {
          textures->remove(surf.textureSlot);
          surf.textureSlot = -1;
        }
      }
    }
    device.waitForAllFramesInFlight();
    surfaces.clear();
    device.cleanUp();
    initialized = false;
  }
};

}  // namespace lf

void LFRenderer::destroyCanvas() {
  if (!canvas) return;
  if (gpu.device) gpu.waitForDevice();
  canvas->shutdown(&textures);
  delete canvas;
  canvas = nullptr;
}

static std::string findCanvasShaderRoot() {
  namespace fs = std::filesystem;
  auto hasQuad = [](const fs::path &root) {
    std::error_code ec;
    return !root.empty() && fs::is_regular_file(root / "shaders/quad.vert.bin", ec);
  };
  if (const char *env = std::getenv("LAVA_CANVAS_SHADERS")) {
    if (hasQuad(env)) return env;
  }
  std::error_code ec;
  fs::path cwd = fs::current_path(ec);
  if (hasQuad(cwd)) return cwd.string();
  if (hasQuad(cwd / "canvas/Sources/CanvasResources")) {
    return (cwd / "canvas/Sources/CanvasResources").string();
  }
  fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  if (!ec) {
    fs::path dir = exe.parent_path();
    if (hasQuad(dir / "HelloWorld_CanvasResources.resources")) {
      return (dir / "HelloWorld_CanvasResources.resources").string();
    }
    if (hasQuad(dir / "CanvasResources")) {
      return (dir / "CanvasResources").string();
    }
  }
  // Source-tree fallback (debug builds & swift test).
  fs::path src = fs::path(__FILE__).parent_path().parent_path().parent_path() /
                 "canvas/Sources/CanvasResources";
  if (hasQuad(src)) return src.string();
  return {};
}

static std::string findDefaultFontPath() {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (const char *env = std::getenv("LAVA_HMI_FONT")) {
    if (fs::is_regular_file(env, ec)) return env;
  }
  static const char *kCandidates[] = {
    "/usr/share/fonts/noto/NotoSans-SemiBold.ttf",
    "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans.ttf",
    "/usr/share/fonts/dejavu/DejaVuSans.ttf",
    "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
    "/usr/share/fonts/gnu-free/FreeSans.ttf",
  };
  for (const char *p : kCandidates) {
    if (fs::is_regular_file(p, ec)) return p;
  }
  return {};
}

static bool ensureCanvasInit(LFRenderer *r, char *error, size_t cap) {
  if (!r || r->gpu.device == VK_NULL_HANDLE) {
    lf::say(error, cap, "renderer has no Vulkan device");
    return false;
  }
  if (r->canvas && r->canvas->initialized) return true;

  auto host = std::make_unique<lf::CanvasHost>();
  host->defaultFontPath = findDefaultFontPath();
  if (std::string root = findCanvasShaderRoot(); !root.empty()) {
    host->device.setShaderBaseDir(std::move(root));
  }
  RenderDevice::BorrowedVulkan ext;
  ext.instance = r->gpu.instance;
  ext.physicalDevice = r->gpu.physical;
  ext.device = r->gpu.device;
  ext.allocator = r->gpu.allocator;
  ext.queueFamily = r->gpu.queueFamily;
  ext.queue = r->gpu.queue;
  ext.queueMutex = &r->gpu.queueMutex;
  ext.waitIdle = [gpu = &r->gpu] { gpu->waitForDevice(); };
  ext.samplerAnisotropy = r->gpu.maxAnisotropy > 1.0f;

  try {
    host->device.initBorrowed(ext);
    host->initialized = true;
  } catch (const std::exception &ex) {
    lf::say(error, cap, "canvas initBorrowed failed: %s", ex.what());
    return false;
  }
  r->canvas = host.release();
  return true;
}

extern "C" {

int lf_renderer_canvas_init(LFRenderer *renderer, char *error, size_t error_capacity) {
  return ensureCanvasInit(renderer, error, error_capacity) ? 1 : 0;
}

int32_t lf_renderer_canvas_register_font(LFRenderer *renderer, const char *path,
                                         float pixel_size) {
  if (!path || path[0] == '\0' || !(pixel_size > 0.0f)) return -1;
  char err[256] = {};
  if (!ensureCanvasInit(renderer, err, sizeof(err))) return -1;
  try {
    const int id = renderer->canvas->device.textRenderer().registerFont(path, pixel_size);
    renderer->canvas->device.syncGlyphAtlas();
    return int32_t(id);
  } catch (...) {
    return -1;
  }
}

int32_t lf_renderer_canvas_create_surface(LFRenderer *renderer,
                                          uint32_t width, uint32_t height,
                                          int transparent,
                                          int32_t *out_texture_slot,
                                          char *error, size_t error_capacity) {
  if (!ensureCanvasInit(renderer, error, error_capacity)) return -1;
  if (width == 0 || height == 0) {
    lf::say(error, error_capacity, "invalid canvas surface size %ux%u", width, height);
    return -1;
  }

  try {
    auto &host = *renderer->canvas;
    const int32_t id = host.nextSurfaceId++;
    auto win = std::make_unique<RenderWindow>(host.device, width, height, uint32_t(id));
    win->setSampledTarget(true);
    win->setTransparent(transparent != 0);
    win->initRenderers();

    // Render one blank frame immediately so the resolve image is transitioned
    // into SHADER_READ_ONLY_OPTIMAL before any 3D shader samples it.
    canvas::DrawList empty{};
    win->render(empty);

    int32_t slot = renderer->textures.addExternalView(
        win->sampledImageView(), width, height, error, error_capacity);
    if (slot < 0) return -1;

    lf::CanvasSurface surf;
    surf.window = std::move(win);
    surf.textureSlot = slot;
    surf.width = width;
    surf.height = height;
    host.surfaces.emplace(id, std::move(surf));
    if (out_texture_slot) *out_texture_slot = slot;
    return id;
  } catch (const std::exception &ex) {
    lf::say(error, error_capacity, "canvas surface creation failed: %s", ex.what());
    return -1;
  }
}

int lf_renderer_canvas_render_drawlist(LFRenderer *renderer,
                                       int32_t surface_id,
                                       const void *commands, uint32_t command_count,
                                       const void *glyphs, uint32_t glyph_count,
                                       const void *mesh_vertices, uint32_t mesh_vertex_count,
                                       const void *gradients, uint32_t gradient_count) {
  if (!renderer || !renderer->canvas || !renderer->canvas->initialized) return 0;
  auto it = renderer->canvas->surfaces.find(surface_id);
  if (it == renderer->canvas->surfaces.end()) return 0;

  try {
    canvas::DrawList list{};
    list.commands = static_cast<const canvas::DrawCommand *>(commands);
    list.commandCount = command_count;
    list.glyphs = static_cast<const canvas::GlyphInstance *>(glyphs);
    list.glyphCount = glyph_count;
    list.meshVertices = static_cast<const canvas::MeshVertex *>(mesh_vertices);
    list.meshVertexCount = mesh_vertex_count;
    list.gradients = static_cast<const canvas::GradientDesc *>(gradients);
    list.gradientCount = gradient_count;

    renderer->canvas->device.syncGlyphAtlas();
    it->second.window->render(list);
    renderer->canvas->device.collectGarbage();
    return 1;
  } catch (...) {
    return 0;
  }
}

int lf_renderer_canvas_resize_surface(LFRenderer *renderer, int32_t surface_id,
                                      uint32_t width, uint32_t height, float scale) {
  if (!renderer || !renderer->canvas || !renderer->canvas->initialized) return 0;
  auto it = renderer->canvas->surfaces.find(surface_id);
  if (it == renderer->canvas->surfaces.end() || width == 0 || height == 0) return 0;

  try {
    renderer->gpu.waitForDevice();
    auto &surf = it->second;
    if (surf.window->resizeTo(width, height, scale > 0.0f ? scale : 1.0f)) {
      surf.width = width;
      surf.height = height;
      canvas::DrawList empty{};
      surf.window->render(empty);
      renderer->textures.updateExternalView(
          surf.textureSlot, surf.window->sampledImageView(), width, height);
    }
    return 1;
  } catch (...) {
    return 0;
  }
}

void lf_renderer_canvas_destroy_surface(LFRenderer *renderer, int32_t surface_id) {
  if (!renderer || !renderer->canvas || !renderer->canvas->initialized) return;
  auto it = renderer->canvas->surfaces.find(surface_id);
  if (it == renderer->canvas->surfaces.end()) return;
  renderer->gpu.waitForDevice();
  if (it->second.textureSlot >= 0) {
    renderer->textures.remove(it->second.textureSlot);
    it->second.textureSlot = -1;
  }
  renderer->canvas->surfaces.erase(it);
}

int lf_renderer_canvas_draw_items(LFRenderer *renderer, int32_t surface_id,
                                  const LFCanvasItem *items, uint32_t count) {
  if (!renderer || !renderer->canvas || !renderer->canvas->initialized) return 0;
  auto &host = *renderer->canvas;
  auto it = host.surfaces.find(surface_id);
  if (it == host.surfaces.end()) return 0;

  try {
    std::vector<canvas::DrawCommand> cmds;
    std::vector<canvas::GlyphInstance> glyphs;
    cmds.reserve(count);

    for (uint32_t i = 0; i < count; ++i) {
      const LFCanvasItem &item = items[i];
      if (item.kind == 0) {
        canvas::DrawCommand c{};
        c.kind = static_cast<uint32_t>(canvas::DrawCommandKind::rect);
        c.x = item.x; c.y = item.y; c.w = item.w; c.h = item.h;
        c.color = item.color;
        cmds.push_back(c);
      } else if (item.kind == 1) {
        canvas::DrawCommand c{};
        c.kind = static_cast<uint32_t>(canvas::DrawCommandKind::roundedRect);
        c.x = item.x; c.y = item.y; c.w = item.w; c.h = item.h;
        c.color = item.color;
        c.aux = item.aux;
        cmds.push_back(c);
      } else if (item.kind == 2) {
        // 1-px..N-px outline built from 4 crisp rects so it renders uniformly
        // without needing a separate border shader path.
        const float bw = item.param > 0 ? float(item.param) : 1.0f;
        auto pushBar = [&](float x, float y, float w, float h) {
          canvas::DrawCommand c{};
          c.kind = static_cast<uint32_t>(canvas::DrawCommandKind::rect);
          c.x = x; c.y = y; c.w = w; c.h = h;
          c.color = item.color;
          cmds.push_back(c);
        };
        pushBar(item.x, item.y, item.w, bw);
        pushBar(item.x, item.y + item.h - bw, item.w, bw);
        pushBar(item.x, item.y, bw, item.h);
        pushBar(item.x + item.w - bw, item.y, bw, item.h);
      } else if (item.kind == 4) {
        canvas::DrawCommand c{};
        c.kind = static_cast<uint32_t>(canvas::DrawCommandKind::line);
        c.x = item.x; c.y = item.y; c.w = item.w; c.h = item.h;
        c.color = item.color;
        c.aux = item.aux;
        cmds.push_back(c);
      } else if (item.kind == 3 && item.text && item.text[0] != '\0') {
        auto *fe = host.fontForSize(item.aux > 0.f ? item.aux : 16.f);
        if (!fe) continue;
        std::string str(item.text);
        auto m = fe->shaper.measure(str);
        auto shaped = fe->shaper.shape(str);
        if (shaped.empty()) continue;

        float originX = item.x;
        if (item.param == 1) { // center
          originX = item.x + (item.w - m.width) * 0.5f;
        } else if (item.param == 2) { // right
          originX = item.x + item.w - m.width;
        }
        float baselineY = item.y + (item.h - fe->height) * 0.5f + fe->ascent;

        const uint32_t firstGlyph = uint32_t(glyphs.size());
        for (const auto &g : shaped) {
          canvas::GlyphInstance gi;
          gi.glyphId = g.glyphId;
          gi.fontId = fe->fontId;
          gi.x = originX + g.x;
          gi.y = baselineY + g.y;
          glyphs.push_back(gi);
        }
        canvas::DrawCommand c{};
        c.kind = static_cast<uint32_t>(canvas::DrawCommandKind::text);
        c.x = originX;
        c.y = item.y;
        c.w = float(shaped.size());
        c.h = fe->height;
        c.color = item.color;
        c.param = firstGlyph;
        cmds.push_back(c);
      }
    }

    canvas::DrawList list{};
    list.commands = cmds.data();
    list.commandCount = cmds.size();
    list.glyphs = glyphs.data();
    list.glyphCount = glyphs.size();

    host.device.syncGlyphAtlas();
    it->second.window->render(list);
    host.device.collectGarbage();
    return 1;
  } catch (...) {
    return 0;
  }
}

}  // extern "C"
