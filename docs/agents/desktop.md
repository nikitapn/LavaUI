# Desktop shell and settings

Start with [LavaPanel](../../Sources/LavaPanel), [LavaDock](../../Sources/LavaDock),
[LavaSurface](../../Sources/LavaSurface), [LavaContextMenu](../../Sources/LavaContextMenu),
[LavaShell](../../Sources/LavaShell), and [LavaSettings](../../Sources/LavaSettings).
See also [desktop apps](../desktop-apps.md) and [native menus](../native-menus.md).

## The dock hides only when something is in the way

`SubscribePanelArea` tells a panel whether a window on the current workspace
overlaps its own strip; the dock stays out while nothing does and falls back to
pointer-driven auto-hide when something does. The compositor recomputes on
window moves and resizes as well as on list changes — geometry the window list
deliberately does not carry — and sends only when the answer flips, so dragging
a window across the bottom edge is two messages, not one per motion event.

It is a `bidi_stream` like the other subscriptions, and the IDL says why at
length: a `server_stream` servant in NPRPC is a generator the stream manager
pulls from, and this data is pushed by the compositor's loop. Read that note
before adding another state stream.

## The context menu is the compositor's, drawn by a client

Right-click the desktop or a window's title bar and `LavaContextMenu` draws a
menu. The split is the interesting part, and it is the opposite of what people
expect: **the compositor decides what is on the menu, and the client only draws
it.**

Every item acts on something only the compositor owns — the stacking order, the
work area, a foreign client's `close` request — and every item's *state* is
something only it can answer: whether this window is already maximized, whether
it is already on top. A menu process that built its own list would be guessing
at both, and the checkmark beside "Always on top" would be a guess rendered as
a fact. So `Server::openContextMenu` builds a `vector<MenuEntry>`, the client
gets ids it never interprets, and `applyMenuChoice` does the work. Adding an
item is a change to `main.cpp` alone.

The flow, once per menu:

```text
BTN_RIGHT on the desktop / a title bar   →  Server::openContextMenu
  MenuRequest  (serial, x, y, target, items)  ──→  LavaContextMenu
                                                    lay out, measure the plate
  ShowMenu     (serial, width, height)        ←──  it is W×H
  place, unconstrain, grab, reveal
  MenuReply    (serial, chosen)               ←──  the user clicked a row
  Server::applyMenuChoice
```

Four things are worth knowing before changing any of it.

**The menu surface is its own kind** (`CreateMenuSurface`), not a window and
not a panel. It lives in `Workspaces::menus`, a scene tree above `panels`, so a
menu opened at the top of the screen is not drawn under the panel. It is
hidden between menus — a resident menu process costs an idle desktop nothing,
and nothing stands in the way of a fullscreen client's direct scanout. It is
not in the window list, has no title bar, and takes the keyboard the way the
switcher does: `setFocusedSurface` without becoming the *active window*, so the
window the menu is about keeps its title-bar highlight and its place on the
panel's global menu.

**The pointer grab is the compositor's**, at the top of `on_cursor_button`. A
press outside the menu dismisses it and is swallowed rather than landing in
whatever was underneath. It has to be there rather than in the client because
"outside" is mostly foreign windows, which a client cannot hit-test.

**Drawing on top and being on top are two separate pieces of code**, and this
is the third time that has cost something here (input regions and the grown
panel were the first two). `SurfaceRegistry::hitTest` walks
`HitLayer::Menu` → `Panel` → `Window`, in that order, because the scene stacks
those three trees in that order and `raise` reorders none of them — so
`surfaces_` says nothing about where any of them sits. The symptom when they
disagree reads as a *stacking* bug and is not one: the menu drew over a foreign
window and hovered nothing, while the same menu over bare desktop worked,
because over the desktop nothing else claimed the point. `visible()` has the
matching half — a menu is on screen exactly while its scene node is enabled,
and it belongs to no workspace — without which a *hidden* menu goes on
answering for the rectangle the last one stood in, at the top of the walk.
Adding a fourth tree means adding a fourth pass.

