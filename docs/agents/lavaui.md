# LavaUI framework

Start with [LavaUI](../../Sources/LavaUI), [LavaText](../../Sources/LavaText),
and [LavaMenu](../../Sources/LavaMenu). See the [API guide](../api.md) and
[retained scene tree](../retained-scene-tree.md) for background.

## Frame pipeline

1. **body** — rebuild retained tree when state requires it
2. **layout** — Yoga (`CYoga`)
3. **emit** — walk tree → `DrawList`
4. **present** — engine presents, or client publishes arena + `Present` RPC

Invalidation levels: `.none` / `.redraw` / `.layout` / `.body`. A pure redraw
skips body and layout. `LAVAUI_DEBUG=1` prints per-frame stage timings.

**A wake is not a frame.** The loop parks in `pumpEvents`, and `present` emits
nothing while the window is clean — so `FrameScheduler.requestWake(in:)` on its
own buys an iteration that does no work. That is correct for anything that
dirties the window from its own tick (`AnimationDriver`, the caret blink).
Anything whose *deadline is the event* — a hover delay, a fade a `Canvas`
drives itself, a timed dismiss — wants `FrameScheduler.requestRedraw(in:)`,
which also marks the frame due. The difference is invisible while the pointer
is moving and freezes the instant it stops.

**An `Equatable` view handed an equal value runs no body**, and nothing below
it is reconciled (`CompositeNode.update`). Most `.body` passes rebuild from the
root, so a list row or a tab that is not opted in pays for its whole subtree
on every keystroke anywhere in the window. In LavaExplorer with 80 tabs, that
was most of a 13 ms body pass and 62% of layout (`FileRow`, `TabItem`).
Opting in is a promise: `==` covers every stored input, and everything else
`body` reads is either observed or a global that announces its own changes
(`Theme.current` → `ViewInvalidation.markGlobalsChanged`). A skipped
subtree's own observed changes still land; a coarse pass re-runs whatever it
did not reach (`BodyRecomputable.bodyIsStale`). Nothing is skipped unless the
type conforms.

## Renderer-owned scrolling and hover

The compositor's canvas is not a dumb blitter. A draw list carries **scene
nodes** (`BeginNode` / `EndNode` in `draw_command.hpp`), which are named
subtrees the renderer owns *between* client frames:

| Flag | Meaning |
|---|---|
| `kSceneNodeClip` | scissor children to the node rect — extended downward by bits 16–23 when set (`ScrollView(clipOutsetBottom:)`), the rect itself unchanged |
| `kSceneNodeScrollY` / `ScrollX` | renderer may translate this subtree |
| `kSceneNodeHitTest` | renderer resolves hover/press here |
| `kSceneNodeAbsoluteCoordinates` | commands inside are window-space already |
| `kSceneNodeWheel` | the widget handles the wheel itself; do not scroll its container |

Consequences that surprise people:

- **Scrolling is renderer-side.** The compositor eases `scrollX/scrollY` and
  reports the result back as a `.nodeScroll` input event; the client *adopts*
  the offset for hit-testing and lazy mounting (`ScrollNode.adoptRendererOffset`)
  rather than driving it. A stopped client still scrolls — as far as the
  overscan it last emitted (`ScrollView.paintedSpan`).
- **A clip inside a node moves with it**, like everything else there. One
  that must not — scrolled content cut at a fixed edge — is
  `pushClip(…, fixedToWindow: true)` (`pushClip.param` bit 0). LavaExplorer's
  current tab uses both: it runs down into its card past the strip's clip, and
  its fill stops at the card's edge however far the strip has scrolled.
- **Hover tints are renderer-side** too, which is why a hover costs no round
  trip and why `.nodeHover` must not force a client repaint.
- One wheel detent is `kPixelsPerNotch` (72) in `render_window.cpp`. Both input
  paths normalise a detent to one notch first — GLFW's Wayland backend scales
  the protocol's 15 units by 1/10, the compositor divides by 15 or prefers
  `delta_discrete / 120`.
- A wheel has only a Y axis, so over a container that scrolls **only** in X the
  renderer maps the vertical wheel onto X (`RenderWindow::scrollScene`).

## Gestures and scroll state

- **In-window gestures resolve through the hit chain, not the click walk.**
  `.onDragGesture`, `.onAnyPress`, `.onDrop` and `.onFileDrag` all walk
  `hitTestScrollChain` *outwards* from the press, so a view keeps its own
  handler and still gets dragged, and a container hears presses its rows take
  ([`Sources/LavaUI/DragGesture.swift`](../../Sources/LavaUI/DragGesture.swift)). A press something inside captured — a
  slider — never becomes a gesture. `.onFrame` reports a box's window-space
  rect from layout (store it; do not mutate the tree from there). `.underlay`
  and `.overlayLayer` pin an inert layer to a box's edges; inert means
  `ignoresInput`, which every hit walk skips — without it a layer over a pane
  hides the pane from all four of the lookups above. `AnyView` is for
  recursion (a split tree); a change of underlying type remounts the subtree.
  `.scrollIntoView(when:)` asks the nearest `ScrollView` for a view on the
  edge of its condition turning true, resolved by a layout pass that runs only
  while a request is pending — an edge, so the container can still be scrolled
  away from it. While a drag gesture runs or a scrollbar thumb is held, the
  draw list leaves every hover tint out (`endNode`), so nothing lights up
  under a pointer that is carrying something. `ScrollView(position:)` takes a `ScrollPosition`, a reference the app keeps
  that follows the renderer's offset without an observed write per frame, and
  `scroll(to:)` jumps there after the next layout — against the new content's
  length, and before a lazy list picks its rows. A lazy list whose elements
  are `Identifiable` reconciles a visible cell that still shows the same `id`
  when the data changes, instead of rebuilding it — without that, a field in
  a row lost focus and caret to a fresh copy of itself on every keystroke.
  A `ScrollView` fills its parent by default; one that should be
  as wide as its content until it overflows (a tab strip) needs
  `.flexGrow(0).flexShrink(1)`.

