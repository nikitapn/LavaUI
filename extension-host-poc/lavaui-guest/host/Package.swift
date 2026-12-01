// swift-tools-version: 6.4
import PackageDescription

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
        ]),
    ],
    cxxLanguageStandard: .gnucxx2b
)
