# In-game UI for Forge

**Decision.** Build the HUD, menus and player tools in Swift with LavaUI.
Embed them in the standalone C++ client. Render through Canvas on Forge's
Vulkan device. The C++ simulation owns gameplay and the dedicated server
has no dependency on Swift, LavaUI, Canvas or a window system.

**First playable test.** Aim at a crate, open the build catalog, type in
the search field, select a part and return to walking. The camera must
stay still while typing. The click that closes the catalog must never
place the part. The next deliberate click requests placement once. Repeat
with a remote server that rejects placement and show the reason.

This is the UI companion to the [C++ runtime rewrite](forge-cpp-rewrite.md).
The module names and interfaces below are proposed. The existing editor
is the reference for behaviour and appearance.

## Hosts and surfaces

| Context | UI owner | How it reaches the screen |
|---|---|---|
| Editor | Swift `LavaForgeApp` | Keep the app's overlays above the engine viewport and its existing [local RPC](../idl/forge.npidl). |
| Standalone game, including solo play | Swift `ForgeGameUI` hosted inside the C++ client | A transparent Canvas surface composited over the final game view. |
| Cockpit display or machine touchscreen | C++ client owns the material and surface. A complex display can host a LavaUI view. | Sample a cached Canvas texture on the physical screen in the scene. |
| Dedicated server | C++ simulation | Maintain device state, panel definitions and permissions. No UI trees or draw surfaces. |

Keep one owner per overlay. When the editor supplies the catalog or
reticle, disable its embedded counterpart. Keep the baked-scene
`ScenePlayer` output free of game overlays by default. An in-world
monitor remains visible to any camera that sees the mesh.

```text
                  Standalone client process
         ┌───────────────────────────────────────────┐
input ──►│ C++ input router ──────────────► gameplay │
         │       │                              │    │
         │       ▼                              ▼    │
         │ Swift ForgeGameUI ◄── presentation state  │
         │       │       └──────► action queue ──────┼─► local or remote authority
         │       ▼                                   │
         │ LavaUI draw lists ──► Canvas ──► Vulkan    │
         └───────────────────────────────────────────┘
```

## What to reuse

Extract shared views and their presentation models into a SwiftPM target.
Give the editor and game separate adapters. Keep `ForgeSession`, NPRPC,
file access and simulation handles out of the shared views. Build the
embedded adapter as a Swift library with a small C header consumed by
Meson. Link a compatible Canvas implementation once in the client and
package the Swift runtime, fonts and assets with it. Test the standalone
install without a development checkout or compositor.

| Existing code | Migration |
|---|---|
| [ForgeView](../Sources/LavaForgeApp/ForgeView.swift) | Extract the centre reticle, interaction hints and ship readouts. Keep editor gizmos and authoring controls in the app. |
| [BuildCatalogOverlay](../Sources/LavaForgeApp/BuildCatalogOverlay.swift) | Reuse search, keyboard navigation, scroll position and selection. Supply catalog entries and thumbnails by stable asset ID. |
| [LaptopOverlay](../Sources/LavaForgeApp/LaptopOverlay.swift) | Preserve unsaved source, focus and selection while telemetry changes. Separate source editing from permission to deploy to a PLC. |
| [HMIBuilderOverlay](../Sources/LavaForgeApp/HMIBuilderOverlay.swift) | Reuse layout editing. Send a versioned proposal for an authorised panel. |
| [HMIController](../Sources/LavaForgeEngine/HMIController.swift) | Split the current combination of drawing, hit testing and machine actions. Keep drawing and hover local. Move action resolution and published signals into the simulation. |

Inventory, crafting, chat and settings can use the same surface. Keep
search strings, drafts, tab selection and scroll offsets in Swift. Store
inventory quantities, build permissions and machine values in the world.

## The in-process contract

Use one opaque UI instance per client and one retained tree per mounted
surface. The client main thread owns Swift calls, input dispatch and
resource registration. Network and simulation workers publish immutable
values to the client. They never enter a Swift view or wait for it.

The following is a sketch of the proposed C ABI. No game RPC is needed
to draw a frame.

```c
GameUI *game_ui_create(const GameUIHostV1 *host);
void game_ui_update(GameUI *, const GameUIUpdate *update);
GameUIRoute game_ui_input(GameUI *, const GameUIEvent *event);
GameUIFrameResult game_ui_render(GameUI *, const GameUISurface *target);
void game_ui_destroy(GameUI *);
```

