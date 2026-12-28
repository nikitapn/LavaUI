# Developing on a Mac from LavaEditor on Linux

**Feasibility assessment, 2 December 2026.** A Linux LavaEditor should be able to open a checkout on an Apple Silicon Mac, show diagnostics for an unsaved edit, and run that checkout’s tests with the Mac’s toolchain. The existing remote-workspace boundary already puts the editor and its tools on the right machines. The estimate is **3–7 working days for a manually started demo, or 2–4 engineer-weeks total for a daily-use host**. These are planning estimates for one developer familiar with the repository and with a Mac available from day one. The assessment is based on source inspection. A cross-machine run is still outstanding.

**Status, 28 December 2026.** `lava-editor-host` builds and runs on macOS (Apple Silicon, Xcode’s Swift 6.4), and the suites of everything it is made of pass there: files, search, Git, folder watching, terminals, language servers (including a real `sourcekit-lsp`), WASM models, and the host itself over mutual-TLS QUIC on one machine. Not done: a Linux editor connecting to it, installation over SSH, and a relocatable binary.

```bash
brew install boost cmake ninja pkgconf openssl@3 libarchive libgit2 ripgrep
# nprpc beside this checkout, with its macOS port, QUIC on: see its docs/BUILD.md
NPIDL=../nprpc/.build/npidl/npidl scripts/gen_stubs.sh
export NPRPC_BUILD_DIR=.build       # nprpc's build folder
swift build --product lava-editor-host
swift test
```

