/* Scripts as a project has them, for test_engine.py: a library in C, so that no
   Swift has to be built for it. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lava_forge_script.h"

typedef struct {
  uint32_t which;
  float number;
  int painted;
} Instance;

static int alive = 0;

static const char *const names[] = {"Slide", "Ring", "Paint", "Chase", "Wrong"};
static const char *name(uint32_t i) { return names[i]; }
static const char *fields(uint32_t i) { return i == 0 ? "[{\"name\":\"speed\",\"kind\":\"number\",\"default\":\"1\"}]" : "[]"; }

static void *create(uint32_t which, const char *parameters, char *error, size_t room) {
  float number = 1;
  if (strstr(parameters, "bad")) return snprintf(error, room, "bad is no number"), NULL;
  sscanf(parameters, "speed = %f", &number);
  Instance *out = calloc(1, sizeof *out);
  out->which = which, out->number = number;
  ++alive;
  return out;
}
static void destroy(void *instance) { free(instance), --alive; }

static void update(void *instance, int32_t id, LFScriptNode *node, const LFScriptNode *authored, double time, double delta, const LFScriptEngine *engine) {
  Instance *is = instance;
  (void)time;
  switch (is->which) {
    case 0:  /* so much a second */
      node->position[0] += is->number * (float)delta;
      break;
    case 1: {  /* all that hangs on it goes up by one, and one more each */
      int32_t children[8];
      const uint32_t n = engine->children(engine->context, id, children, 8);
      for (uint32_t i = 0; i < n && i < 8; ++i) {
        LFScriptNode now, made;
        if (engine->parent(engine->context, children[i]) != id || engine->get_node(engine->context, children[i], &now, &made) != 0) continue;
        now.position[1] = made.position[1] + 1 + (float)i;
        engine->set_node(engine->context, children[i], &now);
      }
      node->rotation[1] = 1.5707963f;
      break;
    }
    case 2: {  /* green, once; and what cannot be is refused */
      uint8_t pixels[4 * 4 * 4];
      char why[64];
      if (is->painted) break;
      for (int i = 0; i < 64; ++i) pixels[i] = i % 4 == 1 || i % 4 == 3 ? 255 : 0;
      if (engine->write_texture(engine->context, id, LF_SCRIPT_TEXTURE_ALBEDO, 4, 4, pixels, 7, why, sizeof why) != -1 || !why[0]) abort();
      if (engine->write_texture(engine->context, 1 << 30, LF_SCRIPT_TEXTURE_ALBEDO, 4, 4, pixels, sizeof pixels, why, sizeof why) != -1) abort();
      if (engine->write_texture(engine->context, id, LF_SCRIPT_TEXTURE_ALBEDO, 4, 4, pixels, sizeof pixels, why, sizeof why) != 0) abort();
      node->color[0] = node->color[1] = node->color[2] = 1;
      is->painted = 1;
      break;
    }
    case 3: {  /* onto another one, wherever that is */
      float matrix[16];
      const int32_t to = engine->find_node(engine->context, "Goal");
      if (to < 0 || engine->world_matrix(engine->context, to, matrix) != 0) break;
      memcpy(node->position, matrix + 12, sizeof node->position);
      node->position[1] = authored->position[1];
      break;
    }
    default: node->position[0] = NAN;
  }
}

const LFScriptLibrary *lava_forge_scripts(void) {
  static const LFScriptLibrary table = {LF_SCRIPT_ABI, sizeof names / sizeof *names, name, fields, create, update, destroy};
  return &table;
}
