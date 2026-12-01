# ADR 003. Swift guests on a core-WASM ABI, without the Component Model

**Status** Accepted for the editor integration. Supersedes the Component
Model direction in [ADR 001](adr-001-runtime.md#component-model-and-a-language-neutral-sdk).

## Context

The [component prototype](../component/README.md) showed that C, Rust, and
Swift guests can implement one versioned WIT world in a single Wasmtime
worker. The Component Model's main benefit is a typed contract that guests
written in different languages share.

[ADR 002](adr-002-wasm-view-layout.md) puts view layout in the guest. The
guest builds LavaUI views, lays them out with Yoga, and captures a draw
frame. LavaUI is Swift, so any extension that draws is a Swift guest by
construction. A Rust or C guest could only implement extensions that never
draw: formatters, document actions, and diagnostics.

The Component Model does not serialize values. Its canonical ABI lowers WIT
types into core wasm arguments and the guest's linear memory. Scalars go as
arguments, and strings and lists are copied once into memory the guest
allocates (`cabi_realloc`). The JSON in this POC comes from two layers of
our own, not from the Component Model:

- The core v1 ABI ([extension-v1.md](../abi/extension-v1.md)) passes
  requests and results as UTF-8 JSON.
- The supervisor and worker exchange length-framed JSON-RPC 2.0
  ([protocol](../protocol/README.md)). The component worker parses that JSON
  and rebuilds it as `wasmtime_component_val_t` values before each call.

Using the Component Model with Swift guests costs more than it gives:

- The working Swift component is Embedded Swift with WIT-generated C
  bindings. LavaUI cannot build as Embedded Swift. It uses existentials
  (`any View`), `Mirror` in state transfer, Observation, and Foundation. A
  LavaUI guest has to be a full WASI Swift build, which would also need the
  preview1 adapter to become a component.
- WasmKit 0.5.0's WIT generator leaves imported functions empty and omits
  the interface version from export names. Its Component Model support
  sits behind a non-default trait.
- The Wasmtime C API has only the dynamic `wasmtime_component_val_t`
  interface. Typed host bindings exist only for Rust hosts.
- Requiring components would tie the editor to Wasmtime. ADR 001 preferred
  WasmKit for the editor's toolchain and distribution.

## Decision

Extensions for LavaEditor are Swift guests built with the regular Swift
WASI SDK as core WebAssembly reactors. Do not adopt the Component Model or
WIT for now.

- **Contract.** One Swift module of boundary types is compiled into both
  the editor's host and the guest SDK. It holds the request, result, and
  callback types and the ABI version. Both sides use the same source, so
  they agree on types without an IDL.
- **ABI.** Keep the shape of the v1 ABI: an allocator export, a run export,
  a free export, and a small set of `host_v1` imports. Each import is
  pointer and length in, status out. The host checks the import and export
  signatures before instantiation, as it does now.
- **Encoding.** Replace JSON with a compact binary encoding of the boundary
  types, versioned with the ABI. Draw frames cross as the embedded draw frame
  format the editor already validates (`EmbeddedDrawFrame`). The guest writes
  the frame into its own memory and the host copies it once before passing
  it to the existing validator. There is no second encoding step.
- **Documents.** The host does not copy the whole document into every call.
  It exposes host imports such as `text(range)`, `line_count()`, and
  `revision()`, and the guest reads what it needs. Edits keep UTF-8 byte
  offsets and the snapshot revision, and the editor applies them as one
  undo step after checking that the revision is still current.
- **Transport.** Drop the JSON-RPC supervisor protocol for the editor. Run
  the runtime in the editor process, or in a worker process reached through
  NPRPC (`idl/editor_extension.npidl`) over shared memory if a process
  boundary is kept. The shared-memory transport also removes the 64 KiB
  payload and 1 MiB frame caps.
- **Limits.** Keep per-store memory and table ceilings, fuel or epoch
  deadlines, an explicit import list, and trap isolation, as both POC hosts
  already do.

## Consequences

- Extensions can be written in Swift only. A formatter or document action
  in Rust or C is not supported.
- The guest SDK and the editor change the boundary types together. A change
  to them is an ABI version change, and the host rejects a guest built
  against another version at load time, as it rejects unknown imports now.
- Calls cost one copy per byte buffer in each direction and a binary decode.
  There is no JSON parse and no intermediate value tree.
- WasmKit stays a candidate for running in the editor process. Its limiter
  SPI and trap classification still need supported APIs (ADR 001).
- A core `.wasm` guest is independent of the CPU architecture. An extension
  that reads the folder can run on a remote workspace host
  (`docs/lavaeditor-remote.md`) as the same file, which native `.so`
  extensions cannot do.
- The component prototype stays in this directory as a record of what was
  measured. It is not built into the editor.

## Alternatives

**Component Model for every extension.** Rejected for now for the reasons
in Context. Revisit it when Swift has a WIT generator that works for full
(non-embedded) Swift guests and WasmKit supports components by default, or
when outside authors need other languages.

**A view tree as data, laid out by the editor.** The guest would return a
description of views, and the native editor would lay them out and draw
them. Guests could then use any language, and the Component Model would be
worth its cost again. It limits what an extension can show to whatever the
data format describes, and every new view needs editor support. ADR 002
chose guest-side LavaUI layout instead.

**Both, side by side.** A WIT world for extensions that do not draw, and
the Swift ABI for those that do. This can be added later without changing
the Swift ABI. Building two contracts now would double the integration work
for no current user.