## Layout and hit targets

- **A column stack that states its own width gets `theme.panel` for free.**
  `StackNode.apply` does this so a sidebar looks like a sidebar
  (`case (.column, .point), (.column, .percent)`). Write
  `VStack(width: .pct(100))` in a full-width container and you paint the whole
  window `panel`, burying everything under it. Let columns stretch instead, or
  use `.frame(width:)`, which goes through the modifier and does not trigger it.
- A modifier that paints lands on the content's own node when that node can
  show it (`LeafNode` / `StackNode` / `StyleBoxNode`) and otherwise wraps in a
  `StyleBoxNode`. Order still matters: `.background()` *after* a modifier that
  wraps applies to the wrapper.
- **`.padding()` before `.frame(width:)`, not after.** After means "a box of
  that width, and then padding outside it", which one node cannot be, so a
  wrapper appears — and then the same split as the trap below: the hover fill
  lands on the wrapper at the outer size while a clickable `Text` keeps its
  own automatic `hoverFill` (`Text.init` gives one to anything with an
  `onClick`) at the width of its glyphs. Two rounded rectangles, one inside
  the other, and only the inner one clickable. Padding first is one node.
  `LavaView`'s zoom readout had it both ways round and the pair is worth
  reading side by side.
- **Stating `alignment:` on `.frame` moves the click target and nothing says
  so.** It forces a wrapper (`forceWrapper: alignment != nil`), so the width,
  `background`, `hoverBackground` and `cursor` all land on that wrapper — but
  a `Text(_:onClick:)` keeps its click on the inner leaf, at the glyphs' own
  size. Measured on LavaView's mode buttons: 44×39 to look at and hover, 27×27
  to click, with `hit_test` returning a different node four pixels inside the
  edge. Use `Text(align:)` instead — same `Alignment`, both axes, moves the pen
  inside the existing node and adds none; `.frame(alignment:)` stays right for
  centring something that is not a text. Neither `layout_tree` nor a screenshot
  shows this — only clicking near the edge does.

## Dependency boundaries

- `LavaText` / `LavaMenu` / `*Core` targets have **no** engine dependency.
- `LavaUI` must stay free of NPRPC **unsafeFlags** so it can be a GitHub
  package. Control plane sits in `LavaClient` / `LavaIDL` above the framework.
- **LavaText, LavaMenu, and LavaUI's core files (everything outside
  [`Sources/LavaUI/Native/`](../../Sources/LavaUI/Native)) use no Foundation.** A native build cannot catch a
  slip: Foundation is in the SDK and an import in any file of the module leaks
  its members into the rest. Reach for [`Sources/LavaUI/Portable.swift`](../../Sources/LavaUI/Portable.swift)
  (`StandardError`, `ProcessEnvironment`, `NumberFormat`, `FilePath`, `Lock`),
  guard what is the editor's alone with `#if !os(WASI)`, and run
  `./scripts/test-wasm-guest.sh` to check — it went from 55.7 MB to ~9 MB on
  this.

## Hot text paths

Use UTF-8 byte offsets for hot text paths. Use `ShapedRun.columns()` for
spans, matches, and fills. `UIFont.shapedRun` caches the column map with the
run. Per-column grapheme walks once cost 130 ms per frame when scrolling past
an 8,000-character Markdown table row. `emitCodeLine` limits drawing to the
editor's visible width.

## Source entry points

### Draw commands / mesh / glyphs

[`Sources/LavaUI/DrawList.swift`](../../Sources/LavaUI/DrawList.swift), [`canvas/src/render/draw_command.hpp`](../../canvas/src/render/draw_command.hpp)

### Window chrome an app draws itself

[`Sources/LavaUI/WindowControls.swift`](../../Sources/LavaUI/WindowControls.swift)

### Pointer image (`.cursor(_:)`)

[`Sources/LavaUI/Cursor.swift`](../../Sources/LavaUI/Cursor.swift), `AppWindow::setCursorShape`, IDL `SetCursor`

### Draggable panes

[`Sources/LavaUI/SplitView.swift`](../../Sources/LavaUI/SplitView.swift)

### Folding, resizable sections down a column (the sidebar's)

[`Sources/LavaUI/SectionStack.swift`](../../Sources/LavaUI/SectionStack.swift) (keyed sections; a header that always shows over a body
that folds; the open bodies share the height by weight, and a divider moves height between the
nearest open section above and below without running a body, as `VSplitView`'s does); the
editor's use is [`Sources/LavaEditorApp/SidebarSections.swift`](../../Sources/LavaEditorApp/SidebarSections.swift) — `SidebarSections` per panel
(`ProjectSession.sections`, `SourceControlModel.sections`) and `SidebarSectionHeader`. A
panel's main list is a headerless first section (the files, the changes); later sections —
COMMITS, and extensions' — fold under headers. Flex factors are rescaled to sum to the number
open: under 1, Yoga hands out only that share of the room

### Dropdown / one-of-many switcher

[`Sources/LavaUI/ComboBox.swift`](../../Sources/LavaUI/ComboBox.swift)

### Restoring where an editor was

`EditorPosition`, `EditorController.position()/restore(_:)`

## Environment

| Variable | Effect |
|---|---|
| `LAVA_FRAME=server` | HelloWorld: compositor title bar instead of its own chrome |
| `LAVAUI_DEBUG=1` | Per-frame body/layout/emit/present timings |
| `LAVAUI_PROFILE=1` | Per-widget paint profiling via agent `profile` |
