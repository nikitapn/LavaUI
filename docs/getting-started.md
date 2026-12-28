# Getting started

Lava is a desktop for Linux: a Wayland compositor, a panel, a dock and the
everyday apps, all written with LavaUI. This page installs it, then sets up an
app of your own that runs on it.

## Install Lava

You need Debian 13 or Arch Linux and a GPU with a Vulkan driver.

```bash
git -c url.https://github.com/.insteadOf=git@github.com: \
    clone --recurse-submodules https://github.com/nikitapn/LavaUI.git
cd LavaUI
./scripts/bootstrap.sh --yes
```

The script installs the system packages and a Swift toolchain, then builds the
desktop and its apps. The first run takes a while, mostly compiling. The apps
then appear in your application menu.

## Start the desktop

To try Lava in a window inside the desktop you already use:

```bash
compositor/scripts/dev-run -r
```

To use it as your desktop, switch to a text console (Ctrl+Alt+F3), log in, and
run:

```bash
cd LavaUI
compositor/scripts/start-lava-compositor
```

The first time, it asks which GPU and keyboard layout to use.

## LavaUI on a Mac

LavaUI apps run on macOS 15 or later in ordinary windows, drawn by the same
Vulkan engine through MoltenVK. The desktop itself (compositor, panel, dock) is
Linux only, and so are LavaShot and LavaFind, which are part of it. LavaForge is
not ported yet.

```bash
brew install molten-vk vulkan-loader vulkan-headers glfw freetype harfbuzz \
    fontconfig pkgconf libarchive libgit2 ripgrep
git submodule update --init
```

