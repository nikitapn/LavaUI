// swift-tools-version: 6.4
import Foundation
import PackageDescription

// The main package links a prebuilt WasmKit when there is one (its
// `wasmKitPrebuilt`); a module importing LavaGuestRuntime has to find
// WasmKit's modules then, and this one is outside that package's reach.
// The main package also checks the prebuilt version; a stale one fails here
// to build rather than quietly mixing two WasmKits.
let wasmKitImport: [SwiftSetting] = {
    let out = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
        .appendingPathComponent("../../../third-party/wasmkit-prebuilt/out").standardized.path
    guard ProcessInfo.processInfo.environment["LAVA_WASMKIT"] != "source",
          FileManager.default.fileExists(atPath: out + "/libWasmKitPrebuilt.a") else { return [] }
    return [.unsafeFlags(["-I", out + "/Modules", "-Xcc", "-fmodule-map-file=" + out + "/include/_CWasmKit/module.modulemap"])]
}()

// Runs the LavaUI guest (../Sources/Demo) the way the editor will:
// LavaGuestRuntime (the main package) instantiates it with the editor's
// fonts, and the frame is checked against the same view laid out natively.
let package = Package(
    name: "LavaUIGuestHost",
    dependencies: [
        .package(name: "helloworld", path: "../../.."),
    ],
    targets: [
        .executableTarget(name: "LavaUIHost", dependencies: [
            .product(name: "LavaGuestRuntime", package: "helloworld"),
            .product(name: "LavaGuestHost", package: "helloworld"),
            .product(name: "LavaUI", package: "helloworld"),
        ], swiftSettings: [
            .swiftLanguageMode(.v5), .interoperabilityMode(.Cxx),
            // Every C++-interop module that imports LavaGuestRuntime loads
            // WasmKit's C header too, as C++, which has no `_Bool`.
            .unsafeFlags(["-Xcc", "-D_Bool=bool"]),
        ] + wasmKitImport),
    ],
    cxxLanguageStandard: .gnucxx2b
)