**Only a layout pass knows how big a menu is.** The first version of
`LavaContextMenu` added up font metrics and paddings, which is a second
implementation of Yoga that agrees with the first until a face changes: it got
a three-item menu 30 px too short and the rows drew inside a plate with a
scrollbar down the side. It now lays out in the arena, reads the plate's
committed frame (`LavaApp.mainLayoutHost` → `agentFrame(sid:)`), resizes to it,
lays out again, and only then calls `ShowMenu`. Three frames, all invisible —
the compositor does not reveal the surface until `ShowMenu` — and each is a
handful of nodes. **Reset the surface to the arena size before measuring**: the
plate is laid out inside whatever the surface currently is, which is still the
*last* menu's size, so without it every menu bigger than the one before it is
measured against that smaller rectangle and shown at the size of its own
clipping.

**A reply is another process's input.** `applyMenuChoice` re-resolves the target
after closing (a window can close while its menu is up), drops a reply whose
serial is not the open menu's, and guards the window actions against a null
surface — a reply naming "Maximize" on the *desktop* menu is otherwise a null
dereference in the compositor.

`MenuRequest` with serial 0 and no items is a **close**: the compositor sends
one whenever it dismisses a menu itself, because taking the surface off the
screen says nothing to the process still drawing into it.

**A menu takes the keyboard focus and has to give it back — all of it.**
`showMenu` points `Server::focusedSurface_` at the menu so it can receive
Escape without becoming the active window, and `closeContextMenu` restores
what it displaced. The case that was missing is the common one: a right-click
on bare desktop runs `blurAll` first, so there is *nothing* to restore, and the
menu's id was simply left in place. A surface that is not on screen then
answers "who is focused" for the rest of the session, and the next workspace
switch re-applies that answer through `surfaces->setFocused(focusedSurface())`
— which draws focus chrome for the menu, including a shadow. `applyShadow`
created it in a workspace tree, `placeShadow` stacked it against the menu's own
node in the menus tree, and `wlr_scene_node_place_below` asserts on exactly
that pair. Open a desktop menu, close it, press Mod+2: SIGABRT.

Both halves are fixed, and the second one is the general rule: **anything
stacked against a surface's own node must be created in that node's parent**,
which is what `contentNodeOf` is for. Naming a tree instead — `workspaces_
->tree[surface.workspace]`, or `panel ? panels : workspace` — needs a new case
for every surface that lives outside the workspaces, and silently grows a
crash when somebody forgets one.

**The menu surface is furniture, and every "act on a window" path has to be
told so.** It sits in `surfaces_` alongside real windows, so anything that
sweeps the list reaches it: `hideDesktop` (Mod+D) minimized it, `minimized`
stuck for the rest of the session, and `placeMenu` goes on enabling the node
without consulting it — so every context menu after that one keypress was
*drawn* and invisible to the pointer, which reads as "the menu stopped
working after a while". `setMinimized`, `hideable`, `moveToWorkspace`,
`setFullscreen`, `toggleMaximize` and `fullyOccluded` now refuse it the way
they already refused panels. The one to copy when adding a path is
`fullyOccluded`: menus and panels are drawn from trees above every workspace,
so nothing on a workspace occludes them however much of the output it covers.

### Always on top, and what outranks it

Stacking's exceptions to "the last thing clicked is in front", and the reason
the context menu was worth building. `ClientSurface::StackRank` is an *ordered*
three-way — `Normal`, `Pinned`, `Overlay` — enforced by `restackRanked`, which
runs at the end of every `raise` and re-applies the ranks lowest first, so each
ends up above the one before. A rank rather than a scene tree per layer:
a workspace is one tree and windows move between workspaces, so that would be
eighteen trees to keep two bits of ordering.

`Pinned` is the user's choice, from the window's own context menu. `Overlay` is
the desktop's own momentary full-screen components — `LavaLauncher` and
`LavaSwitcher` — which have to be above pinned windows: a launcher you cannot
see is one you are typing into blind, and Alt+Tab behind a pinned window is
Alt+Tab you cannot use. It is set in `createSurface` from `isTransientApp`, the
compositor's own list of what those are, and is deliberately **not** something
a client can ask for — a client that could outrank "always on top" would make
the setting a suggestion. `setAlwaysOnTop` refuses an overlay for the same
reason.

Unpinning moves nothing: the window is simply no longer put back, which leaves
it where the user can still see it.

