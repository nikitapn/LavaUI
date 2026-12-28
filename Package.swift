// swift-tools-version: 6.0

import Foundation
import PackageDescription

// ── Optional control plane (NPRPC) ────────────────────────────────────────
//
// The compositor's control plane — naming fonts and textures, attaching a
// window to a client's draw arena — is RPC-shaped, and NPRPC does a
// shared-memory round trip in ~7 µs. But `nprpc_swift` builds with
// `.unsafeFlags`, which SwiftPM permits only for path dependencies, and which
// propagate to anything depending on it. So it is wired in here rather than
// under LavaUI: LavaUI must stay free of unsafe flags to remain usable as a
// GitHub dependency, and the control plane belongs above the UI framework
// anyway.
//
// Detected rather than required, because windowed LavaUI apps do not need it.
// Same search order as meson and scripts/lib/lava.sh: NPRPC_SWIFT_PATH, then
// a clone at third-party/nprpc, then a sibling checkout at ../nprpc.
let nprpcPath: String = {
    if let env = ProcessInfo.processInfo.environment["NPRPC_SWIFT_PATH"], !env.isEmpty {
        return env
    }
    let repo = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
    let candidates = [
        repo.appendingPathComponent("third-party/nprpc/nprpc_swift").path,
        repo.deletingLastPathComponent().appendingPathComponent("nprpc/nprpc_swift").path,
    ]
    for path in candidates {
        if FileManager.default.fileExists(atPath: path + "/Package.swift") {
            return path
        }
    }
    return candidates[0]
}()
let haveNprpc = FileManager.default.fileExists(atPath: nprpcPath + "/Package.swift")

let interopCxx: [SwiftSetting] = [.interoperabilityMode(.Cxx)]
// For LavaGuestRuntime and every C++-interop target that imports it. With
// C++ interop on, WasmKit's C header (_CWasmKit.h) is read as C++, which has
// no `_Bool`; an internal import does not keep it from clients.
let wasmKitUnderCxx: [SwiftSetting] = [.unsafeFlags(["-Xcc", "-D_Bool=bool"])]

// WasmKit, the interpreter extension guests run in: built from source, or —
// when `scripts/prebuild-wasmkit.sh` has left a release build of this same
// version in third-party/wasmkit-prebuilt/out — that build, in debug builds
// as well as release. An interpreter compiled at -Onone runs guests about
// fifty times slower (the parity demo's frames: 135–385 ms, against 2–10 ms),
// and SwiftPM cannot optimise one dependency inside a debug build. A static
// archive, so nothing changes at run time and a binary copied elsewhere — the
// remote host, over ssh — needs nothing beside it.
let wasmKitVersion: Version = "0.5.0"
let wasmKitPrebuilt: String? = {
    if ProcessInfo.processInfo.environment["LAVA_WASMKIT"] == "source" { return nil }
    let out = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .appendingPathComponent("third-party/wasmkit-prebuilt/out").path
    // Another version's modules would build and run the wrong WasmKit.
    guard let stamp = try? String(contentsOfFile: out + "/wasmkit-version", encoding: .utf8),
          stamp.trimmingCharacters(in: .whitespacesAndNewlines) == "\(wasmKitVersion)",
          FileManager.default.fileExists(atPath: out + "/libWasmKitPrebuilt.a")
    else { return nil }
    return out
}()
/// WasmKit's products, when they are built from source; nothing when the
/// prebuilt archive stands in for them.
func wasmKit(_ products: String...) -> [Target.Dependency] {
    wasmKitPrebuilt == nil ? products.map { .product(name: $0, package: "WasmKit") } : []
}
/// The prebuilt modules, for every target: one that imports a module that
/// imports WasmKit has to find WasmKit's modules too. Added to all of them at
/// the end of this file.
let wasmKitImport: [SwiftSetting] = wasmKitPrebuilt.map {
    [.unsafeFlags(["-I", $0 + "/Modules", "-Xcc", "-fmodule-map-file=" + $0 + "/include/_CWasmKit/module.modulemap"])]
} ?? []
/// The archive, on the targets that use WasmKit; the link of every product
/// above them takes it from there.
let wasmKitLink: [LinkerSetting] = wasmKitPrebuilt.map { [.unsafeFlags([$0 + "/libWasmKitPrebuilt.a"])] } ?? []

// Use the host parser already shipped by compatible Swift toolchains.
let swiftSyntaxHost: String = {
    let search = (ProcessInfo.processInfo.environment["PATH"] ?? "").components(separatedBy: ":")
    let compiler = ProcessInfo.processInfo.environment["SWIFT_EXEC"]
        ?? search.map { $0 + "/swiftc" }.first(where: FileManager.default.isExecutableFile(atPath:))
        ?? "/usr/bin/swiftc"
    return URL(fileURLWithPath: compiler).resolvingSymlinksInPath().deletingLastPathComponent()
        .appendingPathComponent("../lib/swift/host").standardizedFileURL.path
}()
let haveSwiftParser = ["SwiftParser", "SwiftSyntax"].allSatisfy {
    FileManager.default.fileExists(atPath: swiftSyntaxHost + "/" + $0 + ".swiftmodule")
}
let syntaxSettings: [SwiftSetting] = haveSwiftParser ? [.unsafeFlags(["-I", swiftSyntaxHost])] : []
let syntaxLinker: [LinkerSetting] = haveSwiftParser
    ? [.unsafeFlags(["-L", swiftSyntaxHost, "-Xlinker", "-rpath", "-Xlinker", swiftSyntaxHost])] : []

// ── Tracy, decided when the package is built ───────────────────────────────
//
// `LAVA_TRACY=1 swift build` compiles Tracy's client (the submodule
// third-party/tracy) in, on demand: it listens for the profiler but records
// nothing until one connects, so a binary left running all day does not grow
// a queue nobody reads. `LAVA_TRACY=full` records from the first instruction
// instead, for startup. Anything else, or unset, leaves Tracy out entirely —
// the shim in `canvas/trace/` is then empty functions, no thread or socket
// exists, and `Trace.zone` in LavaUI is just its closure.
let tracyMode = ProcessInfo.processInfo.environment["LAVA_TRACY"] ?? ""
let tracyEnabled = tracyMode == "1" || tracyMode == "on" || tracyMode == "full"
if tracyEnabled {
    let client = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .appendingPathComponent("third-party/tracy/public/TracyClient.cpp").path
    if !FileManager.default.fileExists(atPath: client) {
        fatalError("LAVA_TRACY needs the Tracy submodule: git submodule update --init third-party/tracy")
    }
}
// Tracy timestamps with `rdtsc` unless told otherwise, which is only right
// where every core's counter agrees. Where the kernel found they do not, it
// stops using the TSC itself and says so in its clocksource — and Tracy's
// zones then jump by the warp whenever a thread changes core. Follow the
// kernel; `LAVA_TRACY_TIMER=tsc` or `=fallback` overrides. Takes
// TRACY_DISALLOW_HW_TIMER rather than TRACY_TIMER_FALLBACK because the latter
// still reads rdtsc whenever CPUID calls the TSC invariant.
let tracyTimer: String = {
    if let forced = ProcessInfo.processInfo.environment["LAVA_TRACY_TIMER"], !forced.isEmpty {
        return forced
    }
    let path = "/sys/devices/system/clocksource/clocksource0/current_clocksource"
    guard let source = try? String(contentsOfFile: path, encoding: .utf8) else { return "tsc" }
    return source.trimmingCharacters(in: .whitespacesAndNewlines) == "tsc" ? "tsc" : "fallback"
}()
// TRACY_ONLY_LOCALHOST: by default the client listens on every interface,
// serving the process's strings, timings and call sites.
let tracyDefines: [CXXSetting] = !tracyEnabled ? [] : [
    .define("TRACY_ENABLE"),
    .define("TRACY_ONLY_LOCALHOST"),
] + (tracyMode == "full" ? [] : [.define("TRACY_ON_DEMAND")])
  + (tracyTimer == "fallback" ? [.define("TRACY_DISALLOW_HW_TIMER")] : [])
let tracyCxxSettings: [CXXSetting] = !tracyEnabled ? [] : [
    .headerSearchPath("../../third-party/tracy/public"),
] + tracyDefines
let lavaUISwiftSettings: [SwiftSetting] = [
    .interoperabilityMode(.Cxx, .when(platforms: [.linux, .macOS])),
] + (tracyEnabled ? [.define("LAVA_TRACY", .when(platforms: [.linux]))] : [])