- **Create.** Check ABI version, structure sizes and supported draw data.
  The host supplies resource, frame storage, wake and action callbacks
  plus a context valid until destruction. Use fixed-width fields, explicit
  counts and UTF-8 spans. No Swift objects or C++ containers cross the ABI.
- **Update.** Send the session generation, committed tick, aim state,
  target ID and generation, ship readouts and relevant revisions. Local
  prediction may drive the reticle. Deliver large collections on change,
  with a baseline on open and a refresh on revision gaps. Copy any borrowed
  data needed after return. Coalesce telemetry while preserving ordered
  command results. Ignore stale sessions and target generations.
- **Input.** Route each event once. Return the next capture mode and
  cursor request synchronously. Handlers may enqueue typed actions but
  cannot re-enter the simulation or block on a reply.
- **Render.** Supply surface generation, logical size, pixel size, scale
  and monotonic time. Report unchanged, submitted, retry or failure.
  Reuse the last complete texture on retry and retain invalidation.
- **Destroy.** Stop dispatch, cancel capture and subscriptions, invalidate
  outstanding callbacks and release the trees. The renderer retires GPU
  resources after their last use. Ignore late completions from old sessions.

The action callback copies the payload into a bounded client queue and
reports acceptance or a visible failure. Local actions such as opening a
menu finish immediately. World requests carry a request ID, target and
expected revision. The C++ client routes them through the same validation
in solo and [multiplayer](forge-multiplayer.md). Mark pending actions in
the UI and reconcile accepted, rejected or disconnected outcomes. A
queue acknowledgement alone cannot change an inventory or open a gate.

## Input and focus

The C++ router owns pointer lock and dispatches by mode **before** calling
Swift. [EmbeddedWindow.handle](../Sources/LavaUI/EmbeddedWindow.swift)
returns no consumption flag. A redraw is also a poor indication of whether
a click was handled.

| Mode | Pointer and keyboard |
|---|---|
| Walking or piloting | Relative motion steers the view. The passive HUD ignores hits. Gameplay bindings can open a menu or enter panel interaction. |
| Catalog, inventory or laptop | Release pointer lock, consume the modal's events including clicks on empty space, and suspend movement and use bindings. |
| Text entry | Route text, editing keys, repeat and clipboard commands to the focused field. Keep text input separate from physical key bindings. |
| Physical panel | Map the screen hit to panel coordinates. Capture the active pointer until release or cancel. Right-click or Escape returns to walking. |

Route a release to the owner of its press. On a mode change, cancel
incompatible gestures and send neutral held controls to gameplay. Suppress
still-held bindings until release. Escape dismisses the innermost popup
first. Restore pointer lock only while focused and discard the recapture
delta. Focus loss, panel destruction and disconnect cancel drags without
firing a button. Add explicit cancellation where the current embedded
focus event only clears keyboard focus. Menus never pause a remote world.

Convert physical pixels to logical coordinates once, accounting for
viewport origin and display scale. Use the inverse of the drawing transform
for hits. Mount and lay out a new surface before dispatching its first
click. Handle committed Unicode text through `EmbeddedInput.text`. Add
composition and selection events for IME preedit before claiming full
text editing support.

## From a Swift view to a GPU texture

1. Open [Editor.openClient](../Sources/LavaUI/Native/Editor.swift) for
   layout and shaping without a second window or GPU. Mount an
   [EmbeddedWindow](../Sources/LavaUI/EmbeddedWindow.swift) with a distinct
   [WindowScope](../Sources/LavaUI/WindowScope.swift) per surface. Keep it
   alive across frames. In its flattened mode the producer handles wheel
   offsets, hover and press tints. Avoid applying them again in Canvas.
2. Implement [GPUResourceHost](../Sources/LavaUI/ResourceHost.swift) for
   Forge's borrowed Canvas device. Match face, size, raster flags and image
   identity between layout and replay. Extend the current font registration
   and image APIs where needed. Map IDs explicitly, including the default
   face. A Forge material slot and a Canvas image ID have separate owners.
