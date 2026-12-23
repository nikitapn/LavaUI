/* stvm -- register virtual machine for the ST bytecode.
 *
 * Freestanding-friendly C99: no malloc, no stdio in the core interpreter, no
 * global mutable state. The embedder supplies all memory, which is what makes
 * this droppable onto a Cortex-M3 (see vm/README section in the top-level
 * README for the memory budget).
 */

#ifndef STVM_H
#define STVM_H

#include <stddef.h>
#include <stdint.h>

#include "stvm/bytecode.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef union {
  int32_t  i;
  uint32_t u;
  float    f;
} stvm_word_t;

typedef enum {
  STVM_OK = 0,
  STVM_HALTED,
  STVM_ERR_BAD_MAGIC,
  STVM_ERR_BAD_VERSION,
  STVM_ERR_TRUNCATED,
  STVM_ERR_BAD_OPCODE,
  STVM_ERR_STACK_OVERFLOW,
  STVM_ERR_STACK_UNDERFLOW,
  STVM_ERR_CALL_DEPTH,
  STVM_ERR_BAD_FUNC,
  STVM_ERR_BAD_SLOT,
  STVM_ERR_BAD_GLOBAL,
  STVM_ERR_PC_OUT_OF_RANGE,
  STVM_ERR_DIV_BY_ZERO,
  STVM_ERR_STEP_LIMIT
} stvm_status_t;

const char *stvm_status_str(stvm_status_t s);

/* A module parsed in place -- the byte image is borrowed, never copied, so it
 * can stay in flash. */
typedef struct {
  const stvm_header_t     *header;
  const stvm_func_entry_t *funcs;
  const stvm_tag_t        *tags;
  const uint8_t           *code;
  const uint32_t          *global_init;
  const char              *strings;
} stvm_module_t;

/* The OPC UA node path a tag subscribes to. */
const char *stvm_tag_value_path(const stvm_module_t *m, uint16_t tag);
const char *stvm_tag_quality_path(const stvm_module_t *m, uint16_t tag);

/* Finds an external tag by its value-node path; -1 if absent. This is the
 * comms stack's entry point: subscribe using the path, then write both words
 * through stvm_tag_write(). */
int stvm_tag_find(const stvm_module_t *m, const char *value_path);

stvm_status_t stvm_module_load(stvm_module_t *m, const void *image, size_t size);

/* Looks a function up by source name (FNV-1a on name_hash). Returns -1 if it
 * is not present. Hot-swap hook: reload a module, re-resolve by name. */
int stvm_module_find(const stvm_module_t *m, const char *name);

typedef struct {
  uint32_t ret_pc;     /* absolute offset into the code blob */
  uint16_t ret_func;
  uint16_t locals_base;
  uint8_t  returns_value;
  uint8_t  ret_reg;    /* where the caller wants the result */
} stvm_frame_t;

/* Host call. Return non-zero to abort execution. `sp` points just past the top
 * of the operand stack; adjust *stack_used to push/pop. */
typedef int (*stvm_syscall_fn)(void *user, uint8_t num, stvm_word_t *stack,
                               uint16_t *stack_used);

typedef struct {
  const stvm_module_t *mod;

  stvm_word_t  *stack;      /* operand stack       */
  uint16_t      stack_cap;
  uint16_t      sp;         /* number of live entries */

  stvm_word_t  *locals;     /* frame-local slots   */
  uint16_t      locals_cap;
  uint16_t      locals_top;

  stvm_frame_t *frames;
  uint16_t      frames_cap;
  uint16_t      fp;         /* number of live frames */

  stvm_word_t  *globals;
  uint16_t      globals_cap;

  uint32_t      pc;         /* absolute offset into the code blob */
  uint16_t      cur_func;

  /* Value from the most recent RET_V, read by stvm_call. */
  stvm_word_t   last_result;

  stvm_syscall_fn syscall;
  void           *user;

  /* Set non-zero to bound execution (0 = unbounded). Guards against a bad
   * bytecode image live-locking a controller. */
  uint64_t      step_limit;
  uint64_t      steps;

  int           trace;      /* non-zero: call trace_fn before each instruction */
  void        (*trace_fn)(void *user, uint32_t pc, uint8_t op, const stvm_word_t *regs,
                          uint16_t nregs);
} stvm_vm_t;

/* Wires up the VM over caller-provided buffers and applies global initialisers.
 * None of the buffers are copied; they must outlive the VM. */
stvm_status_t stvm_init(stvm_vm_t *vm, const stvm_module_t *mod,
                        stvm_word_t *stack, uint16_t stack_cap,
                        stvm_word_t *locals, uint16_t locals_cap,
                        stvm_frame_t *frames, uint16_t frames_cap,
                        stvm_word_t *globals, uint16_t globals_cap);

/* Pushes a frame for `func` (args must already be on the operand stack) and
 * runs until that frame returns. */
stvm_status_t stvm_call(stvm_vm_t *vm, int func, stvm_word_t *result);

/* Runs the module's entry PROGRAM once. */
stvm_status_t stvm_run_entry(stvm_vm_t *vm);

/* Publishes a remote tag's value and StatusCode into the globals the compiled
 * program reads. Call between scans so a scan sees a consistent input image. */
stvm_status_t stvm_tag_write(stvm_vm_t *vm, int tag, stvm_word_t value,
                             uint32_t quality);

#ifdef __cplusplus
}
#endif

#endif /* STVM_H */