// ── Canvas C++ sources (mirrors canvas/meson.build) ────────────────────────
let yogaSources: [String] = [
    "include/yoga/YGConfig.cpp",
    "include/yoga/YGEnums.cpp",
    "include/yoga/YGNode.cpp",
    "include/yoga/YGNodeLayout.cpp",
    "include/yoga/YGNodeStyle.cpp",
    "include/yoga/YGPixelGrid.cpp",
    "include/yoga/YGValue.cpp",
    "include/yoga/algorithm/AbsoluteLayout.cpp",
    "include/yoga/algorithm/Baseline.cpp",
    "include/yoga/algorithm/Cache.cpp",
    "include/yoga/algorithm/CalculateLayout.cpp",
    "include/yoga/algorithm/FlexLine.cpp",
    "include/yoga/algorithm/PixelGrid.cpp",
    "include/yoga/config/Config.cpp",
    "include/yoga/debug/AssertFatal.cpp",
    "include/yoga/debug/Log.cpp",
    "include/yoga/event/event.cpp",
    "include/yoga/node/LayoutResults.cpp",
    "include/yoga/node/Node.cpp",
]

// GLib's D-Bus menus and dma-buf's format names. The sources that use them are
// stubs elsewhere, and so is any need for the libraries.
let canvasLinuxLibraries: [Target.Dependency] = {
    #if os(Linux)
    ["CGIO", "CDbusMenu", "CDrm"]
    #else
    []
    #endif
}()

let canvasEngineSources: [String] = [
    "application.cpp",
    "bridge/canvas_engine.cpp",
    "ipc/draw_arena.cpp",
    "ipc/pixel_arena.cpp",
    "menu/app_menu.cpp",
    "menu/glib_wait.cpp",
    "menu/menu_import.cpp",
    "menu/notification.cpp",
    "menu/status_notifier.cpp",
    "render/blur_pass.cpp",
    "render/dmabuf_image.cpp",
    "render/exif.cpp",
    "render/imported_dmabuf.cpp",
    "render/font.cpp",
    "render/font_key.cpp",
    "render/frame_damage.cpp",
    "render/gpu_trace.cpp",
    "render/gpu_ledger.cpp",
    "render/gpu_report.cpp",
    "render/image_atlas.cpp",
    "render/image_load.cpp",
    "render/png_encode.cpp",
    "render/quad_renderer.cpp",
    "render/raw_preview.cpp",
    "render/shaders.cpp",
    "render/svg_image.cpp",
    "render/text_renderer.cpp",
    "render/texture_manager.cpp",
    "render/render_device.cpp",
    "render/render_window.cpp",
    "util/cout_ext.cpp",
    "util/stack_trace.cpp",
    "util/util.cpp",
    "window/app_window.cpp",
    "window/canvas_window.cpp",
    "window/window_platform.cpp",
]

var packageDependencies: [Package.Dependency] = [
    // LavaForge's script SDK: a package of its own so that a project's
    // scripts build against it alone. The engine takes only its C header.
    .package(path: "ForgeSDK"),
    .package(url: "https://github.com/shadone/KDBXKit.git", exact: "1.3.0"),
    .package(url: "https://github.com/tree-sitter/tree-sitter", exact: "0.25.10"),
    // Python 0.23.6 explicitly compiles its indentation scanner. The 0.25.0
    // manifest looks for the scanner relative to the caller's working directory.
    // Match these grammar releases' bindings URL; GitHub redirects to tree-sitter.
    .package(url: "https://github.com/ChimeHQ/SwiftTreeSitter", exact: "0.10.0"),
    .package(url: "https://github.com/tree-sitter/tree-sitter-python.git", exact: "0.23.6"),
    .package(url: "https://github.com/tree-sitter/tree-sitter-c.git", exact: "0.23.6"),
    .package(url: "https://github.com/tree-sitter/tree-sitter-cpp.git", exact: "0.23.4"),
    // The WASM runtime extension views and models run in (docs/adr/adr-001
    // and docs/adr/adr-004). Declared even when the prebuilt archive is used
    // (`wasmKitPrebuilt`), so Package.resolved does not depend on whether a
    // machine has run the prebuild.
    .package(url: "https://github.com/swiftwasm/WasmKit.git", exact: wasmKitVersion),
]
if haveNprpc {
    packageDependencies.append(.package(path: nprpcPath))
}

var products: [Product] = [
    .executable(name: "HelloWorld", targets: ["HelloWorld"]),
    .executable(name: "TraceLoom", targets: ["TraceLoomApp"]),
    .executable(name: "LavaSpotify", targets: ["SpotifyApp"]),
    .executable(name: "LavaWeather", targets: ["WeatherApp"]),
    .executable(name: "LavaCalc", targets: ["LavaCalcApp"]),
    .executable(name: "LavaView", targets: ["LavaViewApp"]),
    .executable(name: "LavaPDF", targets: ["LavaPDFApp"]),
    .executable(name: "LavaPlayer", targets: ["LavaPlayerApp"]),
    .executable(name: "LavaShot", targets: ["LavaShotApp"]),
    .executable(name: "LavaExplorer", targets: ["LavaExplorerApp"]),
    .executable(name: "LavaPass", targets: ["LavaPassApp"]),
    .executable(name: "LavaTerm", targets: ["LavaTermApp"]),
    .executable(name: "LavaEditor", targets: ["LavaEditor"]),
    .executable(name: "LavaBench", targets: ["LavaBench"]),
    .executable(name: "LavaSurface", targets: ["LavaSurface"]),
    .executable(name: "LavaPanel", targets: ["LavaPanel"]),
    .executable(name: "LavaDock", targets: ["LavaDock"]),
    .executable(name: "LavaSettings", targets: ["LavaSettings"]),
    .executable(name: "LavaDebug", targets: ["LavaDebug"]),
    .executable(name: "LavaFind", targets: ["LavaFind"]),
    .executable(name: "LavaLauncher", targets: ["LavaLauncher"]),
    .executable(name: "LavaSwitcher", targets: ["LavaSwitcher"]),
    .executable(name: "LavaContextMenu", targets: ["LavaContextMenu"]),
    .executable(name: "LavaLock", targets: ["LavaLock"]),
    .executable(name: "LavaChooser", targets: ["LavaChooser"]),
    .executable(name: "lavactl", targets: ["LavaCtl"]),
    .library(name: "CxxCanvas", targets: ["CxxCanvas"]),
    .library(name: "CYoga", targets: ["CYoga"]),
    .library(name: "CTracy", targets: ["CTracy"]),
    .library(name: "CanvasResources", targets: ["CanvasResources"]),
    .library(name: "LavaUI", targets: ["LavaUI"]),
    .library(name: "LavaBinaryCoding", targets: ["LavaBinaryCoding"]),
    .library(name: "LavaUIGuest", targets: ["LavaUIGuest"]),
    .library(name: "LavaModelGuest", targets: ["LavaModelGuest"]),
    .library(name: "LavaJSONRPC", targets: ["LavaJSONRPC"]),
    .library(name: "LavaJSONStream", targets: ["LavaJSONStream"]),
    .library(name: "LavaLanguageServer", targets: ["LavaLanguageServer"]),
    .library(name: "LavaExtensionProtocol", targets: ["LavaExtensionProtocol"]),
    .library(name: "LavaGuestHost", targets: ["LavaGuestHost"]),
    .library(name: "LavaGuestRuntime", targets: ["LavaGuestRuntime"]),
    .library(name: "LavaModelRuntime", targets: ["LavaModelRuntime"]),
    .library(name: "LavaHost", targets: ["LavaHost"]),
    .library(name: "LavaText", targets: ["LavaText"]),
    .library(name: "LavaMenu", targets: ["LavaMenu"]),
    .library(name: "LavaShell", targets: ["LavaShell"]),
    .library(name: "TraceLoomCore", targets: ["TraceLoomCore"]),
    .library(name: "SpotifyCore", targets: ["SpotifyCore"]),
    .library(name: "LavaTermCore", targets: ["LavaTermCore"]),
    .library(name: "LavaTerminal", targets: ["LavaTerminal"]),
    .library(name: "WeatherCore", targets: ["WeatherCore"]),
    .library(name: "LavaCalcCore", targets: ["LavaCalcCore"]),
    .library(name: "LavaViewCore", targets: ["LavaViewCore"]),
    .library(name: "LavaImageViewer", targets: ["LavaImageViewer"]),
    .library(name: "LavaDiffCore", targets: ["LavaDiffCore"]),
    .library(name: "LavaAgentCore", targets: ["LavaAgentCore"]),
    .library(name: "LavaGitCore", targets: ["LavaGitCore"]),
    .library(name: "LavaProjectCore", targets: ["LavaProjectCore"]),
    .library(name: "LavaLSPCore", targets: ["LavaLSPCore"]),
    .library(name: "LavaEditorSettings", targets: ["LavaEditorSettings"]),
    .library(name: "LavaFindCore", targets: ["LavaFindCore"]),
    .library(name: "LavaShotCore", targets: ["LavaShotCore"]),
    .library(name: "LavaExplorerCore", targets: ["LavaExplorerCore"]),
    .library(name: "LavaArchive", targets: ["LavaArchive"]),
    .library(name: "LavaPDFCore", targets: ["LavaPDFCore"]),
    .library(name: "LavaPlayerCore", targets: ["LavaPlayerCore"]),
]