A client *can* ask to start pinned — `LavaClient.open(options: [.alwaysOnTop])`,
`WindowTraits` on `CreateWindow` — because that is only the rank the user
could give it anyway, and the user can take it back. The same call carries
`.singleInstance` (a second launch raises `AlreadyRunning` and the first
window is brought here, checked on the loop so two racing launches get one
window) and `.fixedFrame` (`ClientSurface::fixedFrame`: every move, resize,
maximize and fullscreen gesture refuses it, and it has no remembered frame).
The launcher asks for all three.

A Lava app that draws its own chrome has no title bar to right-click, so the
panel adds a **Window menu** to every focused window's global menu — Always on
Top, Center on Screen, Close — through `SetAlwaysOnTop`, `CenterWindow` and
`CloseWindow` (also `lavactl pin|center|close`). It goes before Help, or into
the app's own Window menu if it has one (`MenuModel.adding(shellMenu:)`), and
its checkmark is `ActiveWindow.alwaysOnTop`, which `setAlwaysOnTop` re-posts
for the focused window whichever menu made the change.

## Notifications

The panel is the session's notification daemon: canvas's `NotificationHost`
owns `org.freedesktop.Notifications`, `Notifications` in LavaUI is the
view-model, and `ToastStack` in LavaPanel draws the cards at the top right of
the panel's own surface — no second process, no new surface kind, because the
panel already has a full-width one that reaches `MenuSession.openHeight` down
the screen for dropdowns.

Supported: body text, `app_icon` and the `image-data`/`image-path` hints,
urgency (critical is red and never expires), actions as buttons with `default`
on the card body, `replaces_id`, hover to pause the countdown. Capabilities are
reported honestly as `body`, `icon-static`, `actions`, `persistence` — no
markup, so nothing prints `<b>` at the user.

If another daemon already owns the name — dunst, or a desktop this is nested
inside — the panel says so once and shows nothing rather than fighting for it.

Both of the edges this used to have were the same edge, and they are gone.
`SetInputRegion` takes a **list** of rectangles, so the panel claims its strip
and the cards and nothing between them — one rectangle could only describe
their union, which is the whole top of the display, so a toast made every click
along that edge land on the panel and the desktop under it went dead until the
notification expired. And the cards' rectangle is now *measured*
(`MenuSession.toastFrame` reads `agentFrame(sid: "notifications")`) rather than
guessed at two lines of summary and three of body per card.

Measuring costs one thing worth knowing: the rectangle comes from the layout,
and `setToasts` runs from the D-Bus pump, which the frame loop drains *before*
it builds the tree. So the region update is deferred with `FrameTasks.after` —
reading it inline measures the stack as it was one toast ago, and on the first
toast there is no node to measure at all.

What remains true is what `ToastStack`'s own comment says: toasts live inside
the panel's surface, so they cannot be deeper than it is, cannot sit at the
bottom of the screen, and go with the panel if it restarts. Those are the
reasons to give notifications their own surfaces one day; the input region was
not one of them.

## Starting things with the session

Two layers, and the split is deliberate.

**The desktop's own parts** — panel, dock, context menu — are `[shell]` in
`lava.conf`, started and supervised by `ShellSupervisor`: restarted with
backoff, abandoned after enough failures, stopped on the way out. A session
without them is broken, so the compositor treats them as its own. The menu is
the one that is idle almost all the time — it draws when a menu is open and
never otherwise — so the heartbeat that catches a wedged panel says nothing
about it, and only the process ending brings it back.

**The user's programs** — tray applets, an idle inhibitor, a notification
daemon — go in `~/.config/lava/autostart`, a plain shell script run with
`/bin/sh` once the socket, the control plane and the shell are up:

```sh
# ~/.config/lava/autostart
blueman-applet &
nm-applet --indicator &
pasystray &
```

Fire and forget, not supervised: an applet that exits was either told to or is
not installed, and neither improves by being restarted every ten seconds. It
runs after the panel is *spawned* rather than after the tray exists, which is
enough — a StatusNotifierItem re-registers when the watcher appears.

**A nested session does not run it.** Applets are singletons on the session
bus, and the second `nm-applet` either fights the first for the tray or exits.
The compositor checks for a logind/libseat session. Headless runs also skip
autostart.

## Source entry points

### Settings → Network (link details, saved profiles, editing IPv4/DNS, VPN import)

