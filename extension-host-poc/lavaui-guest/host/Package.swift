// swift-tools-version: 6.4
import PackageDescription

// Runs the LavaUI guest (../Sources/Demo) the way the editor will: its font
// calls answered by the editor's own faces (LavaGuestHost, in the main
// package), and its frame checked against the same view laid out natively.
let package = Package(
    name: "LavaUIGuestHost",
    dependencies: [
        .package(url: "https://github.com/swiftwasm/WasmKit.git", exact: "0.5.0"),
        .package(name: "helloworld", path: "../../.."),
    ],
    targets: [
        .executableTarget(name: "LavaUIHost", dependencies: [
            .product(name: "WasmKit", package: "WasmKit"),
            .product(name: "WasmKitWASI", package: "WasmKit"),
            .product(name: "LavaGuestHost", package: "helloworld"),
            .product(name: "LavaUI", package: "helloworld"),
        ], swiftSettings: [
            .swiftLanguageMode(.v5), .interoperabilityMode(.Cxx),
            // LavaUI's API is C++ (canvas), so this target imports with C++
            // interop, and then WasmKit's C header is read as C++, which
            // has no `_Bool`.
            .unsafeFlags(["-Xcc", "-D_Bool=bool"]),
        ]),
    ],
    cxxLanguageStandard: .gnucxx2b
)
