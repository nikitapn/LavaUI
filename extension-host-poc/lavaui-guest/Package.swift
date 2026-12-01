// swift-tools-version: 6.4
import PackageDescription

// A LavaUI view extension built for `wasm32-unknown-wasip1` against the main
// repository's `LavaUIGuest` SDK product (docs/adr-002-wasm-view-layout.md).
let package = Package(
    name: "LavaUIDemoGuest",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .executableTarget(
            name: "Demo",
            dependencies: [.product(name: "LavaUIGuest", package: "helloworld")]
        ),
    ]
)
