// swift-tools-version: 6.4
import PackageDescription

// A spike: LavaUI built for a WASI guest (docs/adr-002-wasm-view-layout.md).
// Its sources are the repository's own, symlinked, so what fails to build
// here is the real seam between LavaUI and the engine.
let package = Package(
    name: "LavaUIGuest",
    targets: [
        .target(
            name: "CYoga",
            sources: [
                "include/yoga/YGConfig.cpp", "include/yoga/YGEnums.cpp", "include/yoga/YGNode.cpp",
                "include/yoga/YGNodeLayout.cpp", "include/yoga/YGNodeStyle.cpp", "include/yoga/YGPixelGrid.cpp",
                "include/yoga/YGValue.cpp", "include/yoga/algorithm/AbsoluteLayout.cpp",
                "include/yoga/algorithm/Baseline.cpp", "include/yoga/algorithm/Cache.cpp",
                "include/yoga/algorithm/CalculateLayout.cpp", "include/yoga/algorithm/FlexLine.cpp",
                "include/yoga/algorithm/PixelGrid.cpp", "include/yoga/config/Config.cpp",
                "include/yoga/debug/AssertFatal.cpp", "include/yoga/debug/Log.cpp", "include/yoga/event/event.cpp",
                "include/yoga/node/LayoutResults.cpp", "include/yoga/node/Node.cpp",
            ],
            publicHeadersPath: "include",
            // WASI has no C++ exception runtime. Yoga throws only on a fatal
            // assertion, and without exceptions it aborts there instead.
            cxxSettings: [.headerSearchPath("include"), .unsafeFlags(["-fno-exceptions"])]
        ),
        // The draw-command structs, in Swift (see DrawCommands.swift), and
        // the kinds generated from the drawlist IDL.
        .target(name: "CxxCanvas", dependencies: ["CLavaUIHost", "CxxStdlib"]),
        // `std.string`, which LavaUI's font layer hands the engine.
        .target(name: "CxxStdlib"),
        // The host imports a LavaUI guest calls: fonts.
        .target(name: "CLavaUIHost"),
        .target(name: "LavaText"),
        .target(name: "LavaMenu"),
        // No C++ interop: see DrawCommands.swift.
        .target(name: "LavaUI", dependencies: ["CYoga", "CxxCanvas", "CxxStdlib", "LavaText", "LavaMenu"]),
        // A view laid out and recorded in the guest (`lava_start`).
        .executableTarget(name: "Demo", dependencies: ["LavaUI", "CLavaUIHost", "CxxCanvas"]),
    ],
    cxxLanguageStandard: .cxx20
)