#if os(macOS)
let homebrew = ["/opt/homebrew", "/usr/local"].first { FileManager.default.fileExists(atPath: $0 + "/bin/brew") }
    ?? "/opt/homebrew"
/// Homebrew's folder, for headers and libraries whose pkg-config file does not
/// name it: not on the compiler's path as /usr/include is on Linux. For targets
/// only the apps here use; LavaUI itself stays free of unsafe flags.
let localC: [CSetting] = [.unsafeFlags(["-I" + homebrew + "/include"])]
let localCxx: [CXXSetting] = [.unsafeFlags(["-I" + homebrew + "/include"])]
let localSwift: [SwiftSetting] = [.unsafeFlags(["-Xcc", "-I" + homebrew + "/include"])]
let localLink: [LinkerSetting] = [.unsafeFlags(["-L" + homebrew + "/lib"])]
/// Linked to on macOS where Linux has libsecret.
let keyring: [Target.Dependency] = ["CLavaKeychain"]
// The system's curl has no SFTP, and Homebrew keeps its own out of the way.
let remoteCSettings: [CSetting] = [.unsafeFlags(["-I" + homebrew + "/opt/curl/include"])] + localC
let remoteLink: [LinkerSetting] = [.unsafeFlags(["-L" + homebrew + "/opt/curl/lib", "-L" + homebrew + "/lib"]),
                                   .linkedLibrary("curl"), .linkedLibrary("ssh2")]
#else
let localC: [CSetting] = [], localCxx: [CXXSetting] = []
let localSwift: [SwiftSetting] = [], localLink: [LinkerSetting] = []
let keyring: [Target.Dependency] = ["CSecret"]
let remoteCSettings: [CSetting] = []
let remoteLink: [LinkerSetting] = [
    .linkedLibrary("curl"),
    .linkedLibrary("secret-1"),
    .linkedLibrary("ssh2"),
    .linkedLibrary("glib-2.0"),
    .linkedLibrary("gobject-2.0"),
]
#endif