[`Sources/LavaSettings/NetworkPage.swift`](../../Sources/LavaSettings/NetworkPage.swift); the draft and its checks are `ProfileForm` in
`LavaNetworkCore`; `lava_net_update` / `lava_net_import` in [`Sources/CLavaNet`](../../Sources/CLavaNet). Settings opens
its `NetworkSession(agent: false)` — one agent per user, and the panel is it. Saves go through
`Update` (not libnm's `Update2`) and send no secrets, so NetworkManager keeps the ones it has

### Panel network applet, NetworkManager secret agent

[`Sources/CLavaNet`](../../Sources/CLavaNet) (libnm on its own thread, the agent, keyring, VPN plugins'
`--external-ui-mode` dialogs), [`Sources/LavaNetworkCore`](../../Sources/LavaNetworkCore) (which rows, the glyph),
[`Sources/LavaNetwork`](../../Sources/LavaNetwork) (`NetworkSession`), [`Sources/LavaPanel/NetworkApplet.swift`](../../Sources/LavaPanel/NetworkApplet.swift). Tests run
against [`tools/mock_networkmanager.py`](../../tools/mock_networkmanager.py); libnm will not register an agent with a NetworkManager
root does not own, so the agent is tested through `lava_net_test_get_secrets`

### Settings → Bluetooth (this computer's name and visibility, paired devices: rename, trust, block, forget; search and pair)

[`Sources/LavaSettings/BluetoothPage.swift`](../../Sources/LavaSettings/BluetoothPage.swift); wording and lists in `BluetoothRows`;
`lava_bt_set_alias` / `_set_blocked` / `_set_discoverable` in [`Sources/CLavaBluetooth`](../../Sources/CLavaBluetooth).
Settings opens `BluetoothSession(agent: false)`, so a pairing started there is asked through
the panel's agent — BlueZ falls back to the default one. Its search stops on leaving the page
and after two minutes

### Panel Bluetooth applet, pairing agent

[`Sources/CLavaBluetooth`](../../Sources/CLavaBluetooth) (BlueZ's object tree over GDBus on its own thread, and an
`org.bluez.Agent1` that answers only bluetoothd), [`Sources/LavaBluetoothCore`](../../Sources/LavaBluetoothCore) (which devices,
what an error means, the agent's wording), [`Sources/LavaBluetooth`](../../Sources/LavaBluetooth) (`BluetoothSession`),
[`Sources/LavaPanel/BluetoothApplet.swift`](../../Sources/LavaPanel/BluetoothApplet.swift). Pairing trusts and connects, as blueman does; search
runs only while the "Add a device" pane is open. Tests run against [`tools/mock_bluez.py`](../../tools/mock_bluez.py); its
Pair never calls an agent, so the agent is tested by calling it through the bus
(`lava_bt_test_call_agent`). `LAVA_BT_AGENT=0` for a second panel

### The panel bar's look (docked/floating, glass, chips, workspace dots, tray capsule, clock, the lava button)

[`Sources/LavaPanel/PanelLook.swift`](../../Sources/LavaPanel/PanelLook.swift) (`PanelMetrics`, `PanelPalette`, `LavaButton`); `[panel]
style` in `lava.conf` or `LAVA_PANEL_STYLE`, docked by default. The surface is deeper than the
bar — it holds the shadow — and reserves only `PanelMetrics.reserved`. The power button's card
is [`Sources/LavaPanel/PowerApplet.swift`](../../Sources/LavaPanel/PowerApplet.swift). A card that scrolls (`ScrollingCard`) follows the
height of its rows while it is up — `PopupFit` → `LavaClient.resizePopup` → IDL `ResizePopup`,
placed again under the anchor it opened with. **Known gap:** the cards cast no shadow (the
design's `shadow-lg`) — a popup is furniture, which the compositor gives none, and the surface
is cut to the card with no room for one

### How every menu looks (the panel's, a tray icon's, the desktop's right-click)

[`Sources/LavaContextMenu/MenuLook.swift`](../../Sources/LavaContextMenu/MenuLook.swift) and `MenuPlate`. A row's glyph is SVG path data in
`MenuItem.icon` (`MenuItemModel.icon`), a caption is a `heading` row (`MenuEntry.heading`); one
glyph on a plate gives every row the column. **Known gaps:** no shadow under the plate, as with
the panel's cards; and a row's glyph keeps its colour under the pointer, where the design turns
it `accent-800` — a hover fill is renderer-side and recolours nothing inside the row

### Panel battery applet (glyph in the system capsule, the card)

`PowerSupply` / `BatteryStatus` in [`Sources/LavaShell/PowerSupply.swift`](../../Sources/LavaShell/PowerSupply.swift) (tested against fake
sysfs trees) read `/sys/class/power_supply` directly — no UPower;
[`Sources/LavaPanel/BatteryApplet.swift`](../../Sources/LavaPanel/BatteryApplet.swift) polls it on the clock's thread, 5 s (2 s while the card
is open), and averages the draw for the time left. `LAVA_POWER_SUPPLY=<dir>` reads a directory
of one's own instead — the way to show a discharging battery headless

### Panel global menu (import side)

`canvas/src/menu/menu_import.*`, `Sources/LavaUI/PanelMenu.swift`

### Window list / dock

`SubscribeWindows` in the IDL, [`Sources/LavaDock/`](../../Sources/LavaDock)

### Dock pins (per workspace, `~/.config/lava/dock-pins`)

`DockPins` in [`Sources/LavaShell`](../../Sources/LavaShell) (tested): `[N]` is workspace N's, an empty one is none; a
workspace with no section shows `[*]`, else `DockPins.builtInDefaults`, minus any this install
cannot start

### Dock jump lists (an app's recent workspaces/folders on its icon's menu)

`JumpList` in [`Sources/LavaShell/JumpList.swift`](../../Sources/LavaShell/JumpList.swift) (tested):
`$XDG_DATA_HOME/lava/jumplists/<desktop id>.json`, sections of items, written by the app under
a `flock` with an atomic rename and read by the dock when its menu opens; an item runs the
entry's own `Exec=` with its `arguments` appended (`DesktopEntry.launch(arguments:)`), never a
command of its own, and is hidden once its `path` is gone. An app's Open Recent list is a
`JumpListRecents` — kept there and nowhere else, carried over once from `settings.json`:
LavaEditor's workspaces and folders (`RecentProjects`), LavaPlayer's files, TraceLoom's
workspaces, LavaPDF's documents

### Dock window preview (hover a stack)

[`Sources/LavaDock/WindowPreview.swift`](../../Sources/LavaDock/WindowPreview.swift); live thumbnails are `ImageSurface`, room comes from
`SetPanelThickness`, freshness from `ForgetWindowPoster`

### 3D app switcher

`LavaSwitcher`, launched by Ctrl+Tab / Alt+Tab; live posters via `ImageSurface` (the poster
cache is dropped when its overlay opens)

### The desktop's context menu

`Server::openContextMenu` / `applyMenuChoice` (what is on it, what it does),
[`Sources/LavaContextMenu/`](../../Sources/LavaContextMenu) (drawing), IDL `SubscribeMenu`

### The bar with nothing focused (Desktop, Go, Workspaces, Help)

[`Sources/LavaPanel/DesktopMenus.swift`](../../Sources/LavaPanel/DesktopMenus.swift); places are `Places.standard` from LavaExplorerCore,
opened by launching `LavaExplorer <path>`; workspaces from `SubscribeWindows`, switched with
`SwitchWorkspace`; Show desktop is `ToggleShowDesktop`; "Change wallpaper…" is `LavaSettings
--section background`; About Lava is under Help; glyphs are `MenuGlyphs`

### The panel's Window menu (any focused window)

`MenuSession.windowMenu` in [`Sources/LavaPanel/main.swift`](../../Sources/LavaPanel/main.swift), `SurfaceRegistry::centerWindow` /
`closeWindow`

### Desktop entry for an app that opens files

[`packaging/apps.conf`](../../packaging/apps.conf) — the tenth field is `MimeType`, and declaring one is what adds `%F` to
the Exec

## Environment

| Variable | Effect |
|---|---|
| `LAVA_NO_SHELL=1` | Compositor: do not start panel/dock/wallpaper |
| `LAVA_NO_AUTOSTART=1` | Compositor: do not run the user's autostart script |
| `LAVA_AUTOSTART` | Path to that script, overriding `~/.config/lava/autostart` |
