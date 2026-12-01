# The Lava compositor

A C++20 Wayland compositor on wlroots 0.19: the desktop LavaUI apps run on, and
an ordinary compositor for everything else — xdg-shell, Xwayland, the seat's
clipboard and primary selection, screencopy, a screenshot portal,
xdg-activation, idle-inhibit, ext-idle-notify, and ext-image-copy-capture
for output capture.

Neither foreign-toplevel protocol is offered. Both exist so that something
outside the compositor — waybar, a dock, xdp-wlr's window chooser — can see
or act on a window it does not own, and nothing here is outside: the shell
reads the window set from the control plane. Window capture is not offered
either, so there is no chooser to feed; xdp-wlr shares a screen here and not
a single window.

What is unusual is the client path. A LavaUI app can run with **no GPU at all**:
it lays out, shapes text and emits a draw list into shared memory, and this
process draws it. One Vulkan device, one glyph atlas and one texture cache
serve every window on the desktop, so a second window costs its attachments
rather than a second renderer. The panel, the dock, the launcher and the app
switcher are exactly those clients, with no privilege any other client lacks.

The fastest loop, from the repo root:

```sh
compositor/scripts/dev-run       # nested in the Wayland session you are in
compositor/scripts/dev-run -H    # headless, software rendering
compositor/scripts/dev-run -r    # release, compositor and shell alike
```

Nested, it is a window of your existing session with its own socket, control
plane and window memory, so nothing of the session you are sitting in is
reachable by accident. The QEMU VM below predates that loop and is still the
way to see real KMS output on a machine you would rather not log out of.

## Start the VM

The QEMU guest is an **install test**, not the day-to-day loop: it runs the
same `scripts/bootstrap.sh` a Debian box would, including wlroots 0.19 from
source and NPRPC from GitHub. Nested `scripts/dev-run` is faster when you
already have a session. Full detail: **[docs/install.md](../docs/install.md)**.

Host requirements: `qemu-system-x86_64`, `qemu-img`, `curl`, and `xorriso`
(`../scripts/install-deps.sh --vm-host`).

```sh
../scripts/vm-init
../scripts/vm-run
```

The first boot downloads build dependencies, Swift and NPRPC, so it can take
quite a few minutes. Watch progress on the serial console. When the
compositor unit finishes, the graphical QEMU window is the DRM output.
QEMU's default grab release shortcut is `Ctrl+Alt+G`.

The source tree is shared read-only with the guest. Restarting the service
copies the latest source, rebuilds it, and launches it on the virtual DRM GPU:

```sh
../scripts/vm-ssh sudo systemctl restart lava-compositor
../scripts/vm-ssh sudo journalctl -u lava-compositor -f
```

The development account is `dev` with password `dev`. SSH is forwarded only to
localhost on port 2222. This deliberately convenient configuration is for an
isolated development VM, not production. The wrappers `scripts/vm-*` in this
directory exec the repo-root scripts.

## The shell

The compositor starts the panel and the dock itself, once the Wayland socket
and the control plane are up, and keeps them running. Not a session manager
reading autostart files — these are as much part of this desktop as the window
frames are, and a session that came up without them would be a bug rather than
a configuration.

The panel's **Lava → Session** menu offers Lock Screen, Log Out, Sleep,
Hibernate and Power Off. The **Power** button beside the clock opens the same
power-off confirmation; Cancel leaves the session running. Sleep and Hibernate
request systemd's suspend and hibernate operations, with the existing
lock-before-sleep policy. Power requests respect inhibitors and run off the
panel's input thread. Unsupported hibernation, insufficient swap, authorization
failures and other system errors appear in a popup. These are machine-wide
operations, including when the panel is running in a nested session.

