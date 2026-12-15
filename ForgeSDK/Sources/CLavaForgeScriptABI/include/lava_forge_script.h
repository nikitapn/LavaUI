// The one boundary between LavaForge's engine and a project's scripts.
//
// A project's scripts are a shared library the engine loads while it runs and
// loads again after every build. It exports one symbol:
//
//     const LFScriptLibrary *lava_forge_scripts(void);
//
// and everything else is reached through the table that returns. C rather than
// Swift types on purpose: the engine and the library are built separately, and
// a Swift struct whose layout changed between the two builds is memory
// corruption that looks like anything but (AGENTS.md, "Two ways the
// incremental build will lie to you"). A C struct says its layout out loud,
// and `abi` refuses a library built against another version of this file.
//
// Script state lives in the library and is dropped on every reload: the
// engine destroys each instance and creates it again from its parameters.
// What must survive a reload belongs on the node, which the engine owns.
#ifndef LAVA_FORGE_SCRIPT_H
#define LAVA_FORGE_SCRIPT_H

#include <stddef.h>
#include <stdint.h>

#define LF_SCRIPT_ABI 4

// A node as a script sees it. Lengths, not pointers, so it can be copied.
typedef struct LFScriptNode {
  float position[3];
  // Euler angles in radians: Z, then X, then Y.
  float rotation[3];
  float scale[3];
  // sRGB, alpha last.
  float color[4];
} LFScriptNode;

// Which of a node's material maps a script texture replaces. Albedo and
// emissive are sRGB colour; normal and metallic-roughness are linear data.
typedef enum LFScriptTextureSlot {
  LF_SCRIPT_TEXTURE_ALBEDO = 0,
  LF_SCRIPT_TEXTURE_NORMAL = 1,
  LF_SCRIPT_TEXTURE_METALLIC_ROUGHNESS = 2,
  LF_SCRIPT_TEXTURE_EMISSIVE = 3,
  LF_SCRIPT_TEXTURE_SLOT_COUNT = 4,
} LFScriptTextureSlot;

// What the engine lends a script during `update`, and only then: neither
// the table nor `context` may be kept. Valid on the engine's loop thread.
//
// Resources are the engine's, named by (node, slot) rather than handed out
// as handles, so a reloaded library finds what the last one made: script
// state does not survive a reload, the engine's does. A texture lives
// until it is cleared, its node is removed, or the node whose script made
// it no longer has a script. The engine keeps a copy of the pixels, so it
// can upload them again to a replacement GPU without asking the script.
typedef struct LFScriptEngine {
  void *context;
  // The id of the first node named `name`, or -1.
  int32_t (*find_node)(void *context, const char *name);
  // Gives node `node` a `width` x `height` RGBA8 texture in `slot`: made the
  // first time and when the size changes, rewritten in place otherwise.
  // `byte_count` must be width * height * 4; the engine copies the pixels
  // before returning. The upload waits for the GPU, so write only when the
  // pixels change, and keep animated textures small.
  // Returns 0, or -1 with a NUL-terminated reason in `error`.
  int32_t (*write_texture)(void *context, int32_t node, uint32_t slot,
                           uint32_t width, uint32_t height,
                           const uint8_t *rgba, size_t byte_count,
                           char *error, size_t capacity);
  // Gives `slot` back to the node's own material. Nothing if it has none.
  void (*clear_texture)(void *context, int32_t node, uint32_t slot);

  // Node `node` as it is now in `out`, and as the scene was authored in
  // `authored`; either may be NULL. Local to its parent, like the node a
  // script is given. A node whose script has already run this frame shows
  // what it did; one whose script has not, last frame's. Returns 0, or -1
  // for no such node.
  int32_t (*get_node)(void *context, int32_t node, LFScriptNode *out,
                      LFScriptNode *authored);
  // Writes node `node`'s transform and colour, at once: a script that runs
  // after this one this frame, or reads it, sees the value. Played, not
  // authored: Reset puts it back. On the script's own node, the node its
  // `update` returns wins. Returns 0, or -1 for no such node.
  int32_t (*set_node)(void *context, int32_t node, const LFScriptNode *value);
  // The parent of `node`, or -1 for a root node or no such node.
  int32_t (*parent)(void *context, int32_t node);
  // Up to `capacity` of `node`'s direct children, in scene order, into `out`
  // (which may be NULL to count them). Returns how many it has.
  uint32_t (*children)(void *context, int32_t node, int32_t *out,
                       uint32_t capacity);
  // `node`'s world matrix, column-major, into `out`, with this frame's
  // writes so far. Returns 0, or -1 for no such node.
  int32_t (*world_matrix)(void *context, int32_t node, float out[16]);
} LFScriptEngine;

typedef struct LFScriptLibrary {
  // LF_SCRIPT_ABI, as the library was built.
  uint32_t abi;
  uint32_t count;
  // The name of script `index`, < count. Lives as long as the library.
  const char *(*name)(uint32_t index);
  // Script `index`'s settings, as a JSON array the editor draws controls
  // from, in declaration order. Each is an object with `name`, `kind`
  // (number, bool, vector, color, text, choice or node), `default` (as a
  // binding writes it), `label`, `integer`, `components`, and optionally
  // `min`, `max`, `logarithmic`, `options` and `help`. Lives as long as
  // the library.
  const char *(*fields)(uint32_t index);
  // An instance of script `index` configured by `parameters` (`name = value;
  // …`, one per field; names it has no field for are ignored), or NULL with a
  // message in `error` (NUL-terminated, at most `capacity` bytes).
  void *(*create)(uint32_t index, const char *parameters, char *error,
                  size_t capacity);
  // One frame of the script on node `id`. `node` is read and written;
  // `authored` is the node as the scene was made, for a script that moves
  // it about a fixed point. `engine` is valid for this call only.
  void (*update)(void *instance, int32_t id, LFScriptNode *node,
                 const LFScriptNode *authored, double time, double delta,
                 const LFScriptEngine *engine);
  void (*destroy)(void *instance);
} LFScriptLibrary;

typedef const LFScriptLibrary *(*LFScriptEntry)(void);

#define LF_SCRIPT_ENTRY "lava_forge_scripts"

#endif