LavaUI links [NPRPC](https://github.com/nikitapn/nprpc), which is built first,
beside this checkout, in the folder `swift build` looks in:

```bash
cd ..
git -c url.https://github.com/.insteadOf=git@github.com: \
    clone --recurse-submodules https://github.com/nikitapn/nprpc.git
cd nprpc
brew install boost cmake ninja
cmake -G Ninja -S . -B .build_relwith_debinfo -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DNPRPC_BUILD_JS=OFF -DNPRPC_BUILD_TESTS=OFF \
    -DNPRPC_USE_BORINGSSL=ON -DNPRPC_ENABLE_QUIC=ON -DNPRPC_ENABLE_HTTP3=ON
cmake --build .build_relwith_debinfo
BUILD_DIR=.build_relwith_debinfo nprpc_swift/gen_stubs.sh
cd ../LavaUI
NPIDL=../nprpc/.build_relwith_debinfo/npidl/npidl scripts/gen_stubs.sh
```

For an NPRPC built in another folder, set `NPRPC_BUILD_DIR` to its name; without
either, the build ends in `library 'nprpc.1' not found`. Then:

```bash
swift run HelloWorld
swift run LavaEditor path/to/a/project
swift run LavaTerm          # LavaCalc, LavaView, LavaWeather, TraceLoom, LavaPass, LavaSpotify
```

Three more apps are built when their libraries are there:

```bash
brew install poppler        # LavaPDF
brew install mpv            # LavaPlayer
brew install curl libssh2   # LavaExplorer: the system's curl has no SFTP
```

LavaPass and LavaExplorer keep passwords in the Keychain. LavaPlayer draws its
video through mpv's software renderer. LavaSpotify plays on a Spotify Connect
device through the Web API, since spotifyd is controlled over D-Bus.

LavaEditor's project search needs `ripgrep`, and agents that outlive its window
need `tmux`. Its settings are in `~/Library/Application Support/LavaEditor`.
Command does what Control does for menus, the clipboard and links under the
pointer; in its terminal Command+C and V are the clipboard's and Control+C is
the program's.

The windows have no title bar: each app draws its own close, minimize and
maximize buttons, and is moved by its toolbar. `LAVA_FRAME=server` brings the
system's title bar back. An app of yours gets the same from `LavaHost.open`, and
draws `WindowControls()` and marks what it is dragged by with `.windowDrag()`.

Files are dragged as Finder drags them, in and out of any app that uses
`.onFileDrag` and `.onDrop`: moved on the same disk and copied to another, with
Option to copy and Command to move. A drag with the right button, which asks on
landing, stays within its window.

### Installing the apps

To have them as apps, for Finder, the Dock and Spotlight:

```bash
packaging/macos/install.sh                        # all of them, in ~/Applications
packaging/macos/install.sh LavaExplorer LavaTerm  # these two
packaging/macos/make-app.sh --all -o FOLDER       # the bundles, somewhere else
```

Run it again to update them; one that is open has to be quit and reopened. To remove one,
drag it to the Trash. Finder offers them under Open With for the files each one
reads, and changes no default you have: for that, choose the app in a file's Get
Info and press Change All. A kind of file no other app opens, such as `.mkv` or
`.kdbx` on a new Mac, does open in them. LavaExplorer's "Open Terminal Here" starts LavaTerm when
it is installed, else Terminal.

Each app carries its libraries, MoltenVK and resources, and needs neither this
checkout nor Homebrew. It runs on the macOS its libraries were built for and
later, and Homebrew's are built for the system they were installed on; the
script prints which that is. They are signed ad hoc: fine on the Mac that made
them, while a downloaded copy would be stopped by Gatekeeper. macOS knows such
an app by its exact contents, so after an update it asks again for access to
folders and to passwords saved in the Keychain.

Files and folders open in it from Finder's Open With or dropped on its Dock
icon. `ripgrep`, language servers and `tmux` are still the ones installed on
the Mac, found on the `PATH` of your login shell. Opening remote folders is
left out of the app: the host program it would copy over is not in it.

`CANVAS_VK_VALIDATION=1` works here too, with `brew install
vulkan-validationlayers` and its directories named:

```bash
export VK_LAYER_PATH=/opt/homebrew/opt/vulkan-validationlayers/share/vulkan/explicit_layer.d
export DYLD_LIBRARY_PATH=/opt/homebrew/opt/vulkan-validationlayers/lib
```

## Your first app

A LavaUI app is a Swift package. Create one next to the `LavaUI` folder:

```bash
mkdir MyApp && cd MyApp
swift package init --type executable
```

Replace `Package.swift` with this:

```swift
// swift-tools-version: 6.0
import PackageDescription

let package = Package(
    name: "MyApp",
    dependencies: [
        .package(path: "../LavaUI"),
    ],
    targets: [
        .executableTarget(
            name: "MyApp",
            dependencies: [
                .product(name: "LavaUI", package: "LavaUI"),
                .product(name: "LavaHost", package: "LavaUI"),
            ],
            // LavaUI's engine is C++, and Swift calls it directly.
            swiftSettings: [.interoperabilityMode(.Cxx)]
        ),
    ],
    cxxLanguageStandard: .gnucxx2b
)
```

Replace the file in `Sources/MyApp` with `main.swift`:

```swift
import Foundation
import LavaHost
import LavaUI

struct Counter: View {
    @State private var count = 0

    var body: some View {
        VStack(padding: 16, spacing: 8) {
            // On Lava, an app draws its own window buttons.
            if WindowBridge.drawsOwnChrome {
                WindowControls()
            }
            Text("Count: \(count)", color: .accent)
            HStack(spacing: 8) {
                Button("Increment") { count += 1 }
                Button("Reset") { count = 0 }
            }
        }
        .windowDrag() // the empty space moves the window
    }
}

guard let editor = LavaHost.open(title: "My App", width: 480, height: 320) else {
    exit(1)
}
LavaHost.run(editor: editor) {
    Counter()
}
```

Run it:

```bash
swift run MyApp
```

The first build compiles the engine and takes a few minutes. Later builds are
quick.

Started from a terminal on the Lava desktop, the app opens as a Lava window.
Anywhere else, it opens a window of its own. Changing `count` redraws only
what reads it, and an idle app uses no CPU.

## Without the desktop

LavaUI also works on its own, on any Linux desktop. Then you only need the
packages and the toolchain, not the compositor:

```bash
./scripts/install-deps.sh --yes
./scripts/install-swift.sh
```

Depend on the package by URL instead of by path, and use only the `LavaUI`
product, with `LavaApp.open` and `LavaApp.run`:

```swift
.package(url: "https://github.com/nikitapn/LavaUI.git", branch: "main"),
```

## Where next

- [API guide](api.md): layout, modifiers, lists and input, images, theming
  and animation.
- [SwiftUI parity](swiftui-parity.md): what carries over from SwiftUI.
- [Installing Lava](install.md): what the install script does, step by step,
  and the Docker and VM test setups.
- The API reference, generated from the source, is in the sidebar.
