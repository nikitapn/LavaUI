// swift-tools-version: 6.4
import PackageDescription

// A pure `view.wasm` LavaUI extension (ADR 002, ADR 004): runs inside the
// editor's bounded WasmKit store with zero Foundation dependency.
let package = Package(
    name: "JSONOverview",
    dependencies: [
        .package(name: "helloworld", path: "../.."),
    ],
    targets: [
        .executableTarget(
            name: "JSONOverview",
            dependencies: [
                .product(name: "LavaUIGuest", package: "helloworld"),
            ]
        ),
    ]
)