Two failures, handled separately because they look nothing alike. A component
that **ends** is seen through `SIGCHLD`, which the compositor gets because it
is the parent. A component that is **still running and has stopped drawing** is
invisible to the operating system, so clients say so themselves: the panel and
the dock are started with `LAVA_HEARTBEAT=1`, and a LavaUI client that sees it
sends `Heartbeat` every two seconds, from inside its frame loop rather than
from the thread that times it — a beat that has to pass through the loop that
draws is the only kind that proves the loop is turning. Miss enough of them and
the component is asked to go, then made to. The context menu is supervised for
its process ending only: it is idle by design, and its silence means nothing.

Either way it comes back, after a delay that grows if it keeps happening
(250 ms → 20 s) and with a point past which the compositor stops trying and
says why. No other client beats at all — a wakeup every two seconds from every
window on the desktop, to a compositor that is not listening, is idle cost a
laptop pays for nothing.

`[shell]` in the config points them elsewhere or turns one off, and
`LAVA_NO_SHELL=1` turns the lot off for one run — which is what you want when
running the dock under a debugger.

Meson builds the compositor and canvas. SwiftPM builds the shell components.
For a bare program name, the compositor checks `LAVA_SHELL_DIR`, its own
executable directory, the checkout’s `.build/debug-only/debug`, the legacy
`.build/debug`, and `.build/release`, then searches `PATH`. A configured
program containing a slash is used as written. This lookup also serves the
compositor’s app shortcuts. Selecting an application inside LavaLauncher
uses that application’s desktop entry.

`scripts/dev-run` builds both halves and sets `LAVA_SHELL_DIR` to the matching
SwiftPM output: `.build/debug-only/debug` by default, `.build/release` for
`-r`, and `.build-tracy/release` for `-t`. The DRM session script
`scripts/start-lava-compositor` defaults to release. Set `BUILD_DIR=build`
for a prebuilt debug session or `LAVA_SHELL_DIR` for a custom shell directory.

Every client also costs shared memory before it has drawn anything: two nprpc
rings, one each way, created by the compositor and resident for the life of
the window. They are asked for at 4 MiB in `control_plane.cpp` rather than
left at nprpc's 1 MiB default, and only because of `CaptureSurface` — a
screenshot is a whole window as a PNG in one reply, measured at 542 KiB for a
1280×720 window with album art, and a ring that cannot carry one turns the
agent's screenshot into a timeout. Everything else here is input events,
`Present` and heartbeats, which would fit a hundred times over.

That memory comes back when a window closes and does *not* when the process
is killed — one that runs no destructor removes nothing, and a client ending
with `exit()` is no different, which is how every LavaUI client ends. So both
halves are swept by whoever comes next rather than by whoever left: a new
compositor clears stale `nprpc_*` rings before creating its own, and a new
client clears stale `lava-arena-*` before creating its own. The second is a
sweep per client rather than per session because the arenas that pile up are
launcher invocations — dozens between one compositor start and the next.
`/dev/shm` filling up is a thing that used to happen and no longer should.

**Alt+P** opens the application launcher, which is *not* supervised: it is
spawned per invocation and exits as soon as it has launched something or been
dismissed, the way rofi does. A LavaUI client reaches its first frame in about
200 ms, so there is nothing to gain from keeping one resident and holding an
arena for the time nobody is launching anything. It is found in the same places
a supervised component is — beside the compositor, then this repo's SwiftPM
build directory, then PATH.

**Mod+Space** opens file search (`LavaFind`), the same kind of one-shot
overlay. It asks the per-user `lava-index` daemon rather than the disk, and
says so when the daemon is not running — see `packaging/README.md`.

**Ctrl+Tab** (and **Mod+Tab**) opens the 3D app switcher, the same way: a
one-shot `LavaSwitcher` client. Keep the modifier down and press Tab again
to cycle, Shift+Tab to go backwards, then release to activate. Escape
cancels. The cards are live screenshots from `CaptureSurface` — Lava
windows from their canvas framebuffer, foreign Wayland/X11 windows from
the buffer they last committed. A window that cannot be read back shows
its icon instead. The overlay is filtered out of the window list so the
dock does not offer to switch to the switcher.

