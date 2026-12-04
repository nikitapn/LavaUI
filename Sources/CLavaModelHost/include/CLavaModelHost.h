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

/// Starts a child process in `directory` (inside the workspace; the root
/// when empty) with `environment` applied over the inherited one, or over
/// none with `flags` bit 0: NUL-separated `NAME=value` to set, `NAME` to
/// remove. `argv[0]` is found on the resulting PATH. Returns a handle >= 0,
/// or a negative errno (EINVAL, EPERM, ENOENT, ENOTDIR, EAGAIN past the
/// process limit).
LAVA_MODEL_IMPORT("process_start_ex")
int32_t lava_model_process_start_ex(const void *_Nullable argv, uint32_t argv_length,
                                    const void *_Nullable directory, uint32_t directory_length,
                                    const void *_Nullable environment, uint32_t environment_length,
                                    uint32_t flags);

/// The environment processes inherit on the model's machine, as
/// NUL-separated `NAME=value`, sorted, written to `out` if it fits in
/// `capacity`; returns the byte length needed.
LAVA_MODEL_IMPORT("environment")
int32_t lava_model_environment(void *_Nullable out, uint32_t capacity);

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

// Workspace files, on the machine the model runs on (the remote host for a
// remote workspace). A path is absolute or relative to the workspace root,
// and must resolve inside it, links followed. Each call returns a request
// id >= 0, or -1 when refused at once (a bad path argument, too many in
// flight); the answer is a `lava_event` with that id as `handle` and
// `value` 0 or a negative errno (EPERM outside the workspace, EFBIG over
// 16 MiB). Not the editor's buffers: unsaved edits are not in these files.

/// Answered by event 8 (`fileRead`) carrying the file's bytes.
LAVA_MODEL_IMPORT("file_read")
int32_t lava_model_file_read(const void *_Nullable path, uint32_t path_length);

/// Replaces the file whole, atomically; its folder must exist. Answered by
/// event 9 (`fileWritten`).
LAVA_MODEL_IMPORT("file_write")
int32_t lava_model_file_write(const void *_Nullable path, uint32_t path_length,
                              const void *_Nullable bytes, uint32_t length);

/// A folder's entries, sorted and NUL-separated, a folder's name ending in
/// "/". Answered by event 10 (`fileListed`).
LAVA_MODEL_IMPORT("file_list")
int32_t lava_model_file_list(const void *_Nullable path, uint32_t path_length);

/// Kind, size, modification time and identity, links followed: a
/// LavaExtensionProtocol `FileStatus`, 25 bytes. Answered by event 12
/// (`fileStatus`).
LAVA_MODEL_IMPORT("file_stat")
int32_t lava_model_file_stat(const void *_Nullable path, uint32_t path_length);

/// At most `length` bytes (16 MiB at most) from `offset`, fewer at the end of
/// the file, of a file of any size. With an `expected` status (25 bytes, or
/// none), fails with ESTALE (116) when the file no longer has it. Answered by
/// event 8 (`fileRead`).
LAVA_MODEL_IMPORT("file_read_range")
int32_t lava_model_file_read_range(const void *_Nullable path, uint32_t path_length,
                                   uint64_t offset, uint32_t length,
                                   const void *_Nullable expected, uint32_t expected_length);

/// A folder's entries with their status: a LavaExtensionProtocol
/// `FileListEntry` listing. Answered by event 10 (`fileListed`).
LAVA_MODEL_IMPORT("file_list_status")
int32_t lava_model_file_list_status(const void *_Nullable path, uint32_t path_length);

// File watches: changes to files and folders inside the workspace, on the
// model's machine, in batches.

/// Watches `paths` (NUL-separated: folders, files, or files not made yet
/// whose folder exists). A folder is watched one level deep, or every level
/// with `flags` bit 0; `globs` (NUL-separated, may be empty) filter the
/// names reported in watched folders. Changes are coalesced for
/// `latency_ms` after the first one and arrive as event 13
/// (`fileChanged`), `handle` the watch, the bytes a LavaExtensionProtocol
/// `FileChange` batch. Returns the watch's handle, or a negative errno.
LAVA_MODEL_IMPORT("watch_start")
int32_t lava_model_watch_start(const void *_Nullable paths, uint32_t paths_length, uint32_t flags,
                               const void *_Nullable globs, uint32_t globs_length, uint32_t latency_ms);

/// Stops a watch; changes not yet delivered are dropped.
LAVA_MODEL_IMPORT("watch_stop")
void lava_model_watch_stop(int32_t handle);

// Editor actions: done by the editor showing the model's view, after the
// call returns. 0 = sent, -1 = refused (outside the workspace, not a file,
// too many too fast, or no editor to ask).

/// Opens the file in a tab, at `line` and `column` (one-based; 0 keeps the
/// tab's caret).
LAVA_MODEL_IMPORT("open_file")
int32_t lava_model_open_file(const void *_Nullable path, uint32_t path_length, uint32_t line, uint32_t column);

/// Configures the language server `name` for this workspace: `overlay` is
/// JSON — `arguments` appended to its command, `initializationOptions` and
/// `settings` merged over its own — or empty to remove this extension's.
/// The editor applies it if the manifest's `configuresServers` names the
/// server, and says in the Extension Log either way.
LAVA_MODEL_IMPORT("configure_server")
int32_t lava_model_configure_server(const void *_Nullable name, uint32_t name_length,
                                    const void *_Nullable overlay, uint32_t overlay_length);

/// Writes setting `key` of this extension to a settings file — `file` 0 the
/// folder's, 1 the user's — as `value` (JSON), or removes it when `value` is
/// empty. The editor checks it against the manifest's `settings`, and the
/// new value comes back as a `settings` invocation. 0 = sent, -1 = refused.
LAVA_MODEL_IMPORT("settings_set")
int32_t lava_model_settings_set(const void *_Nullable key, uint32_t key_length,
                                const void *_Nullable value, uint32_t value_length, uint32_t file);

/// Asks the user something through the editor's palette: `request` is a
/// LavaExtensionProtocol `PromptRequest`, at most 8 MiB. The answer comes as
/// an `invoke` event with `EditorInvocation.promptAnswer` of the same id.
/// 0 = sent, -1 = refused at once (too many too fast).
LAVA_MODEL_IMPORT("prompt")
int32_t lava_model_prompt(const void *_Nullable request, uint32_t length);

/// A line for the editor's notice bar, at most 1000 bytes of UTF-8.
LAVA_MODEL_IMPORT("show_notice")
int32_t lava_model_show_notice(const void *_Nullable text, uint32_t length);

// Commands (ADR 004, "Commands on a model"): the editor asks with an
// `invoke` event (11) — `handle` the invocation id, the bytes a
// LavaExtensionProtocol `EditorInvocation` — and the model answers once,
// whenever it is done, with an `InvocationResult`. 0 = taken, -1 = unknown
// id (answered already, or never asked) or over 20 MiB.
LAVA_MODEL_IMPORT("invocation_reply")
int32_t lava_model_invocation_reply(int32_t id, const void *_Nullable bytes, uint32_t length);

#pragma clang assume_nonnull end