3. For the first reticle and text test, use the existing commands and
   glyphs returned by `EmbeddedWindow.frame`. Its [capture path](../Sources/LavaUI/EmbeddedDrawFrame.swift)
   omits mesh vertices and gradients. Before enabling icons and richer
   controls, add a retained-window emission path into a host-provided
   [FrameSink](../Sources/LavaUI/FrameSink.swift). Supply commands, glyphs,
   2D mesh vertices and gradients. Reject unsupported spatial draws and
   use a rendered thumbnail for 3D previews.
4. Match [Canvas layouts](../canvas/src/render/draw_command.hpp) and
   validate counts and ranges. Preserve the written prefix on growth.
   Commit only complete frames. Keep buffer storage alive through replay
   and defer reuse of any GPU-visible allocation until its fence signals.
5. Reuse [canvas_bridge.cpp](../Sources/CLavaForgeRender/canvas_bridge.cpp)
   to draw into a sampled surface on Forge's device, allocator and queue
   mutex. Order writes before sampling and finish prior readers before
   overwriting. Never round-trip the rendered pixels through the CPU.
6. Add a full-screen HUD composite to [frame.cpp](../Sources/CLavaForgeRender/frame.cpp)
   after bloom, tone mapping and world overlays, before export or present.
   Follow the [Canvas colour contract](colour-and-blending.md) for
   premultiplied sRGB bytes on UNORM targets. Check both direct and copy
   export paths. Physical panels use the existing unlit scene material.

Coalesce resize requests. The current bridge waits for the device on
resize and destruction, so avoid allocating surfaces every frame. On a
device switch invalidate all slots, recreate the resource mapping and
redraw before sampling. Preserve open menus, drafts and focus where valid.

## When to redraw

Service [FrameScheduler](../Sources/LavaUI/State.swift) and
[AnimationDriver](../Sources/LavaUI/Animation.swift) once per host iteration.
Merge the earliest UI wake with the client wait deadline. Use
`requestRedraw(in:)` for a timed visual change and invalidate the affected
scope. A wake alone can leave a clean surface unchanged. Include caret
blinks and animation deadlines even with a stationary camera.

Repaint on first use, changed visible values, input invalidation, due
animation, resize, scale or resource changes. Otherwise sample the cached
texture. A new simulation tick alone should cause no UI work. Compare the
displayed value before invalidating a rounded speed or altitude label.

Start machine telemetry at the existing 10 Hz and redraw interaction
feedback immediately. Give visible cockpit instruments independent rates.
Suspend hidden panel drawing and bound cached surfaces by bytes. Refresh
from the latest revision on return. Keep machine simulation running.

## Example of a physical panel press

Keep the existing 512 × 384 layout coordinates for machine panels even if
the texture resolution changes. A player points at a gate control. The
client draws the pressed state and sends the panel reference, layout
revision, hit coordinates and request ID. The server checks reach, line
of sight, power and permission, then hit-tests its canonical layout and
resolves the action. A stale layout gets a rejection and refresh. The
committed gate position reaches all observers. Cursors and hover stay
local. No surface, widget callback or client-supplied gate command is
needed on the server.

## Delivery and verification

| Stage | Acceptance test |
|---|---|
| 1. Embedded HUD | Render text and a reticle over a moving scene. Inspect pixels at 1× and 2× scale on light and dark backgrounds. After settling, camera motion alone causes zero new HUD submissions. |
| 2. Interactive catalog | Run the opening test with thumbnails, keyboard repeat, wheel scrolling, resizing and focus loss mid-click. Check a mesh icon and gradient alongside text. |
| 3. Laptop and chat | Type while telemetry changes. Verify caret blink, selection, clipboard, Unicode, no gameplay key leakage and preserved drafts after a device switch. |
| 4. Physical panels | Two players press a control during a layout change. Reject stale input, apply a retried valid request once and show consistent results. Hide the panel and check zero redraws while the PLC keeps scanning. |
| 5. Packaging | Launch the game and editor separately. Check for duplicate overlays. Run the dedicated server without Swift or UI assets. |

Extend [EmbeddedWindowTests](../Tests/LavaUITests/EmbeddedWindowTests.swift)
for focus and input, and [CanvasBridgeTests](../Tests/LavaForgeRenderTests/CanvasBridgeTests.swift)
for replay and device lifetime. Verify actual GPU execution on a machine
with a render node. The existing bridge test can return early without one.
In release builds compare UI disabled, idle HUD, scrolling catalog and
multiple visible panels. Record body, layout and emit counts, submitted
bytes, surface memory, GPU time and p95 input-to-visible latency.
