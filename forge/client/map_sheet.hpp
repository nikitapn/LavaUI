#pragma once
// The paper on a survey board, as it is drawn.
#include <string>
#include <vector>

#include "forge/map.hpp"
#include "lava_forge_render.h"

namespace forge {

/// What is drawn on a picture, with the words it is drawn from.
struct Sheet {
  struct Item {
    LFCanvasItem is;
    std::string text;
  };
  std::vector<Item> items;

  void box(float x, float y, float w, float h, uint32_t color, float radius = 0) { items.push_back({{radius > 0 ? 1u : 0u, x, y, w, h, color, radius, 0, nullptr}, {}}); }
  void rim(float x, float y, float w, float h, uint32_t color, uint32_t wide = 1) { items.push_back({{2, x, y, w, h, color, 0, wide, nullptr}, {}}); }
  void words(std::string s, float x, float y, float w, float h, float size, uint32_t color, bool middle = false) {
    items.push_back({{3, x, y, w, h, color, size, middle ? 1u : 0u, nullptr}, std::move(s)});
  }
  void line(float x, float y, float toX, float toY, uint32_t color, float wide = 1.5f) { items.push_back({{4, x, y, toX, toY, color, wide, 0, nullptr}, {}}); }
};

/// With the hand of who works at it, and where that is.
struct MapCursor {
  float x = 0, y = 0;
  bool there = false, down = false;
};
void drawMap(Sheet& on, const MapSheet& sheet, double radius, const MapHand& hand, const MapCursor& cursor);

}  // namespace forge
