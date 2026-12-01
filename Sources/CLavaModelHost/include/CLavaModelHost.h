#include <stdint.h>

#pragma clang assume_nonnull begin

// What the workspace host gives a WASM extension model (ADR 004): workspace
// root, non-blocking child processes, timers, a log, and the single
// view<->model message channel. Every call returns at once; what happens
// later arrives through `lava_event`.
#define LAVA_MODEL_IMPORT(name) __attribute__((import_module("lava_model_v1"), import_name(name)))

LAVA_MODEL_IMPORT("log")
void lava_model_log(const void *_Nullable bytes, uint32_t length);

/// The workspace root directory on the host, as UTF-8. Written when it fits
/// in `capacity`; returns the byte length needed, or -1 if none.
LAVA_MODEL_IMPORT("workspace_root")
int32_t lava_model_workspace_root(void *_Nullable out, uint32_t capacity);

/// Starts a child process in the workspace root. `argv` is NUL-separated UTF-8.
/// Returns a handle >= 0, or -1 on error.
LAVA_MODEL_IMPORT("process_start")
int32_t lava_model_process_start(const void *_Nullable argv, uint32_t length);

/// Queues stdin bytes on the host: 0 = room left, 1 = queued past limit
/// (wait for a `writable` event), -1 = process gone.
LAVA_MODEL_IMPORT("process_write")
int32_t lava_model_process_write(int32_t handle, const void *_Nullable bytes, uint32_t length);

LAVA_MODEL_IMPORT("process_close_input")
void lava_model_process_close_input(int32_t handle);

/// Terminates a running child process started by this model.
LAVA_MODEL_IMPORT("process_stop")
void lava_model_process_stop(int32_t handle);

/// Schedules a `timer` event after `delay_ns`, returning its timer id.
LAVA_MODEL_IMPORT("timer_start")
int32_t lava_model_timer_start(uint64_t delay_ns);

/// Sends one whole message to the paired view over the extension channel.
/// Returns 0 = delivered/queued, 1 = queue full, -1 = channel unavailable.
LAVA_MODEL_IMPORT("channel_send")
int32_t lava_model_channel_send(const void *_Nullable bytes, uint32_t length);

/// Optional exit notification (used by standalone test models).
LAVA_MODEL_IMPORT("finish")
void lava_model_finish(int32_t status);

#pragma clang assume_nonnull end