On macOS the package holds the host, LavaUI with the apps built there ([Getting started](getting-started.md#lavaui-on-a-mac)), what those depend on and their tests; `LAVA_ALL_TARGETS=1` brings the rest back. What differs there is in [LavaSystem](../Sources/LavaSystem/Platform.swift) (arguments and paths that Foundation would alter), [LavaFolderEvents](../Sources/LavaFolderEvents/FolderEvents.swift) (FSEvents for inotify) and [PtySession](../Sources/LavaTermCore/PtySession.swift) (`posix_spawn` for `fork`). The sections below are the assessment as written before the port.

## What runs where

```text
Linux                                            macOS
LavaEditor                                       lava-editor-host
  unsaved buffers, undo, input                     checkout, git, file watching
  view.wasm, Yoga, font services                   model.wasm in a WasmKit store
  rendering and presentation                       SourceKit-LSP, shell, swift test
                       SSH for setup and trust
                  <==== NPRPC over mutual-TLS QUIC ====>
```

A click on Run in the Swift Test Runner illustrates the split. The Linux view sends the test identifier. The Mac model launches the test beside the checkout and streams progress back. The same guest module can run on either architecture. The native host executable and its libraries must be built for the Mac. Vulkan, wlroots and a macOS LavaUI window are outside this port. Local shared memory is relevant when two processes on the **same Mac** need NPRPC. The first remote demo can run its model inside the host and use QUIC across machines. [Remote workspace design](lavaeditor-remote.md) · [View and model placement](adr/adr-004-extension-view-model.md) · [Host target dependencies](../Package.swift)

## Work and acceptance criteria

| Cumulative estimate | Deliverable | Acceptance check |
| --- | --- | --- |
| 1–3 working days | Prove the Darwin NPRPC build and transport | A Linux client invokes a generated Swift servant on the Mac over authenticated QUIC and receives a streamed reply. |
| 3–7 working days | Manually installed workspace host | Open a Mac Swift package in Linux LavaEditor, edit and save a file, and run a test through the existing WASM Test Runner. |
| 2–4 engineer-weeks | Daily development on one Apple Silicon Mac | Bootstrap over SSH, get diagnostics for an unsaved edit, observe an external file change, resize a terminal, cancel a child process, and reconnect to a running model. |

**Start with the transport.** NPRPC’s Swift manifest declares macOS 13 and links a native C++ library. The pinned WasmKit manifest declares macOS 15, making Apple Silicon on macOS 15 or newer a practical first target. NPRPC’s current CMake build always includes SHM sources, and the TCP option adds epoll and io_uring sources. Check which sources and dependencies a QUIC host actually needs, build that combination on Darwin, and exercise certificate authentication in both directions. A Swift manifest accepting the platform proves only the first step. The SSH-tunnel TCP fallback described in the remote design is still a proposal. [NPRPC Swift manifest](../third-party/nprpc/nprpc_swift/Package.swift) · [Native build options](../third-party/nprpc/CMakeLists.txt) · [WasmKit 0.5.0 manifest](https://github.com/swiftwasm/WasmKit/blob/0.5.0/Package.swift)

**Port the services a developer touches.** The headless host already builds independently of the renderer, but its dependency graph includes file, search, Git, terminal and language-server services. Several files import Glibc or qualify POSIX calls with it. Folder watching uses inotify and needs a Darwin implementation with the same changed-folder behavior. Verify PTY allocation, resize, signals and process cancellation on the Mac. Also exercise tool discovery through an SSH-launched host: a successful file save says little about which Xcode toolchain SourceKit-LSP or a test process actually uses. [File services](../Sources/LavaEditorRemote/HostFiles.swift) · [Folder watcher](../Sources/LavaExplorerCore/FolderWatcher.swift) · [Process services](../Sources/LavaEditorRemote/HostProcesses.swift) · [Model runtime](../Sources/LavaModelRuntime/ModelGuest.swift)

**Automate installation after the manual demo.** The SSH bootstrap probes the destination with `uname -sm` and checks it against the local system before uploading a missing binary. A Linux editor therefore needs a way to select and deploy a Darwin arm64 artifact with its required libraries. Host startup and replacement also inspect `/proc/self/exe` and `/proc/<pid>/exe`. Replace those checks with Darwin equivalents and test an upgrade while an older host is running. [SSH bootstrap](../Sources/LavaEditorRemote/SSHBootstrap.swift) · [Host entry point](../Sources/LavaEditorHost/main.swift)

## Local NPRPC shared memory on macOS

*Done in NPRPC’s macOS port, descriptor passing included: rings are files in the user’s cache directory. What follows is the analysis from before it.*

Darwin offers the POSIX primitives used by the ring, including `shm_open` and `mmap`. NPRPC already reads the system page size and has a non-Linux wakeup path using a Boost interprocess condition variable. Three details determine how much of the existing transport works on a Mac.

1. **Object names exceed Darwin’s limit.** NPRPC forms `/nprpc_<uuid>_c2s` from a 36-character UUID. That is 47 characters against Darwin’s 31-character limit. The connection-ready flag also embeds the UUID. Keep the full channel ID in the protocol and derive short, collision-resistant OS names for the rings and handshake objects. Boost creates the ring and NPRPC reopens it with native `shm_open`, so both steps must identify the same object. [Name construction](../third-party/nprpc/include/nprpc/impl/lock_free_ring_buffer.hpp) · [Listener handshake](../third-party/nprpc/src/shm/shared_memory_listener.cpp) · [Darwin name limit](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/sys/posix_shm.h)
2. **Verify wraparound and wakeup together.** The ring reserves a contiguous address range and maps the same payload into it twice. A message crossing the end of the first mapping should arrive intact. Test this between two Mac processes, including a reader asleep before the send. Then kill a peer, reconnect, and check cleanup. Linux has a fast peer watcher and a stale-object reaper that scans `/dev/shm`; Darwin needs its own verification for peer death and cleanup. [Ring mapping and wakeups](../third-party/nprpc/src/shm/lock_free_ring_buffer.cpp) · [Peer detection](../third-party/nprpc/src/shm/shared_memory_channel.cpp) · [Reaper](../third-party/nprpc/src/shm/shared_memory_reaper.cpp)
3. **Descriptor passing has its own completion criterion.** The descriptor side channel currently has stubs outside Linux. An ordinary SHM request/reply can be tested independently. When a local Mac service needs descriptor transfer, add a two-process test that sends a descriptor, uses it in the receiver, and verifies ownership on disconnect. [Descriptor side channel](../third-party/nprpc/src/shm/shm_fd_link.cpp)

A Windows port could reuse the ring layout and RPC contract. Its native mapping backend would use file-mapping objects and mapped views, with Windows handle ownership and lifetime rules. That makes Darwin the smaller first port for local SHM. For the remote-workspace project, the first decision point remains the authenticated Linux-to-Mac RPC: use that measurement to revisit the estimate before taking on bootstrap and the full workspace service set. [Windows named shared memory](https://learn.microsoft.com/en-us/windows/win32/memory/creating-named-shared-memory)
