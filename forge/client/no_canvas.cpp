// The renderer without the canvas it draws touchscreens with (canvas_bridge.cpp),
// for a build that has none: their glass stays dark.
#include "renderer_internal.hpp"

void LFRenderer::destroyCanvas() {}
int32_t lf_renderer_canvas_create_surface(LFRenderer*, uint32_t, uint32_t, int, int32_t*, char* error, size_t capacity) {
  lf::say(error, capacity, "this engine was built without canvas");
  return -1;
}
void lf_renderer_canvas_destroy_surface(LFRenderer*, int32_t) {}
int lf_renderer_canvas_draw_items(LFRenderer*, int32_t, const LFCanvasItem*, uint32_t) { return 0; }
