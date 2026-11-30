// swift-tools-version: 6.4
import PackageDescription

// `Codable` to compact bytes and back, with nothing but the standard
// library: what an extension's view and model send each other over their
// channel (docs/adr-004-extension-view-model.md). Builds for the WASI guest
// and natively, where its tests run.
let package = Package(
    name: "BinaryCoding",
    products: [.library(name: "BinaryCoding", targets: ["BinaryCoding"])],
    targets: [
        .target(name: "BinaryCoding"),
        .testTarget(name: "BinaryCodingTests", dependencies: ["BinaryCoding"]),
    ]
)