The list it shows comes from freedesktop desktop entries, which is the only
registry of installed applications Linux has: a directory walk over
`applications/` under each XDG data directory. `Sources/LavaShell` is where
that is implemented, and it is shared with the dock, so an entry the launcher
can read is one the dock can find an icon for.

## Configuration

`$LAVA_CONFIG`, else `$XDG_CONFIG_HOME/lava/lava.conf`, else
`~/.config/lava/lava.conf`. INI-shaped, read at startup and again on `SIGHUP`;
unknown keys are reported and skipped, so a file written for a newer build
still starts an older one. See `src/config.hpp` for every key.

On a new machine run `scripts/start-lava-compositor setup` (or just
`start-lava-compositor`, which offers the same TUI when `[core]` has no
GPU yet). It lists every DRM card and the screens hanging off it — the
usual hybrid-laptop question, Radeon vs NVIDIA — then the keyboard
layouts and the key that cycles them, and writes those into the file.
The compositor reads `[core]` before it creates the backend, so the
start script no longer hardcodes `card0`.

Most of it can now be changed without a text editor: `swift run LavaSettings`
opens a panel over the control plane that applies each change to the *running*
compositor and then writes it here. That write is surgical — it replaces the
values it changes and leaves every other line, comments included, exactly where
you put them — so a hand-tuned file survives being edited by the app, and vice
versa. What it cannot change is what `SIGHUP` cannot either: the `[core]` GPU
settings, which are read once while the backend is being created.
`primary-output` is the exception in that section — the panel moves as soon
as Settings writes it.

Window positions are not in this file. The compositor remembers the last
frame of each application — position, size, whether it was maximized — in
`~/.config/lava/windows`, keyed by `app_id` / WM_CLASS. A first launch of
an application is centred on the primary screen. Moves and closes update
the in-memory map; the file is rewritten every 30 seconds and again on
orderly shutdown (`SIGTERM` / `SIGINT`). Delete a section to forget that
app. A nested compositor writes `$XDG_RUNTIME_DIR/lava-windows` instead,
so a development session does not overwrite the one you are sitting in.
`LAVA_WINDOWS` overrides the path.

```ini
[core]
renderer = vulkan
# Which screen hosts the panel. Unset, the layout origin is used.
# primary-output = DP-3
# extend (default) or mirror. LavaSettings writes this.
# arrangement = extend

[keyboard]
layout = us
# Compositor shortcut modifier: alt (default) or super (Win key).
# Also gates mod+drag to move/resize windows.
# A nested compositor — one with no seat of its own, which is how the
# backend reports a session running inside another compositor — always uses
# Alt, so Super+… stays with the host. That override gates dispatch only: it
# is not written back here, and `GetKeyboard` still reports the configured
# key rather than the one in force.
# mod-key = alt

[mouse]
# libinput's settings, per kind of pointer; Settings → Mouse & Touchpad writes
# them. Applied to every device as it is plugged in, and again on SIGHUP. A
# nested or headless session has no libinput devices, so they do nothing there.
# Speed is libinput's own scale, -1 (slowest) to 1 (fastest), 0 its default.
# speed = 0.00
# adaptive (faster hand, further pointer) or flat (one ratio: games, trackballs)
# acceleration = adaptive
# natural-scroll = off

[touchpad]
# speed = 0.00
# acceleration = adaptive
# natural-scroll = on
# tap-to-click = on
# A moment's deafness after a key, so a palm does not move the pointer.
# disable-while-typing = on
# two-finger, edge or off
# scroll = two-finger
# Pressing the pad: areas (bottom corners are the buttons), fingers (one, two,
# three fingers are left, right, middle), or default (the pad's own).
# click = default

[render]
# Multisampling for 3D scenes (the switcher's shelf, a Scene3D): 1, 2, 4
# (default) or 8, clamped to what the GPU supports. Nothing else is
# multisampled — see below.
# msaa = 4
# How long a wheel scroll takes to settle, in milliseconds (default 75): the
# time constant of the ease, so it is mostly there in that long. `off` (or 0)
# is no easing — each notch lands in one frame. Re-read on SIGHUP, and
# LAVA_SCROLL_EASING overrides it for one process.
# scroll-easing = 75

[appearance]
# Window corner radius in pixels. 0 (the default) is square; clamped to 64.
corner-radius = 10
# Drop shadow under every window. blur 0 (the default) turns it off.
shadow-blur = 24
shadow-opacity = 0.35
shadow-offset-y = 4
# An unfocused window's shadow as a fraction of the focused one's. 0 puts a
# shadow under the focused window only.
shadow-inactive = 0.45

[output DP-3]
mode = 2560x1440@144
position = 0,0

# What the workspaces are called, numbered as Mod+1…9 counts them. The
# compositor never shows these; an app with profiles opens the one of the
# same name on the workspace it starts on (LavaExplorer's "Work" here).
[workspaces]
2 = Work
3 = Games
```