var targets: [Target] = [
    // ── Canvas C++ engine, Yoga layout, Tracy client & SPIR-V resources ────
    // Checked-in shader bytecode only — no C++. Fonts/images belong on
    // LavaUI / app targets (user-level), not the engine target.
    .target(
        name: "CanvasResources",
        path: "canvas/Sources/CanvasResources",
        resources: [
            .copy("shaders"),
        ]
    ),
    .systemLibrary(
        name: "CFreeType",
        path: "canvas/canvas_swift/Sources/CFreeType",
        pkgConfig: "freetype2",
        providers: [
            .apt(["libfreetype-dev"]),
            .brew(["freetype"]),
        ]
    ),
    .systemLibrary(
        name: "CHarfBuzz",
        path: "canvas/canvas_swift/Sources/CHarfBuzz",
        pkgConfig: "harfbuzz",
        providers: [
            .apt(["libharfbuzz-dev"]),
            .brew(["harfbuzz"]),
        ]
    ),
    .systemLibrary(
        name: "CGLFW",
        path: "canvas/canvas_swift/Sources/CGLFW",
        pkgConfig: "glfw3",
        providers: [
            .apt(["libglfw3-dev"]),
            .brew(["glfw"]),
        ]
    ),
    .systemLibrary(
        name: "CVulkan",
        path: "canvas/canvas_swift/Sources/CVulkan",
        pkgConfig: "vulkan",
        providers: [
            .apt(["libvulkan-dev"]),
            .brew(["vulkan-headers", "vulkan-loader", "molten-vk"]),
        ]
    ),
    .systemLibrary(
        name: "CGIO",
        path: "canvas/canvas_swift/Sources/CGIO",
        pkgConfig: "gio-2.0",
        providers: [
            .apt(["libglib2.0-dev"]),
            .brew(["glib"]),
        ]
    ),
    .systemLibrary(
        name: "CDbusMenu",
        path: "canvas/canvas_swift/Sources/CDbusMenu",
        pkgConfig: "dbusmenu-glib-0.4",
        providers: [
            .apt(["libdbusmenu-glib-dev"]),
        ]
    ),
    // drm_fourcc.h only — no DRM device ioctls. Used by dmabuf export.
    .systemLibrary(
        name: "CDrm",
        path: "canvas/canvas_swift/Sources/CDrm",
        pkgConfig: "libdrm",
        providers: [
            .apt(["libdrm-dev"]),
            .brew(["libdrm"]),
        ]
    ),
    // Yoga (C API for LavaUI layout; symbols owned here).
    .target(
        name: "CYoga",
        path: "canvas/canvas_swift/Sources/CYoga",
        sources: yogaSources,
        publicHeadersPath: "include",
        cxxSettings: [
            .headerSearchPath("include"),
        ],
        linkerSettings: [
            .linkedLibrary("m"),
        ]
    ),
    // Tracy's client, the one copy in the process (canvas/trace/lava_trace.cpp).
    // Always built: without LAVA_TRACY it is a handful of empty functions.
    .target(
        name: "CTracy",
        path: "canvas/trace",
        sources: ["lava_trace.cpp"],
        publicHeadersPath: "include",
        cxxSettings: [
            .headerSearchPath("../../third-party/tracy/public"),
        ] + tracyDefines,
        linkerSettings: [
            .linkedLibrary("dl"),
            .linkedLibrary("pthread"),
        ]
    ),
    // Canvas engine (Vulkan / GLFW / FreeType / HarfBuzz).
    .target(
        name: "CxxCanvas",
        dependencies: [
            "CLavaVma",
            "CFreeType",
            "CHarfBuzz",
            "CGLFW",
            "CVulkan",
            "CTracy",
        ] + canvasLinuxLibraries,
        path: "canvas/src",
        exclude: [
            "main.cpp",
            "shaders",
        ],
        sources: canvasEngineSources,
        publicHeadersPath: "swiftpm/include",
        cxxSettings: [
            .headerSearchPath("."),
            .headerSearchPath("bridge"),
            .headerSearchPath("../../third-party/stb"),
            .headerSearchPath("../../third-party/vma/include"),
            // Tracy.hpp / TracyVulkan.hpp, whose macros are empty
            // without TRACY_ENABLE — see `tracyDefines`.
            .headerSearchPath("../../third-party/tracy/public"),
            .define("CANVAS_HAVE_X11", .when(platforms: [.linux])),
            .define("CANVAS_HAVE_DBUSMENU", .when(platforms: [.linux])),
        ] + tracyDefines,
        linkerSettings: [
            .linkedLibrary("m"),
            .linkedLibrary("X11", .when(platforms: [.linux])),
            .linkedLibrary("boost_stacktrace_basic", .when(platforms: [.linux])),
        ]
    ),

    // Pure text-editing logic: no C++ interop, no Vulkan.
    .target(name: "LavaText"),
    // Application menu IR + DSL. Headless-testable.
    .target(name: "LavaMenu"),
    // What a desktop shell needs to know about the machine it is a shell for:
    // which applications are installed, and which picture belongs to each.
    // Pure Foundation — no engine, no control plane — so it is testable
    // without either. See Sources/LavaShell/DesktopEntry.swift.
    .target(name: "LavaShell", dependencies: ["LavaSystem"]),
    // libpulse client for the panel volume applet (PulseAudio / PipeWire-Pulse).
    .target(
        name: "CPulse",
        path: "Sources/CPulse",
        publicHeadersPath: "include",
        linkerSettings: [
            .linkedLibrary("pulse", .when(platforms: [.linux])),
        ]
    ),
    // sd-bus MPRIS client for the panel media applet (spotifyd and friends).
    .target(
        name: "CMpris",
        path: "Sources/CMpris",
        publicHeadersPath: "include",
        linkerSettings: [
            .linkedLibrary("systemd", .when(platforms: [.linux])),
        ]
    ),
    // Swift façade over CMpris. Shared by the panel and LavaSpotify so
    // transport (next / pause / OpenUri / volume) stays on the session bus.
    .target(
        name: "LavaMpris",
        dependencies: ["CMpris", "LavaUI"],
        swiftSettings: interopCxx
    ),
    .target(name: "TraceLoomCore"),
    .target(name: "SpotifyCore"),
    // The terminal's parser and screen, and the PTY — no engine, so the
    // remote workspace host runs shells with it.
    .target(
        name: "LavaTermCore",
        linkerSettings: [
            .linkedLibrary("util", .when(platforms: [.linux])),
        ]
    ),
    .target(name: "WeatherCore"),
    .target(name: "LavaCalcCore"),
    // Which pictures are next to this one, and where the picture sits in
    // the window. No engine — see Sources/LavaViewCore.
    .target(name: "LavaViewCore"),
    // Line diff, word-level highlights, side-by-side rows. No engine — see
    // Sources/LavaDiffCore.
    .target(name: "LavaDiffCore"),
    // A coding agent's sessions and its stream, as LavaEditor's inline chat
    // drives them: listing, the CLI's JSON lines, the edit it proposes. No
    // UI, no process — Sources/LavaAgentCore.
    .target(name: "LavaAgentCore"),
    // libgit2, for LavaGitCore. Header-only on our side, like CArchive.
    .systemLibrary(
        name: "CGit2",
        pkgConfig: "libgit2",
        providers: [.apt(["libgit2-dev"]), .brew(["libgit2"])]
    ),
    // A git working tree through libgit2: a file at HEAD, status, staging,
    // commits. No engine.
    .target(name: "LavaGitCore", dependencies: ["CGit2", "LavaSystem"]),
    // An editor's project folder: the lazily listed tree and what git says
    // about each row of it. No engine.
    .target(name: "LavaProjectCore", dependencies: [
        "LavaExplorerCore", "LavaGitCore", "LavaExtensionProtocol", "LavaSystem",
    ]),
    // A language server client: JSON-RPC over a child's stdio, document sync,
    // positions. No engine, no UI — tested against a fake server.
    .target(name: "LavaLSPCore", dependencies: ["LavaSystem"]),
    // LavaEditor's hand-edited settings: defaults, then the user's
    // `editor.json`, then a folder's `.lava/settings.json`.
    .target(name: "LavaEditorSettings"),
    .systemLibrary(
        name: "CFontconfig",
        pkgConfig: "fontconfig",
        providers: [.apt(["libfontconfig-dev"]), .brew(["fontconfig"])]
    ),
    .target(name: "LavaFontCore", dependencies: ["CFontconfig"]),
    // What a search row says about a file: size, date, badge, `~` paths,
    // the match highlight. No engine — see Sources/LavaFindCore.
    .target(name: "LavaFindCore"),
    // Selection geometry, the annotation document, and the names of the
    // tools. No engine — the arithmetic a screenshot tool gets wrong is
    // testable without photographing anything.
    .target(name: "LavaShotCore"),
    // Folder listing, sort, history and the FileSource seam. No engine —
    // a file manager that lists the wrong names is a test, not a screenshot.
    .target(name: "LavaPassCore", dependencies: [.product(name: "KDBXKit", package: "KDBXKit")]),
    .target(name: "CLavaPass", dependencies: keyring, publicHeadersPath: "include"),
    // The macOS Keychain, for LavaPass and LavaExplorer's network folders.
    .target(
        name: "CLavaKeychain",
        linkerSettings: [.linkedFramework("Security", .when(platforms: [.macOS])),
                         .linkedFramework("CoreFoundation", .when(platforms: [.macOS]))]
    ),
    .executableTarget(
        name: "LavaPassApp", dependencies: ["LavaUI", "LavaHost", "LavaPassCore", "CLavaPass", "LavaShell", "LavaSystem"],
        swiftSettings: interopCxx
    ),
    .testTarget(
        name: "LavaPassCoreTests", dependencies: ["LavaPassCore", "LavaSystem", .product(name: "KDBXKit", package: "KDBXKit")],
        resources: [.copy("Resources")]
    ),
    .target(name: "LavaPaneCore"),
    // Small differences between Linux and macOS, under the headless code.
    .target(name: "LavaSystem"),
    // FSEvents, for what watches folders with inotify on Linux.
    .target(name: "LavaFolderEvents"),
    .target(name: "LavaExplorerCore", dependencies: [
        "LavaArchive", "LavaPaneCore", "LavaSystem",
        .target(name: "LavaFolderEvents", condition: .when(platforms: [.macOS])),
    ]),
    .target(
        name: "CUDisks",
        publicHeadersPath: "include",
        linkerSettings: [.linkedLibrary("systemd", .when(platforms: [.linux])),
                         .linkedFramework("DiskArbitration", .when(platforms: [.macOS])),
                         .linkedFramework("CoreFoundation", .when(platforms: [.macOS]))]
    ),
    // libarchive, for reading and writing zip, tar and the rest. A system
    // library like CPulse, but header-only on our side: nothing to compile.
    .systemLibrary(
        name: "CArchive",
        path: "Sources/CArchive",
        pkgConfig: "libarchive",
        providers: [.apt(["libarchive-dev"]), .brew(["libarchive"])]
    ),
    // List, extract, create — blocking, for a worker thread. No engine, so
    // hostile archives are a unit test. See Sources/LavaArchive/Archive.swift.
    .target(name: "LavaArchive", dependencies: ["CArchive"]),
    // libcurl for FTP, FTPS and SFTP, and libsecret for the passwords they
    // need. Nothing to compile in either, like CArchive.
    .systemLibrary(
        name: "CCurl",
        path: "Sources/CCurl",
        pkgConfig: "libcurl",
        providers: [.apt(["libcurl4-openssl-dev"])]
    ),
    .systemLibrary(
        name: "CSecret",
        path: "Sources/CSecret",
        pkgConfig: "libsecret-1",
        providers: [.apt(["libsecret-1-dev"])]
    ),
    // Both are variadic all the way down (`curl_easy_setopt`,
    // `secret_password_lookup_sync`), which Swift cannot call, so a little C
    // gives them fixed signatures. See Sources/CLavaRemote/include/lava_remote.h.
    .target(
        name: "CLavaRemote",
        dependencies: ["CCurl"] + keyring,
        cSettings: remoteCSettings,
        linkerSettings: remoteLink
    ),
    // libnm, NetworkManager's own client library, for the panel's network
    // applet: the object model, kept current, and a secret-agent base class.
    .systemLibrary(
        name: "CNM",
        path: "Sources/CNM",
        pkgConfig: "libnm",
        providers: [.apt(["libnm-dev"])]
    ),
    // One NMClient on a thread of its own, posting snapshots, and the
    // panel's secret agent. GObject all the way down, so a little C again.
    // See Sources/CLavaNet/include/lava_net.h.
    .target(
        name: "CLavaNet",
        dependencies: ["CNM", "CSecret"],
        linkerSettings: [
            .linkedLibrary("nm"), .linkedLibrary("secret-1"), .linkedLibrary("gio-2.0"),
            .linkedLibrary("glib-2.0"), .linkedLibrary("gobject-2.0"),
        ]
    ),
    // Which Wi-Fi rows, in what order, and what the strip glyph says — from
    // a snapshot, with no NetworkManager. See Sources/LavaNetworkCore.
    .target(name: "LavaNetworkCore"),
    // The live session over CLavaNet: snapshots, commands, the agent's prompts.
    .target(name: "LavaNetwork", dependencies: ["CLavaNet", "LavaNetworkCore", "LavaUI"],
            swiftSettings: interopCxx),
    // GIO's D-Bus client, for BlueZ: it has no client library of its own, its
    // API is the bus. The .pc brings GLib's include paths along.
    .systemLibrary(
        name: "CGio",
        path: "Sources/CGio",
        pkgConfig: "gio-2.0",
        providers: [.apt(["libglib2.0-dev"])]
    ),
    // BlueZ's object tree on a thread of its own, posting snapshots, and the
    // panel's pairing agent. See Sources/CLavaBluetooth/include/lava_bt.h.
    .target(
        name: "CLavaBluetooth",
        dependencies: ["CGio"],
        linkerSettings: [
            .linkedLibrary("gio-2.0"), .linkedLibrary("glib-2.0"), .linkedLibrary("gobject-2.0"),
        ]
    ),
    // Which devices, in what order, what a BlueZ error means — from a
    // snapshot, with no bluetoothd. See Sources/LavaBluetoothCore.
    .target(name: "LavaBluetoothCore"),
    // The live session over CLavaBluetooth: snapshots, commands, the agent.
    .target(name: "LavaBluetooth", dependencies: ["CLavaBluetooth", "LavaBluetoothCore", "LavaUI"],
            swiftSettings: interopCxx),
    // Connections, transfers and the keyring, blocking, for worker threads.
    // What a remote folder *is* — its address, its listing — stays in
    // LavaExplorerCore, where it is a test.
    .target(name: "LavaRemote", dependencies: ["CLavaRemote", "LavaExplorerCore"]),
    // poppler-cpp, for opening, rendering and reading PDFs. Like CArchive,
    // nothing to compile: it is here for the pkg-config flags and the link.
    .systemLibrary(
        name: "CPoppler",
        path: "Sources/CPoppler",
        pkgConfig: "poppler-cpp",
        providers: [.apt(["libpoppler-cpp-dev"]), .brew(["poppler"])]
    ),
    // The one C++ file that talks to poppler, behind a C API so the model
    // above it needs no interop. See Sources/CLavaPDF/include/lava_pdf.h.
    // poppler-glib for the outline and links, which poppler-cpp lacks.
    //
    // Named by what it needs rather than by `poppler-glib`, on purpose:
    // SwiftPM reads .pc files itself, and poppler-glib.pc continues its
    // `Requires.private` over three lines with backslashes, which that
    // parser gives up on without a word — every flag from it was simply
    // missing. GObject's .pc brings GLib's include paths, CCairo brings
    // cairo's, the bridge includes poppler's glib header by full path, and
    // links the library by name below — a modulemap's `link` only counts
    // when Swift imports the module, which a C target never does.
    .systemLibrary(
        name: "CPopplerGlib",
        path: "Sources/CPopplerGlib",
        pkgConfig: "gobject-2.0",
        providers: [.apt(["libpoppler-glib-dev"])]
    ),
    .systemLibrary(
        name: "CCairo",
        path: "Sources/CCairo",
        pkgConfig: "cairo",
        providers: [.apt(["libcairo2-dev"])]
    ),
    .target(
        name: "CLavaPDF",
        dependencies: ["CPoppler", "CPopplerGlib", "CCairo"],
        cxxSettings: localCxx,
        linkerSettings: localLink + [.linkedLibrary("poppler-glib")]
    ),
    // Pages, tiles, and the text on a page: what to render, at what scale,
    // and what a drag across a page selects. No engine — a reader that
    // selects the wrong words is a test, not a screenshot.
    .target(name: "LavaPDFCore", dependencies: ["CLavaPDF"]),
    // libmpv, for LavaPlayer. Nothing to compile, like CPoppler.
    .systemLibrary(
        name: "CMpv",
        path: "Sources/CMpv",
        pkgConfig: "mpv",
        providers: [.apt(["libmpv-dev"]), .brew(["mpv"])]
    ),
    // mpv's render thread: a windowless GL context on the compositor's GPU,
    // rendering into dma-bufs the compositor imports. C, for the reason
    // CLavaPDF is. See Sources/CLavaVideo/include/lava_video.h.
    .target(
        name: "CLavaVideo",
        dependencies: ["CMpv"],
        cSettings: localC,
        linkerSettings: localLink + [.linkedLibrary("EGL", .when(platforms: [.linux])), .linkedLibrary("gbm", .when(platforms: [.linux]))]
    ),
    // The queue and the clock: what plays next, and how a time is written.
    // No mpv — what a player *decides* is a test, not a screenshot.
    .target(name: "LavaPlayerCore"),
    // VMA's implementation, once for the engine: the renderer owns the
    // allocator and CLavaForgeCMS allocates its compute buffers from it.
    .target(
        name: "CLavaVma",
        dependencies: ["CVulkan"],
        cxxSettings: [.headerSearchPath("../../third-party/vma/include")],
        linkerSettings: [.linkedLibrary("vulkan")]
    ),
    // LavaForge: a 3D engine's editor (prototype). The engine is a process of
    // its own that renders with Vulkan into dma-bufs on the compositor's GPU;
    // the app attaches them and draws the rest. The two talk over NPRPC
    // (idl/forge.npidl), so both executables are in the `haveNprpc` block.
    // The engine is C++ and Meson's (forge/): only what the app and scripts share
    // with it is built here.
    //
    // Scene, picking and the buffer-set book (math and Transform live in
    // ForgeSDK's LavaForgeMath so scripts share them). No engine, no GPU and
    // no RPC: what the two processes agree on is a test.
    .target(
        name: "LavaForgeCore",
        dependencies: [.product(name: "LavaForgeMath", package: "ForgeSDK")],
        // The build parts, which forge/ reads from the same file.
        resources: [.embedInCode("Resources/parts.json")]
    ),

    // A LavaUI app with no window and no GPU, drawn by the wlroots compositor
    // and driven by input it forwards. See Sources/LavaSurface/main.swift.
    .executableTarget(
        name: "LavaSurface",
        dependencies: ["LavaUI"]
            + (haveNprpc ? [Target.Dependency("LavaClient")] : []),
        swiftSettings: interopCxx
    ),
    // The desktop's top panel, as an ordinary LavaUI client — the shell built
    // out of the same client API an app uses. See Sources/LavaPanel.
    .executableTarget(
        name: "LavaPanel",
        dependencies: ["LavaUI", "CPulse", "LavaMpris", "LavaShell", "LavaNetwork", "LavaNetworkCore",
                       "LavaBluetooth", "LavaBluetoothCore", "LavaExplorerCore"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        resources: [
            .process("Resources"),
        ],
        swiftSettings: interopCxx
    ),
    // The dock: what is open on this workspace, as icons. The other half of a
    // shell, and the first client that needed the window list.
    .executableTarget(
        name: "LavaDock",
        dependencies: ["LavaUI", "LavaShell"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // The application launcher: everything installed, as a wall of icons.
    .executableTarget(
        name: "LavaLauncher",
        dependencies: ["LavaUI", "LavaShell"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // Ctrl+Tab / Mod+Tab: live window posters in a Scene3D shelf.
    .executableTarget(
        name: "LavaSwitcher",
        dependencies: ["LavaUI", "LavaShell"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // Right-click on the desktop or a window's title bar. Resident, started
    // by the compositor, populated over a bidi stream — it draws menus it is
    // handed and never learns what an item does.
    // See Sources/LavaContextMenu/main.swift.
    .executableTarget(
        name: "LavaContextMenu",
        dependencies: ["LavaUI", "LavaMenu"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // The lock screen. Started by the compositor per lock, never by hand: it
    // draws the password field, the compositor checks the password.
    // See Sources/LavaLock/main.swift.
    .executableTarget(
        name: "LavaLock",
        dependencies: ["LavaUI"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL"),
                            Target.Dependency("LavaBakedScene")] : []),
        swiftSettings: interopCxx
    ),
    // The control plane from a shell script: no window, no GPU, one answer
    // and exit. See Sources/LavaCtl/main.swift.
    .executableTarget(
        name: "LavaCtl",
        dependencies: haveNprpc ? [Target.Dependency("LavaClient"),
                                   Target.Dependency("LavaIDL")] : [],
        swiftSettings: interopCxx
    ),
    // The screen picker xdg-desktop-portal-wlr shells out to before a screen
    // share. See Sources/LavaChooser/main.swift.
    .executableTarget(
        name: "LavaChooser",
        dependencies: ["LavaUI"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // The desktop's settings, and the first client that changes the desktop
    // rather than asking it questions. See Sources/LavaSettings/main.swift.
    .executableTarget(
        name: "LavaSettings",
        dependencies: ["LavaUI", "LavaFindCore", "LavaNetwork", "LavaNetworkCore",
                       "LavaBluetooth", "LavaBluetoothCore"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // File search over lava-index (indexer/). Spawned per use like the
    // launcher. See Sources/LavaFind/main.swift.
    .executableTarget(
        name: "LavaFind",
        dependencies: ["LavaUI", "LavaFindCore"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // Where the compositor's VRAM went: the GPU report, as a window and as
    // `--once` text. See Sources/LavaDebug/main.swift.
    .executableTarget(
        name: "LavaDebug",
        dependencies: ["LavaUI"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                            Target.Dependency("LavaIDL")] : []),
        swiftSettings: interopCxx
    ),
    // Bundled fonts for native LavaUI apps, kept in their own target (like
    // CanvasResources) so LavaUI has no `resources:` and SwiftPM does not
    // synthesize a Foundation-importing `Bundle.module` accessor on WASI.
    .target(
        name: "LavaUIResources",
        resources: [
            .copy("Resources/fonts"),
        ]
    ),
    // The `lava_ui_v1` host imports a WASI LavaUI guest calls (fonts, theme,
    // document, frames).
    .target(name: "CLavaUIHost"),
    // Swift stand-ins for the engine's draw-command structs, font calls and
    // `std.string` when LavaUI builds for WASI without C++ interop. The pure
    // struct layouts also build natively so tests can assert byte parity with
    // `CxxCanvas`.
    .target(
        name: "LavaGuestCanvas",
        dependencies: [
            .target(name: "CLavaUIHost", condition: .when(platforms: [.wasi])),
        ]
    ),
    .target(
        name: "LavaUI",
        dependencies: [
            .target(name: "LavaFontCore", condition: .when(platforms: [.linux, .macOS])),
            .target(name: "LavaUIResources", condition: .when(platforms: [.linux, .macOS])),
            "LavaText",
            "LavaMenu",
            "LavaPaneCore",
            .target(
                name: "CxxCanvas",
                condition: .when(platforms: [.linux, .macOS])
            ),
            "CYoga",
            .target(
                name: "CanvasResources",
                condition: .when(platforms: [.linux, .macOS])
            ),
            .target(
                name: "CTracy",
                condition: .when(platforms: [.linux, .macOS])
            ),
            .target(name: "CLavaUIHost", condition: .when(platforms: [.wasi])),
            "LavaGuestCanvas",
        ],
        swiftSettings: lavaUISwiftSettings
    ),
    // Compact, stdlib-only binary Codable wire codec + JSON parser shared by
    // WASM view/model guests and native hosts (no Foundation).
    .target(name: "LavaBinaryCoding"),
    // The `lava_model_v1` host imports a WASI extension model calls (workspace
    // root, processes, timers, log, view<->model channel).
    .target(name: "CLavaModelHost"),
    // What the editor asks a WASM model that serves commands and what it
    // answers (ADR 004): stdlib-only Codable types both sides compile.
    .target(name: "LavaExtensionProtocol"),
    // The guest SDK for a WASI extension model (ADR 004): single-threaded
    // host-driven Swift concurrency executor, non-blocking HostProcess, and
    // ModelChannel over BinaryCoding.
    // JSON-RPC 2.0 over a byte stream — framing, messages, a connection
    // that routes requests to typed handlers — stdlib only, for a model that
    // speaks a protocol such as LSP. Re-exported by LavaModelGuest.
    .target(name: "LavaJSONRPC", dependencies: ["LavaBinaryCoding"]),
    // A JSON parser fed in pieces, reporting events, for files too large to
    // hold whole (`HostFiles.chunks`) — stdlib only. Re-exported by
    // LavaModelGuest.
    .target(name: "LavaJSONStream", dependencies: ["LavaBinaryCoding"]),
    // A language server for a model to be, on LavaJSONRPC: the protocol's
    // types, documents kept in step with positions converted, and the
    // lifecycle, so an extension supplies only hover, definition,
    // completion, semantic tokens and diagnostics. Stdlib only. Not
    // re-exported by LavaModelGuest: its Codable conformances are kept in
    // every binary that links it (~219 KB), so only a model serving a
    // language depends on it.
    // Serves the editor's sessions through LavaModelGuest's router.
    .target(name: "LavaLanguageServer", dependencies: ["LavaJSONRPC", "LavaModelGuest"]),
    // The editor's own settings files, served in the editor's process.
    .target(name: "LavaSettingsLanguageServer", dependencies: ["LavaLanguageServer", "LavaEditorSettings"]),
    .target(
        name: "LavaModelGuest",
        dependencies: [
            "LavaBinaryCoding",
            "LavaExtensionProtocol",
            "LavaJSONRPC",
            "LavaJSONStream",
            .target(name: "CLavaModelHost", condition: .when(platforms: [.wasi])),
        ]
    ),
    // The guest SDK a WASI LavaUI view extension depends on: re-exports
    // `LavaUI` and supplies `GuestApp`, `HostDocument`, and `HostFonts` over
    // `lava_ui_v1`.
    .target(
        name: "LavaUIGuest",
        dependencies: [
            "LavaUI",
            "LavaBinaryCoding",
            .target(name: "CLavaUIHost", condition: .when(platforms: [.wasi])),
        ],
        swiftSettings: [
            .interoperabilityMode(.Cxx, .when(platforms: [.linux])),
        ]
    ),
    // What the editor answers a LavaUI extension guest with (fonts, and the
    // font map its frames replay through). No WebAssembly runtime: the one
    // that runs the guest copies bytes in and out and calls this.
    .target(
        name: "LavaGuestHost",
        dependencies: [
            "LavaUI",
            .target(name: "CxxCanvas", condition: .when(platforms: [.linux, .macOS])),
        ],
        swiftSettings: interopCxx
    ),
    // A LavaUI extension view in a WASM store inside the editor: the
    // guest's imports over LavaGuestHost. WasmKit is imported internally, so
    // nothing above this sees it.
    .target(
        name: "LavaGuestRuntime",
        dependencies: [
            "LavaGuestHost",
            "LavaModelRuntime",
            "LavaUI",
        ] + wasmKit("WasmKit", "WasmKitWASI"),
        swiftSettings: interopCxx + wasmKitUnderCxx,
        linkerSettings: wasmKitLink
    ),
    // An engine-free WASM extension model runtime (ADR 004): runs `model.wasm`
    // over WasmKit with workspace root, child processes, timers, and the
    // view<->model channel. Usable in both LavaEditor and headless LavaEditorHost.
    .target(
        name: "LavaModelRuntime",
        dependencies: ["LavaExtensionProtocol", "LavaSystem",
                       .target(name: "LavaFolderEvents", condition: .when(platforms: [.macOS]))]
            + wasmKit("WasmKit", "WasmKitWASI"),
        linkerSettings: wasmKitLink
    ),
    // Runtime host selection stays above LavaUI so NPRPC remains optional.
    .target(
        name: "LavaHost",
        dependencies: ["LavaUI", "LavaSystem"]
            + (haveNprpc ? [Target.Dependency("LavaClient"),
                           .product(name: "NPRPC", package: "nprpc_swift")] : []),
        swiftSettings: interopCxx + (haveNprpc ? [.define("LAVA_HAS_CLIENT")] : [])
    ),
    .executableTarget(
        name: "HelloWorld",
        dependencies: [
            "LavaUI",
            "LavaHost",
        ],
        resources: [
            .process("Resources"),
        ],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "TraceLoomApp",
        dependencies: ["LavaUI", "LavaHost", "TraceLoomCore", "LavaShell"],
        resources: [.process("Resources")],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "SpotifyApp",
        dependencies: [
            "LavaUI",
            "LavaHost",
            "SpotifyCore",
            "LavaMpris",
        ],
        swiftSettings: interopCxx
    ),
    .systemLibrary(name: "CSQLite", pkgConfig: "sqlite3", providers: [.apt(["libsqlite3-dev"])]),
    .target(name: "LavaOrgNotes", dependencies: ["CSQLite", "LavaSystem"]),
    .testTarget(name: "LavaOrgNotesTests", dependencies: ["LavaOrgNotes", "LavaEditorSettings"]),
    .target(
        name: "LavaEditorApp",
        dependencies: [
            "LavaOrgNotes",
            "LavaUI", "LavaHost", "LavaText", "LavaDiffCore", "LavaGitCore", "LavaProjectCore", "LavaAgentCore",
            "LavaExplorerCore", "LavaLSPCore", "LavaEditorSettings", "LavaSettingsLanguageServer",
            "LavaTerminal", "LavaEditorSyntax",
            "LavaShell", "LavaGuestHost", "LavaGuestRuntime", "LavaModelRuntime", "LavaExtensionProtocol",
            "LavaBinaryCoding", "LavaImageViewer", "LavaViewCore", "LavaSystem",
        ] + (haveNprpc ? [Target.Dependency("LavaClient"),
                           "LavaEditorRemote", "LavaEditorHostAPI",
                           .product(name: "NPRPC", package: "nprpc_swift")] : []),
        resources: [.copy("Resources")],
        swiftSettings: interopCxx + wasmKitUnderCxx
    ),
    .executableTarget(
        name: "LavaEditor",
        dependencies: ["LavaEditorApp"],
        swiftSettings: interopCxx + wasmKitUnderCxx
    ),
    .testTarget(
        name: "LavaEditorAppTests",
        dependencies: [
            "LavaEditorApp", "LavaProjectCore", "LavaGitCore", "LavaDiffCore", "LavaUI",
            "LavaLanguageServer", "LavaModelGuest",
        ],
        swiftSettings: interopCxx + wasmKitUnderCxx
    ),
    .target(
        name: "LavaEditorSyntax",
        dependencies: [
            "LavaText",
            .product(name: "TreeSitter", package: "tree-sitter"),
            .product(name: "SwiftTreeSitter", package: "SwiftTreeSitter"),
            .product(name: "TreeSitterPython", package: "tree-sitter-python"),
            .product(name: "TreeSitterC", package: "tree-sitter-c"),
            .product(name: "TreeSitterCPP", package: "tree-sitter-cpp"),
        ],
        // One folder per grammar, `indents.scm` and whatever comes next.
        resources: [.copy("Queries")],
        swiftSettings: syntaxSettings + [.enableExperimentalFeature("CheckImplementationOnly")],
        linkerSettings: syntaxLinker
    ),
    .testTarget(name: "LavaEditorSyntaxTests", dependencies: ["LavaEditorSyntax", "LavaText"]),
    // A terminal as a view: the PTY, the session and the grid, no window.
    // LavaTerm wraps it in chrome; LavaEditor puts it in a panel.
    .target(
        name: "LavaTerminal",
        dependencies: ["LavaUI", "LavaTermCore"],
        swiftSettings: interopCxx,
        linkerSettings: [
            .linkedLibrary("util", .when(platforms: [.linux])),
        ]
    ),
    .executableTarget(
        name: "LavaTermApp",
        dependencies: ["LavaUI", "LavaHost", "LavaTermCore", "LavaTerminal"],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "WeatherApp",
        dependencies: ["LavaUI", "LavaHost", "WeatherCore"],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "LavaCalcApp",
        dependencies: ["LavaUI", "LavaHost", "LavaCalcCore"],
        swiftSettings: interopCxx
    ),
    .target(
        name: "LavaImageViewer",
        dependencies: ["LavaUI", "LavaViewCore"],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "LavaViewApp",
        dependencies: ["LavaUI", "LavaHost", "LavaViewCore", "LavaImageViewer"],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "LavaPDFApp",
        dependencies: ["LavaUI", "LavaHost", "LavaPDFCore", "LavaShell", "LavaSystem"],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "LavaPlayerApp",
        dependencies: ["LavaUI", "LavaHost", "LavaPlayerCore", "CLavaVideo", "CMpv", "LavaShell", "LavaSystem"],
        swiftSettings: interopCxx + localSwift
    ),
    .executableTarget(
        name: "LavaShotApp",
        dependencies: ["LavaUI", "LavaHost", "LavaShotCore"],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "LavaExplorerApp",
        dependencies: ["LavaUI", "LavaHost", "LavaExplorerCore", "LavaRemote", "LavaShell", "CUDisks", "LavaSystem"],
        resources: [
            .process("Resources"),
        ],
        swiftSettings: interopCxx
    ),
    .executableTarget(
        name: "LavaBench",
        dependencies: ["LavaUI", "LavaText", "TraceLoomCore", "LavaTermCore", "LavaEditorApp"],
        swiftSettings: interopCxx + wasmKitUnderCxx
    ),
    .testTarget(name: "LavaTextTests", dependencies: ["LavaText"], resources: [.copy("Fixtures")]),
    .testTarget(name: "LavaMenuTests", dependencies: ["LavaMenu"]),
    .testTarget(name: "LavaShellTests", dependencies: ["LavaShell"]),
    .testTarget(name: "LavaNetworkCoreTests", dependencies: ["LavaNetworkCore"]),
    // Against a mock NetworkManager on a private system bus; skipped unless
    // LAVA_NET_TEST_BUS names one. See tools/mock_networkmanager.py.
    .testTarget(name: "LavaNetworkTests", dependencies: ["LavaNetwork", "LavaNetworkCore"],
                swiftSettings: interopCxx),
    .testTarget(name: "LavaBluetoothCoreTests", dependencies: ["LavaBluetoothCore"]),
    // Against python-dbusmock's BlueZ on a private system bus; skipped unless
    // LAVA_BT_TEST_BUS names one. See tools/mock_bluez.py.
    .testTarget(name: "LavaBluetoothTests", dependencies: ["LavaBluetooth", "LavaBluetoothCore"],
                swiftSettings: interopCxx),
    .testTarget(name: "TraceLoomCoreTests", dependencies: ["TraceLoomCore"]),
    .testTarget(
        name: "LavaUITests",
        dependencies: ["LavaUI", "LavaGuestCanvas"],
        swiftSettings: interopCxx
    ),
    .testTarget(name: "LavaBinaryCodingTests", dependencies: ["LavaBinaryCoding"]),
    .testTarget(name: "LavaJSONRPCTests", dependencies: ["LavaJSONRPC"]),
    .testTarget(name: "LavaJSONStreamTests", dependencies: ["LavaJSONStream"]),
    .testTarget(name: "LavaLanguageServerTests", dependencies: ["LavaLanguageServer"]),
    .testTarget(name: "LavaSettingsLanguageServerTests",
                dependencies: ["LavaSettingsLanguageServer", "LavaEditorSettings"]),
    // The editor's LSP client against the guest SDK's server, in one process.
    .testTarget(name: "LavaLanguageServerInteropTests", dependencies: ["LavaLanguageServer", "LavaLSPCore"]),
    .testTarget(name: "LavaGuestHostTests", dependencies: ["LavaGuestHost", "LavaUI"], swiftSettings: interopCxx),
    .testTarget(
        name: "LavaGuestRuntimeTests",
        dependencies: ["LavaGuestRuntime", "LavaGuestHost", "LavaUI", "LavaBinaryCoding"] + wasmKit("WAT"),
        swiftSettings: interopCxx + wasmKitUnderCxx
    ),
    .testTarget(
        name: "LavaModelRuntimeTests",
        dependencies: ["LavaModelRuntime", "LavaExtensionProtocol", "LavaBinaryCoding"] + wasmKit("WAT")
    ),
    .testTarget(name: "LavaTermCoreTests", dependencies: ["LavaTermCore"]),
    .testTarget(name: "LavaTerminalTests", dependencies: ["LavaTerminal", "LavaTermCore"], swiftSettings: interopCxx),
    .testTarget(name: "WeatherCoreTests", dependencies: ["WeatherCore"]),
    .testTarget(name: "LavaCalcCoreTests", dependencies: ["LavaCalcCore"]),
    .testTarget(name: "LavaViewCoreTests", dependencies: ["LavaViewCore"]),
    .testTarget(name: "LavaDiffCoreTests", dependencies: ["LavaDiffCore"]),
    .testTarget(name: "LavaAgentCoreTests", dependencies: ["LavaAgentCore"]),
    .testTarget(name: "LavaGitCoreTests", dependencies: ["LavaGitCore"]),
    .testTarget(name: "LavaProjectCoreTests", dependencies: ["LavaProjectCore", "LavaGitCore"]),
    .testTarget(name: "LavaLSPCoreTests", dependencies: ["LavaLSPCore"]),
    .testTarget(name: "LavaEditorSettingsTests", dependencies: ["LavaEditorSettings"]),
    .testTarget(name: "LavaFontCoreTests", dependencies: ["LavaFontCore", "CFontconfig"]),
    .testTarget(name: "LavaPDFCoreTests", dependencies: ["LavaPDFCore"]),
    .testTarget(name: "LavaPlayerCoreTests", dependencies: ["LavaPlayerCore"]),
    .testTarget(name: "LavaForgeCoreTests", dependencies: ["LavaForgeCore"]),
    .testTarget(name: "LavaFindCoreTests", dependencies: ["LavaFindCore"]),
    .testTarget(name: "LavaShotCoreTests", dependencies: ["LavaShotCore"]),
    .testTarget(name: "LavaExplorerCoreTests", dependencies: ["LavaExplorerCore"]),
    .testTarget(name: "LavaPaneCoreTests", dependencies: ["LavaPaneCore"]),
    .testTarget(name: "LavaRemoteTests", dependencies: ["LavaRemote", "LavaExplorerCore"]),
    .testTarget(name: "LavaArchiveTests", dependencies: ["LavaArchive", "CArchive"]),
]

if haveNprpc {
    products.append(.library(name: "LavaEditorHostAPI", targets: ["LavaEditorHostAPI"]))
    products.append(.library(name: "LavaEditorRemote", targets: ["LavaEditorRemote"]))
    products.append(.executable(name: "lava-editor-host", targets: ["LavaEditorHost"]))
    products.append(.executable(name: "LavaForge", targets: ["LavaForgeApp"]))
    products.append(.library(name: "LavaBakedScene", targets: ["LavaBakedScene"]))
    targets.append(contentsOf: [
        // idl/editor_host.npidl: what LavaEditor asks of a folder on another
        // machine, and what the host there answers.
        Target.target(name: "LavaEditorHostAPI",
                      dependencies: [.product(name: "NPRPC", package: "nprpc_swift")],
                      swiftSettings: interopCxx),
        // Remote workspaces, both ends: the host's servants over the editor's
        // own `Local…` code, and the conversions to and from the wire. No
        // engine — the host runs on machines with no screen.
        Target.target(name: "LavaEditorRemote",
                      dependencies: ["LavaEditorHostAPI", "LavaProjectCore", "LavaGitCore",
                                     "LavaExplorerCore", "LavaLSPCore", "LavaTermCore",
                                     "LavaModelRuntime",
                                     .product(name: "NPRPC", package: "nprpc_swift")],
                      swiftSettings: interopCxx + wasmKitUnderCxx),
        Target.executableTarget(name: "LavaEditorHost",
                                dependencies: ["LavaEditorRemote", "LavaEditorHostAPI",
                                               .product(name: "NPRPC", package: "nprpc_swift")],
                                swiftSettings: interopCxx + wasmKitUnderCxx),
        Target.testTarget(name: "LavaEditorRemoteTests",
                          dependencies: ["LavaEditorRemote", "LavaEditorHostAPI", "LavaProjectCore",
                                         "LavaGitCore", "LavaLSPCore", "LavaTermCore",
                                         "LavaModelRuntime", "LavaBinaryCoding",
                                         .product(name: "NPRPC", package: "nprpc_swift")] + wasmKit("WAT"),
                          swiftSettings: interopCxx + wasmKitUnderCxx),
        // idl/forge.npidl: LavaForge and its engine. Stubs plus the
        // conversions to LavaForgeCore's types.
        Target.target(name: "LavaForgeAPI",
                      dependencies: ["LavaForgeCore", .product(name: "NPRPC", package: "nprpc_swift")],
                      swiftSettings: interopCxx),
        // Embeddable live 3D scene view (`BakedScene` + `BakedSceneController`)
        // backed by a headless `LavaForgeEngine --play` process.
        Target.target(name: "LavaBakedScene",
                      dependencies: ["LavaUI", "LavaClient", "LavaForgeCore", "LavaForgeAPI",
                                     .product(name: "NPRPC", package: "nprpc_swift")],
                      swiftSettings: interopCxx),
        // LavaClient for the process's one NPRPC runtime, which the viewport
        // object is hosted on.
        Target.executableTarget(name: "LavaForgeApp",
                                dependencies: ["LavaUI", "LavaHost", "LavaClient", "LavaForgeCore", "LavaPaneCore",
                                               "LavaForgeAPI",
                                               .product(name: "NPRPC", package: "nprpc_swift")],
                                swiftSettings: interopCxx),
        Target.target(
            name: "LavaIDL",
            dependencies: [.product(name: "NPRPC", package: "nprpc_swift")],
            swiftSettings: interopCxx
        ),
        Target.target(
            name: "LavaClient",
            dependencies: [
                "LavaUI", "LavaIDL",
                .product(name: "NPRPC", package: "nprpc_swift"),
            ],
            swiftSettings: interopCxx
        ),
    ])
}

#if os(macOS)
// The editor host and what it is made of (docs/lavaeditor-macos-host.md), and
// LavaUI with the apps known to build on it: most of the rest needs the
// compositor or a Linux library, and a plain `swift build` or
// `swift test` builds all there is. `LAVA_ALL_TARGETS=1` keeps everything, for
// building WASI guests on a Mac.
if ProcessInfo.processInfo.environment["LAVA_ALL_TARGETS"] != "1" {
    let byName = Dictionary(uniqueKeysWithValues: targets.map { ($0.name, $0) })
    var kept = Set<String>()
    var queue = haveNprpc ? ["LavaEditorHost", "LavaEditorRemoteTests"] : []
    queue += ["LavaArchiveTests", "LavaExplorerCoreTests", "LavaGitCoreTests", "LavaLSPCoreTests",
              "LavaModelRuntimeTests", "LavaPaneCoreTests", "LavaProjectCoreTests", "LavaTermCoreTests"]
    // The canvas engine draws through MoltenVK. Left out where the Vulkan
    // loader is not installed, so the host builds without it.
    let haveVulkan = ["/opt/homebrew", "/usr/local"].contains {
        FileManager.default.fileExists(atPath: $0 + "/include/vulkan/vulkan.h")
    }
    if haveVulkan {
        queue += ["HelloWorld", "LavaCalcApp", "LavaUITests", "LavaTextTests", "LavaMenuTests",
                  "LavaEditor", "LavaEditorAppTests", "LavaEditorSyntaxTests", "LavaEditorSettingsTests",
                  "LavaTerminalTests", "LavaGuestHostTests", "LavaGuestRuntimeTests", "LavaAgentCoreTests",
                  "LavaDiffCoreTests", "LavaShellTests", "LavaViewCoreTests", "LavaOrgNotesTests",
                  "LavaTermApp", "LavaViewApp", "WeatherApp", "TraceLoomApp",
                  "WeatherCoreTests", "TraceLoomCoreTests", "SpotifyApp"]
        // The rest each need a library more, and are left out without it.
        func has(_ header: String) -> Bool {
            FileManager.default.fileExists(atPath: homebrew + "/" + header)
        }
        queue += ["LavaPassApp", "LavaPassCoreTests"]
        if has("include/poppler/cpp/poppler-document.h") { queue += ["LavaPDFApp", "LavaPDFCoreTests"] }
        if has("include/mpv/client.h") { queue += ["LavaPlayerApp", "LavaPlayerCoreTests"] }
        if has("opt/curl/include/curl/curl.h") && has("include/libssh2.h") {
            queue += ["LavaExplorerApp", "LavaRemoteTests"]
        }
    }
    while let name = queue.popLast() {
        guard let target = byName[name], kept.insert(name).inserted else { continue }
        for dependency in target.dependencies {
            switch dependency {
            case .targetItem(let name, _), .byNameItem(let name, _): queue.append(name)
            default: break
            }
        }
    }
    targets.removeAll { !kept.contains($0.name) }
    products.removeAll { product in
        let parts = (product as? Product.Library)?.targets ?? (product as? Product.Executable)?.targets ?? []
        return !kept.isSuperset(of: parts)
    }
}
#endif

// Post-SwiftCrossUI: C++ interop (CxxCanvas). No Gtk.
// LavaUI = declarative View DSL + Yoga + draw list + engine bridge.
// Canvas engine is built by SwiftPM via the `CxxCanvas` target in this package.
let package = Package(
    name: "HelloWorld",
    platforms: [.macOS(.v15)],
    products: products,
    dependencies: packageDependencies,
    targets: targets,
    // Same C++23 as canvas_swift so interop headers parse consistently.
    cxxLanguageStandard: .gnucxx2b
)

// See `wasmKitImport`. Empty, and so a no-op, when WasmKit is built from source.
for target in package.targets where target.type != .system && target.type != .binary && !wasmKitImport.isEmpty {
    target.swiftSettings = (target.swiftSettings ?? []) + wasmKitImport
}
