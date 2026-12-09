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

#define LF_SCRIPT_ABI 1

// A node as a script sees it. Lengths, not pointers, so it can be copied.
typedef struct LFScriptNode {
  float position[3];
  // Euler angles in radians: Z, then X, then Y.
  float rotation[3];
  float scale[3];
  // sRGB, alpha last.
  float color[4];
} LFScriptNode;

typedef struct LFScriptLibrary {
  // LF_SCRIPT_ABI, as the library was built.
  uint32_t abi;
  uint32_t count;
  // The name of script `index`, < count. Lives as long as the library.
  const char *(*name)(uint32_t index);
  // An instance of script `index` configured by `parameters`, or NULL with a
  // message in `error` (NUL-terminated, at most `capacity` bytes).
  void *(*create)(uint32_t index, const char *parameters, char *error,
                  size_t capacity);
  // One frame. `node` is read and written; `authored` is the node as the
  // scene was made, for a script that moves it about a fixed point.
  void (*update)(void *instance, LFScriptNode *node,
                 const LFScriptNode *authored, double time, double delta);
  void (*destroy)(void *instance);
} LFScriptLibrary;

typedef const LFScriptLibrary *(*LFScriptEntry)(void);

#define LF_SCRIPT_ENTRY "lava_forge_scripts"

#endif
