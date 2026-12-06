# Installing LavaUI

A Debian or Arch machine should be able to clone this repo, run one script,
and end up with a compositor and the Swift clients. NPRPC is a second
GitHub repo — fetched into `third-party/nprpc`, not vendored — because the
control plane is optional: windowed LavaUI still builds without it.

```sh
git -c url.https://github.com/.insteadOf=git@github.com: \
    clone --recurse-submodules https://github.com/nikitapn/LavaUI.git
cd LavaUI
./scripts/bootstrap.sh --yes          # debug compositor + clients
# or
./scripts/bootstrap.sh --yes --release
```

`bootstrap.sh` is four steps that can also be run on their own:

| Step | Script | What |
|---|---|---|
| 1 | `scripts/install-deps.sh` | Distro packages. Builds wlroots 0.19 into `/usr/local` when the distro does not have it (Debian 13 / Ubuntu 24.04 still ship 0.17/0.18; Arch extra has moved on to 0.20). Ubuntu 24.04 also gets `g++-14`: the default is GCC 13, which cannot parse nprpc's C++23 `this Self&`. |
| 2 | `scripts/install-swift.sh` | Reuses Swift 6.3+ or a suitable Arch package. The fallback is the Swift 6.4.3 Ubuntu 24.04 tarball from swift.org. On Arch the script installs the compatibility packages and adapts that toolchain to Arch's ncurses libraries. |
| 3 | `scripts/fetch-nprpc.sh` + `scripts/build-nprpc.sh` | Clone https://github.com/nikitapn/nprpc (or reuse `../nprpc`) and build `libnprpc.so` with the transports used by the desktop and remote workspaces. |
| 4 | Meson, SwiftPM and `packaging/install.sh` | Builds the compositor in `build/` (or `build-release/`) and the clients in `.build/`. Installs the clients' desktop entries and icons for the current user. |

`--no-nprpc` skips the control plane. `--no-swift` stops after the C++ compositor. `--deps-only` is just the packages. `--check` runs `scripts/check-env.sh`.

A sibling checkout at `../nprpc` — the layout this repo was developed with — is still found automatically. `fetch-nprpc.sh` will symlink it into `third-party/nprpc` so meson does not need `-Dnprpc_root=`.

Bootstrap installs XDG desktop entries, icons, and links in `~/.local/bin`
for the build it just finished. Use `--no-install` for a build-only run.
Run the installer separately to register the default file handlers and set up
the index service:

```sh
LAVA_BIN_DIR=.build/debug LAVA_MESON_DIR=build packaging/install.sh
```

For a release build, the installer defaults to `.build/release` and
`build-release`.

Use `compositor/scripts/start-lava-compositor` to start a DRM session. It
prefers `build-release/` and falls back to the default bootstrap's `build/`.
Use `compositor/scripts/dev-run` for a nested Wayland session.

## Packages

Canonical lists are `packaging/deps/debian.txt` and `packaging/deps/arch.txt`. `scripts/install-deps.sh --list` prints what this machine would install.

They cover four groups, not just the engine:

- **canvas / LavaUI** — Vulkan, GLFW, FreeType, HarfBuzz, GLM, GLib, libdbusmenu-glib, librsvg, cairo, X11, libdrm, Boost.Stacktrace
- **compositor** — wlroots 0.19, wayland, xkbcommon, pixman, libseat, libinput, libdisplay-info, libliftoff, libsystemd, seatd, Xwayland
- **NPRPC** — Boost headers + program_options
- **apps** — libpulse (panel volume), libarchive (LavaExplorer's archives)

On Arch the list includes `perl-file-mimeinfo`. Outside a desktop that sets
`XDG_CURRENT_DESKTOP`, `xdg-mime` and `xdg-open` fall back to `mimetype`, and
without it to `file --mime-type`, which only sniffs content: a `.log` file
comes out `text/plain` instead of `text/x-log`, so a `text/x-log` default
never fires. `xdg-mime query filetype some.log` should say `text/x-log`.

Software Vulkan (`mesa-vulkan-drivers` / `vulkan-swrast`) is installed so Docker and VMs have lavapipe. A real machine still needs its vendor ICD (`vulkan-radeon`, `nvidia-utils`, `vulkan-intel`).

`scripts/install-deps.sh --vm-host` adds qemu and xorriso for the install-test VM.

## NPRPC and meson

NPRPC is CMake, not meson. It is not a wrap, and it is not a git submodule: both would either drag MsQuic/BoringSSL in or force a clone on people who only want windowed LavaUI.

`scripts/build-nprpc.sh` builds the shared-memory, TCP, TLS, HTTP, WebSocket,
QUIC and HTTP/3 transports. It also builds `npidl` for `scripts/gen_stubs.sh`.

`scripts/fetch-nprpc.sh` initializes the native build dependencies and the
`swift-mustache` submodule required by NPRPC's Swift manifest. Git uses HTTPS
for the GitHub submodule fetches. `--install` runs `cmake --install` into
`PREFIX` (default `/usr/local`).

Meson, Package.swift and `scripts/gen_stubs.sh` search, in order:

1. `-Dnprpc_root=` / `NPRPC_ROOT` / `NPRPC_SWIFT_PATH`
2. `third-party/nprpc`
3. `../nprpc`
4. a system `libnprpc` (meson only)

A tree that has the headers but no `libnprpc.so` is a warning, not a silent disable — run `scripts/build-nprpc.sh`.

## Docker

Two images, each running the same scripts a person would:

```sh
scripts/docker-test.sh            # debian + arch
scripts/docker-test.sh debian
scripts/docker-test.sh arch
```

Debian 13 builds wlroots 0.19 from source (trixie still has 0.18). Arch installs `wlroots0.19` when extra still has it, otherwise the same source build. Both run `meson test` and `swift test`; a failed test fails the image.

The first build downloads the Swift tarball (~1 GB) and compiles the engine twice (meson + SwiftPM). Later builds reuse those layers unless `scripts/` or `packaging/deps/` changed.

This does **not** start a compositor or look at pixels. It answers "do the packages and the two build systems still work on a clean Debian/Arch".

## VM

### Arch Linux build check

`scripts/install-deps.sh --vm-host` installs the QEMU host tools and OVMF
firmware. Run the headless guest in one terminal. The first run downloads the
Arch cloud image and creates a guest disk and SSH key under `.vm/arch`.

```sh
scripts/vm-arch run
```

Once the guest has booted, use another terminal to build LavaUI and run the
Meson tests, connect to the guest, or power it off.

```sh
scripts/vm-arch check
scripts/vm-arch ssh
scripts/vm-arch ssh sudo poweroff
```

The first check copies the local checkout's tracked source files and initialized
submodules into `~/LavaUI`. Later checks reuse that guest checkout and its build
cache. The latest check is logged to `~/vm-check.log` in the guest. Set
`VM_ARCH_DIR=.vm/arch-fresh` for both `run` and `check` to test with a fresh
guest disk. Set `VM_ARCH_PORT` to use a different SSH port if needed.

The default console username and password are both `builder`. SSH uses the
VM key. If a guest was created before the console password was added, set
it through SSH with `sudo passwd builder`.

Install the guest's VirtIO Vulkan driver before using the graphical display.

```sh
scripts/vm-arch ssh
sudo pacman -S --needed vulkan-virtio
sudo poweroff
```

From the host's graphical session, run `scripts/vm-arch run --gui`. In the
QEMU window, log in and start LavaUI from that console.

```sh
cd ~/LavaUI
./compositor/scripts/start-lava-compositor --vm
```

The `--vm` launcher uses wlroots' GLES2 renderer through Zink so it and
LavaUI's Vulkan canvas share the guest's Venus driver. It also draws the
cursor into the guest framebuffer so it appears in the QEMU window.

The window uses QEMU's SDL OpenGL display and a VirtIO GPU with Venus. On an
Arch host the QEMU modules are `qemu-ui-sdl` and
`qemu-hw-display-virtio-vga-gl`. Press Ctrl+Alt+G to release QEMU's grab.

### Ubuntu compositor VM

A QEMU guest that is Ubuntu 24.04 on purpose: oldest glibc Swift still publishes, and the Debian-family path that has to compile wlroots 0.19.

```sh
scripts/install-deps.sh --vm-host
scripts/vm-init
scripts/vm-run
```

First boot downloads build deps, wlroots, Swift and NPRPC — several minutes, watch the serial console. The graphical window is the compositor's DRM output on virtio-gpu (GLES2: virtio's Vulkan is not something we rely on). User `dev` / password `dev`, SSH on localhost:2222.

```sh
scripts/vm-ssh sudo journalctl -u lava-compositor -f
scripts/vm-ssh sudo systemctl restart lava-compositor   # rsync + rebuild
```

The source tree is 9p-mounted read-only. Restarting the unit copies it to `/opt/lava` and runs `scripts/bootstrap.sh --release` again. Reset the guest with `rm .vm/lava.qcow2 && scripts/vm-init`.

`compositor/scripts/vm-*` still work; they exec these.

## What this does not do

- It does not package `.deb` / `.pkg.tar`. `packaging/install.sh` is XDG desktop entries for a tree you already built.
- It does not install a display manager or replace the running compositor. `start-lava-compositor` is a DRM session you launch yourself.
- Headless Docker cannot exercise pointer input, decorations, or scanout. That is still a machine with a seat, or this VM's graphical window.