**Only 3D scenes are multisampled now** (since 2026-11-23): every surface's
main pass is single-sampled, and a `Scene3D` is drawn in a pass of its own at
this sample count and composited back. So the cost below is paid by a surface
that draws 3D, and only once it has — the rest of this paragraph is how the
decision was argued.

`msaa` costs about 16 MiB per surface per step at 1920x1080, and there is one
surface per client window plus one each for its title bar, its shadow and the
frost behind it — the compositor's own GPU report (`kill -USR2`, or
`LavaDebug`) shows the multisampled colour and depth attachments as the two
largest categories in it. What it buys is smoothness on *diagonal* edges. It
does nothing for text (coverage-blended from the glyph atlas), nothing for
axis-aligned rectangles, and nothing for rounded corners or the window buttons
(anti-aliased analytically in the shader): a full-screen capture at 8 against
the same frame at 2 differs in 0.012% of its pixels. Where it earns its memory
is 3D and charts — the switcher's shelf, a `Mesh`/`Polyline` plot, an FBD
diagram. Requires a restart: the render passes and pipelines are built against
it.

`enabled = false` on an output is honoured only while some other screen is on.
When the last lit screen goes — the external monitor of a laptop whose own
panel is disabled, unplugged — the compositor turns one back on (a built-in
`eDP`/`LVDS`/`DSI` panel first), and turns it off again as soon as a screen
the config does want comes back. Nothing is written to the file; the log says
which screen is on as a stand-in.

`[workspaces]` is read again on `SIGHUP`, and an app asks for it with
`GetWorkspaces` — the workspace on screen and every name, empty for one
without — before it opens, since a new window opens on the workspace on screen.
`lavactl workspaces` prints the same list. Settings → Workspaces names them
through `SetWorkspaceNames`, which applies at once and writes only the lines
that changed; a cleared name is written as `3 =`. The compositor cleans what
it keeps: no spaces round it, no `#` (it would start a comment), no line
breaks, at most 64 bytes (`workspace_names.cpp`, tested). A name only matters to an app that
looks for it: today that is LavaExplorer, whose profile of the same name (case
ignored) opens there, and every other workspace keeps the profile last picked.

`corner-radius` applies to what the compositor draws — LavaUI clients and the
title bars above them — and takes effect on `SIGHUP` without restarting
anything, because it is a number the renderer reads per frame rather than a
property baked into a surface. Wayland clients keep square corners: their
pixels are their own buffer, composited by `wlr_scene`, which has no per-node
shader hook. Rounding those means compositing the scene by hand.

Which windows get a bar at all is the client's decision, taken by whether it
asks. A client that creates an `xdg-decoration` object is told "server side"
and gets our frame; one that never creates one is drawing its own header —
GTK has no `xdg-decoration` support at all and always does — and a bar from us
would be the second on the window. X11 says the same thing through its Motif
hint. There is no protocol for a client to advertise *where* its draggable
part is, and none is needed: the client sees the press land on its own header
and sends `xdg_toplevel.move`, which starts the same interactive move a drag
on our title bar does. `_NET_WM_MOVERESIZE` is the X11 spelling.

