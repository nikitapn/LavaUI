// swift-tools-version: 6.4
import PackageDescription

// Runs the LavaUI guest (../Sources/Demo) with stand-in fonts: fixed
// advances, and glyph ids that are the characters themselves, so a recorded
// frame reads back as text at positions.
let package = Package(
    name: "LavaUIGuestHost",
    dependencies: [.package(url: "https://github.com/swiftwasm/WasmKit.git", exact: "0.5.0")],
    targets: [
        .executableTarget(name: "LavaUIHost", dependencies: [
            .product(name: "WasmKit", package: "WasmKit"),
            .product(name: "WasmKitWASI", package: "WasmKit"),
        ], swiftSettings: [.swiftLanguageMode(.v5)]),
    ]
)
