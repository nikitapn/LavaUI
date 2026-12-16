# Installing Lava

[Getting started](getting-started.md) is the short version. This page is what
the install script does, step by step, and how the install is tested.

A Debian or Arch machine should be able to clone this repo, run one script,
and end up with the Lava desktop: the compositor and the apps, built for
release. NPRPC is a second GitHub repo — fetched into `third-party/nprpc`, not
vendored — because the control plane is optional: windowed LavaUI still builds
without it.

```sh
git -c url.https://github.com/.insteadOf=git@github.com: \
    clone --recurse-submodules https://github.com/nikitapn/LavaUI.git
cd LavaUI
./scripts/bootstrap.sh --yes
```

`bootstrap.sh` is four steps that can also be run on their own:

| Step | Script | What |
|---|---|---|
| 1 | `scripts/install-deps.sh` | Distro packages. Builds wlroots 0.19 into `/usr/local` when the distro does not have it (Debian 13 / Ubuntu 24.04 still ship 0.17/0.18; Arch extra has moved on to 0.20). Ubuntu 24.04 also gets `g++-14`: the default is GCC 13, which cannot parse nprpc's C++23 `this Self&`. |
| 2 | `scripts/install-swift.sh` | Reuses Swift 6.3+ or a suitable Arch package. The fallback is the Swift 6.4.3 Ubuntu 24.04 tarball from swift.org. On Arch the script installs the compatibility packages and adapts that toolchain to Arch's ncurses libraries. |
| 3 | `scripts/fetch-nprpc.sh` + `scripts/build-nprpc.sh` | Clone https://github.com/nikitapn/nprpc (or reuse `../nprpc`) and build `libnprpc.so` with the transports used by the desktop and remote workspaces. |
| 4 | Meson, SwiftPM and `packaging/install.sh` | Builds the compositor in `build-release/` and the apps in `.build/release`. Installs the apps' desktop entries and icons for the current user. |

`--no-nprpc` skips the control plane. `--no-swift` stops after the C++ compositor. `--deps-only` is just the packages. `--check` runs `scripts/check-env.sh`.

A sibling checkout at `../nprpc` — the layout this repo was developed with — is still found automatically. `fetch-nprpc.sh` will symlink it into `third-party/nprpc` so meson does not need `-Dnprpc_root=`.

Bootstrap installs XDG desktop entries, icons, and links in `~/.local/bin`
for the build it just finished. Use `--no-install` for a build-only run.
Run the installer separately to register the default file handlers and set up
the index service:

```sh
packaging/install.sh
```

It installs from `.build/release` and `build-release`, the build bootstrap
just made.

Use `compositor/scripts/start-lava-compositor` to start a DRM session, and
`compositor/scripts/dev-run -r` for a nested Wayland session. Bootstrap builds
release only; `dev-run` without `-r` builds and runs a debug compositor in
`build/` for working on Lava itself.

## Packages

Canonical lists are `packaging/deps/debian.txt` and `packaging/deps/arch.txt`. `scripts/install-deps.sh --list` prints what this machine would install.

They cover four groups, not just the engine:

- **canvas / LavaUI** — Vulkan, GLFW, FreeType, HarfBuzz, GLib, libdbusmenu-glib, librsvg, cairo, X11, libdrm, Boost.Stacktrace
- **compositor** — wlroots 0.19, wayland, xkbcommon, pixman, libseat, libinput, libdisplay-info, libliftoff, libsystemd, seatd, Xwayland
- **NPRPC** — Boost headers + program_options
- **apps** — libpulse (panel volume), libarchive (LavaExplorer's archives), libzstd (Forge voxel pages), xxHash (Forge source IDs)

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
QUIC and HTTP/3 transports. TLS uses the BoringSSL revision pinned by NPRPC.
Set `NPRPC_USE_BORINGSSL=OFF` to build with system OpenSSL 3.5 or newer.
The script also builds `npidl` for `scripts/gen_stubs.sh`.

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

Debian 13 (Trixie) and Arch Linux have the same QEMU workflow. Install the
host tools and OVMF firmware once, then boot a guest.

```sh
scripts/install-deps.sh --vm-host
scripts/vm-debian run
```

The first run downloads the distribution's cloud image and creates a disk and
SSH key. Run `scripts/vm-debian init` to prepare those files without booting.
In a second terminal, wait for provisioning to finish, then build LavaUI and
run the Meson tests.

```sh
scripts/vm-debian ssh cloud-init status --wait
scripts/vm-debian check
scripts/vm-debian ssh
```

For Arch, use `scripts/vm-arch` with the same commands. The first `check`
copies the local checkout's tracked files and initialized submodules to
`~/LavaUI`. Later checks reuse that guest checkout and its build cache.
The latest log is `~/vm-check.log` in the guest.

| Guest | Default disk directory | SSH port on localhost | Overrides |
| --- | --- | --- | --- |
| Debian 13 | `.vm/debian` | 2271 | `VM_DEBIAN_DIR`, `VM_DEBIAN_PORT` |
| Arch Linux | `.vm/arch` | 2269 | `VM_ARCH_DIR`, `VM_ARCH_PORT` |

Set the directory override on each command to use a fresh guest disk.
`VM_CPUS` and `VM_MEMORY` set guest resources. The console username and
password are both `builder`. SSH uses the VM key. For older Arch guests,
set the console password with `scripts/vm-arch ssh sudo passwd builder`.

### Graphical session

For Debian 13, install the Mesa packages from `trixie-backports` inside
the guest. Trixie's stock Mesa 25.0.7 fails to export the VirtIO display
buffers in this setup. Enable `trixie-backports` in APT if it is absent
from the guest's sources.

```sh
sudo apt-get update
sudo apt-get install --no-remove \
    mesa-vulkan-drivers/trixie-backports libgl1-mesa-dri/trixie-backports \
    libegl-mesa0/trixie-backports libgbm-dev/trixie-backports \
    libglx-mesa0/trixie-backports
```

For Arch, install the guest driver with
`sudo pacman -S --needed vulkan-virtio`.

If the VM is running headlessly, shut it down before starting it with a
window. From the host's graphical session, run:

```sh
scripts/vm-debian ssh sudo poweroff
scripts/vm-debian run --gui
```

Log in from the QEMU window and start the compositor there.

```sh
cd ~/LavaUI
./compositor/scripts/start-lava-compositor --vm
```

LavaUI's Vulkan canvas and wlroots' GLES2 renderer share the guest's Venus
driver through Zink. The compositor draws the cursor into the guest
framebuffer. On an Arch host the QEMU display modules are `qemu-ui-sdl`
and `qemu-hw-display-virtio-vga-gl`. Press Ctrl+Alt+G to release QEMU's grab.

## What this does not do

- It does not package `.deb` / `.pkg.tar`. `packaging/install.sh` is XDG desktop entries for a tree you already built.
- It does not install a display manager or replace the running compositor. `start-lava-compositor` is a DRM session you launch yourself.
- Headless Docker cannot exercise pointer input, decorations, or scanout. That is still a machine with a seat, or this VM's graphical window.