## The clipboard

A LavaUI client has no `wl_data_device` — it draws through a shared-memory
arena and talks over the control plane — so copy and paste are two RPC calls.
What they are *not* is a private drawer: both go through `wlr_seat`'s
selection, the same one every Wayland client reads and writes, so text copied
in LavaTerm pastes into Firefox and text copied in Firefox pastes into
LavaTerm. Five MIME types are offered, four of them the spellings X11 clients
ask for through Xwayland, which is what makes a copy here work in an xterm.

Reading is the direction with a hazard, because the answer comes from another
process: the compositor asks the selection's owner to write down a pipe and
waits for it, on the loop that draws everything. So the wait is bounded at
250 ms — a healthy client answers in about three — and a frozen one costs a
dropped paste rather than a frozen desktop. A selection this compositor owns
itself is answered from memory without a pipe at all, since waiting on this
thread for a write only this thread can perform is not a risk but a
certainty.

The **primary selection** — what middle-click pastes — is a second, separate
selection with a protocol of its own, and it works the same way. Selecting
text fills it, with no copy command anywhere: that is the whole convention,
and it is why a client writes it from wherever a drag ends rather than from a
keybinding. So a drag in LavaTerm is readable by `wl-paste --primary`, and a
middle-click in LavaTerm pastes what you highlighted in Firefox. Two
selections is not duplication — it is what lets you paste something copied an
hour ago into a line assembled from things you are selecting now.

Text is the everyday case. Print Screen is the other: the compositor
reads the output under the cursor (the next presented frame) and offers
the result as `image/png` on the same seat selection, so a paste in
Firefox or GIMP is the picture. The primary selection stays text — a
screenshot is a copy, not a highlight.

The seat also advertises `ext-data-control-v1` and
`wlr-data-control-unstable-v1`. Those are how a client copies without an
input serial — Flameshot (via KGuiAddons), `wl-copy`, clipboard managers.
`wl_data_device.set_selection` still needs a serial newer than the
current offer; a compositor screenshot uses `wl_display_next_serial`, so
a tool that only speaks that protocol cannot reliably replace it.

A client selection is snapshotted as soon as it is set: the compositor
reads the PNG (or text) off the source and becomes the owner. Flameshot's
GUI exits the moment the crop is copied; without that copy the seat
selection dies with it and paste is empty.

A Wayland window is therefore square *including* its title bar, and its shadow
is square too. Rounding only the bar would round two corners of a rectangle
whose other two stay sharp, and the shadow behind it could match one end or the
other but not both — square all the way round is the version that looks
finished rather than half-applied.

Every window casts a shadow, and the **focused window's is the strongest** —
the others are the same shadow at `shadow-inactive` of its strength. That
difference is what says a window is active, with no border tint to go and look
for. Unlike rounding it works for
Wayland clients as well, because a shadow is drawn on a surface *behind* the
window and needs nothing from the window's own pixels. It is a shape rather
than a blurred picture of anything: the compositor knows the rectangle a window
occupies, and a distance field describes what falls outside it exactly, so
nothing is sampled or blurred per frame.

## Useful commands

```sh
# Inspect first-boot provisioning
../scripts/vm-ssh cloud-init status --wait
../scripts/vm-ssh sudo journalctl -u cloud-final -f

# Rebuild without restarting
../scripts/vm-ssh sudo /usr/local/sbin/build-lava

# Reset the guest while retaining the downloaded base image
rm ../.vm/lava.qcow2
../scripts/vm-init
```

If `/dev/kvm` is accessible, `vm-run` uses hardware acceleration. Otherwise it
falls back to TCG emulation, which is substantially slower.
