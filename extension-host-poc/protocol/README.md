# Supervisor protocol

The native worker reads a four-byte unsigned big-endian length followed by a
UTF-8 JSON-RPC 2.0 request on stdin. Replies use the same framing on stdout.
Only structured replies go on stdout. The worker writes diagnostics to
stderr. A frame is limited to 1 MiB with at most 64 JSON nesting levels.

A request has a string `id`, a `method`, and an object `params`. A reply echoes
the ID and carries a `result` object with `status`, `elapsed_ns`, and method
fields. The Python supervisor additionally reports `host_generation`.

| Method | Parameters | Success result fields |
|---|---|---|
| `load` | `extension`, `manifest`, optional `grants` | `generation`, `cache_hit`, `compile_ns`, `instantiate_ns` |
| `invoke` | `extension`, `request`, optional `document` | `generation`, `guest_status`, `value`, `logs` |
| `unload` | `extension` | |
| `list` | empty | `value` containing extension IDs, generations, and readiness |
| `ping`, `shutdown` | empty | |

Status values are `ok`, `guest_error`, `validation_error`, `denied`, `trap`,
`timeout`, `resource_limit`, `host_error`, and supervisor-generated
`worker_died`. Failures may include a bounded `diagnostic`. A guest trap,
deadline, or fuel exhaustion discards the affected instance. A later call may
start it with a new generation. After three failures in 60 seconds, the host
refuses to restart that ID until the failure window expires or it is unloaded.

The prototype handles one request at a time. Concurrent Python callers queue
at the supervisor. A read/write deadline or broken stream kills the worker,
fails the in-flight request, and restores loaded manifests on the next
request. Guest state is lost when the worker dies. The supervisor never
replays the failed invocation. Manifest paths and grants are supplied by the
trusted parent process.

Tests can explicitly enable `--test-controls` for a deliberate process abort
and a fixture with a blocking native callback.
