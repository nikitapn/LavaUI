#include <stdint.h>

#pragma clang assume_nonnull begin

// What the host gives a guest: processes, timers, a log. Every call returns
// at once; what happens later comes back through `lava_event`.
#define LAVA_IMPORT(name) __attribute__((import_module("lava_async_v1"), import_name(name)))

LAVA_IMPORT("log") void lava_log(const void *_Nullable bytes, uint32_t length);
/// argv as NUL-separated UTF-8. A handle, or -1.
LAVA_IMPORT("process_start") int32_t lava_process_start(const void *_Nullable argv, uint32_t length);
/// Queued on the host: 0, room left; 1, queued but past the limit — wait for
/// a `writable` event; -1, the process is gone.
LAVA_IMPORT("process_write") int32_t lava_process_write(int32_t handle, const void *_Nullable bytes, uint32_t length);
LAVA_IMPORT("process_close_input") void lava_process_close_input(int32_t handle);
/// A `timer` event after `delay_ns`, carrying the id returned.
LAVA_IMPORT("timer_start") int32_t lava_timer_start(uint64_t delay_ns);
LAVA_IMPORT("finish") void lava_finish(int32_t status);

#pragma clang assume_nonnull end
