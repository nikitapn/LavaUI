# Extension guest ABI v1

The module is core WebAssembly with one unshared wasm32 memory, at most one
table, and synchronous calls. Numeric arguments in `policy.json` use `i` for i32
and `I` for i64. The host checks import and export kinds and signatures before
instantiation. It accepts the optional WASI reactor `_initialize()`, calls it
once after instantiation, and then calls `extension_init()`. Both phases have
execution budgets, including the module's own start section.

The host calls `extension_alloc(i32 length) -> i32 address`, copies compact
UTF-8 JSON request bytes into the resulting range, and calls
`extension_run(i32 address, i32 length) -> i32 status`. It calls
`extension_free(i32 address, i32 length)` after a normal return. A trap during
allocation, execution or free discards the store and any buffered result.

The guest calls the `host_v1` imports with two i32 arguments and receives an
i32 result.

| Import | Arguments | Return |
|---|---|---|
| `log` | UTF-8 address and length | 0 on accept, 1 on rejection |
| `emit_result` | UTF-8 JSON address and length | 0 on accept, 1 on rejection |
| `read_document` | Destination address and capacity | Byte count or -1 on failure |

An invocation may emit one JSON result during `extension_run`. The host copies
the bytes immediately, validates JSON, and returns the value only if run and
free return successfully and the guest status is zero. A nonzero status
indicates a recoverable guest error. The host reports invalid callback
arguments even if the guest ignores the callback return code. Logging accepts
up to 16 entries per invocation at 1 KiB each. Further log calls return 1.
Each memory access checks the unsigned address and length against the current
memory in widened arithmetic.

Document read requires a manifest request and an explicit supervisor grant.
It returns only the invocation's mock document supplied by the supervisor.
Each host implements the same explicit list of WASI signatures. The Swift
runtime gets empty arguments and environment, host time, and bounded random
bytes. Its retained file, stream and poll imports return `ENOTCAPABLE`.
`proc_exit` ends the guest with a trap. Imports outside the list, including
sockets, are rejected. See [policy.json](policy.json) for limits and
[manifest.schema.json](manifest.schema.json) for the manifest shape.

The Swift guest SDK bridges the C imports to `Extension.run(context:request:)`
with Codable requests and results. The fixture owns the four C exports and
uses the regular WASI SDK with FoundationEssentials.
